#!/usr/bin/env python3
"""Read a generated ASTC-HDR-to-BMP fixture using the existing offline reader."""
import argparse
import hashlib
from pathlib import Path
import struct
import sys

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/"scripts"/"dev"))
from analyze_frame_content import bmp_identity


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output",type=Path)
    opts=parser.parse_args()
    report=opts.output
    if report.name!="s334-owned-hdr" or {p.name for p in report.iterdir()}!={"hdr-owned.bmp"}:
        raise ValueError("the owned fixture directory must have precisely one BMP")
    whole=(report/"hdr-owned.bmp").read_bytes()
    palette=(bytes.fromhex("ff bc 89"),bytes.fromhex("00 ff ff"),
             bytes.fromhex("89 00 ff"),bytes.fromhex("00 bc ff"))
    rgb=b"".join(palette[(x>=4)+2*(y>=4)] for y in range(5) for x in range(7))
    if len(whole)!=194 or struct.unpack_from("<IiiHHII",whole,14)!=(40,7,-5,1,32,0,140):
        raise ValueError("wrong intended owned BMP dimensions")
    if bmp_identity(whole)!=(7,5,hashlib.sha256(rgb).hexdigest()):
        raise ValueError("offline reader did not agree with independently authored tile RGB")
    print("astc-hdr-bmp-offline: owned_files=1 rgb_bytes=105 dimensions=7x5 reader_equal=1")
    return 0


if __name__=="__main__":
    sys.exit(main())
