"""Stop only a disposable sample process with its file still open and check recovery."""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample


def verify(runner, cache, out):
    app = build_system_sample("NativeSyncWrites", "sync_writes.c")
    for mode in ("hold", "vector"):
        # This device has its own exclusive volume. The only way for the
        # file's new directory entry to survive is an in-process commit.
        with tempfile.TemporaryDirectory(dir=out) as folder:
            command = [runner, app, "--dyld-cache", cache, "--dyld-start", "--fast-faults",
                       "--device-state", Path(folder) / "device", "--exec-timeout-ms", "45000", "--"]
            log = out / f"sync-{mode}.log"
            with log.open("wb") as stream:
                proc = subprocess.Popen([*command, mode], stdout=stream, stderr=subprocess.STDOUT,
                                        cwd=ROOT, creationflags=subprocess.CREATE_NO_WINDOW)
                try:
                    deadline = time.monotonic() + 20
                    while proc.poll() is None and time.monotonic() < deadline:
                        if b"PASS sync before close" in log.read_bytes():
                            break
                        time.sleep(.03)
                    else:
                        raise RuntimeError(f"{mode} failed before writing, see {log}")
                    if proc.poll() is not None:
                        raise RuntimeError(f"{mode} exited before interruption")
                finally:
                    if proc.poll() is None:
                        proc.kill()
                    proc.wait()
            result = subprocess.run([*command, "read"], capture_output=True, timeout=30, cwd=ROOT,
                                    creationflags=subprocess.CREATE_NO_WINDOW)
            check = out / f"sync-{mode}-restart.log"
            check.write_bytes(result.stdout + result.stderr)
            if result.returncode != 0 or b"PASS sync restart" not in result.stdout:
                raise RuntimeError(f"restart after {mode} failed, see {check}")
            print("PASS sync", mode, "unclosed recovery", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=False)
    verify(args.runner.resolve(), args.cache.resolve(), args.out.resolve())
