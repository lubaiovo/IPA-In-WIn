"""Compare 21D61-style AIR matrix kernels with a scalar guest reference."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_air_library import AIR, BIN, TYPES, pack
from build_native_dyld_sample import build_system_sample


def environment(default_adapter):
    env = {k: v for k, v in os.environ.items() if k != "IPA_D3D12_WARP"}
    return env if default_adapter else dict(env, IPA_D3D12_WARP="1")


def build():
    app = build_system_sample("NativeMetalMatrix", "metal_matrix.m", "-framework", "Metal", "-framework",
                              "Foundation", "-framework", "MetalPerformanceShaders", "-fobjc-arc",
                              "-Wno-deprecated-declarations")
    functions = []
    with tempfile.TemporaryDirectory() as work:
        for name in ("tiles", "fragments", "lanes"):
            bitcode = Path(work) / (name + ".bc")
            subprocess.run([BIN / "clang.exe", "-x", "ir", "-target", "spir64", "-O0", "-Wno-override-module",
                            "-c", "-emit-llvm", AIR / (name + ".ll"), "-o", bitcode], check=True)
            functions.append((name, TYPES["kernel"], bitcode.read_bytes()))
        (app / "default.metallib").write_bytes(pack(functions))
    return app


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-only", action="store_true")
    parser.add_argument("--reuse", action="store_true")
    parser.add_argument("--runner", type=Path)
    parser.add_argument("--shim", type=Path)
    parser.add_argument("--default-adapter", action="store_true", help="the graphics card instead of WARP")
    parser.add_argument("--build-root", type=Path, default=ROOT / ".build")
    args = parser.parse_args()
    app = ROOT / ".build/native-tests/signed/NativeMetalMatrix.app" if args.reuse else build()
    if not args.build_only:
        if not args.runner or not args.shim:
            parser.error("provide --runner and --shim")
        release = args.build_root / "native/Release"
        work = ROOT / ".build/metal-matrix"
        work.mkdir(parents=True, exist_ok=True)
        run = subprocess.run([args.runner, app, "--dyld-cache",
                              args.build_root / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                              "--dyld-start", "--shim", args.shim, "--mute-audio", "--fast-faults",
                              "--device-state", work / str(time.time_ns()), "--host-cache", work / "cache",
                              "--static-trust-cache", release / "StaticTrustCache.img4",
                              "--cryptex-trust-cache", release / "cryptex.trustcache"],
                             capture_output=True, timeout=120, env=environment(args.default_adapter))
        sys.stdout.buffer.write(run.stdout)
        checks = (b"tile 1 ok", b"tile 32 ok", b"fragments ok", b"lanes ok", b"convolution ok")
        if run.returncode or not all(x in run.stdout for x in checks):
            sys.stderr.buffer.write(run.stderr)
            sys.exit(1)
