"""Offline Studio import, first presentation and orderly close for each pinned IPA.

No taps or text entry. Each application gets an empty test library. A captured
frame is evidence of presentation only. Review the PNGs separately.
"""
import copy
import csv
import ctypes
from ctypes import wintypes
import json
from pathlib import Path
import shutil
from statistics import median
import subprocess
import tempfile
import time

from verify_studio_app import inspect_original, read_launch, require
from verify_studio_launch import digest, environment, prepare, studio_parser
from verify_text_input import find_picture
from dev.hidden_frame_probe import png_from_bmp


def close_after_first(proc, work, case, row):
    launch = read_launch(work/"launch.json", proc, time.monotonic()+110)
    row.update(import_ms=launch["import_ms"], spawn_ms=launch["spawn_ms"])
    require(launch["id"] == case["bundle"] and launch["version"] == case["version"]
            and Path(launch["program"]).samefile(work/".build/native/Release/ipa-runner.exe")
            and launch["activations"] == 1 and "--hidden-window" in launch["arguments"]
            and "--network" not in launch["arguments"], "unexpected launch")
    pid = launch["pid"]
    limit = time.monotonic()+28
    first = work/"app/logs/frame.bmp"
    while proc.poll() is None and time.monotonic() < limit and not first.is_file():
        time.sleep(.05)
    require(first.is_file(), "no first capture before deadline")
    api, picture = find_picture(pid, limit)
    api.GetParent.restype = wintypes.HWND
    parent = wintypes.HWND(api.GetParent(wintypes.HWND(picture)))
    until = min(limit, time.monotonic()+4)
    while time.monotonic() < until and proc.poll() is None:
        time.sleep(.05)
    owner = wintypes.DWORD()
    api.GetWindowThreadProcessId(parent, ctypes.byref(owner))
    require(parent and owner.value == pid and proc.poll() is None and not api.IsWindowVisible(parent),
            "no matching hidden window to close")
    if not api.PostMessageW(parent, 0x10, 0, 0):
        raise ctypes.WinError(ctypes.get_last_error())
    row["close_sent"] = True


def collect(work, folder, row):
    logs = work/"app/logs"
    for path in [work/"launch.json", *logs.glob("studio-*"), logs/"timing.csv"]:
        if path.is_file():
            shutil.copyfile(path, folder/path.name)
    reports = list(folder.glob("studio-*.json"))
    if len(reports) == 1:
        result = json.loads(reports[0].read_bytes())
        client = result.get("client") or {}
        shutdown = result.get("service_shutdown") or {}
        row.update(exit=client.get("exit_code"), fault=client.get("fault"),
                   server_fault=(result.get("server") or {}).get("fault"),
                   network=result.get("network_enabled"), muted=client.get("audio_muted"),
                   first_us=client.get("first_present_after_start_us"), frames=client.get("presented_frames"),
                   shutdown_us=shutdown.get("elapsed_us"),
                   failed_jobs=sum(bool(j["fault"] or j["deadline_kill"]) for j in shutdown.get("jobs", [])))
    if (logs/"timing.csv").exists():
        with (logs/"timing.csv").open() as f:
            row["timings"] = sum(1 for _ in csv.DictReader(f))
    captures = sorted(logs.glob("frame*.bmp"), key=lambda p: 1 if p.stem == "frame" else int(p.stem[6:]))
    row["captures"] = {p.name:digest(p) for p in captures}
    for p in dict.fromkeys(captures[:1] + captures[-1:]):
        require(png_from_bmp(p,folder/p.with_suffix(".png").name), "incomplete capture")


def run(args, source, row, folder):
    ipa = Path(source["input"]).resolve(strict=True)
    case = dict(bundle=source["bundle_id"], version=source["version"],
                sha256=source["fingerprint"]["input_sha256"])
    row.update(case)
    app, executable, binary = inspect_original(ipa, case)
    row["binary"] = binary
    # Qt installs long resource names successfully. Keep regular paths for the
    # probe, but let Windows enumerate those same files during Python cleanup.
    with tempfile.TemporaryDirectory(dir="\\\\?\\" + str(folder)) as temp:
        opts = copy.copy(args)
        opts.out = folder/Path(temp).name/"probe"
        require(opts.out.parent.samefile(temp), "unexpected temporary directory")
        _, work, sources, tools = prepare(opts)
        row["hashes"] = {k:digest(p) for k,p in sources.items()}
        with environment(work, args.qt) as env, (folder/"studio.log").open("xb") as log:
            proc = subprocess.Popen([sources["probe"], work, ipa], cwd=work, env=env,
                                    stdout=log, stderr=log, creationflags=subprocess.CREATE_NO_WINDOW)
            try:
                close_after_first(proc, work, case, row)
            finally:
                try:
                    row["probe_exit"] = proc.wait(timeout=90)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
                    raise
                finally:
                    collect(work, folder, row)
        launch = json.loads((folder/"launch.json").read_bytes())
        dest = work/"app/installed/apps"/ipa.stem/app
        require(Path(launch["installed"]).samefile(dest) and Path(launch["source"]).samefile(ipa)
                and digest(dest/executable) == binary and digest(ipa) == case["sha256"],
                "unexpected installed program or input")
        require(all(digest(p) == row["hashes"][k] for k,p in sources.items())
                and all(digest(work/".build/native/Release"/f) == sha for f,sha in tools.items()),
                "test binaries changed")
        require(row["probe_exit"] == launch["exit"] == row["exit"] == 0 and row["fault"] is None
                and row["server_fault"] is None and row["shutdown_us"] is not None and row["failed_jobs"] == 0
                and row["network"] is False and row["muted"] and row["timings"] == row["frames"] > 0
                and row["captures"] and row["first_us"] > 0, "unclean run or missing frame evidence")


