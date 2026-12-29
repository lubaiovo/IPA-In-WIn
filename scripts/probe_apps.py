"""批量隐藏探测 IPA/.app，按停止原因汇总；--dry-run 只读取输入。"""

from __future__ import annotations

import argparse
import csv
import ctypes
from ctypes import wintypes
from collections import Counter
from dataclasses import dataclass
from datetime import datetime
import hashlib
import importlib.util
import json
import math
import os
from pathlib import Path, PurePosixPath
import plistlib
import re
import struct
import subprocess
import sys
import time
from urllib.parse import quote
from xml.parsers.expat import ExpatError
import zipfile


ROOT = Path(__file__).resolve().parents[1]
UUID = re.compile(r"\b[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}\b", re.I)
UNSUPPORTED = re.compile(r"\b(?:unimplemented|not implemented|not supported|unsupported)\b", re.I)
JIT = re.compile(
    r"(?:instruction not supported by the JIT|undefined/unsupported instruction|"
    r"unknown instruction|unimplemented (?:ARM64 |AArch64 )?instruction|"
    r"unsupported (?:ARM64 |AArch64 )?instruction)\s*[:(]?\s*(0x[0-9a-f]{1,8})\b",
    re.I,
)


@dataclass
class App:
    path: Path
    bundle_id: str = ""
    name: str = ""
    version: str = ""
    error: str = ""


def path_key(path: Path) -> str:
    return os.path.normcase(str(path.resolve()))


def input_paths(paths: list[Path], list_file: Path | None) -> list[Path]:
    if list_file:
        for line in list_file.read_text(encoding="utf-8").lstrip("\ufeff").splitlines():
            line = line.strip()
            if line and not line.startswith("#"):
                path = Path(line)
                paths.append(path if path.is_absolute() else list_file.parent / path)
    found: dict[str, Path] = {}
    for path in paths:
        path = path.expanduser().resolve()
        if path.is_dir() and path.suffix.lower() != ".app":
            # 只检查这一层和下一层，避免扫描 App 内的扩展包及框架。
            children = list(path.iterdir())
            candidates = [p for p in children if
                          (p.is_file() and p.suffix.lower() == ".ipa") or
                          (p.is_dir() and p.suffix.lower() == ".app")]
            for child in children:
                if child.is_dir() and child.suffix.lower() != ".app":
                    candidates.extend(p for p in child.iterdir()
                                      if p.is_dir() and p.suffix.lower() == ".app")
            candidates.sort(key=lambda p: str(p).casefold())
            if not candidates:
                candidates = [path]
        else:
            candidates = [path]
        for candidate in candidates:
            found.setdefault(path_key(candidate), candidate)
    return list(found.values())


def read_app(path: Path) -> App:
    app = App(path=path, name=path.stem)
    try:
        if path.suffix.lower() == ".ipa" and path.is_file():
            with zipfile.ZipFile(path) as archive:
                matches = []
                for entry in archive.infolist():
                    parts = PurePosixPath(entry.filename).parts
                    if (len(parts) == 3 and parts[0] == "Payload"
                            and parts[1].endswith(".app") and parts[2] == "Info.plist"):
                        matches.append(entry)
                if len(matches) != 1:
                    raise ValueError(f"Payload 下应有一个主应用 Info.plist，找到 {len(matches)} 个")
                info = plistlib.loads(archive.read(matches[0]))
        elif path.suffix.lower() == ".app" and path.is_dir():
            info = plistlib.loads((path / "Info.plist").read_bytes())
        else:
            raise ValueError("路径不存在或不是 IPA/.app，或目录中没有候选应用")
        if not isinstance(info, dict):
            raise ValueError("Info.plist 顶层不是字典")
        bundle = info.get("CFBundleIdentifier")
        if not isinstance(bundle, str) or not bundle.strip():
            raise ValueError("Info.plist 缺少有效的 CFBundleIdentifier")
        app.bundle_id = bundle.strip()
        name = info.get("CFBundleDisplayName") or info.get("CFBundleName")
        app.name = str(name) if name else path.stem
        app.version = str(info.get("CFBundleShortVersionString") or "")
    except (OSError, ValueError, TypeError, OverflowError, zipfile.BadZipFile,
            RuntimeError, EOFError, ExpatError) as error:
        app.error = str(error)
    return app


def normalize_stop(text: str, *, unsupported: bool = False) -> str:
    # main.cpp 添加 exec/XPC 包装；聚合依据是内部缺口，不是哪个服务先遇到它。
    text = text.strip()
    text = re.sub(r"^.*?\bstopped:\s*", "", text, flags=re.I)
    text = re.sub(r"^(?:\[[\w -]+\]\s*)+", "", text)
    text = re.sub(r"^XPC service\s+[^:]+:\s*", "", text)
    if unsupported:
        # kernel_files/kernel/bsd 的后缀之后只有参数上下文，例如 (length=...)。
        text = re.split(r"\s+(?:is |are )?not (?:implemented|supported)\b",
                        text, maxsplit=1, flags=re.I)[0]
        text = re.sub(r"^unsupported\s*[: -]?\s*", "", text, flags=re.I)
        text = re.sub(r"\bunsupported\b(?:\s*:)?", "", text, flags=re.I)
    # 保留 Mach/syscall/selector 等十进制编号；只抹去运行间变化的定位信息。
    text = re.sub(r"\s+at\s+0x[0-9a-f]+.*$", "", text, flags=re.I)
    text = UUID.sub("<uuid>", text)
    text = re.sub(r"\b(?:pid|tid)\s*[=: ]\s*\d+\b", "", text, flags=re.I)
    # 路径中的时间戳、设备实例与随机十六进制组件不能拆分同一停点。
    text = re.sub(r"(?<=[/\\._-])(?:\d{10,}|[0-9a-f]{16,})(?=[/\\.\s'\"]|$)",
                  "<id>", text, flags=re.I)
    text = re.sub(r"0x[0-9a-f]+\b", "<hex>", text, flags=re.I)
    text = re.sub(r"\s+", " ", text).strip(" ,:;")
    return text or "未提供停止描述"


