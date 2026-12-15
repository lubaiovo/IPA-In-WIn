"""Names the functions containing addresses of the local dyld shared cache.

usage: dsc_addr.py ADDR [ADDR...]
       dsc_addr.py IMAGE+0xOFFSET [...]       as printed by the runner backtraces

Each address is resolved to the image containing it and the nearest symbol at
or below it, from the image's LC_SYMTAB (mach-o/loader.h, nlist.h) and the
unmapped local symbols of the .symbols file (dyld-1122 dyld_cache_format.h
dyld_cache_header.localSymbolsOffset 0x48 -> dyld_cache_local_symbols_info,
entries dyld_cache_local_symbols_entry_64 {u64 dylibOffset, u32 start, count}).
Addresses are unslid cache addresses, the ones the runner maps.
"""
from __future__ import annotations

import bisect
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from dsc_read import CACHE, read  # noqa: E402
from dsc_symbol import images  # noqa: E402


def load_commands(header: int):
    ncmds, sizeofcmds = struct.unpack("<II", read(header + 16, 8))
    commands = read(header + 32, sizeofcmds)
    at = 0
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", commands, at)
        yield cmd, commands[at:at + size]
        at += size


def image_end(header: int) -> int:
    end = header
    for cmd, body in load_commands(header):
        if cmd == 0x19 and body[8:24].split(b"\0")[0] == b"__TEXT":
            vmaddr, vmsize = struct.unpack_from("<QQ", body, 24)
            end = max(end, vmaddr + vmsize)
    return end


def data_owner(images: list[tuple[int, str]], address: int) -> tuple[int, str]:
    for header, path in images:
        for cmd, body in load_commands(header):
            if cmd != 0x19 or body[8:24].split(b"\0")[0] in (b"__TEXT", b"__LINKEDIT"):
                continue
            vmaddr, vmsize = struct.unpack_from("<QQ", body, 24)
            if vmaddr <= address < vmaddr + vmsize:
                return header, path
    return 0, ""


def symtab_symbols(header: int) -> list[tuple[int, str]]:
    linkedit = symtab = None
    for cmd, body in load_commands(header):
        if cmd == 0x19 and body[8:24].split(b"\0")[0] == b"__LINKEDIT":
            linkedit = struct.unpack_from("<QQQ", body, 24)
        elif cmd == 0x2:  # LC_SYMTAB symoff nsyms stroff strsize
            symtab = struct.unpack_from("<IIII", body, 8)
    if not linkedit or not symtab or not symtab[1]:
        return []
    base = linkedit[0] - linkedit[2]
    entries = read(base + symtab[0], symtab[1] * 16)
    strings = read(base + symtab[2], symtab[3])
    out = []
    for i in range(symtab[1]):
        strx, kind, sect, _, value = struct.unpack_from("<IBBHQ", entries, i * 16)
        if kind & 0xe0 or (kind & 0x0e) != 0x0e or not sect or not value:  # N_STAB / not N_SECT
            continue
        out.append((value, strings[strx:strings.index(b"\0", strx)].decode(errors="replace")))
    return out


_LOCAL = None


def local_symbols(header: int, cache_base: int) -> list[tuple[int, str]]:
    global _LOCAL
    path = CACHE.with_name(CACHE.name + ".symbols")
    if not path.exists():
        return []
    with path.open("rb") as f:
        if _LOCAL is None:
            head = f.read(0x200)
            offset = struct.unpack_from("<Q", head, 0x48)[0]
            f.seek(offset)
            info = struct.unpack("<6I", f.read(24))
            f.seek(offset + info[4])
            table = f.read(info[5] * 16)
            _LOCAL = (offset, info, {struct.unpack_from("<Q", table, i * 16)[0]:
                                     struct.unpack_from("<II", table, i * 16 + 8) for i in range(info[5])})
        offset, info, entries = _LOCAL
        entry = entries.get(header - cache_base)
        if not entry:
            return []
        f.seek(offset + info[0] + entry[0] * 16)
        nlists = f.read(entry[1] * 16)
        out = []
        for i in range(entry[1]):
            strx, kind, sect, _, value = struct.unpack_from("<IBBHQ", nlists, i * 16)
            if kind & 0xe0 or (kind & 0x0e) != 0x0e or not sect or not value:
                continue
            f.seek(offset + info[2] + strx)
            name = b""
            while b"\0" not in name:
                name += f.read(512)
            out.append((value, name[:name.index(b"\0")].decode(errors="replace")))
        return out


def main() -> None:
    table = images()
    cache_base = struct.unpack_from("<Q", CACHE.open("rb").read(0x100), 0xe0)[0]  # sharedRegionStart
    starts = sorted(table)
    cached: dict[int, tuple[list[int], list[str]]] = {}
    for arg in sys.argv[1:]:
        if "+" in arg:
            name, offset = arg.split("+", 1)
            name = name.strip("[]")
            hits = [(a, p) for a, p in table if p.rsplit("/", 1)[-1] == name]
            if not hits:
                print(f"{arg}: no image {name}")
                continue
            address = hits[0][0] + int(offset.rstrip("]"), 16)
        else:
            address = int(arg, 16)
        i = bisect.bisect_right(starts, (address, "￿")) - 1
        if i >= 0 and address < image_end(starts[i][0]):
            header, path = starts[i]
        else:
            # Data addresses (classes, selectors) lie in an image's other
            # segments, which the cache places apart from its __TEXT.
            header, path = data_owner(starts, address)
            if not header:
                print(f"{address:#x}: outside the cache images")
                continue
        if header not in cached:
            symbols = sorted(set(symtab_symbols(header) + local_symbols(header, cache_base)))
            cached[header] = ([v for v, _ in symbols], [n for _, n in symbols])
        values, names = cached[header]
        j = bisect.bisect_right(values, address) - 1
        where = f"{names[j]}+{address - values[j]:#x}" if j >= 0 else "?"
        print(f"{address:#x} {path.rsplit('/', 1)[-1]}+{address - header:#x} {where}")


if __name__ == "__main__":
    main()
