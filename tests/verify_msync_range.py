"""Check ARM64 shared file writeback, including recovery before normal shutdown."""
import argparse
import json
from pathlib import Path
import re
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample


def launch(runner, app, cache, device, mode, log, marker, interrupt=False):
    command = [runner, app, "--dyld-cache", cache, "--dyld-start", "--fast-faults",
               "--device-state", device, "--exec-timeout-ms", "45000", "--", mode]
    with log.open("wb") as stream:
        proc = subprocess.Popen(command, stdout=stream, stderr=subprocess.STDOUT,
                                cwd=ROOT, creationflags=subprocess.CREATE_NO_WINDOW)
        try:
            if interrupt:
                deadline = time.monotonic() + 20
                while proc.poll() is None and time.monotonic() < deadline:
                    if marker in log.read_bytes():
                        break
                    time.sleep(.025)
                else:
                    raise RuntimeError(f"did not reach interruption point in {log}")
                if proc.poll() is not None:
                    raise RuntimeError(f"process already exited in {log}")
            elif proc.wait(timeout=50) or marker not in log.read_bytes():
                raise RuntimeError(f"msync {mode} failed in {log}")
        finally:
            # Only this test's disposable runner. A normal shutdown would
            # flush all mappings and conceal a missing or over-broad sync.
            if proc.poll() is None:
                proc.kill()
            proc.wait()


def verify(runner, cache, out, baseline=None, pairs=0):
    app = build_system_sample("NativeMSync", "msync_range.c", output_dir=out / "msync-samples")
    done = b"msync range alias private async rename close verified"
    live = b"msync live check"
    for mode, marker, check, expected in (
            ("errors", b"msync invalid=4 hole=ENOMEM anonymous=2", None, None),
            ("hold", live, "partial", b"msync restart B only"),
            ("default", live, "partial", b"msync restart B only"),
            ("hole", live, "sides", b"msync restart A C"),
            ("write", done, "read", b"msync restart ABC Z"),
            ("exit", b"msync exit with live mappings", "read", b"msync restart ABC Z")):
        with tempfile.TemporaryDirectory(dir=out) as folder:
            device = Path(folder) / "device"
            launch(runner, app, cache, device, mode, out / f"msync-{mode}.log", marker, marker == live)
            if check:
                launch(runner, app, cache, device, check, out / f"msync-{mode}-restart.log", expected)
            print("PASS msync", mode, flush=True)
    if pairs:
        samples = {"baseline": [], "candidate": []}
        variants = [("baseline", baseline), ("candidate", runner)]
        for index in range(pairs):
            for name, exe in variants:
                log = out / f"msync-bench-{index}-{name}.log"
                with tempfile.TemporaryDirectory(dir=out) as folder:
                    device = Path(folder) / "device"
                    launch(exe, app, cache, device, "bench", log, done)
                    launch(exe, app, cache, device, "read", log.with_suffix(".restart.log"), b"msync restart ABC Z")
                match = re.search(rb"msync 24 elapsed_us=(\d+)", log.read_bytes())
                if not match:
                    raise RuntimeError(f"no benchmark result in {log}")
                samples[name].append(int(match[1]))
            variants.reverse()
        result = dict(samples_us=samples, median_us={k: statistics.median(v) for k,v in samples.items()},
                      baseline=str(baseline), candidate=str(runner), sync_count=24, unrelated_files=24)
        (out / "msync-times.json").write_text(json.dumps(result, indent=2), encoding="utf8")
        print(result)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--pairs", type=int, default=0)
    args = parser.parse_args()
    if args.pairs < 0 or (args.pairs and not args.baseline):
        parser.error("positive --pairs requires --baseline")
    args.out.mkdir(parents=True, exist_ok=False)
    verify(args.runner.resolve(), args.cache.resolve(), args.out.resolve(),
           args.baseline.resolve() if args.baseline else None, args.pairs)
