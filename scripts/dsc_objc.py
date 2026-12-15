"""Finds Objective-C method implementations for a selector in the local dyld shared cache.

usage: dsc_objc.py SELECTOR [IMAGE_SUFFIX...] [--dis BYTES]

dyld-1122 dyld_cache_format.h: objcOptsOffset (header 0x1d0) names the
ObjCOptimizationHeader whose relativeMethodSelectorBaseAddressOffset (+0x30)
is the base of the uniqued selector strings. objc4-912 objc-runtime-new.h
method_t::small: relative method lists (entsizeAndFlags bit 31) hold 12-byte
entries {int32 name, int32 types, int32 imp}; in the shared cache (bit 30,
uniqued) name is an offset from that selector base, types and imp are
relative to their own field. Each image is searched in its __objc_methlist and
__objc_const sections for entries naming the selector; the enclosing
method list and owning class are not resolved, so each hit lists the
implementation, its type encoding and the image.
"""
from __future__ import annotations

import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from dsc_read import CACHE, MAPS, read  # noqa: E402
from dsc_symbol import images  # noqa: E402

BASE = MAPS[0][1]


def selector_base() -> int:
    opts = struct.unpack_from("<Q", CACHE.open("rb").read(0x1d8), 0x1d0)[0]
    return BASE + struct.unpack("<Q", read(BASE + opts + 0x30, 8))[0]


def find_string(text: bytes, near: int, span: int = 64 << 20) -> int:
    needle = b"\0" + text + b"\0"
    for start in (near, near - span):
        at = start
        while at < start + span:
            try:
                chunk = read(at, 1 << 22)
            except SystemExit:
                break
            hit = chunk.find(needle)
            if hit >= 0:
                return at + hit + 1
            at += len(chunk) - len(needle)
    raise SystemExit(f"selector {text.decode()} not found near the selector base")


def sections(header: int, wanted: tuple[bytes, ...]):
    ncmds, size = struct.unpack("<II", read(header + 16, 8))
    commands = read(header + 32, size)
    at = 0
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", commands, at)
        if cmd == 0x19:
            nsects = struct.unpack_from("<I", commands, at + 64)[0]
            for i in range(nsects):
                s = at + 72 + i * 80
                name = commands[s:s + 16].split(b"\0")[0]
                addr, length = struct.unpack_from("<QQ", commands, s + 32)
                if name in wanted:
                    yield name.decode(), addr, length
        at += cmdsize


def main() -> None:
    args = sys.argv[1:]
    dis = 0
    if "--dis" in args:
        i = args.index("--dis")
        dis = int(args[i + 1], 0)
        del args[i:i + 2]
    selector, suffixes = args[0].encode(), args[1:]
    sel_base = selector_base()
    target = find_string(selector, sel_base) - sel_base
    print(f"selector {selector.decode()} at base+{target:#x}")
    for header, path in images():
        if suffixes and not any(path.endswith(s) for s in suffixes):
            continue
        for _name, addr, length in sections(header, (b"__objc_const", b"__objc_methlist")):
            data = read(addr, length)
            off = data.find(struct.pack("<i", target))
            while off >= 0:
                if off % 4 == 0 and off + 12 <= len(data):
                    _, types, imp = struct.unpack_from("<iii", data, off)
                    entry = addr + off
                    imp_address = entry + 8 + imp
                    types_address = entry + 4 + types
                    try:
                        encoding = read(types_address, 64).split(b"\0")[0].decode("ascii")
                    except (SystemExit, UnicodeDecodeError):
                        encoding = None
                    if encoding and header <= imp_address < header + (1 << 32):
                        print(f"{path}: imp {imp_address:#x} types {encoding}")
                        if dis:
                            from capstone import CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN, Cs
                            md = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)
                            for ins in md.disasm(read(imp_address, dis), imp_address):
                                print(f"  {ins.address:#x} {ins.mnemonic:8s} {ins.op_str}")
                                if ins.mnemonic in ("ret", "retab") or (ins.mnemonic == "b" and ins.address > imp_address):
                                    break
                off = data.find(struct.pack("<i", target), off + 1)


if __name__ == "__main__":
    main()