def audit(out, apps, fingerprint):
    """Reconcile the saved results with the probe and runner, without launching."""
    report = json.loads((out/"result.json").read_bytes())
    rows = report["applications"]
    require(report["matrix"] == fingerprint and report["profile"] == "iphone13"
            and report["renderer"] == "WARP" and report["network"] is False
            and report["count"] == len(rows) == len(apps), "wrong or incomplete matrix")
    measurements = []
    for i, (row, source) in enumerate(zip(rows, apps), 1):
        folder = out/f"{i:02}"
        require(row["index"] == i and row["name"] == source["name"]
                and row["bundle"] == source["bundle_id"] and row["version"] == source["version"]
                and row["sha256"] == source["fingerprint"]["input_sha256"], f"{i} unexpected input")
        if not row["passed"]:
            print(i, row.get("error"))
            continue
        require(row["hashes"] == rows[0]["hashes"] and row["close_sent"] and row["probe_exit"] == 0,
                f"{i} different build or failed close")
        launch = json.loads((folder/"launch.json").read_bytes())
        flags = launch["arguments"]
        require(launch["id"] == row["bundle"] and launch["version"] == row["version"]
                and launch["exit"] == 0 and launch["activations"] == 1 and not launch["reopen"]
                and "--hidden-window" in flags and "--mute-audio" in flags and "--network" not in flags
                and launch["import_ms"] == row["import_ms"] and launch["spawn_ms"] == row["spawn_ms"],
                f"{i} launch mismatch")
        path, = folder.glob("studio-*.json")
        result = json.loads(path.read_bytes())
        client, services = result["client"], result["service_shutdown"]
        require(not result["network_enabled"] and client["audio_muted"] and not result["server"]["fault"]
                and client["exit_code"] == row["exit"] == 0 and client["fault"] is None
                and client["first_present_after_start_us"] == row["first_us"] > 0
                and services["elapsed_us"] == row["shutdown_us"] and services["jobs"]
                and not any(j["deadline_kill"] or j["fault"] for j in services["jobs"]), f"{i} failed run")
        with (folder/"timing.csv").open() as f:
            frames = list(csv.DictReader(f))
        require(len(frames) == row["frames"] == client["presented_frames"] > 0
                and all(int(frame["frame"]) == n for n,frame in enumerate(frames,1))
                and all(int(a["dxgi_present_us"]) < int(b["dxgi_present_us"]) for a,b in zip(frames,frames[1:])),
                f"{i} invalid timeline")
        captures = [("frame" if n == 1 else f"frame-{n}") for n,f in enumerate(frames,1) if int(f["captured"])]
        require(captures and set(row["captures"]) == {f"{stem}.bmp" for stem in captures}
                and all((folder/f"{stem}.png").read_bytes().startswith(b"\x89PNG\r\n\x1a\n")
                        for stem in {captures[0], captures[-1]}), f"{i} capture mismatch")
        measurements.append([row["import_ms"], row["first_us"]/1000, row["shutdown_us"]/1000])
    summary = dict(count=len(apps), verified=len(measurements), matrix=fingerprint,
                   columns=["import_ms","first_ms","shutdown_ms"], timings=measurements,
                   median=[median(v) for v in zip(*measurements)], maximum=[max(v) for v in zip(*measurements)])
    print("verified", summary["verified"], "of", len(apps), "median ms", summary["median"], "max ms", summary["maximum"])
    (out/"audit.json").write_text(json.dumps(summary, indent=2), encoding="utf8")
    return 0 if report["passed"] and len(measurements) == len(apps) else 1


def main():
    parser = studio_parser(__doc__)
    parser.add_argument("--matrix", type=Path, required=True)
    parser.add_argument("--audit", action="store_true", help="only check an existing output directory")
    args = parser.parse_args()
    out = args.out.resolve()
    apps = json.loads(args.matrix.read_bytes())
    require(apps and len({r["bundle_id"] for r in apps}) == len(apps), "empty or duplicate matrix")
    if args.audit:
        return audit(out, apps, digest(args.matrix))
    out.mkdir(parents=True, exist_ok=False)
    rows = []
    report = dict(matrix=digest(args.matrix), profile="iphone13", renderer="WARP", network=False,
                  count=len(apps), applications=rows, passed=False)

    def save():
        (out/"result.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf8")

    save()
    for index, source in enumerate(apps,1):
        folder = out/f"{index:02}"
        folder.mkdir()
        row = dict(index=index,name=source["name"],passed=False)
        rows.append(row)
        try:
            run(args, source, row, folder)
            row["passed"] = True
        except Exception as exc:
            row["error"] = str(exc)
        print(index, row["name"], row["passed"], row.get("frames"), row.get("error",""),flush=True)
        save()
    report["passed"] = all(row["passed"] for row in rows)
    save()
    return audit(out, apps, report["matrix"])


if __name__ == "__main__":
    raise SystemExit(main())
