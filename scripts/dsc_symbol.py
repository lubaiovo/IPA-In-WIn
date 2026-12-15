"""Looks up exported symbols of images in the local dyld shared cache and disassembles them.

usage: dsc_symbol.py IMAGE_SUFFIX SYMBOL [SYMBOL...] [--dis BYTES]

IMAGE_SUFFIX selects the image whose install path ends with it (e.g. IOSurface).
SYMBOL is the C name without the leading underscore; a name ending in * lists
every export with that prefix. dyld-1122 dyld_cache_format.h (imagesOffset at
0x1c0) and mach-o/loader.h LC_DYLD_EXPORTS_TRIE / LC_DYLD_INFO_ONLY.
"""
from __future__ import annotations

import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from dsc_read import CACHE, read  # noqa: E402


def images() -> list[tuple[int, str]]:
    head = CACHE.read_bytes()[:0x200] if CACHE.stat().st_size < 1 << 20 else CACHE.open("rb").read(0x200)
    offset, count = struct.unpack_from("<II", head, 0x1c0)
    data = CACHE.read_bytes()
    out = []
    for i in range(count):
        address, _, _, path_offset, _ = struct.unpack_from("<QQQII", data, offset + i * 32)
        out.append((address, data[path_offset:data.index(b"\0", path_offset)].decode()))
    return out


def uleb(data: bytes, at: int) -> tuple[int, int]:
    value = shift = 0
    while True:
        byte = data[at]
        at += 1
        value |= (byte & 0x7f) << shift
        shift += 7
        if byte < 0x80:
            return value, at


def exports(header: int) -> dict[str, int]:
    ncmds = struct.unpack("<I", read(header + 16, 4))[0]
    commands = read(header + 32, struct.unpack("<I", read(header + 20, 4))[0])
    linkedit = trie = None
    at = 0
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", commands, at)
        if cmd == 0x19 and commands[at + 8:at + 24].split(b"\0")[0] == b"__LINKEDIT":
            linkedit = struct.unpack_from("<QQQ", commands, at + 24)  # vmaddr, vmsize, fileoff
        elif cmd == 0x80000033:  # LC_DYLD_EXPORTS_TRIE
            trie = struct.unpack_from("<II", commands, at + 8)
        elif cmd == 0x80000022 and trie is None:  # LC_DYLD_INFO_ONLY export_off/size
            trie = struct.unpack_from("<II", commands, at + 40)
        at += size
    if not linkedit or not trie or not trie[1]:
        return {}
    data = read(linkedit[0] + trie[0] - linkedit[2], trie[1])
    found: dict[str, int] = {}
    stack = [(0, b"")]
    while stack:
        node, prefix = stack.pop()
        terminal, at = uleb(data, node)
        if terminal:
            flags, value_at = uleb(data, at)
            if not flags & 0x8:  # EXPORT_SYMBOL_FLAGS_REEXPORT
                value, _ = uleb(data, value_at)
                found[prefix.decode()] = header + value
        at += terminal
        children = data[at]
        at += 1
        for _ in range(children):
            end = data.index(b"\0", at)
            label = data[at:end]
            child, at = uleb(data, end + 1)
            stack.append((child, prefix + label))
    return found


def main() -> None:
    args = sys.argv[1:]
    dis = 0
    if "--dis" in args:
        i = args.index("--dis")
        dis = int(args[i + 1], 0)
        del args[i:i + 2]
    suffix, names = args[0], args[1:]
    matches = [(a, p) for a, p in images() if p.endswith("/" + suffix) or p.endswith(suffix)]
    if not matches:
        raise SystemExit(f"no image ends with {suffix}")
    address, path = matches[0]
    table = exports(address)
    print(f"{path} at {address:#x}, {len(table)} exports")
    for name in names:
        wanted = "_" + name
        hits = sorted((v, k) for k, v in table.items() if (k.startswith(wanted[:-1]) if name.endswith("*") else k == wanted))
        if not hits:
            print(f"{name}: not exported")
        for value, key in hits:
            print(f"{key[1:]} {value:#x}")
            if dis:
                from capstone import CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN, Cs
                md = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)
                for ins in md.disasm(read(value, dis), value):
                    print(f"  {ins.address:#x} {ins.mnemonic:8s} {ins.op_str}")
                    if ins.mnemonic in ("ret", "retab", "b", "braa", "brab") and ins.address > value:
                        break


if __name__ == "__main__":
    main()
