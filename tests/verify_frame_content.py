"""End-to-end frame hashes for software, drawable transitions and sparse captures."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

from verify_software_present import expected

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts/dev"))
from analyze_frame_content import analyze
from build_native_dyld_sample import build_system_sample


def check_rows(folder, case):
    frames = []
    for frame in expected(case):
        if not frames or frames[-1] != frame:
            frames.append(frame)
    result = analyze(folder)
    rows = list(csv.DictReader((folder / "timing.csv").read_text().splitlines()))
    assert len(rows) == len(frames), result
    for row, (width, height, bgra) in zip(rows, frames):
        rgb = bytes(bgra[i + channel] for i in range(0, len(bgra), 4) for channel in (2, 1, 0))
        assert (int(row["width"]), int(row["height"])) == (width, height), row
        assert row["rgb_sha256"] == hashlib.sha256(rgb).hexdigest(), row
    counts = (result["presented"], result["content_frames"], result["distinct"])
    assert counts == {"switch": (3, 3, 2), "pixels": (6, 5, 4), "unreadable": (1, 1, 1)}[case], result
    if case == "unreadable":
        assert result["exit"] == 134 and result["fault"] == "UIKit compositor: unreadable Core Graphics bitmap"
    else:
        assert not result["exit"] and not result["fault"]
    if case == "pixels":
        assert result["sampled_frames"] == 3 and result["changed_center_samples"] == 0
    return result


def verify(check, execute, params, out):
    for name in ("pixels", "switch", "pixels-sparse", "unreadable"):
        folder = out / name
        folder.mkdir()
        case = name.split("-")[0]
        sparse = name.endswith("-sparse")
        proc = execute("content-" + name, *params, "--frame-hashes", "--frame-changes",
                       "--frame-timings", folder / "timing.csv", "--report", folder / "run.json",
                       "--capture-frame", folder / "frame.bmp", "--capture-frame-count", "12",
                       "--capture-frame-step", "3" if sparse else "1", "--", case)
        try:
            result = check_rows(folder, case)
            assert proc.returncode == result["exit"]
            if sparse:
                assert result["checked_bitmaps"] == [1, 4, 6]
                assert sorted(p.name for p in folder.glob("*.bmp")) == ["frame-4.bmp", "frame-6.bmp", "frame.bmp"]
            else:
                assert len(result["checked_bitmaps"]) == result["presented"]
            (folder / "content.json").write_text(json.dumps(result, indent=2))
        except (AssertionError, KeyError, TypeError, OSError, ValueError) as exc:
            check("frame-content-" + name, False, {"reason": repr(exc), "tail": proc.stderr[-500:]})
        else:
            check("frame-content-" + name, True, result)

    # Never alter the actual evidence when exercising failure paths.
    folder = out / "pixels"
    test = out / "invalid"
    test.mkdir()
    try:
        (test / "run.json").write_bytes((folder / "run.json").read_bytes())
        text = (folder / "timing.csv").read_text()
        for p in folder.glob("*.bmp"):
            (test / p.name).write_bytes(p.read_bytes())
        rows = text.splitlines()
        digest = next(csv.DictReader(rows))["rgb_sha256"]
        malformed = (text.replace(digest, "0" * 64, 1), text.replace(digest, "?", 1),
                     "\n".join(rows[:-1]), text.replace("\n2,", "\n1,", 1))
        for changed in malformed:
            (test / "timing.csv").write_text(changed)
            try:
                analyze(test)
            except ValueError:
                continue
            raise AssertionError("invalid timing data accepted")
        (test / "timing.csv").write_text(text)
        (test / "frame.bmp").write_bytes(b"BM")
        try:
            analyze(test)
        except ValueError:
            pass
        else:
            raise AssertionError("incomplete BMP accepted")
    except (AssertionError, KeyError, OSError, StopIteration) as exc:
        check("frame-content-reject-inconsistent-input", False, repr(exc))
    else:
        check("frame-content-reject-inconsistent-input", True, "digest, format, count, sequence, incomplete BMP")


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    for name in ("runner", "shim", "out"):
        cli.add_argument("--" + name, type=Path, required=True)
    cli.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    args = cli.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    app = build_system_sample("NativeSoftwarePresent", "software_present.m", "-framework", "Metal",
                              "-framework", "QuartzCore", "-framework", "Foundation", "-fobjc-arc",
                              output_dir=out / "sample")
    report = {"hashes": {p.name: hashlib.sha256(p.read_bytes()).hexdigest()
                         for p in (args.runner, args.shim, app / app.stem)}, "checks": []}

    def execute(name, *params):
        proc = subprocess.run([args.runner.resolve(), *params], cwd=ROOT, env=dict(os.environ, IPA_D3D12_WARP="1"),
                              text=True, capture_output=True, encoding="utf8", errors="replace",
                              creationflags=subprocess.CREATE_NO_WINDOW, timeout=60)
        (out / (name + ".log")).write_text(proc.stdout + proc.stderr, encoding="utf8")
        return proc

    def check(name, passed, detail):
        print("PASS" if passed else "FAIL", name)
        report["checks"].append(dict(name=name, passed=passed, detail=detail))
        (out / "result.json").write_text(json.dumps(report, indent=2), encoding="utf8")

    verify(check, execute, [app, "--dyld-cache", args.cache.resolve(), "--dyld-start", "--shim", args.shim.resolve(),
                            "--device-state", out / "device", "--hidden-window", "--mute-audio",
                            "--exec-timeout-ms", "25000"], out)
    return int(not all(c["passed"] for c in report["checks"]))


if __name__ == "__main__":
    sys.exit(main())
