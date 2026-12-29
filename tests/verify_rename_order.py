"""Names and contents of the data volume keep their order when the runner is stopped between two commits."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import re
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "scripts"), str(ROOT / "tests")]
from build_native_dyld_sample import build_system_sample
from verify_msync_range import launch

WAYS = ("write", "pwrite", "writev", "aio", "truncate")


def verify(runner, cache, out):
    """What is wrong, by the way to write."""
    app = build_system_sample("NativeRenameOrder", "rename_order.c", output_dir=out / "rename-order-samples")

    def one(way):
        with tempfile.TemporaryDirectory(dir=out) as folder:
            device = Path(folder) / "device"
            launch(runner, app, cache, device, way, out / f"rename-order-{way}.log", b"order live check", True)
            again = out / f"rename-order-{way}-restart.log"
            launch(runner, app, cache, device, "check", again, b"order restart")
            found = re.search(rb"order restart .*?(?=\r?\n)", again.read_bytes())[0].decode()
            return None if found.count("=1") == 4 else found

    with ThreadPoolExecutor(2) as pool:
        return {way: wrong for way, wrong in zip(WAYS, pool.map(one, WAYS)) if wrong}


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser()
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    args.out.mkdir(parents=True)
    wrong = verify(args.runner.resolve(), args.cache, args.out.resolve())
    print("FAIL" if wrong else "PASS", "names before contents", wrong or "")
    raise SystemExit(bool(wrong))
