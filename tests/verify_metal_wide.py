"""Compare Metal drawables against the default extended-sRGB CAMetalLayer space."""
import argparse
import math
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample

FORMATS = (94, 552, 553, 554, 555)
FRAMES = [(f, "default") for f in FORMATS] + [(94, "p3"), (555, "p3"), (554, "linear"), (553, "linear"), (555, "linear")]
BANDS = ((-2, .5, 2), (.125, 1.125, -.25), (.75, -.5, .0625), (.003, .25, .875))


def transfer(v, encode):
    a = abs(v)
    if encode:
        return math.copysign(12.92*a if a <= .0031308 else 1.055*a**(1/2.4)-.055, v)
    return math.copysign(a/12.92 if a <= .04045 else ((a+.055)/1.055)**2.4, v)


def preview(f, band, space):
    def stored(v):
        if f == 94:
            return round(1023 * max(0, min(v, 1))) / 1023
        if f in (553, 555):
            v = transfer(v, True)
        return (max(0, min(1023, round(510*v+384)))-384) / 510
    rgb = [stored(v) for v in band]
    if space != "linear":
        rgb = [transfer(v, False) for v in rgb]
    if space == "p3":
        r, g, b = rgb
        rgb = [1.2249402*r-.2249402*g, -.042057*r+1.042057*g, -.0196376*r-.078636*g+1.0982736*b]
    return tuple(round(max(0, min(1, transfer(v, True)))*255) for v in rgb)


def overlay_gray(index, overlay):
    base = round(510*transfer(.25, True))/510
    # An opaque gray bitmap, premultiplied gray, a gray GPU plane with
    # a linear alpha mask, and a fully transparent bitmap.
    if overlay:
        alpha = (1, 128/255, 128/255, 0)[index]
        straight = (128/255, .5, 128/255, 0)[index]
        base = transfer(straight, False)*alpha + base*(1-alpha)
    return (round(255 * transfer(base, True)),)*3


