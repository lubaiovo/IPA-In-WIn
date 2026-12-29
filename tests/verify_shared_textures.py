"""One Metal texture on several queues, watched by the D3D12 debug layer on the software adapter.

A texture without ALLOW_SIMULTANEOUS_ACCESS must not be in use on two D3D12 queues at once. The pictures are right even
so, but NVIDIA's driver reset the graphics processor after an hour of short videos. Only the debug layer tells, and only
one reader can hold its messages (scripts/dev/d3d12_messages.py), so this is not part of verify_native_dyld.py.
"""
import argparse
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample

parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
parser.add_argument("--runner", type=Path, required=True)
parser.add_argument("--shim", type=Path, required=True)
args = parser.parse_args()
app = build_system_sample("NativeMetalManyQueues", "metal_many_queues.m", "-framework", "Foundation", "-framework", "Metal", "-fobjc-arc")
result = subprocess.run(
    [sys.executable, ROOT / "scripts/dev/d3d12_messages.py", "--warp", "--", args.runner.resolve(), app,
     "--dyld-cache", ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e", "--dyld-start",
     "--mute-audio", "--shim", args.shim.resolve(), "--exec-timeout-ms", "110000"],
    capture_output=True, text=True, encoding="utf8", errors="replace")
errors = re.findall(r"D3D12 ERROR: [^\n]*", result.stdout)
passed = result.returncode == 0 and "metal many queues passed" in result.stdout and not errors
print("exit", result.returncode, "debug layer errors", len(errors), *[e[:300] for e in errors[:3]], sep="\n" if errors else " ")
print("shared textures", "verified" if passed else "FAILED")
sys.exit(not passed)