def log_tail(path: Path) -> str:
    if not path.is_file():
        return ""
    # 日志可能很大，分类只需末尾；忽略截断处或客体输出中的坏字节。
    with path.open("rb") as stream:
        stream.seek(0, os.SEEK_END)
        start = max(0, stream.tell() - 256 * 1024)
        stream.seek(start)
        data = stream.read()
    if start and b"\n" in data:
        data = data.split(b"\n", 1)[1]
    return data.decode("utf-8", errors="replace")


def read_json(path: Path) -> object:
    return json.loads(path.read_text(encoding="utf-8"))


def report_part(report: dict, key: str) -> dict:
    value = report.get(key)
    return value if isinstance(value, dict) else {}


def integer(value: object) -> int | None:
    try:
        return int(value) if value is not None else None
    except (TypeError, ValueError, OverflowError):
        return None


def first_symbol(backtrace: object) -> str:
    lines = backtrace if isinstance(backtrace, list) else str(backtrace or "").splitlines()
    for line in lines:
        # guest_process.cpp::describe 当前提供 [映像+偏移] 或 [hle/缺失符号]。
        # 保留相对偏移以区分同一库中的不同等待点，丢弃绝对 PC。
        if isinstance(line, dict):
            symbol = line.get("symbol") or line.get("function")
            if symbol:
                return str(symbol)
            continue
        line = re.sub(r"^\s*#\d+\s*", "", str(line))
        line = re.sub(r"^0x[0-9a-f]+\s*", "", line, flags=re.I).strip()
        if line and re.search(r"[A-Za-z_\u0080-\uffff]", line) and not line.startswith("registers:"):
            return line
    return ""


def explicit_stop(text: str) -> tuple[str, str] | None:
    if match := JIT.search(text):
        return "jit-instruction", f"JIT 未支持指令 {match[1].lower()}"
    if UNSUPPORTED.search(text):
        return "unsupported", normalize_stop(text, unsupported=True)
    return None


def classify(report: dict | None, tail: str, host_code: int | None,
             host_timeout: bool = False) -> tuple[str, str]:
    if report is None:
        last = next((line.strip() for line in reversed(tail.splitlines()) if line.strip()), "无运行日志")
        return "runner-error", last
    client, server = report_part(report, "client"), report_part(report, "server")
    # 客户程序的原始停点优先；不能被退出时服务端的次生错误覆盖。
    for part in (client, server):
        if part.get("fault"):
            text = str(part["fault"])
            return explicit_stop(text) or ("fault", normalize_stop(text))
    parts = (report, client, server, report_part(report, "result"))
    timed_out = host_timeout or host_code == 124 or any(
        integer(part.get("exit_code")) == 124
        or part.get("timed_out") is True or part.get("timeout") is True
        or str(part.get("status", "")).lower() in {"timeout", "timed_out"}
        for part in parts
    ) or bool(re.search(r"host time limit .* reached|\bexecution timed out\b", tail, re.I))
    frames = integer(client.get("presented_frames"))
    if timed_out:
        symbol = first_symbol(client.get("main_backtrace")) or first_symbol(server.get("main_backtrace"))
        detail = (f"{frames} 帧" if frames is not None else "帧数未知") + (f"；主线程 {symbol}" if symbol else "")
        # A static consent dialog can be a single presentation. Neither a
        # blank image nor responsiveness can be inferred from the count.
        return {None: "timeout-unknown", 0: "timeout-no-frame", 1: "timeout-single-frame"}.get(
            frames, "timeout-multiple-frames"), detail
    # 只有缺少结构化故障、且不是运行至时限时才回退到日志。
    lines = tail.splitlines()
    stops = [line for line in lines if "stopped:" in line or "[unsupported]" in line]
    for text in stops or reversed(lines):
        if stop := explicit_stop(text):
            return stop
    result = report_part(report, "result")
    if result.get("error") or str(result.get("status", "")).endswith("failed"):
        return "runner-error", normalize_stop(str(result.get("error") or result["status"]))
    code = integer(client.get("exit_code"))
    return "exited", f"退出码 {code if code is not None else host_code}"


def command(args: argparse.Namespace, app: App, folder: Path) -> list[str]:
    argv = [args.runner, args.scene_host, "--client-app", app.path,
            "--dyld-cache", args.dyld_cache, "--dyld-start", "--launchd-service",
            "com.apple.frontboard.systemappservices", "--shim", args.shim,
            "--hidden-window", "--mute-audio", "--frame-summary"]
    if not args.precise_faults:
        argv.append("--fast-faults")
    if args.network:
        argv.append("--network")
    if args.frame_hashes:
        argv.extend(["--frame-timings", folder / "timing.csv", "--frame-hashes"])
    argv.extend(["--device-state", folder / "device", "--display-settings", folder / "display.json",
                 "--report", folder / "run.json", "--exec-timeout-ms", str(math.ceil(args.seconds * 1000)),
                 "--capture-frame", folder / "frame.bmp", "--capture-frame-count", str(args.frames),
                 "--capture-frame-step", str(args.frame_step)])
    if args.frame_interval:
        argv.extend(["--capture-frame-interval-ms", str(max(1, math.ceil(args.frame_interval * 1000)))])
    argv.extend(args.runner_arg)
    argv.extend(["--", app.bundle_id])
    return list(map(str, argv))


