#!/usr/bin/env python3
"""Offline consumer contract for one owned BMP and a generated frame timeline."""
import argparse
import csv
import hashlib
import json
from pathlib import Path
import struct
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts" / "dev"))
from analyze_frame_content import analyze, bmp_identity


GOLDEN_HEADER = bytes.fromhex(
    "42 4d 46 00 00 00 00 00 00 00 36 00 00 00"
    " 28 00 00 00 02 00 00 00 fe ff ff ff 01 00 20 00 00 00 00 00"
    " 10 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00"
)
A_BGRA = bytes.fromhex("00 00 ff ff c9 80 11 09 51 ef 05 1b 2c fa 84 78")
A_RGB = bytes.fromhex("ff 00 00 11 80 c9 05 ef 51 84 fa 2c")
B_BGRA = bytes.fromhex("00 00 ff ff c9 80 13 09 51 ef 05 1b 2c fa 84 78")
B_RGB = bytes.fromhex("ff 00 00 13 80 c9 05 ef 51 84 fa 2c")


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def altered(data, kind, offset, value):
    result = bytearray(data)
    struct.pack_into(kind, result, offset, value)
    return bytes(result)


def compare_identities(data):
    a_id = (2, 2, hashlib.sha256(A_RGB).hexdigest())
    b_id = (2, 2, hashlib.sha256(B_RGB).hexdigest())
    other = GOLDEN_HEADER + B_BGRA
    require(data == GOLDEN_HEADER + A_BGRA, "writer bypassed the owned exact 2x2 fixture")
    require(bmp_identity(data) == a_id and bmp_identity(other) == b_id and a_id != b_id,
            "writer/reader channel and row identity")
    optional_count = altered(data, "<I", 34, 0)
    require(bmp_identity(optional_count) == a_id, "optional BI_RGB image-size field")
    gap = altered(altered(data, "<I", 10, 58), "<I", 2, 74)
    gap = gap[:54] + b"\x33\x44\x55\x66" + gap[54:]
    require(bmp_identity(gap) == a_id, "valid larger bitmap offset")
    ignored_alpha = bytearray(data)
    ignored_alpha[57::4] = b"\x01\x02\x03\x04"
    require(bmp_identity(ignored_alpha) == a_id, "BI_RGB high bytes are not part of RGB identity")
    return a_id, b_id, other


def rejected_metadata(data):
    triplets = [
        ("<I", 2, 69), ("<I", 2, 71), ("<H", 6, 1), ("<H", 8, 1),
        ("<I", 34, 15), ("<I", 34, 17),
    ]
    for kind, offset, value in triplets:
        try:
            bmp_identity(altered(data, kind, offset, value))
        except ValueError as error:
            expected = ("inconsistent BMP file size or reserved fields" if offset < 10
                        else "inconsistent BMP image byte count")
            require(str(error) == expected, f"wrong diagnostic at {offset}")
        else:
            raise ValueError(f"reader accepted inconsistent metadata at {offset}")
    return len(triplets)


def exclusive(path, bytes_):
    with path.open("xb") as out:
        out.write(bytes_)


def generated_run(folder, first, second, a, b):
    # A,A,B,A,A; explicitly save frames 1 and 3, plus shutdown's unmarked last image.
    folder.mkdir()
    captures = ({"source": "UIWindow"}, {"source": "CAMetalLayer"})
    run = {"client": {"presented_frames": 5, "captured_frame_times": captures, "exit_code": 0}}
    exclusive(folder / "run.json", json.dumps(run, separators=(",", ":")).encode("ascii"))
    rows = (
        ("UIWindow", "1", a, "-1"), ("CAMetalLayer", "0", a, "0"),
        ("CAMetalLayer", "1", b, "-1"), ("UIWindow", "0", a, "0.25"),
        ("CAMetalLayer", "0", a, "-1"),
    )
    fields = ("frame", "dxgi_present_us", "captured", "source", "width", "height", "rgb_sha256",
              "hash_us", "changed")
    with (folder / "timing.csv").open("x", encoding="ascii", newline="") as stream:
        out = csv.writer(stream)
        out.writerow(fields)
        for i, (source, captured, sig, changed) in enumerate(rows, 1):
            out.writerow((i, 900 + 100*i, captured, source, *sig, 4+i, changed))
    exclusive(folder / "frame.bmp", first)
    exclusive(folder / "frame-3.bmp", second)
    exclusive(folder / "frame-5.bmp", first)
    events = {"events": [{"pressed_qpc_us": 1100}, {"pressed_qpc_us": 1300}]}
    exclusive(folder / "events.json", json.dumps(events, separators=(",", ":")).encode("ascii"))
    return analyze(folder)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--writer-bmp", type=Path, help="the optional authored s321 probe's finalized BMP")
    parser.add_argument("--output", type=Path, required=True, help="new report subfolder")
    args = parser.parse_args()
    out = args.output.resolve()
    report_root = (ROOT / ".build" / "reports").resolve()
    require(out.is_relative_to(report_root) and not out.exists() and out.parent.is_dir(),
            "choose a new report subfolder inside this workspace")
    data = args.writer_bmp.read_bytes() if args.writer_bmp else GOLDEN_HEADER + A_BGRA
    a, b, other = compare_identities(data)
    invalid = rejected_metadata(data)
    result = generated_run(out, data, other, a, b)
    expected = dict(exit=0, presented=5, distinct=2, content_frames=3, consecutive_repeats=2,
                    checked_bitmaps=[1, 3, 5], sampled_frames=2, changed_center_samples=1)
    for field, value in expected.items():
        require(result.get(field) == value, f"{field}={result.get(field)!r}, expected {value!r}")
    first, second = result["presses"]
    require((first["status"], first["reference_frame"], first["next_rgb_change_frame"], first["presented"])
            == ("observed_rgb_change", 1, 3, 1), "first synthetic event open interval")
    require((second["status"], second["reference_frame"], second["next_rgb_change_frame"], second["presented"])
            == ("no_rgb_change_in_window", 3, None, 1), "second synthetic event tie was not excluded")
    exclusive(out / "analysis.json", (json.dumps(result, indent=2) + "\n").encode("ascii"))
    print(f"frame-content-cpu: writer_artifact={int(args.writer_bmp is not None)} metadata_rejected={invalid} compatible=3")
    print("frame-content-cpu: presented=5 distinct=2 changes_including_initial=3 repeats=2 bitmaps=1,3,5 event_windows=2")
    return 0


if __name__ == "__main__":
    sys.exit(main())
