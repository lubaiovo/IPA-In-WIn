"""Offline Vision and Core ML checks on a fresh device."""
import argparse
import base64
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

from verify_no_account import ROOT, build_system_sample, entitle
from vision_qr import pixels

NAME = "NativeVision"
BUNDLE = "dev.ipaworkbench.native.nativevision"
EXPECTED = {
    "ci": "1 1 Offline", "qr": "1 1 QR Offline", "rotate": "1 1 QR Offline", "ean": "1 1 EAN13 4006381333931",
    "code": "1 1 Code128 Offline", "fast": "1 1 Offline", "accurate": "1 1 Offline", "zh": "1 1 中文识别",
    "fastLine": "1 1 Hello World",
    "face": "1 0 -", "person": "1 1 2016x1512 foreground=0",
    "cpu": "3 0 0 7", "gpu": "3 0 0 7", "all": "3 0 0 7",
    "library": "1988 1988 1",
}


def environment(default_adapter):
    env = {k: v for k, v in os.environ.items() if k != "IPA_D3D12_WARP"}
    return env if default_adapter else dict(env, IPA_D3D12_WARP="1")


def relu():
    # Core ML Model.proto, version 1 neuralNetwork, one activation layer.
    def varint(n):
        return bytes([n]) if n < 128 else bytes([128 | (n & 127)]) + varint(n >> 7)

    def field(n, data):
        if isinstance(data, int):
            return varint(n << 3) + varint(data)
        return varint(n << 3 | 2) + varint(len(data)) + data

    def feature(name):
        array = field(1, 3) + field(2, 65568)  # FLOAT32
        return field(1, name) + field(3, field(5, array))

    description = field(1, feature(b"x")) + field(10, feature(b"y"))
    layer = field(1, b"activation") + field(2, b"x") + field(3, b"y") + field(130, field(10, b""))
    return field(1, 1) + field(2, description) + field(500, field(1, layer))


def ean():
    left = "0001101 0011001 0010011 0111101 0100011 0110001 0101111 0111011 0110111 0001011".split()
    right = [x.translate(str.maketrans("01", "10")) for x in left]
    # Leading 4 selects LGLLGG. Last digit is the check digit.
    first = "".join(left[d] if p == "L" else right[d][::-1] for d, p in zip([0, 0, 6, 3, 8, 1], "LGLLGG"))
    return "101" + first + "01010" + "".join(right[d] for d in [3, 3, 3, 9, 3, 1]) + "101"


def build(out):
    libs = "UIKit CoreImage CoreGraphics CoreVideo Foundation CoreML Vision Metal".split()
    app = build_system_sample(NAME, "vision.m", "-target", "arm64-apple-ios16.0", "-fobjc-arc", "-lobjc",
                              "-Wno-deprecated-declarations", *(x for lib in libs for x in ("-framework", lib)), output_dir=out)
    (app / "relu.mlmodel").write_bytes(relu())
    (app / "ean.txt").write_text(ean(), encoding="ascii")
    entitle(app, BUNDLE)


def run(args, steps):
    folder = args.out / str(time.time_ns())
    folder.mkdir()
    guest, release = args.build_root / "native-guest", args.build_root / "native/Release"
    settings = folder / "display.json"
    settings.write_text(json.dumps({"profile": args.display, "languages": ["en"], "region": "US"}))
    cmd = [args.runner, guest / args.guest / "SceneHost.app", "--client-app", args.out / (NAME + ".app"),
           "--dyld-start", "--dyld-cache", args.build_root / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
           "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", args.shim or guest / f"IPAShim-{args.guest}.dylib",
           "--hidden-window", "--mute-audio", "--fast-faults", "--host-cache", args.out / "cache",
           "--static-trust-cache", release / "StaticTrustCache.img4", "--cryptex-trust-cache", release / "cryptex.trustcache",
           "--display-settings", settings, "--device-state", folder / "device", "--diag-env", "STEPS=" + ",".join(steps),
           "--report", folder / "report.json", "--exec-timeout-ms", "180000",
           *(["--diag-env", "CPU_ONLY=1"] if args.cpu_only else []),
           *(["--trace-kernel"] if args.trace else []), "--", BUNDLE]
    print(folder, flush=True)
    log = folder / "run.log"
    with log.open("wb") as output, (folder / "runner.log").open("wb") as diagnostics:
        try:
            result = subprocess.run(cmd, stdout=output, stderr=diagnostics, timeout=200,
                                    env=environment(args.default_adapter), creationflags=subprocess.CREATE_NO_WINDOW)
            passed = result.returncode == 0
        except subprocess.TimeoutExpired:
            passed = False
    seen = set()
    finished = False
    images = {k: bytearray() for k in ("scaled", "canvas", "luma")}
    with log.open(encoding="utf8", errors="replace") as stream:
        for line in stream:
            if line.startswith("row "):
                _, name, count, data = line.split()
                images[name].extend(base64.b64decode(data) * int(count))
            if line.startswith(("begin ", "result ", "error ", "exception ", "vision finished")):
                print(line.rstrip())
            if line.startswith(("error ", "exception ")):
                passed = False
            if line.rstrip() == "vision finished":
                finished = True
            match = re.fullmatch(r"result (\w+) (.*)", line.rstrip())
            # -0 and +0 are both correct ReLU outputs.
            if match:
                key, value = match.groups()
                if key in ("cpu", "gpu", "all"):
                    value = value.replace(" -0 ", " 0 ")
                if EXPECTED.get(key) == value:
                    seen.add(key)
                else:
                    passed = False
    if "qr" in steps:
        for name, image in images.items():
            reference = [pixels(mask, name != "scaled") for mask in range(8)]
            if image not in reference:
                print("FAIL", name, len(image), "bytes", "range", min(image, default=None), max(image, default=None))
                passed = False
            else:
                print(name, "mask", reference.index(image), "matched", len(image), "pixels")
    if set(steps) - seen:
        print("FAIL", sorted(set(steps) - seen))
        passed = False
    return passed and finished


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-root", type=Path, default=ROOT / ".build")
    parser.add_argument("--runner", type=Path)
    parser.add_argument("--shim", type=Path)
    parser.add_argument("--cpu-only", action="store_true", help="ask Vision to use the CPU for comparison")
    parser.add_argument("--guest", default="s620")
    parser.add_argument("--display", default="iphone13")
    parser.add_argument("--default-adapter", action="store_true", help="the graphics card instead of WARP")
    parser.add_argument("--out", type=Path, default=ROOT / ".build/vision")
    parser.add_argument("--build-only", action="store_true")
    parser.add_argument("--reuse", action="store_true")
    parser.add_argument("--trace", action="store_true")
    parser.add_argument("--steps", nargs="+", choices=EXPECTED, default=list(EXPECTED))
    args = parser.parse_args()
    args.out = args.out.resolve()
    args.out.mkdir(parents=True, exist_ok=True)
    args.runner = args.runner or args.build_root / f"native/Release/ipa-runner-{args.guest}.exe"
    if not args.reuse:
        build(args.out)
    if not args.build_only:
        sys.exit(0 if run(args, args.steps) else 1)
