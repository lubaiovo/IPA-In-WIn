"""Exercise an original IPA via Studio twice, in a private offline library.

The case supplies a package fingerprint, expected pixels in iPhone 13 points,
and optional taps on those pages. Only post to the test runner's hidden HWND.
"""
import csv
import ctypes
from ctypes import wintypes
import hashlib
import json
from pathlib import Path
import plistlib
import sqlite3
import struct
import subprocess
import time
import zipfile

from verify_studio_launch import digest, environment, prepare, studio_parser
from verify_text_input import find_picture, WIDTH, HEIGHT


def require(ok, reason):
    if not ok:
        raise RuntimeError(reason)


def inspect_original(ipa, case):
    require(digest(ipa) == case["sha256"], "unexpected IPA contents")
    with zipfile.ZipFile(ipa) as z:
        info_path, = [p for p in z.namelist() if p.startswith("Payload/") and
                      p.count("/") == 2 and p.endswith(".app/Info.plist")]
        info = plistlib.loads(z.read(info_path))
        require(info["CFBundleIdentifier"] == case["bundle"] and
                info["CFBundleShortVersionString"] == case["version"], "unexpected app or version")
        name = info["CFBundleExecutable"]
        require(name and Path(name).name == name and name not in (".", ".."), "invalid executable")
        with z.open(info_path[:-10] + name) as binary:
            return Path(info_path).parent.name, name, hashlib.file_digest(binary, "sha256").hexdigest()


def latest(logs, after, samples):
    for index in range(32, after, -1):
        path = logs / ("frame.bmp" if index == 1 else f"frame-{index}.bmp")
        if not path.is_file():
            continue
        try:
            with path.open("rb") as f:
                header = f.read(54)
                if len(header) < 54:
                    return None
                offset, _, w, h, _, bits = struct.unpack_from("<IIiiHH", header, 10)
                require(header[:2] == b"BM" and bits == 32 and w > 0 and abs(h)*WIDTH == w*HEIGHT,
                        "unexpected frame format")
                if path.stat().st_size < offset + w*abs(h)*4:
                    return None
                for x, y, *rgb in samples:
                    row = round(y * abs(h) / HEIGHT)
                    if h > 0:
                        row = h - 1 - row
                    f.seek(offset + (row*w + round(x*w/WIDTH))*4)
                    raw = f.read(3)
                    if len(raw) != 3 or any(abs(a-b) > 24 for a, b in zip(raw[::-1], rgb)):
                        return None
                return index
        except OSError:
            return None
    return None


def read_launch(meta, proc, limit):
    # QSaveFile publishes a complete document by rename. On Windows the
    # name can be visible while the exclusive handle is still being closed.
    # Only retry file availability, never malformed data or a dead probe.
    last_error = None
    while proc.poll() is None and time.monotonic() < limit:
        try:
            return json.loads(meta.read_bytes())
        except (FileNotFoundError, PermissionError) as exc:
            last_error = exc
        time.sleep(.05)
    raise RuntimeError("Studio failed to publish launch metadata before exit or timeout") from last_error