def verify(path, f, space):
    data = path.read_bytes()
    offset, = struct.unpack_from("<I", data, 10)
    w, h, planes, bpp = struct.unpack_from("<iiHH", data, 18)
    # The compositor redraws a retained frame at the window resolution.
    size = w if space == "overlay" and w >= 32 else 32
    if data[:2] != b"BM" or (w, abs(h), planes, bpp) != (size, size, 1, 32):
        raise ValueError(f"unexpected capture {path} {w}x{h}x{bpp}")
    error = 0
    colors = [overlay_gray(i, space == "overlay") if f == "UI" else preview(f, BANDS[i], space) for i in range(4)]
    row = [colors[(4*x+2)//w] for x in range(w)]
    previous = None
    for y in range(abs(h)):
        line = data[offset+y*w*4:offset+(y+1)*w*4]
        if len(line) != w*4:
            raise ValueError("truncated capture")
        if line == previous:
            continue
        previous = line
        for x, wanted in enumerate(row):
            b, g, r, _ = struct.unpack_from("4B", line, 4*x)
            error = max(error, *(abs(a-b) for a, b in zip((r, g, b), wanted)))
            # The swap-chain FP16 and BMP conversion can change half steps by one.
            if error > 1:
                raise AssertionError((f, x, y, (r, g, b), wanted))
    print(f"{f} {space} {w*abs(h)} captured RGB pixels, max channel error {error}")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--build-only", action="store_true", help="build the sample under the caller's build lock")
    p.add_argument("--only", choices=("550", "dual", "wide", "edges", "legacy", "paths", "bytes"), help="select one probe for building or running")
    p.add_argument("--runner", type=Path, default=ROOT / ".build/native/Release/ipa-runner.exe")
    p.add_argument("--shim", type=Path, default=ROOT / ".build/native-guest/IPAShim-staged.dylib")
    p.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    p.add_argument("--system-files", type=Path, help="directory containing original 21D61 trust caches")
    args = p.parse_args()
    out = ROOT / ".build/metal-wide"
    def selected(name):
        return args.only is None or args.only == name

    if args.build_only:
        for test, name, source, options in [
            ("550", "NativeMetalDual", "metal_xr.m", ["-DXR_ALPHA_PROBE"]),
            ("dual", "NativeMetalDualCurve", "metal_xr.m", ["-DXR_ALPHA_PROBE", "-DXR_SRGB_PROBE"]),
            ("wide", "NativeMetalWide", "metal_wide.m", []),
            ("paths", "NativeMetalFormatPaths", "metal_format_paths.m", []),
            ("bytes", "NativeMetalFormatBytes", "metal_format_bytes.m", []),
            ("edges", "NativeMetalEdges", "metal_xr_boundaries.m", []),
        ]:
            if not selected(test) and not (test == "edges" and args.only == "legacy"):
                continue
            app = build_system_sample(name, source, "-fobjc-arc", *options, "-framework", "Foundation",
                                      "-framework", "QuartzCore", "-framework", "Metal", "-framework", "IOSurface",
                                      "-framework", "CoreVideo", "-framework", "CoreFoundation", "-framework",
                                      "CoreGraphics", output_dir=out)
            print(app, flush=True)
            if test == "edges":
                from build_air_library import build
                build(app / "default.metallib", out / "air")
        return
    common = ["--dyld-cache", args.cache, "--dyld-start", "--shim", args.shim,
           "--host-cache", out / "cache", "--device-state", out / "device", "--hidden-window", "--mute-audio",
           "--fast-faults", "--exec-timeout-ms", "90000"]
    if args.system_files:
        common += ["--static-trust-cache", args.system_files / "StaticTrustCache.img4",
                   "--cryptex-trust-cache", args.system_files / "cryptex.trustcache"]

    def execute(app, *extra):
        run = subprocess.run([args.runner, out / app, *common, *extra], capture_output=True, text=True,
                             encoding="utf-8", errors="replace", env=dict(os.environ, IPA_D3D12_WARP="1"),
                             creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        print(run.stdout if run.returncode or app == "NativeMetalFormatPaths.app" else run.stdout[-2500:],
              run.stderr if run.returncode else run.stderr[-2000:])
        if run.returncode == 0 and os.environ.get("IPA_METAL_TRACE") and app == "NativeMetalEdges.app":
            print("ordered XR fetch draws", run.stderr.count("[metal] ordered XR fetch"))
            for line in run.stderr.splitlines():
                if "cannot be queued" in line:
                    print(line)
        run.check_returncode()
        return run

    if selected("paths"):
        result = execute("NativeMetalFormatPaths.app")
        for f in (*FORMATS, 31, 240, 241):
            if f"format {f} passed" not in result.stdout:
                raise AssertionError(f"missing pixel checks for {f}")
    if selected("bytes"):
        result = execute("NativeMetalFormatBytes.app")
        if "storage formats 128, failures 0" not in result.stdout:
            raise AssertionError("missing public format storage checks")
    if args.only == "legacy":
        old = execute("NativeMetalEdges.app", "--", "legacy")
        if "legacy XR read passed" not in old.stdout:
            raise AssertionError("legacy support or read-only texture regression")
        return
    for test, name in [("550", "NativeMetalDual.app"), ("dual", "NativeMetalDualCurve.app")]:
        if selected(test):
            dual = execute(name)
            if "b3a8 wide RGB and alpha shader reads, clear, pitches and padding verified" not in dual.stdout:
                raise AssertionError(f"missing two-plane {test} checks")
    if not selected("edges") and not selected("wide"):
        return
    frames = Path(tempfile.mkdtemp(dir=out))
    print("captures", frames, flush=True)
    if selected("edges"):
        edges = execute("NativeMetalEdges.app", "--capture-frame", frames / "ui.bmp", "--capture-frame-count", "2")
        if "wide edges passed" not in edges.stdout:
            raise AssertionError("missing XR write or snapshot checks")
        verify(frames / "ui.bmp", "UI", "base")
        verify(frames / "ui-2.bmp", "UI", "overlay")
    if not selected("wide"):
        return
    run = execute("NativeMetalWide.app", "--capture-frame", frames / "wide.bmp", "--capture-frame-count", str(len(FRAMES)))
    if "wide color spaces passed" not in run.stdout:
        raise AssertionError("missing color space checks")
    for n, (f, space) in enumerate(FRAMES, 1):
        if f"wide {f} passed" not in run.stdout:
            raise AssertionError(f"guest checks for {f} missing")
        verify(frames / ("wide.bmp" if n == 1 else f"wide-{n}.bmp"), f, space)


if __name__ == "__main__":
    main()