def process_names() -> list[str]:
    """所有进程的映像名。tlhelp32.h 的快照不需要 WMI，受限账户也能完整枚举。"""
    class Entry(ctypes.Structure):  # PROCESSENTRY32W
        _fields_ = [("size", wintypes.DWORD), ("usage", wintypes.DWORD), ("pid", wintypes.DWORD),
                    ("heap", ctypes.c_size_t), ("module", wintypes.DWORD), ("threads", wintypes.DWORD),
                    ("parent", wintypes.DWORD), ("priority", wintypes.LONG), ("flags", wintypes.DWORD),
                    ("name", wintypes.WCHAR * 260)]
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    kernel.CreateToolhelp32Snapshot.argtypes = [wintypes.DWORD, wintypes.DWORD]
    for call in (kernel.Process32FirstW, kernel.Process32NextW):
        call.argtypes = [wintypes.HANDLE, ctypes.POINTER(Entry)]
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    snapshot = kernel.CreateToolhelp32Snapshot(2, 0)  # TH32CS_SNAPPROCESS
    if snapshot in (None, ctypes.c_void_p(-1).value):
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        entry = Entry(size=ctypes.sizeof(Entry))
        names = []
        more = kernel.Process32FirstW(snapshot, ctypes.byref(entry))
        while more:
            names.append(entry.name)
            more = kernel.Process32NextW(snapshot, ctypes.byref(entry))
        if ctypes.get_last_error() != 18:  # ERROR_NO_MORE_FILES
            raise ctypes.WinError(ctypes.get_last_error())
        return names
    finally:
        kernel.CloseHandle(snapshot)


def wait_for_runner(no_wait: bool) -> None:
    while True:
        names = sorted({name for name in process_names() if name.lower().startswith("ipa-runner")})
        if not names:
            return
        message = "已有运行器：" + "、".join(names)
        if no_wait:
            raise RuntimeError(message + "；--no-wait 已停止批次")
        print(message + "；5 秒后再检查", flush=True)
        time.sleep(5)


def convert_frames(folder: Path, *, keep_bmp: bool = False) -> list[str]:
    bitmaps = sorted(folder.glob("frame*.bmp"))
    if bitmaps:
        try:
            spec = importlib.util.spec_from_file_location("hidden_frame_probe", ROOT / "scripts/dev/hidden_frame_probe.py")
            module = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(module)
        except Exception as error:
            print(f"截图转换器导入失败，保留 BMP：{error}", file=sys.stderr)
        else:
            for bitmap in bitmaps:
                try:
                    if module.png_from_bmp(bitmap, bitmap.with_suffix(".png")) and not keep_bmp:
                        bitmap.unlink()
                except (OSError, ValueError, struct.error) as error:
                    print(f"截图转换失败，保留 {bitmap.name}：{error}", file=sys.stderr)
    # In frame order (frame.png is frame 1, frame-N.png frame N); the last one
    # shows where the run ended.
    def order(path: Path) -> int:
        digits = path.stem.rpartition("-")[2]
        return int(digits) if digits.isdigit() else 1
    return [str(p) for p in sorted(folder.glob("frame*.png"), key=order)]


