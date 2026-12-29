"""Compare eager and copy-on-write cache data on the same offline UIKit/Metal scene."""
import argparse
import json
import os
from pathlib import Path
import re
import statistics
import subprocess
import sys
import time
import zipfile

from verify_plane_reuse import inspect_planes

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample
import probe_apps as probe


def run(opts, app, folder, eager):
    probe.wait_for_runner(True)
    folder.mkdir()
    (folder / "device").mkdir()
    fp = probe.fingerprint(opts, app)
    fp["cache_eager"] = eager
    fp["resource_interval_seconds"] = 0.25
    probe.write_json(folder / "display.json", fp["display"])
    probe.write_json(folder / "fingerprint.json", fp)
    argv = probe.command(opts, app, folder)
    probe.write_json(folder / "command.json", argv)
    env = dict(os.environ, IPA_D3D12_WARP="1")
    if eager:
        env["IPA_CACHE_EAGER"] = "1"
    else:
        env.pop("IPA_CACHE_EAGER", None)
    samples = []
    start = time.monotonic()
    with (folder / "run.log").open("xb") as log:
        proc = subprocess.Popen(argv, stdout=log, stderr=log, env=env, creationflags=subprocess.CREATE_NO_WINDOW)
        try:
            while True:
                try:
                    proc.wait(timeout=.25)
                except subprocess.TimeoutExpired:
                    if time.monotonic() - start > opts.seconds + 40:
                        break
                samples.append(probe.runner_sample(proc, start))
                if proc.returncode is not None:
                    break
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
    elapsed = time.monotonic() - start
    probe.write_json(folder / "resources.json", {"samples": samples, "exit": proc.returncode})
    path = folder / "run.json"
    report = json.loads(path.read_bytes()) if path.exists() else {}
    client = report.get("client", {})
    ok, pixels = inspect_planes(folder)
    probe.write_json(folder / "pixels.json", pixels)
    log = (folder / "run.log").read_text(encoding="utf8", errors="replace")
    tasks = len(re.findall(r"^\[cache\] ", log, re.M))
    cow = re.findall(r"^\[cache-cow\] ([\d.]+) MiB, reused ([\d.]+) MiB", log, re.M)
    total = sum(float(a) for a, b in cow)
    reuse = sum(float(b) for a, b in cow)
    first = client.get("first_present_after_start_us")
    correct = (proc.returncode == client.get("exit_code") == 0 and ok and first and
               not client.get("fault") and "plane changes complete" in client.get("stdout", "") and
               report.get("network_enabled") is False and not report["server"]["fault"] and tasks >= 2 and
               (not cow if eager else tasks == len(cow) and 0 < reuse < total))
    if correct:
        probe.convert_frames(folder)
    return dict(mode="eager" if eager else "cow", directory=folder.name, correct=bool(correct),
                seconds=round(elapsed, 4), exit=proc.returncode, tasks=tasks, reused_mib=round(reuse, 2),
                first_ms=first / 1000 if first else None, frames=client.get("presented_frames"),
                cpu_s=round(samples[-1]["cpu_100ns"]/1e7, 4) if samples else None,
                **{k+"_mib": round(max((s.get(k, 0) for s in samples), default=0)/2**20, 2)
                   for k in ("peak_working_set", "private_bytes")})


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    for name in ("runner", "scene-host", "shim", "out"):
        cli.add_argument("--" + name, type=Path, required=True)
    cli.add_argument("--dyld-cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    cli.add_argument("--rounds", type=probe.positive_int, default=3)
    cli.add_argument("--precise-faults", action="store_true")
    args = cli.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    sample = build_system_sample("NativePlaneReuse", "plane_reuse.m", *(
        "-framework UIKit -framework Foundation -framework QuartzCore -framework Metal "
        "-framework CoreGraphics -lobjc -fobjc-arc").split(), output_dir=out / "sample")
    ipa = out / "scene.ipa"
    with zipfile.ZipFile(ipa, "x", zipfile.ZIP_DEFLATED) as archive:
        for filename in (sample.stem, "Info.plist"):
            archive.write(sample / filename, f"Payload/{sample.name}/{filename}")
    app = probe.read_app(ipa)
    opts = probe.parser().parse_args(["--frames", "32", "--seconds", "45", "--resources"])
    for name in ("runner", "scene_host", "shim", "dyld_cache"):
        setattr(opts, name, getattr(args, name).resolve())
    opts.precise_faults = args.precise_faults
    data = {"runs": []}
    reference = None
    for i in range(args.rounds):
        for eager in ((True, False) if i % 2 == 0 else (False, True)):
            folder = out / (("eager" if eager else "cow") + f"-{i+1}")
            row = run(opts, app, folder, eager)
            if row["correct"]:
                hashes = json.loads((folder / "pixels.json").read_bytes())["hashes"]
                if reference is None:
                    reference = hashes
                row["correct"] = hashes == reference
            data["runs"].append(row)
            print(row, flush=True)
            probe.write_json(out / "result.json", data)
    if not all(row["correct"] for row in data["runs"]):
        return 1
    for mode in ("eager", "cow"):
        rows = [row for row in data["runs"] if row["mode"] == mode]
        data[mode] = {key: statistics.median(row[key] for row in rows)
                      for key in ("first_ms", "seconds", "cpu_s", "peak_working_set_mib", "private_bytes_mib")}
    probe.write_json(out / "result.json", data)
    print("PASS identical pixels in all 17 states", data["eager"], data["cow"])
    return 0


if __name__ == "__main__":
    sys.exit(main())
