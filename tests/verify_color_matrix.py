"""Real QuartzCore matrix descriptors, bridge rejection and captured RGBA.

The pixel reference is independent Python double arithmetic on unfiltered
captures. Interior constant-color blocks avoid assuming matching blur kernels.
This test does not establish a global one-byte error bound or native UI FPS.
"""
from __future__ import annotations
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--runner", type=Path, default=ROOT / ".build/native/Release/ipa-runner-staged.exe")
    parser.add_argument("--shim", type=Path, default=ROOT / ".build/native-guest/IPAShim-staged.dylib")
    parser.add_argument("--out", type=Path, default=ROOT / ".build/reports/color-matrix")
    parser.add_argument("--sections", default="descriptor,bridge,pixels")
    parser.add_argument("--cases", default="none,identity,asymmetric,bias,coverage-identity,coverage-bias,swap,negative,overrange,nil,flag-true,keyboard,blur-bias,dynamic,toggle,background,shared,reset,saturate,dark-keyboard")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=False)
    rows = []
    env = {k: v for k, v in os.environ.items() if not k.startswith("IPA_")}
    env.update(QT_QPA_PLATFORM="offscreen", PYTHONUTF8="1")
    inputs = [args.runner, args.shim, ROOT / ".build/native/Release/ipa-runner.exe", ROOT / ".build/native-guest/IPAShim.dylib"]
    def hashes():
        return {str(p): hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs}
    before = hashes()
    cache = ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e"

    def record(row):
        rows.append(row)
        (args.out / "results.json").write_text(json.dumps(dict(before=before, cases=rows), indent=2), encoding="utf8")
        print(json.dumps(row, ensure_ascii=False), flush=True)

    def run(name, app, extra=(), scene=False):
        folder = args.out / name
        folder.mkdir()
        command = [str(args.runner), str(ROOT / ".build/native-tests/kernel/SceneHost.app" if scene else app)]
        if scene:
            command += ["--client-app", str(app), "--static-trust-cache", str(ROOT / ".build/native/Release/StaticTrustCache.img4"),
                        "--cryptex-trust-cache", str(ROOT / ".build/native/Release/cryptex.trustcache"),
                        "--launchd-service", "com.apple.frontboard.systemappservices"]
        command += ["--dyld-cache", str(cache), "--dyld-start", "--shim", str(args.shim), "--hidden-window",
                    "--mute-audio", "--device-state", str(folder / "device"), "--exec-timeout-ms", "30000",
                    "--report", str(folder / "run.json"), *map(str, extra)]
        (folder / "command.json").write_text(json.dumps(command, indent=2), encoding="utf8")
        started = time.monotonic()
        with (folder / "run.log").open("wb") as log:
            try:
                result = subprocess.run(command, cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT,
                                        creationflags=subprocess.CREATE_NO_WINDOW, timeout=100)
                code = result.returncode
            except subprocess.TimeoutExpired:
                code = -1
        text = (folder / "run.log").read_text(encoding="utf8", errors="replace")
        # The App's stdout and the host's stderr share run.log, so a host line
        # can land inside a sample line. The report keeps the App's stdout
        # whole: take the sample lines from there.
        try:
            client = json.loads((folder / "run.json").read_text(encoding="utf8")).get("client") or {}
        except (OSError, ValueError):
            client = {}
        if scene and client.get("stdout"):
            host = [line for line in text.splitlines() if "matrix_render" not in line]
            text = client["stdout"] + "\n" + "\n".join(host) + "\n"
        return folder, code, text, time.monotonic() - started

    if "descriptor" in args.sections.split(","):
        app = build_system_sample("NativeColorMatrixDescriptor", "color_matrix_descriptor.m", "-fobjc-arc",
                                  "-framework", "Foundation", "-framework", "QuartzCore")
        folder, code, text, seconds = run("descriptor", app)
        record(dict(name="descriptor", passed=code == 0 and "PASS colorMatrix descriptor" in text,
                    exit_code=code, seconds=seconds, tail=text[-1000:]))
    if "bridge" in args.sections.split(","):
        app = build_system_sample("NativeColorMatrixBridge", "color_matrix_bridge.c")
        reject = {"zero": "GPU overlay layer count", "129": "GPU overlay layer count", "address": "GPU filtered overlay address",
                  "mode": "invalid backdrop color matrix mode", "reserved": "invalid backdrop color matrix mode",
                  "plain": "invalid backdrop color matrix mode", "saturation": "invalid backdrop color matrix mode",
                  "curve": "invalid backdrop color matrix mode", "brightness": "invalid backdrop color matrix mode"}
        reject.update({f"nan{i}": "invalid backdrop color matrix coefficients" for i in range(12)})
        for case in ["valid", "128", *reject]:
            folder, code, text, seconds = run("bridge-" + case, app, ["--", case])
            passed = code == 0 and f"PASS matrix bridge {case}" in text if case not in reject else code != 0 and reject[case] in text
            record(dict(name="bridge-" + case, passed=passed, exit_code=code, seconds=seconds, expected=reject.get(case)))
    if "pixels" in args.sections.split(","):
        app = build_system_sample("NativeColorMatrixRender", "color_matrix_render.m", "-fobjc-arc",
                                  "-framework", "Foundation", "-framework", "UIKit", "-framework", "QuartzCore",
                                  "-framework", "CoreGraphics", "-framework", "Metal")
        def bmp(path):
            data = path.read_bytes()
            w, h, planes, bits, compression = struct.unpack_from("<iiHHI", data, 18)
            assert data[:2] == b"BM" and w > 0 and h and planes == 1 and bits == 32 and compression == 0
            offset = struct.unpack_from("<I", data, 10)[0]
            def pixel(x, y):
                p = offset + ((y if h < 0 else abs(h)-1-y)*w+x)*4
                b, g, r, a = data[p:p+4]
                return [r, g, b, a]
            return w, abs(h), pixel
        def number(path):
            match = re.search(r"-(\d+)\.bmp$", path.name)
            return int(match[1]) if match else 1
        # software: the window in a bitmap. gpu: the window drawn by CARenderer, on
        # an opaque display. QuartzCore commits nothing when a filter of a layer
        # changes in place, so the cases that do it belong to the first one, which
        # reads the layers themselves.
        static = ("none", "asymmetric", "coverage-bias", "swap", "negative", "overrange", "keyboard", "saturate", "dark-keyboard")
        for mode in ("software", "gpu", "metal"):
            baseline = None
            points = []
            outside = []
            for case in args.cases.split(","):
                if mode == "gpu" and case not in static:
                    continue
                folder = args.out / f"{mode}-{case}"
                extras = ["--capture-frame", folder / "frame.bmp", "--capture-frame-count", "32",
                          "--diag-env", "MATRIX_MODE=" + ("metal" if mode == "metal" else "software"),
                          "--diag-env", f"IPA_GPU_WINDOWS={int(mode != 'software')}", "--diag-env", f"MATRIX_CASE={case}",
                          "--", "dev.ipaworkbench.native.nativecolormatrixrender"]
                folder, code, text, seconds = run(f"{mode}-{case}", app, extras, scene=True)
                files = sorted(folder.glob("frame*.bmp"), key=number)
                row = dict(name=f"{mode}-{case}", exit_code=code, seconds=seconds, frames=len(files), passed=False)
                adapters = re.findall(r"^matrix_render_adapter name=(.+) registry=(\S+)$",text,re.M)
                if adapters:
                    row["adapter"] = dict(name=adapters[-1][0], registry=adapters[-1][1])
                life = code == 0 and "matrix_render_complete lifecycle_only_no_pixel_assertion" in text
                if not files or not life:
                    row["tail"] = text[-2000:]
                    record(row)
                    continue
                width, height, last = bmp(files[-1])
                if case == "none":
                    points = [(int((c+.5)*width/4)+dx, int((r+.5)*height/3)+dy)
                              for r in range(3) for c in range(4) for dy in range(-2,3) for dx in range(-2,3)]
                    baseline = [last(x,y) for x,y in points]
                    nominal = [[160,32,16,255],[32,144,48,255],[32,64,160,255],[64,96,128,255],
                               [80,16,8,128],[16,72,24,128],[16,32,80,128],[32,48,64,128],*([[0,0,0,0]]*4)]
                    if mode == "gpu":
                        nominal = [[*color[:3], 255] for color in nominal]
                    calibrated = all(b == nominal[i//25] for i,b in enumerate(baseline))
                    outside = [(x,y,last(x,y)) for x in (0,width-1) for y in (height//6,height//2,5*height//6)]
                    row.update(passed=calibrated, size=[width,height], alpha_rows=[baseline[i*100][3] for i in range(3)],
                               baseline_rgba=[baseline[i*25] for i in range(12)])
                    if not calibrated:
                        baseline = None
                    record(row)
                    continue
                if baseline is None:
                    row["error"] = "none calibration is required before filtered cases"
                    record(row)
                    continue
                matrices = [(int(p), [float.fromhex(v) for v in values.split()]) for p, values in
                            re.findall(r"^matrix_render_coefficients phase=(\d+) (.+)$", text, re.M)]
                coverage = 64/255 if case == "overrange" else 128/255 if case.startswith("coverage-") else 1
                phase_results = []
                lifecycle = case in ("dynamic", "toggle", "background", "shared", "reset")
                phase_count = 5 if case == "shared" else 4 if lifecycle else 1
                secondary_rows = [(int(p), [float.fromhex(v) for v in values.split()]) for p,values in
                                  re.findall(r"^matrix_render_secondary_coefficients phase=(\d+) (.+)$",text,re.M)]
                secondary = dict(secondary_rows)
                threads = [(int(p), int(main)) for p, main in
                           re.findall(r"^matrix_render_thread phase=(\d+) main=([01])$",text,re.M)]
                if case == "background":
                    row["main_thread_by_phase"] = threads
                if ([p for p,_ in matrices] != list(range(phase_count))
                        or [p for p,_ in secondary_rows] != (list(range(5)) if case == "shared" else [])
                        or not all(len(m)==20 and all(math.isfinite(v) for v in m) for _,m in matrices+secondary_rows)
                        or (case == "background" and threads != [(0,1),(1,0),(2,0),(3,0)])):
                    row["error"] = "missing or malformed matrix, phase sequence or thread evidence"
                    record(row)
                    continue
                saturation = re.search(r"^matrix_render_saturation (\S+)$", text, re.M)
                previous_frame = 0
                for phase, m in matrices:
                    expected = []
                    for (x,y), b in zip(points,baseline):
                        coeff=secondary[phase] if case=="shared" and x>=width/2 else m
                        rgb, before_alpha, alpha = b[:3], b[3], b[3]
                        if saturation:
                            grey = 0.2126*rgb[0] + 0.7152*rgb[1] + 0.0722*rgb[2]
                            rgb = [grey + (v-grey)*float(saturation[1]) for v in rgb]
                        if (coeff[18], coeff[19]) != (1, 0):  # QuartzCore's shader 20: premultiplied by the new alpha
                            alpha = coeff[18]*before_alpha + coeff[19]*255
                            rgb = [v*alpha/max(before_alpha, .005*255) for v in rgb]
                        f = [sum(coeff[i*5+j]*rgb[j] for j in range(3)) + coeff[i*5+4]*alpha for i in range(3)] + [alpha]
                        if mode == "gpu": # CA::OGL keeps a filtered group in an 8-bit surface before its opacity
                            f = [min(255,max(0,v)) for v in f]
                        expected.append([min(255,max(0,b[i]+coverage*(f[i]-b[i]))) for i in range(4)])
                    best = None
                    # Require the last phase to match the final displayed image too.
                    candidates = files if lifecycle and phase + 1 < phase_count else files[-1:]
                    candidates = [p for p in candidates if number(p) > previous_frame]
                    for path in candidates:
                        fw, fh, pixel = bmp(path)
                        assert (fw,fh) == (width,height)
                        errors = [(abs(a-e), x, y, channel, a, e) for (x,y), exp in zip(points,expected)
                                  for channel,(a,e) in enumerate(zip(pixel(x,y),exp))]
                        maximum = max(errors)
                        candidate = dict(phase=phase, frame=number(path), max_absolute_error=maximum[0],
                                         over_one_byte=sum(v[0]>1 for v in errors), worst=list(maximum[1:]),
                                         passed=maximum[0]<=1 and all(pixel(x,y)==rgba for x,y,rgba in outside))
                        if candidate["passed"]:
                            best = candidate
                            break
                        if best is None or candidate["max_absolute_error"] < best["max_absolute_error"]:
                            best = candidate
                    if best is None:
                        best = dict(phase=phase, frame=previous_frame, passed=False, error="no later frame")
                    phase_results.append(best)
                    if best["passed"]:
                        previous_frame = best["frame"]
                ordered = not lifecycle or (len(phase_results)==phase_count and all(a["frame"]<b["frame"] for a,b in zip(phase_results,phase_results[1:])))
                outside_unchanged = all(last(x,y)==rgba for x,y,rgba in outside)
                row.update(passed=bool(phase_results) and all(p["passed"] for p in phase_results) and ordered and outside_unchanged,
                           phases=phase_results, ordered=ordered, samples=len(points), coverage=coverage,
                           outside_unchanged=outside_unchanged,
                           scope="constant interiors only; blur edges and general error bounds are not established")
                record(row)
    after = hashes()
    final = dict(before=before, after=after, unchanged=before==after, passed=before==after and all(r["passed"] for r in rows), cases=rows)
    (args.out / "results.json").write_text(json.dumps(final, indent=2), encoding="utf8")
    return 0 if final["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