def write_json(path: Path, value: object) -> None:
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def digest(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def executable(app: Path) -> Path:
    with (app / "Info.plist").open("rb") as stream:
        name = plistlib.load(stream).get("CFBundleExecutable")
    if not isinstance(name, str) or not name or Path(name).name != name:
        raise ValueError("无效的 CFBundleExecutable")
    binary = (app / name).resolve()
    if binary.parent != app.resolve():
        raise ValueError("主程序不在应用目录中")
    return binary


def fingerprint(args: argparse.Namespace, app: App) -> dict:
    # Keep evidence per run so that resuming a batch never attributes old
    # results to a newly built runner. A .app digest covers its main binary only.
    archive = app.path.is_file()
    return {"input_kind": "ipa" if archive else "executable",
            "input_sha256": digest(app.path if archive else executable(app.path)),
            "runner_sha256": digest(args.runner), "shim_sha256": digest(args.shim),
            "scene_sha256": digest(executable(args.scene_host)), "cache": str(args.dyld_cache),
            "network": args.network, "renderer": "DXGI default" if args.default_adapter else "WARP",
            **({"trace_adapter": True} if args.default_adapter or args.frame_hashes else {}),
            **({"frame_hashes": True} if args.frame_hashes else {}), "seconds": args.seconds,
            **({"resource_interval_seconds": 1} if args.resources else {}),
            "precise_faults": args.precise_faults, "taps": [list(t) for t in args.tap],
            "frames": args.frames, "frame_step": args.frame_step, "frame_interval": args.frame_interval,
            "runner_args": args.runner_arg, "display": {"profile": "iphone13", "orientation": "portrait",
                                                       "refresh_hz": 60}}


def renderer_env(args: argparse.Namespace) -> dict:
    env = os.environ.copy()
    if args.default_adapter:
        env.pop("IPA_D3D12_WARP", None)
    else:
        env["IPA_D3D12_WARP"] = "1"
    if args.default_adapter or args.frame_hashes:
        env["IPA_METAL_LOCK_TIMING"] = "1"
    else:
        env.pop("IPA_METAL_LOCK_TIMING", None)
    return env


def observed_adapters(log: Path) -> list[dict]:
    pattern = re.compile(r'\[metal-adapter\] pid=(\d+) name="([^"]+)" luid=(0x[0-9a-fA-F]+)')
    with log.open(encoding="utf8", errors="replace") as stream:
        return [dict(pid=int(pid), name=name, luid=luid)
                for line in stream for pid, name, luid in pattern.findall(line)]


def frame_record(folder: Path, *, create: bool = False) -> dict:
    from dev.analyze_frame_content import analyze
    # Keep the original captures. On resume, independently reconstruct the
    # distribution and check every captured bitmap before reusing evidence.
    path = folder / "content.json"
    try:
        data = analyze(folder)
        if not data["checked_bitmaps"] or data["checked_bitmaps"][0] != 1:
            raise ValueError("missing first screenshot")
        data.update(timing_sha256=digest(folder / "timing.csv"), report_sha256=digest(folder / "run.json"))
        if create:
            write_json(path, data)
        elif read_json(path) != data:
            raise ValueError("content.json does not match runner evidence")
        return data
    except (OSError, ValueError, KeyError, TypeError, AttributeError, csv.Error, OverflowError) as exc:
        return {"error": str(exc) or type(exc).__name__}


def service_shutdown(report: dict) -> dict | None:
    """Keep incomplete or older evidence distinct from a measured empty domain."""
    shutdown = report_part(report, "service_shutdown")
    elapsed = shutdown.get("elapsed_us")
    jobs = shutdown.get("jobs")
    if type(elapsed) is not int or elapsed < 0 or not isinstance(jobs, list):
        return None
    pids = set()
    for job in jobs:
        if not isinstance(job, dict):
            return None
        pid = job.get("pid")
        if (type(pid) is not int or pid <= 0 or pid in pids or not isinstance(job.get("label"), str)
                or job.get("kind") not in ("xpc", "daemon", "boot")
                or type(job.get("exit_code")) is not int or "fault" not in job
                or not isinstance(job["fault"], (str, type(None)))
                or type(job.get("shutdown_signal")) is not int or job["shutdown_signal"] not in (0, 9, 15)
                or type(job.get("deadline_kill")) is not bool or type(job.get("unscheduled")) is not bool
                or "signal_to_finish_us" not in job):
            return None
        duration = job["signal_to_finish_us"]
        if duration is not None and (type(duration) is not int or duration < 0 or duration > elapsed
                                     or not job["shutdown_signal"]):
            return None
        if job["deadline_kill"] and job["shutdown_signal"] != 15:
            return None
        pids.add(pid)
    return shutdown


def result_row(app: App, folder: Path, host_code: int | None = None,
               elapsed: float | None = None, host_timeout: bool = False, *, fresh: bool = False) -> dict:
    report = None
    report_error = ""
    if (folder / "run.json").is_file():
        try:
            value = read_json(folder / "run.json")
            if not isinstance(value, dict) or not (report_part(value, "client") or report_part(value, "result")):
                raise ValueError("run.json 缺少应用运行结果")
            report = value
        except (OSError, ValueError) as error:
            report_error = f"run.json 无法解析：{error}"
    category, detail = classify(report, log_tail(folder / "run.log"), host_code, host_timeout)
    if report_error:
        detail = report_error
    if app.error:
        category, detail = "bad-input", app.error
    client = report_part(report or {}, "client")
    record = folder / "fingerprint.json"
    metadata = read_json(record) if record.is_file() else None
    resources = resource_record(folder)
    status = "bad-input" if app.error else "complete" if report is not None else "incomplete"
    adapters = content = None
    if metadata and metadata.get("trace_adapter"):
        adapters = observed_adapters(folder / "run.log") if (folder / "run.log").is_file() else []
    if metadata and metadata.get("frame_hashes"):
        content = frame_record(folder, create=fresh)
        if "error" in content:
            status = "incomplete"
    return {"input": str(app.path), "name": app.name, "version": app.version,
            "bundle_id": app.bundle_id, "status": status, "fingerprint": metadata,
            "host_exit_code": host_code, "client_exit_code": integer(client.get("exit_code")),
            "presented_frames": integer(client.get("presented_frames")),
            "software_duplicates": integer(client.get("software_duplicates")),
            "resources": resources, "service_shutdown": service_shutdown(report or {}),
            "adapters": adapters, "content": content,
            "first_present_after_start_us": integer(client.get("first_present_after_start_us")),
            "category": category, "detail": detail, "elapsed_seconds": elapsed,
            "directory": str(folder), "screenshots": convert_frames(folder, keep_bmp=content is not None)}


def folder_for(out: Path, app: App, index: int) -> Path:
    # 文件名不能允许 plist 中的路径分隔符逃逸，也不能依赖显示名的语言。
    stem = re.sub(r"[^A-Za-z0-9._-]", "_", app.bundle_id)[:160].strip(". ") or "bad-input"
    folder = out / f"{stem}-{index:04d}"
    suffix = 1
    while folder.exists():
        folder = out / f"{stem}-{index:04d}-{suffix}"
        suffix += 1
    return folder


def resource_record(folder: Path) -> dict | None:
    try:
        record = read_json(folder / "resources.json")
    except (OSError, ValueError):
        return None
    if not isinstance(record, dict) or not isinstance(record.get("samples"), list) or not record["samples"]:
        return None
    if not all(isinstance(sample, dict) for sample in record["samples"]):
        return None
    return record


def completed_runs(out: Path) -> dict[str, dict]:
    completed = {}
    if not out.is_dir():
        return completed
    previous = {}
    try:
        summary = read_json(out / "summary.json")
        if isinstance(summary, list):
            previous = {path_key(Path(row["directory"])): row for row in summary
                        if isinstance(row, dict) and row.get("directory")}
    except (OSError, ValueError):
        pass
    for folder in sorted(out.iterdir(), key=lambda p: p.stat().st_mtime_ns):
        if not (folder / "run.json").is_file():
            continue
        try:
            report = read_json(folder / "run.json")
            if not isinstance(report, dict) or not report_part(report, "client"):
                continue
            metadata_path = folder / "fingerprint.json"
            metadata = read_json(metadata_path) if metadata_path.is_file() else None
            if metadata_path.is_file() and not isinstance(metadata, dict):
                continue
            if metadata and metadata.get("resource_interval_seconds") and not resource_record(folder):
                continue
            if metadata and metadata.get("frame_hashes") and "error" in frame_record(folder):
                continue
            if metadata and metadata.get("trace_adapter") and not (folder / "run.log").is_file():
                continue
        except (OSError, ValueError):
            continue
        row = previous.get(path_key(folder), {})
        source = row.get("input")
        if not source:
            try:
                argv = read_json(folder / "command.json")
                source = argv[argv.index("--client-app") + 1]
            except (OSError, ValueError, TypeError, IndexError, AttributeError):
                continue
        completed[path_key(Path(source))] = {"folder": folder, "row": row, "fingerprint": metadata}
    return completed


def cell(value: object) -> str:
    return str(value if value is not None else "—").replace("|", "\\|").replace("\n", "<br>").replace("\r", "")


def aggregate(rows: list[dict]) -> list[tuple[tuple[str, str], int]]:
    counts = Counter((row["category"], row["detail"]) for row in rows)
    return sorted(counts.items(), key=lambda item: (-item[1], item[0]))


def summary(out: Path, rows: list[dict]) -> None:
    write_json(out / "summary.json", rows)
    lines = ["# 应用探测汇总", "", "首帧从运行器启动算起。帧数是呈现次数，不能据此判断画面内容、可交互性或流畅度。"
             "软件重复数仅含与上一张软件画面完全相同而复用的提交，旧版缺失时显示 —。"
             "timeout 表示达到观察时限。版本哈希和运行条件见 summary.json。", "",
             "| 应用 | 版本 | Bundle ID | 输入 | 宿主退出码 | 客体退出码 | 帧数 | 软件重复数 | 首帧（秒） | 分类 | 停点 | 耗时（秒） | 截图 |",
             "| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |"]
    for row in rows:
        links = []
        for screenshot in row["screenshots"]:
            relative = Path(screenshot).relative_to(out).as_posix()
            links.append(f"[{cell(Path(screenshot).name)}]({quote(relative, safe='/')})")
        elapsed = row["elapsed_seconds"]
        first = row.get("first_present_after_start_us")
        values = [row["name"], row["version"], row["bundle_id"], row["input"],
                  row["host_exit_code"], row["client_exit_code"], row["presented_frames"],
                  row.get("software_duplicates"),
                  f"{first / 1e6:.3f}" if first is not None else None,
                  row["category"], row["detail"], f"{elapsed:.2f}" if elapsed is not None else None]
        lines.append("| " + " | ".join(map(cell, values)) + " | " + (" ".join(links) or "—") + " |")
    if any(row.get("adapters") is not None for row in rows):
        lines.extend(["", "## 显示设备与画面内容", "",
                      "适配器来自 Metal 初始化日志。未观测到时不推断硬件。内容帧含首帧及每次 RGB 或尺寸变化，返回旧画面也计入。"
                      "不同画面按尺寸与 RGB 去重。内容间隔含静止等待，不代表触摸响应时间。"
                      "逐帧读回、散列和日志会增加耗时，不与普通启动混算。间隔和散列开销单位均为毫秒。", "",
                      "| 应用 | 请求 | 实测适配器 | 内容帧 | 不同画面 | 间隔数 | p50 | p95 | p99 | 最长 | 散列 p50 | 证据 |",
                      "| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |"])
        for row in rows:
            devices = sorted({f"{a['name']} ({a['luid']})" for a in row.get("adapters") or []})
            data = row.get("content") or {}
            gaps = data.get("content_intervals", {})
            values = [row["name"], (row.get("fingerprint") or {}).get("renderer"), ", ".join(devices) or "未观测",
                      data.get("content_frames"), data.get("distinct"), gaps.get("count")]
            for value in [gaps.get(k) for k in ("p50_ms", "p95_ms", "p99_ms", "max_ms")] + [data.get("hash_cost", {}).get("p50_ms")]:
                values.append(f"{value:.3f}" if value is not None else None)
            evidence = cell(data.get("error"))
            if "checked_bitmaps" in data:
                path = (Path(row["directory"]) / "content.json").relative_to(out).as_posix()
                evidence = f"[核对 {len(data['checked_bitmaps'])} 图]({quote(path, safe='/')})"
            lines.append("| " + " | ".join(map(cell, values)) + f" | {evidence} |")
    if any(row.get("service_shutdown") for row in rows):
        lines.extend(["", "## 后台服务关停", "",
                      "耗时从开始关停到所有服务工作线程结束。任务数包含提前结束与重新启动的实例。"
                      "超时只统计等待 SIGTERM 后到期的任务，正常调度的 SIGKILL 单独记录在原始报告。"
                      "缺少完整记录时显示 —。应用主进程的结果单独统计。", "",
                      "| 应用 | 关停毫秒 | 任务数 | 超时 | 信号投递失败 | 故障 |",
                      "| --- | ---: | ---: | --- | --- | --- |"])
        for row in rows:
            data = row.get("service_shutdown")
            if not data:
                lines.append(f"| {cell(row['name'])} | — | — | — | — | — |")
                continue
            jobs = data["jobs"]
            values = [row["name"], f"{data['elapsed_us']/1000:.3f}", len(jobs)]
            for field in ("deadline_kill", "unscheduled", "fault"):
                values.append(", ".join(f"{job['label']} ({job['pid']})" for job in jobs if job[field]) or "0")
            lines.append("| " + " | ".join(map(cell, values)) + " |")
    if any(row.get("resources") for row in rows):
        lines.extend(["", "## 运行器资源", "", "CPU 为进程内所有线程累计用时，含启动和关停。工作集峰值取系统计数器，专用字节峰值取约每秒一次的样本。",
                      "", "| 应用 | CPU 秒 | 工作集峰值 MiB | 采样专用字节峰值 MiB | 原始记录 |",
                      "| --- | ---: | ---: | ---: | --- |"])
        for row in rows:
            data = row.get("resources")
            if not data:
                continue
            cpu = data.get("final_cpu_s")
            values = [row["name"], f"{cpu:.3f}" if isinstance(cpu, (int, float)) else None]
            for key in ("peak_working_set", "private_bytes"):
                peak = max((s[key] for s in data["samples"] if isinstance(s.get(key), int)), default=None)
                values.append(f"{peak / 2**20:.1f}" if peak is not None else None)
            path = (Path(row["directory"]) / "resources.json").relative_to(out).as_posix()
            lines.append("| " + " | ".join(map(cell, values)) + f" | [采样]({quote(path, safe='/')}) |")
    lines.extend(["", "## 停点统计", "", "| 分类 | 停点 | 次数 |", "| --- | --- | --- |"])
    lines.extend(f"| {cell(category)} | {cell(detail)} | {count} |"
                 for (category, detail), count in aggregate(rows))
    (out / "summary.md").write_text("\n".join(lines) + "\n", encoding="utf-8")


def run_app(args: argparse.Namespace, app: App, folder: Path, metadata: dict | None) -> dict:
    if not app.error:
        wait_for_runner(args.no_wait)
    folder.mkdir(parents=True, exist_ok=False)
    argv = command(args, app, folder) if not app.error else []
    write_json(folder / "command.json", argv)
    if app.error:
        (folder / "run.log").write_text(app.error + "\n", encoding="utf-8")
        return result_row(app, folder, elapsed=0.0)
    (folder / "device").mkdir()
    write_json(folder / "fingerprint.json", metadata)
    write_json(folder / "display.json", metadata["display"])
    started = time.monotonic()
    host_code, timed_out = None, False
    with (folder / "run.log").open("w", encoding="utf-8") as log:
        try:
            process = subprocess.Popen(argv, env=renderer_env(args),
                                       stdout=log, stderr=subprocess.STDOUT,
                                       creationflags=subprocess.CREATE_NO_WINDOW)
        except OSError as error:
            log.write(f"\n[probe] 无法启动运行器：{error}\n")
        else:
            samples = []
            next_sample = started

            def sample():
                nonlocal next_sample
                try:
                    samples.append(runner_sample(process, started))
                except OSError as error:
                    samples.append({"elapsed_s": time.monotonic() - started, "error": str(error)})
                next_sample = time.monotonic() + 1

            def wait_until(deadline):
                while process.poll() is None:
                    now = time.monotonic()
                    if now >= deadline:
                        return
                    if args.resources and now >= next_sample:
                        sample()
                    remaining = deadline - now
                    if args.resources:
                        remaining = min(remaining, next_sample - now)
                    try:
                        process.wait(timeout=remaining)
                    except subprocess.TimeoutExpired:
                        pass

            end = started + args.seconds + 70
            for at, x, y in sorted(args.tap):
                wait_until(min(started + at, end))
                if process.poll() is not None or time.monotonic() >= end:
                    break
                log.flush()
                log.write(f"[probe] 第 {at:g} 秒点击 ({x:g}, {y:g})：{'已发送' if tap(process.pid, x, y) else '未找到窗口'}\n")
                log.flush()
            wait_until(end)
            host_code = process.poll()
            if host_code is None:
                process.kill()
                process.wait()
                timed_out = True
                log.write(f"\n[probe] 宿主子进程超时（{args.seconds + 70:g} 秒）\n")
            if args.resources:
                sample()
                write_json(folder / "resources.json", {"samples": samples, "host_timeout": timed_out,
                           "final_cpu_s": samples[-1]["cpu_100ns"] / 1e7 if "cpu_100ns" in samples[-1] else None})
    return result_row(app, folder, host_code, round(time.monotonic() - started, 3), timed_out, fresh=True)


class ProcessMemory(ctypes.Structure):
    # Windows SDK 10.0.26100.0, Psapi.h PROCESS_MEMORY_COUNTERS_EX
    _fields_ = [("cb", wintypes.DWORD), ("faults", wintypes.DWORD)] + [
        (name, ctypes.c_size_t) for name in (
            "peak_working_set", "working_set", "peak_paged", "paged", "peak_nonpaged",
            "nonpaged", "pagefile", "peak_pagefile", "private_bytes")]


def runner_sample(process, started):
    """Cumulative process CPU (all its threads) and working set. No guest-side instrumentation."""
    api = ctypes.WinDLL("kernel32", use_last_error=True)
    api.GetProcessTimes.argtypes = [wintypes.HANDLE] + [ctypes.POINTER(wintypes.FILETIME)] * 4
    api.K32GetProcessMemoryInfo.argtypes = [wintypes.HANDLE, ctypes.POINTER(ProcessMemory), wintypes.DWORD]
    # Popen owns this handle through wait(). A PID may get reused on exit.
    handle = wintypes.HANDLE(int(process._handle))
    times = [wintypes.FILETIME() for _ in range(4)]
    if not api.GetProcessTimes(handle, *(ctypes.byref(t) for t in times)):
        raise ctypes.WinError(ctypes.get_last_error())
    cpu = sum((t.dwHighDateTime << 32) + t.dwLowDateTime for t in times[2:])
    row = {"elapsed_s": round(time.monotonic() - started, 6), "cpu_100ns": cpu}
    mem = ProcessMemory()
    mem.cb = ctypes.sizeof(mem)
    if api.K32GetProcessMemoryInfo(handle, ctypes.byref(mem), mem.cb):
        row.update(working_set=mem.working_set, peak_working_set=mem.peak_working_set,
                   private_bytes=mem.private_bytes)
    else:
        row["memory_error"] = ctypes.get_last_error()
    return row


def tap(pid: int, x: float, y: float) -> bool:
    """Posts a left click to the runner's hidden window without changing focus, at a fraction of its picture."""
    from ctypes import wintypes as w
    api = ctypes.WinDLL("user32", use_last_error=True)
    callback = ctypes.WINFUNCTYPE(w.BOOL, w.HWND, w.LPARAM)
    api.EnumWindows.argtypes = [callback, w.LPARAM]
    api.GetWindowThreadProcessId.argtypes = [w.HWND, ctypes.POINTER(w.DWORD)]
    api.GetClassNameW.argtypes = [w.HWND, w.LPWSTR, ctypes.c_int]
    api.GetClientRect.argtypes = [w.HWND, ctypes.POINTER(w.RECT)]
    api.PostMessageW.argtypes = [w.HWND, w.UINT, w.WPARAM, w.LPARAM]
    api.GetWindow.argtypes, api.GetWindow.restype = [w.HWND, w.UINT], w.HWND
    found = []

    @callback
    def visit(handle, _):
        owner, name = w.DWORD(), ctypes.create_unicode_buffer(96)
        api.GetWindowThreadProcessId(handle, ctypes.byref(owner))
        api.GetClassNameW(handle, name, len(name))
        if owner.value == pid and name.value == "IPAWorkbench.NativeFrame":
            found.append(handle)
        return True

    api.EnumWindows(visit, 0)
    picture = api.GetWindow(found[0], 5) if found else None  # GW_CHILD: the picture below the title bar
    if not picture:
        return False
    rect = w.RECT()
    api.GetClientRect(picture, ctypes.byref(rect))
    at = int(rect.right * x) | (int(rect.bottom * y) << 16)
    if not api.PostMessageW(picture, 0x201, 1, at):  # WM_LBUTTONDOWN, MK_LBUTTON
        return False
    # Held for a few frames: games under WARP draw a few frames a second and
    # may drop a touch that begins and ends between two of them.
    time.sleep(0.4)
    return bool(api.PostMessageW(picture, 0x202, 0, at))  # WM_LBUTTONUP


def tap_spec(value: str) -> tuple[float, float, float]:
    try:
        seconds, point = value.split(":", 1)
        x, y = point.split(",", 1)
        result = float(seconds), float(x), float(y)
    except ValueError:
        raise argparse.ArgumentTypeError("格式为 秒:x,y，x、y 为 0 到 1 的窗口比例") from None
    if not (math.isfinite(result[0]) and result[0] >= 0 and 0 <= result[1] <= 1 and 0 <= result[2] <= 1):
        raise argparse.ArgumentTypeError("秒数不能为负，x、y 必须在 0 到 1 之间")
    return result


def positive_seconds(value: str) -> float:
    number = float(value)
    if not math.isfinite(number) or number <= 0:
        raise argparse.ArgumentTypeError("秒数必须是大于零的有限数")
    return number


def positive_int(value: str) -> int:
    number = int(value)
    if number <= 0:
        raise argparse.ArgumentTypeError("帧数必须大于零")
    return number


def parser() -> argparse.ArgumentParser:
    result = argparse.ArgumentParser(description=__doc__, add_help=False,
        epilog="列表内相对路径以列表文件所在目录为基准；目录只找本层 IPA 和最多一层子目录中的 .app。--resume 在原目录追加。")
    result.add_argument("-h", "--help", action="help", help="显示帮助并退出")
    result.add_argument("paths", metavar="路径", nargs="*", type=Path, help="IPA、.app 或包含应用的目录")
    result.add_argument("--list", type=Path, dest="list_file", metavar="文件", help="UTF-8 路径列表，# 开头为注释")
    result.add_argument("--runner", type=Path, default=ROOT / ".build/native/Release/ipa-runner-staged.exe", help="宿主运行器路径")
    result.add_argument("--shim", type=Path, default=ROOT / ".build/native-guest/IPAShim-staged.dylib", help="客体垫片路径")
    result.add_argument("--dyld-cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e", help="dyld 缓存路径")
    result.add_argument("--scene-host", type=Path, default=ROOT / ".build/native-guest/SceneHost.app", help="SceneHost 应用路径")
    result.add_argument("--seconds", type=positive_seconds, default=60, help="客体执行秒数，默认 60；宿主额外等待 70 秒")
    result.add_argument("--network", action="store_true", help="启用网络（默认关闭）")
    result.add_argument("--default-adapter", action="store_true", help="请求 DXGI 默认设备并记录所见 Metal 适配器（默认 WARP）")
    result.add_argument("--frame-hashes", action="store_true", help="诊断每次呈现的 RGB 内容，保留 BMP、帧时间及实际设备日志，增加读回开销")
    result.add_argument("--resources", action="store_true", help="每秒记录宿主运行器累计 CPU 时间、工作集和专用字节")
    result.add_argument("--precise-faults", action="store_true", help="使用精确故障模式（默认 --fast-faults）")
    result.add_argument("--frames", type=positive_int, default=8, help="截图帧数，默认 8")
    result.add_argument("--frame-step", type=positive_int, default=1, help="每隔几帧截一张，默认 1")
    result.add_argument("--frame-interval", type=positive_seconds, metavar="秒",
                        help="改为按时间截图：首帧之后每隔这么多秒截一张，仍以 --frames 为上限；适合看运行结束时的画面")
    result.add_argument("--tap", type=tap_spec, action="append", default=[], metavar="秒:x,y",
                        help="启动后第几秒点击窗口内的比例坐标，可重复，例如 25:0.5,0.707")
    result.add_argument("--runner-arg", action="append", default=[], metavar="参数",
                        help="原样追加给运行器的参数（放在 -- 之前），可重复，例如 --runner-arg=--trace-kernel")
    result.add_argument("--out", type=Path, help="输出目录，默认 .build/reports/probe/年月日-时分秒")
    result.add_argument("--no-wait", action="store_true", help="已有 ipa-runner 进程时直接报错退出")
    result.add_argument("--dry-run", action="store_true", help="只读取输入并打印命令，不启动运行器、不写文件或设备目录")
    result.add_argument("--resume", type=Path, metavar="目录", help="复用同条件的完整记录，文件或参数改变时重测")
    return result


def main() -> int:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")
    cli = parser()
    args = cli.parse_args()
    if not args.paths and not args.list_file:
        cli.error("请提供输入路径或 --list 文件")
    if args.resume and not args.resume.is_dir():
        cli.error("--resume 目录不存在")
    if args.resume and args.out and path_key(args.resume) != path_key(args.out):
        cli.error("--resume 与 --out 必须指向同一个目录")
    out = (args.resume or args.out or ROOT / ".build/reports/probe" / datetime.now().strftime("%Y%m%d-%H%M%S")).resolve()
    for key in ("runner", "shim", "dyld_cache", "scene_host"):
        setattr(args, key, getattr(args, key).expanduser().resolve())
    try:
        paths = input_paths(args.paths, args.list_file)
        done = completed_runs(out) if args.resume else {}
    except (OSError, ValueError) as error:
        cli.error(str(error))
    rows = []
    exit_code = 0
    try:
        for index, path in enumerate(paths, 1):
            app = read_app(path)
            previous = done.get(path_key(path))
            metadata = None
            if not app.error and (not args.dry_run or previous):
                try:
                    metadata = fingerprint(args, app)
                except (OSError, ValueError, ExpatError) as error:
                    app.error = f"无法确认测试文件：{error}"
                    previous = None
                if previous and metadata:
                    if previous["fingerprint"] != metadata:
                        print(f"重新运行：{app.name}（文件或运行条件变化）", flush=True)
                        previous = None
            if previous:
                old = previous["row"]
                # 已完成的运行不因原 IPA 被移动或后来损坏而改为 bad-input。
                app = App(path, old.get("bundle_id") or app.bundle_id,
                          old.get("name") or app.name, old.get("version") or app.version)
                print(f"跳过：{app.name}（已有 run.json）", flush=True)
                if not args.dry_run:
                    rows.append(result_row(app, previous["folder"], old.get("host_exit_code"), old.get("elapsed_seconds")))
                continue
            folder = folder_for(out, app, index)
            print(f"[{index}/{len(paths)}] {app.name} | {app.version} | {app.bundle_id}", flush=True)
            if args.dry_run:
                if app.error:
                    print(f"bad-input: {app.error}", flush=True)
                else:
                    prefix = "IPA_D3D12_WARP=<unset> " if args.default_adapter else "IPA_D3D12_WARP=1 "
                    if args.default_adapter or args.frame_hashes:
                        prefix += "IPA_METAL_LOCK_TIMING=1 "
                    print(prefix + subprocess.list2cmdline(command(args, app, folder)), flush=True)
                continue
            row = run_app(args, app, folder, metadata)
            rows.append(row)
            summary(out, rows)  # 每个应用完成即落盘，批次中断后仍可续跑。
            print(f"{row['category']}: {row['detail']}", flush=True)
    except (OSError, RuntimeError) as error:
        print(f"错误：{error}", file=sys.stderr)
        exit_code = 2
    except KeyboardInterrupt:
        print("批次已中断；已完成结果可用 --resume 续跑", file=sys.stderr)
        exit_code = 130
    finally:
        if rows:
            summary(out, rows)
    if not args.dry_run and rows:
        print("\n停点统计\n分类\t次数\t停点")
        for (category, detail), count in aggregate(rows):
            print(f"{category}\t{count}\t{detail}")
        print(f"汇总：{out / 'summary.md'}")
    return exit_code


if __name__ == "__main__":
    raise SystemExit(main())
