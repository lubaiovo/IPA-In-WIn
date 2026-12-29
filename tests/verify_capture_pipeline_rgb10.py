#!/usr/bin/env python3
"""Check composed synthetic RGB10 files with the real offline BMP reader."""
import argparse
import hashlib
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts" / "dev"))
from analyze_frame_content import bmp_identity


EXPECTED_HEADER = bytes.fromhex(
    "42 4d 5e 00 00 00 00 00 00 00 36 00 00 00"
    " 28 00 00 00 05 00 00 00 fe ff ff ff 01 00 20 00 00 00 00 00"
    " 28 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00"
)
EXPECTED_BGRA = bytes.fromhex(
    "00 01 00 00 80 7f 00 55 ff 80 00 aa 00 fe 01 ff 7f ff 7f 00"
    " ff ff 80 55 00 ff fe aa 01 00 ff ff fe 00 ff 00 ff 00 ff 55"
)
EXPECTED_RGB = bytes.fromhex(
    "00 01 00 00 7f 80 00 80 ff 01 fe 00 7f ff 7f"
    " 80 ff ff fe ff 00 ff 00 01 ff 00 fe ff 00 ff"
)


def require(value, detail):
    if not value:
        raise ValueError(detail)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sse2", type=Path)
    parser.add_argument("scalar", type=Path)
    args = parser.parse_args()
    identity = (5, 2, hashlib.sha256(EXPECTED_RGB).hexdigest())
    for variant, path in (("sse2", args.sse2), ("scalar-lut", args.scalar)):
        require(path.name == "s324-owned-" + variant and {p.name for p in path.iterdir()} == {"early.bmp", "late.bmp"},
                f"not a known owned output pair: {variant}")
        for name in ("early.bmp", "late.bmp"):
            data = (path / name).read_bytes()
            require(data == EXPECTED_HEADER + EXPECTED_BGRA and len(data) == 94, f"file bytes: {variant}/{name}")
            require(bmp_identity(data) == identity, f"project reader content: {variant}/{name}")
    print("capture-pipeline-offline: paired_backends=2 owned_files=4 ideal_bytes=94 rgb_payload_bytes=30 all_equal=1")
    return 0


if __name__ == "__main__":
    sys.exit(main())