def drive(proc, work, case, record):
    logs = work / "app/logs"
    launch = read_launch(work / "launch.json", proc, time.monotonic() + 100)
    require(launch["id"] == case["bundle"] and launch["version"] == case["version"] and
            Path(launch["program"]).samefile(work / ".build/native/Release/ipa-runner.exe"),
            "unexpected Studio launch")
    pid = launch["pid"]
    limit = time.monotonic() + 29
    api, handle = find_picture(pid, limit)
    api.GetParent.restype = wintypes.HWND
    picture = wintypes.HWND(handle)
    parent = wintypes.HWND(api.GetParent(picture))
    owner, area = wintypes.DWORD(), wintypes.RECT()

    def send(hwnd, message, at=0):
        api.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
        require(owner.value == pid and proc.poll() is None and not api.IsWindowVisible(hwnd),
                "expected test runner's hidden window")
        if not api.PostMessageW(hwnd, message, int(message == 0x201), at):
            raise ctypes.WinError(ctypes.get_last_error())

    after = 0
    try:
        for step in case["steps"]:
            while time.monotonic() < limit and proc.poll() is None:
                index = latest(logs, after, step["pixels"])
                if index:
                    time.sleep(.6)
                    index = latest(logs, after, step["pixels"])
                    if index:
                        break
                time.sleep(.075)
            else:
                raise RuntimeError("no matching screen for " + step["state"])
            event = dict(state=step["state"], frame=index)
            record["events"].append(event)
            print("matched", step["state"], index, flush=True)
            after = index
            if "tap" in step:
                require(api.GetClientRect(picture, ctypes.byref(area)) and area.bottom > 0 and area.right > 0
                        and abs(area.right*HEIGHT-area.bottom*WIDTH) <= WIDTH+HEIGHT, "unexpected hidden viewport")
                x, y = step["tap"]
                at = (round(y*area.bottom/HEIGHT) << 16) | round(x*area.right/WIDTH)
                event.update(tap=[x,y], pressed_us=time.perf_counter_ns()//1000)
                send(picture, 0x201, at)
                time.sleep(.08)
                send(picture, 0x202, at)
    finally:
        if proc.poll() is None:
            record["close_us"] = time.perf_counter_ns()//1000
            send(parent, 0x10)  # WM_CLOSE, same orderly exit as the player window.


def volume_state(device, bundle):
    found = []
    for path in (device / "volumes").glob("*/volume.sqlite3"):
        db = sqlite3.connect(path.as_uri()+"?mode=ro", uri=True)
        try:
            row = db.execute("select uuid from container where bundle=?", (bundle,)).fetchone()
            if not row:
                continue
            require(db.execute("pragma quick_check").fetchall() == [("ok",)], "volume consistency check failed")
            prefs = db.execute("select bytes,payload from nodes where path=?",
                               ("/private/var/mobile/Library/Preferences/"+bundle+".plist",)).fetchone()
            require(prefs, "no app preference file")
            data, payload = prefs
            if payload:
                require(Path(payload).name == payload and payload.isalnum(), "unexpected volume payload")
                data = (path.parent / "files" / payload).read_bytes()
            obj = plistlib.loads(data)
            require(isinstance(obj, dict) and len(obj), "empty preferences")
            found.append(dict(uuid=row[0], preference_keys=len(obj), preference_sha256=hashlib.sha256(data).hexdigest()))
        finally:
            db.close()
    require(len(found) == 1 and found[0]["uuid"], "expected exactly one saved app volume")
    return found[0]


def run_once(env, probe, work, folder, ipa, case, record):
    reopen = record["reopen"]
    folder.mkdir()
    command = [probe, work, ipa] + (["--reopen"] if reopen else [])
    with (folder / "studio.log").open("xb") as log:
        proc = subprocess.Popen(command, cwd=work, env=env, stdout=log, stderr=log,
                                creationflags=subprocess.CREATE_NO_WINDOW)
        try:
            drive(proc, work, case, record)
        finally:
            try:
                record["exit"] = proc.wait(timeout=90)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                raise
            finally:
                if "close_us" in record:
                    record["close_to_probe_exit_us"] = time.perf_counter_ns()//1000 - record["close_us"]
                for src in (work / "launch.json", work / "app/logs"):
                    if src.exists():
                        src.rename(folder / src.name)
    require(record["exit"] == 0, "Studio probe failed")
    launch = json.loads((folder / "launch.json").read_bytes())
    logs = folder / "logs"
    report, = logs.glob("studio-*.json")
    result = json.loads(report.read_bytes())
    client = result["client"]
    shutdown = result["service_shutdown"]
    device = work / "app/sandboxes/native-devices/iphone13"
    record.update(import_ms=launch["import_ms"], spawn_ms=launch["spawn_ms"],
                  first_present_us=client["first_present_after_start_us"], frames=client["presented_frames"],
                  shutdown_us=shutdown["elapsed_us"], volume=volume_state(device, case["bundle"]))
    with (logs / "timing.csv").open() as f:
        timings = list(csv.DictReader(f))
    require(len(timings) == record["frames"], "missing timing rows")
    previous = None
    for event in record["events"]:
        row = timings[event["frame"]-1]
        require(row["captured"] == "1" and int(row["frame"]) == event["frame"], "capture mismatch")
        event["present_us"] = int(row["dxgi_present_us"])
        if previous:
            event["input_to_state_us"] = event["present_us"] - previous["pressed_us"]
            require(event["input_to_state_us"] > 0, "stale frame")
        previous = event
    require(launch["exit"] == 0 and launch["activations"] == 1 and launch["reopen"] == reopen
            and Path(launch["source"]).samefile(ipa) and client["exit_code"] == 0 and client["fault"] is None
            and result["server"]["fault"] is None and result["network_enabled"] is False and client["audio_muted"]
            and all(not j["fault"] and not j["deadline_kill"] for j in shutdown["jobs"]), "unclean run")
    print("reopen", reopen, "first present", record["first_present_us"], "shutdown", record["shutdown_us"])
    return Path(launch["installed"])


def main():
    parser = studio_parser(__doc__)
    parser.add_argument("--ipa", required=True, type=Path)
    parser.add_argument("--case", required=True, type=Path)
    args = parser.parse_args()
    ipa = args.ipa.resolve(strict=True)
    case = json.loads(args.case.read_bytes())
    require(len(case["steps"]) >= 2, "need initial and final states")
    for i, step in enumerate(case["steps"]):
        require(len(step["pixels"]) >= 3 and all(len(p) == 5 for p in step["pixels"]), "missing references")
        require(("tap" in step) == (i < len(case["steps"])-1), "expected one tap per transition")
        for x, y, *rgb in step["pixels"] + ([step["tap"]] if "tap" in step else []):
            require(0 <= x < WIDTH and 0 <= y < HEIGHT and all(0 <= v <= 255 for v in rgb), "invalid point")
    app, name, binary = inspect_original(ipa, case)
    out, work, sources, tools = prepare(args)
    sources.update(ipa=ipa, case=args.case)
    native = work / ".build/native/Release"
    guest = work / ".build/native-guest"
    installed = work / "app/installed/apps" / ipa.stem / app
    hashes = {k: digest(p) for k,p in sources.items()}
    report = dict(hashes=hashes, binary=binary, case=case, profile="iphone13", renderer="WARP",
                  network=False, runs=[], passed=False)
    try:
        with environment(work, args.qt) as env:
            for reopen, folder in ((False, out / "cold"), (True, out / "reopen")):
                row = dict(reopen=reopen, events=[])
                report["runs"].append(row)
                actual = run_once(env, sources["probe"], work, folder, ipa, case, row)
                require(actual.samefile(installed) and digest(actual / name) == binary,
                        "wrong app installation or binary")
                require(row["volume"]["uuid"] == report["runs"][0]["volume"]["uuid"], "changed container")
        require(all(digest(p) == hashes[k] for k,p in sources.items()) and
                digest(native / "ipa-runner.exe") == hashes["runner"] and
                digest(guest / "SceneHost.app/SceneHost") == hashes["scene"] and
                digest(guest / "IPAShim.dylib") == hashes["shim"] and
                all(digest(native / f) == sha for f,sha in tools.items()), "binary changed")
        report["passed"] = True
    except Exception as exc:
        report["error"] = str(exc)
        raise
    finally:
        (out / "result.json").write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf8")
    print("PASS offline Studio import, interaction, close, volume and relaunch")


if __name__ == "__main__":
    main()
