"""Read-only ARM64 IPA API inventory. No extraction or guest execution.

Pass IPA files or directories, --sdk pointing at iPhoneOS.sdk, and --xnu
pointing at xnu-10002.81.5. Output is derived API metadata, never images,
resources, arbitrary string dumps, usage description values or shader bodies.
"""
from __future__ import annotations

import argparse
from collections import Counter, defaultdict
import json
import os
from pathlib import Path
import plistlib
import re
import struct
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "native/src"
FRAMEWORKS = """Metal MetalKit MetalPerformanceShaders AVFoundation AVFAudio
AVKit VideoToolbox CoreMedia CoreVideo CoreML GameController CoreMotion StoreKit
Network NetworkExtension CFNetwork CoreLocation Photos PhotosUI CoreBluetooth
CoreHaptics HealthKit ReplayKit ARKit Vision UIKit""".split()


def read(path):
    return path.read_text(encoding="utf-8", errors="replace")


def clean(text):
    return re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S)


def selector(signature):
    parts = re.findall(r"(\w+)\s*:", signature)
    return "".join(p + ":" for p in parts) if parts else signature.split()[0]


def declarations(text):
    # As in metal_api_inventory.py, include custom getters and setters.
    for body in re.findall(r"^\s*[-+]\s*\([^;{]*?\)\s*([^;{]+?)\s*(?:API_|NS_|MTL_|;|\{)", text, re.M):
        if body.strip():
            yield selector(body)
    for attrs, name in re.findall(r"^\s*@property\s*(?:\(([^)]*)\))?\s*[^;{}]*?[\s*](\w+)\s*"
                                  r"(?:API_|NS_|MTL_|__|;)", text, re.M):
        getter = re.search(r"getter\s*=\s*(\w+)", attrs)
        yield getter[1] if getter else name
        if "readonly" not in attrs:
            setter = re.search(r"setter\s*=\s*(\w+:)", attrs)
            yield setter[1] if setter else "set" + name[0].upper() + name[1:] + ":"


def sdk_selectors(sdk):
    frameworks = sdk / "System/Library/Frameworks"
    index = defaultdict(set)
    for framework in FRAMEWORKS:
        paths = list((frameworks / (framework + ".framework/Headers")).glob("*.h"))
        if framework == "Metal":
            paths.append(frameworks / "QuartzCore.framework/Headers/CAMetalLayer.h")
        if framework == "Network":
            paths += [frameworks / "Foundation.framework/Headers" / h for h in
                      ("NSURLSession.h", "NSURLRequest.h", "NSURLConnection.h", "NSStream.h")]
        for path in paths:
            if path.exists():
                for name in declarations(clean(read(path))):
                    index[name].add(framework + "/" + path.stem)
    if not any("Metal/MTLDevice" in v for v in index.values()):
        raise ValueError("missing SDK Metal headers")
    return index


def region(data, off, size):
    if off < 0 or size < 0 or off + size > len(data):
        raise ValueError("invalid range")
    return memoryview(data)[off:off + size]


def thin(data, cpu):
    if data[:4] in (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf"):
        fmt = ">IIQQII" if data[3] == 191 else ">IIIII"
        count, = struct.unpack_from(">I", data, 4)
        table = region(data, 8, count * struct.calcsize(fmt))
        choices = [(sub & 0xffffff, off, size) for kind, sub, off, size, *_ in
                   struct.iter_unpack(fmt, table) if kind == cpu]
        if not choices:
            raise ValueError("missing slice")
        _, off, size = min(choices)
        return region(data, off, size).tobytes()
    return data


PROBES = {"_task_info", "_thread_info", "_host_info", "_host_statistics", "_host_statistics64",
          "_host_processor_info", "_thread_policy_set", "_thread_policy_get", "_task_policy_get",
          "_task_identity_token_get_task_port", "_proc_pidinfo", "_clock_alarm",
          "_fcntl", "_task_get_special_port", "_thread_get_state", "_thread_set_state"}


def arguments(data, sections, symbols, indirect):
    """Look for a constant w1 followed by a direct BL to an imported stub.

    Conservative local evidence only. Allow simple unrelated register moves
    and address calculations in between. No claims about control flow.
    """
    stubs = {}
    for section in (b"__stubs", b"__auth_stubs"):
        if section not in sections:
            continue
        addr, length, _, first, stride = sections[section]
        if not stride or first + length // stride > len(indirect) // 4:
            continue
        for i in range(length // stride):
            idx, = struct.unpack_from("<I", indirect, 4 * (first + i))
            if idx in symbols:
                stubs[addr + stride * i] = symbols[idx]
    values = defaultdict(set)
    if stubs and b"__text" in sections:
        addr, size, off = sections[b"__text"]
        code = region(data, off, size)
        # Small enum values (0..2047) only, not multi-instruction ioctl words.
        for match in re.finditer(rb"\x80[\x52\xd2]", code):
            p = match.start() - 2
            if p < 0 or p % 4 or code[p] & 31 != 1:
                continue
            val = (struct.unpack_from("<I", code, p)[0] >> 5) & 0xffff
            for at in range(p + 4, min(p + 28, size - 3), 4):
                word, = struct.unpack_from("<I", code, at)
                if word >> 26 == 37:
                    target = addr + at + ((word & 0x1ffffff) - (word & 0x2000000)) * 4
                    if target in stubs:
                        values[stubs[target]].add(val)
                    break
                if word & 31 == 1 or (word >> 24) & 0x7f not in (0x11, 0x2a, 0x52):
                    break
    return {k: sorted(v) for k, v in values.items()}


def macho(raw, index, known):
    data = thin(raw, 0x100000c)
    magic, cpu, _, _, count, size = struct.unpack_from("<6I", data)
    if magic != 0xfeedfacf or cpu != 0x100000c:
        raise ValueError("not arm64")
    sections, libs = {}, [""]
    sym = undef = chain = None
    indirect = b""
    probes = {}
    base = encrypted = 0
    at = 32
    for _ in range(count):
        cmd, n = struct.unpack_from("<II", data, at)
        if n < 8 or at + n > size + 32:
            raise ValueError("bad load command")
        if cmd == 0x19:
            vm, _, fileoff, length, _, _, num = struct.unpack_from("<4Q3I", data, at + 24)
            if not fileoff and length:
                base = vm
            if 72 + num * 80 > n:
                raise ValueError("section count")
            for s in range(at + 72, at + 72 + num * 80, 80):
                name = data[s:s + 16].rstrip(b"\0")
                if name in (b"__objc_methname", b"__objc_selrefs", b"__cstring", b"__text", b"__stubs", b"__auth_stubs"):
                    addr, length, off = struct.unpack_from("<QQI", data, s + 32)
                    region(data, off, length)
                    sections[name] = addr, length, off
                    if name.endswith(b"stubs"):
                        sections[name] += struct.unpack_from("<II", data, s + 68)
        elif cmd == 2:
            sym = struct.unpack_from("<4I", data, at + 8)
        elif cmd == 11:
            undef = struct.unpack_from("<2I", data, at + 24)
            loc, num = struct.unpack_from("<2I", data, at + 56)
            indirect = region(data, loc, num * 4)
        elif cmd in (0xc, 0x80000018, 0x8000001f, 0x80000023):
            pos, = struct.unpack_from("<I", data, at + 8)
            libs.append(data[at + pos:at + n].split(b"\0")[0].decode(errors="replace"))
        elif cmd in (0x21, 0x2c):
            encrypted, = struct.unpack_from("<I", data, at + 16)
        elif cmd == 0x80000034:
            chain = struct.unpack_from("<II", data, at + 8)
        at += n

    imports, system = set(), set()

    def add(pos, end, ordinal):
        stop = data.find(b"\0", pos, end)
        if stop < 0:
            raise ValueError("unterminated import")
        name = data[pos:stop].decode(errors="replace")
        imports.add(name)
        if 0 < ordinal < len(libs) and libs[ordinal].startswith(("/System/", "/usr/lib/")):
            system.add(name)
            return name

    if sym:
        off, total, strings, length = sym
        region(data, strings, length)
        first, num = undef or (0, total)
        if first + num > total:
            raise ValueError("undefined symbol range")
        rows = struct.iter_unpack("<IBBHQ", region(data, off + first * 16, num * 16))
        for idx, (i, kind, _, desc, _) in enumerate(rows, first):
            if kind & 0xef == 1 and i:
                name = add(strings + i, strings + length, desc >> 8)
                if name and (name in PROBES or name.startswith("_IOConnectCall")):
                    probes[idx] = name
    if chain and chain[1]:
        off, length = chain
        blob = region(data, off, length)
        _, _, imp, strings, num, fmt, compressed = struct.unpack_from("<7I", blob)
        if compressed or fmt not in (1, 2, 3):
            raise ValueError("unsupported chained imports")
        stride = (0, 4, 8, 16)[fmt]
        region(blob, imp, num * stride)
        for pos in range(imp, imp + num * stride, stride):
            value, = struct.unpack_from("<Q" if fmt == 3 else "<I", blob, pos)
            add(off + strings + (value >> (32 if fmt == 3 else 9)), off + length,
                value & (65535 if fmt == 3 else 255))

    refs, missing, selectors, keys = 0, 0, set(), set()
    if not encrypted:
        _, length, off = sections.get(b"__objc_selrefs", (0, 0, 0))
        # Plain pointers and dyld chained rebase targets (absolute or image-relative).
        targets = [sections[k] for k in (b"__objc_methname", b"__cstring") if k in sections]
        for ptr, in struct.iter_unpack("<Q", region(data, off, length)):
            refs += 1
            low = ptr & ((1 << 36) - 1)
            pos = None
            for addr, size, start in targets:
                if addr <= low < addr + size:
                    pos = start + low - addr
                elif addr <= base + low < addr + size:
                    pos = start + base + low - addr
                if pos is not None:
                    end = data.find(b"\0", pos, min(start + size, pos + 512))
                    if end > pos:
                        name = data[pos:end].decode(errors="replace")
                        if name in index:
                            selectors.add(name)
                    break
            if pos is None:
                missing += 1
        _, length, off = sections.get(b"__cstring", (0, 0, 0))
        for m in re.finditer(rb"(?:^|\x00)([a-z]{2,12}\.[\w.]{1,120})(?=\x00)", region(data, off, length)):
            key = m[1].decode().removesuffix(".")
            if key in known:
                keys.add(key)
    classes = {s.split("$_", 1)[1] for s in system if s.startswith("_OBJC_CLASS_$_")}
    return dict(import_count=len(imports), system=sorted(system), classes=sorted(classes),
                arguments={} if encrypted else arguments(data, sections, probes, indirect),
                selrefs=refs, unresolved=missing, selectors=sorted(selectors), sysctls=sorted(keys),
                frameworks=sorted({m[1] for lib in libs if (m := re.match(r"/System/Library/(?:Private)?Frameworks/(\w+)\.framework/", lib))}),
                encrypted=bool(encrypted), no_symbols=not (sym or chain))


def package(path, index, known, air):
    result = dict(app=path.stem, images={}, errors=[], air=Counter())
    with zipfile.ZipFile(path) as z:
        plist, = [n for n in z.namelist() if re.fullmatch(r"Payload/[^/]+\.app/Info.plist", n)]
        info = plistlib.loads(z.read(plist))
        root = plist[:-10]
        main = info["CFBundleExecutable"]
        caps = info.get("UIRequiredDeviceCapabilities", [])
        result.update(required=caps if isinstance(caps, dict) else dict.fromkeys(caps, True),
                      usage=sorted(k for k in info if k.endswith("UsageDescription")),
                      background=info.get("UIBackgroundModes", []), minimum=info.get("MinimumOSVersion"))
        for item in z.infolist():
            if not item.filename.startswith(root) or item.is_dir():
                continue
            name = item.filename[len(root):]
            if re.search(r"\.(appex|app)/", name):
                continue
            try:
                if name.lower().endswith(".metallib"):
                    if air:
                        air(z.read(item), result["air"])
                elif (name == main or name.endswith(".dylib") or
                      re.search(r"\.framework/(?:Versions/[^/]+/)?[^/]+$", name) and
                      not name.endswith(("Info.plist", ".car", ".nib", ".strings"))):
                    if name != main and not name.endswith(".dylib"):
                        with z.open(item) as member:
                            if member.read(4) not in (b"\xcf\xfa\xed\xfe", b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf"):
                                continue
                    result["images"]["main" if name == main else name] = macho(z.read(item), index, known)
            except (ValueError, struct.error, IndexError, zipfile.BadZipFile) as error:
                result["errors"].append([name, str(error)])
        if "main" not in result["images"]:
            result["errors"].append(["main", "not scanned"])
    return result


class Bitcode:
    """LLVM BitCodeFormat, as in air_module.cpp. Skip types, constants and debug data."""

    def __init__(self, data):
        self.data = data
        self.bit = 32
        self.shared = defaultdict(list)
        if data[:4] != b"BC\xc0\xde":
            raise ValueError("LLVM magic")

    def bits(self, width):
        at = self.bit
        self.bit += width
        if width > 64 or self.bit > len(self.data) * 8:
            raise ValueError("bitcode range")
        word = int.from_bytes(self.data[at >> 3:(self.bit + 7) >> 3], "little")
        return (word >> (at & 7)) & ((1 << width) - 1)

    def vbr(self, width):
        if not 2 <= width <= 64:
            raise ValueError("VBR width")
        flag = 1 << (width - 1)
        result = 0
        for shift in range(0, 64, width - 1):
            part = self.bits(width)
            result |= (part & (flag - 1)) << shift
            if part < flag:
                return result
        raise ValueError("VBR range")

    def scalar(self, kind, value):
        if kind == 0:
            return value
        if kind == 1:
            return self.bits(value)
        if kind == 2:
            return self.vbr(value)
        if kind == 4:
            return b"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._"[self.bits(6)]
        raise ValueError("bad abbreviation")

    def align(self):
        self.bit = (self.bit + 31) & ~31

    def records(self, block, width, end, depth=0):
        table = list(self.shared[block])
        target = None
        if depth > 8 or not 2 <= width <= 32:
            raise ValueError("invalid block")
        while self.bit < end:
            tag = self.bits(width)
            if tag == 0:
                self.align()
                break
            if tag == 1:
                kind, size = self.vbr(8), self.vbr(4)
                self.align()
                limit = self.bits(32) * 32 + self.bit
                if limit > end:
                    raise ValueError("block range")
                if kind in (0, 8, 12, 14, 23) and block in (-1, 8):
                    yield from self.records(kind, size, limit, depth + 1)
                self.bit = limit
            elif tag == 2:
                spec = []
                for _ in range(self.vbr(5)):
                    if self.bits(1):
                        spec.append((0, self.vbr(8)))
                    else:
                        enc = self.bits(3)
                        n = self.vbr(5) if enc in (1, 2) else 0
                        spec.append((0 if enc in (1, 2) and not n else enc, n))
                (self.shared[target] if block == 0 else table).append(spec)
            else:
                if tag == 3:
                    row = [self.vbr(6)]
                    row.extend(self.vbr(6) for _ in range(self.vbr(6)))
                else:
                    row = []
                    spec = table[tag - 4]
                    for j, (enc, n) in enumerate(spec):
                        if enc == 3:
                            count = self.vbr(6)
                            if count > end - self.bit:
                                raise ValueError("array length")
                            row.extend(self.scalar(*spec[j + 1]) for _ in range(count))
                            break
                        if enc == 5:
                            count = self.vbr(6)
                            self.align()
                            row.append(region(self.data, self.bit // 8, count).tobytes())
                            self.bit += count * 8
                            self.align()
                            break
                        row.append(self.scalar(enc, n))
                if block == 0 and row[0] == 1:
                    target = row[1]
                yield block, row
        if self.bit > end:
            raise ValueError("record range")

    def features(self):
        result, names, ranges = Counter(), {}, {}
        declarations = set()
        version = value = 0
        strings = b""
        for block, row in self.records(-1, 2, len(self.data) * 8):
            code = row[0]
            if block == 8:
                if code == 1:
                    version = row[1]
                    result[f"version.{version}"] += 1
                elif code in (7, 8, 9, 14, 15):
                    if code == 8 and row[5 if version >= 2 else 3]:
                        declarations.add(value)
                        if version >= 2:
                            ranges[value] = row[1:3]
                    if code not in (7, 8):
                        result["alias/ifunc"] += 1
                    value += 1
            elif block == 12 and code not in (1, 33, 35):
                result[f"inst.{code}"] += 1
            elif block == 14 and code in (1, 3):
                names[row[1]] = bytes(row[2 if code == 1 else 3:])
            elif block == 23 and code == 1:
                strings += row[1]
        for i in declarations:
            if i in ranges:
                at, length = ranges[i]
                names[i] = region(strings, at, length).tobytes()
            name = names.get(i, b"")
            if re.fullmatch(rb"(?:air|llvm)\.[\w.]{1,160}", name):
                result[name.decode()] += 1
        return result


def metallib(data, totals):
    data = thin(data, 0x1000017)
    if data[:4] != b"MTLB":
        raise ValueError("not MTLB")
    size, directory, length, _, _, _, _, start, size_code = struct.unpack_from("<9Q", data, 16)
    if size != len(data):
        raise ValueError("MTLB length")
    code = region(data, start, size_code)
    table = region(data, directory, length + 4)
    count, = struct.unpack_from("<I", table)
    at = 4
    totals["libraries"] += 1
    for _ in range(count):
        n, = struct.unpack_from("<I", table, at)
        entry = region(table, at, n)
        at += n
        pos, off, stage = 4, None, None
        while pos + 4 <= n and entry[pos:pos + 4] != b"ENDT":
            tag, length = struct.unpack_from("<4sH", entry, pos)
            payload = region(entry, pos + 6, length)
            if tag == b"TYPE":
                stage = payload[0]
            if tag == b"OFFT":
                off, = struct.unpack_from("<Q", payload, 16)
            pos += 6 + length
        if off is None or stage is None:
            raise ValueError("MTLB directory")
        totals[f"stage.{stage}"] += 1
        magic, _, skip, length = struct.unpack_from("<4I", code, off)
        if magic != 0xb17c0de:
            raise ValueError("AIR wrapper")
        totals.update(Bitcode(region(code, off + skip, length)).features())
        totals["modules"] += 1


def metal_methods(sdk):
    """Only compare protocols backed by our objects, not Apple's descriptors."""
    text = clean(read(ROOT / "native/guest/shim/Metal.m"))
    drivers = {protocol: cls for cls, protocol in
               re.findall(r"class_addProtocol\((\w+)\.class,\s*@protocol\((\w+)\)", text)}
    # The normal compiler returns IPAMetalBinaryLibrary. The source-only
    # IPAMetalLibrary is a diagnostic path. Resource methods can live on
    # the concrete texture and buffer rather than the common base.
    drivers.update(MTLArgumentEncoder="IPAMetalArgumentEncoder", MTLLibrary="IPAMetalBinaryLibrary",
                   MTLResource="IPAMetalTexture",
                   MTLCommandEncoder="IPAMetalEncoder", MTLParallelRenderCommandEncoder="IPAMetalParallelEncoder",
                   MTLDrawable="IPAMetalDrawable")
    parents = dict(re.findall(r"@interface\s+(\w+)\s*:\s*(\w+)", text))
    implemented, stops = defaultdict(set), {}
    for cls, body in re.findall(r"@interface\s+(\w+)(.*?)@end", text, re.S):
        # A synthesized property may declare several names in Metal.m.
        for attributes, decl in re.findall(r"@property\s*(\([^)]*\))?\s*([^;]+);", body):
            for var in decl.split(","):
                implemented[cls].update(declarations(f"@property{attributes} id {var.strip()};"))
    for cls, body in re.findall(r"@implementation\s+(\w+)(.*?)@end", text, re.S):
        for sig, code in re.findall(r"^-\s*\([^)]+\)\s*([^{;]+)\{(.*?)(?=^[-+]\s*\(|^static |\Z)", body, re.M | re.S):
            key = selector(sig)
            implemented[cls].add(key)
            if "unsupported(" in code:
                stops[cls, key] = "stop" if code.strip().startswith("unsupported(") else "conditional"
    result = {}
    for path in (sdk / "System/Library/Frameworks/Metal.framework/Headers").glob("*.h"):
        for protocol, body in re.findall(r"@protocol\s+(\w+)\s*<[^>]+>(.*?)@end", clean(read(path)), re.S):
            if protocol not in drivers:
                continue
            # macOS-only optional methods do occur as strings in iOS binaries.
            body = re.sub(r"(?m)^\s*(?:[-+]|@property)[^;]*?API_UNAVAILABLE\([^)]*\bios\b[^)]*\)[^;]*;", "", body)
            for key in declarations(body):
                for driver in ([drivers[protocol], "IPAMetalBuffer"] if protocol == "MTLResource" else [drivers[protocol]]):
                    cls = driver
                    while cls in parents and key not in implemented[cls]:
                        cls = parents[cls]
                    owner = driver.replace("IPAMetal", "MTL") if protocol == "MTLResource" else protocol
                    if key not in implemented[cls]:
                        result[owner, key] = "missing?"
                    elif (cls, key) in stops:
                        result[owner, key] = stops[cls, key]
    return result


def host_inventory(sdk, xnu):
    # A source match only establishes a dispatch candidate. The same number
    # can also be an unrelated subcommand. Check aliases before reporting gaps.
    mig = clean(read(SRC / "mig.cpp") + read(SRC / "vm_queries.cpp"))
    ids = set(map(int, re.findall(r"(?:\bid\s*==\s*|case\s+)(\d+)", mig)))
    for low, high in re.findall(r"id >= (\d+) && id <= (\d+)", mig):
        ids.update(range(int(low), int(high) + 1))
    mach = {name: int(num) for p in (sdk / "usr/include/mach").glob("*.h")
            if p.stem not in ("exc", "mach_exc", "notify", "clock_reply")
            for name, num in re.findall(r'\{\s*"(\w+)",\s*(\d+)\s*\}', read(p))}
    # LP64 vm_* calls use mach_vm_*. mach_port_kernel_object is a skipped
    # slot in the kernel, handled by mig.cpp at 3230 on 21D61.
    mach["mach_port_kernel_object"] = 3230
    # The SDK's mach_vm.h is a stub. Slot order from osfmk/mach/mach_vm.defs.
    for i, op in enumerate(("allocate deallocate protect inherit read read_list write copy read_overwrite "
                            "msync behavior_set map machine_attribute remap page_query region_recurse region").split()):
        mach["mach_vm_" + op] = 4800 + i
    mach["vm_map_page_query"] = 4814
    for name in list(mach):
        if name.startswith("vm_"):
            mach[name] = mach.get("mach_" + name.removesuffix("_64"), mach[name])
    mach["mach_make_memory_entry_64"] = 4817
    kernel = clean(read(SRC / "kernel.cpp"))
    for name in list(mach):
        trap = "k" + "".join(w.title() for w in name.removeprefix("mach_").split("_")) + "Trap"
        if len(re.findall(r"\b" + trap + r"\b", kernel)) >= 2:
            del mach[name]

    bsd = clean(read(SRC / "bsd.cpp"))
    src = "\n".join(clean(read(p)) for p in SRC.glob("*.cpp"))
    calls = set(map(int, re.findall(r"(?:\bcase\s+|\b(?:number|syscall|call|code)\s*==\s*)(\d+)\b", src)))
    for low, high in re.findall(r"syscall >= (\d+) && syscall <= (\d+)", src):
        calls.update(range(int(low), int(high) + 1))
    for body in re.findall(r"uint16_t absent\[\]\s*=\s*\{([^}]+)", bsd):
        calls.update(map(int, re.findall(r"\d+", body)))
    master = read(xnu / "bsd/kern/syscalls.master")
    bsd_names = {name.removeprefix("sys_").strip("_"): int(num) for num, name in
                 re.findall(r"^(\d+).*?\{\s*[\w*]+\s+(\w+)\(", master, re.M)
                 if name not in ("nosys", "enosys")}
    # _copyfile is libcopyfile's state/flags API, not the four-argument
    # kernel entry with the same basename.
    bsd_names.pop("copyfile", None)
    oid = bsd.rsplit("static std::optional<std::vector<int32_t>> sysctl_oid(", 1)[1].split("static bool sysctl_by_mib")[0]
    covered = set(re.findall(r'"([\w.]+)"', read(SRC / "sysctl_oids.h") + oid))
    catalogue = ROOT / ".build/native/Release/sysctl-21D61.tsv"
    if not catalogue.is_file():
        raise SystemExit(f"Missing {catalogue}. Run scripts/setup_ios.py with the 21D61 IPSW first.")
    known = {name for name, kind, _ in (line.split("\t") for line in read(catalogue).splitlines()) if int(kind, 16) & 15}
    missing = {key for key in known - covered if not key.startswith("hw.features.") and
               not re.match(r"hw\.perflevel[1-9]", key)}
    return dict(MIG={k: v for k, v in mach.items() if v not in ids},
                BSD={k: v for k, v in bsd_names.items() if v not in calls}), known, missing


def io_selectors():
    # io_connect_method and io_connect_async_method. A selector only has
    # meaning within a client. Preserve that distinction even for a direct BL.
    result = {"sync": {}, "async": {}}
    blocks = re.findall(r"^    if \(port->kind == PortKind::(\w+)Connection && id == (286[56])\) \{"
                        r"(.*?)^    \}", clean(read(SRC / "mig.cpp")), re.M | re.S)
    for client, msg, body in blocks:
        if "key_store_call(" in body:
            body = clean(read(SRC / "key_store.cpp"))
        values = set(map(int, re.findall(r"selector\s*[!=]=\s*(\d+)", body)))
        if "switch (selector)" in body:
            values.update(map(int, re.findall(r"case (\d+):", body)))
        for low, high in re.findall(r"selector >= (\d+) && selector <= (\d+)", body):
            values.update(range(int(low), int(high) + 1))
        result["sync" if msg == "2865" else "async"][client] = sorted(values)
    return result


def conditional_stops():
    # These wrappers have paths that can fault. Keep them separate from
    # missing dispatch and include locations so conditions can be reviewed.
    sources = {p: read(SRC / p).splitlines() for p in ("mig.cpp", "kernel_files.cpp", "bsd.cpp", "vt_paravirt.cpp")}
    for area, path, pairs in (
        ("IOKit", "mig.cpp", {
            "IORegistryEntryCreateCFProperties": 'fault("the property table of /',
            "IORegistryEntryGetChildIterator": 'fault("io_registry_entry_get_child_iterator',
            "IOServiceGetMatchingService": 'fault("io_service_get_matching_service_bin',
            "IOServiceGetMatchingServices": 'fault("io_service_get_matching_service_bin',
            "IOServiceAddMatchingNotification": 'fault("io_service_add_notification_bin_64',
        }),
        ("IOKit", "vt_paravirt.cpp", {"VTDecompressionSessionCreate": "a second decoder for guest"}),
        ("BSD", "kernel_files.cpp", {"fcntl": 'unsupported("fcntl command', "ioctl": 'unsupported("ioctl command'}),
        ("BSD", "bsd.cpp", {s: f'fault("{s} ' for s in ("mprotect", "madvise", "proc_pidinfo")}),
        ("MIG", "mig.cpp", {s: f'fault("{s} ' for s in (
            "task_identity_token_get_task_port", "host_info", "host_processor_info", "task_info", "task_policy_get",
            "thread_policy_set", "thread_policy_get", "thread_set_state", "thread_get_state",
            "task_get_special_port", "mach_port_request_notification")}),
    ):
        for api, marker in pairs.items():
            for i, line in enumerate(sources[path], 1):
                if marker in line:
                    yield area, api, f"{path}:{i}"
                    break


def air_gaps(features):
    parser = clean(read(SRC / "air_module.cpp")).split("bool instruction(")[1].split("default:")[0]
    records = set(re.findall(r"case (\d+):", parser))
    translator = clean(read(SRC / "air_to_dxil.cpp") + read(SRC / "air_constants.cpp"))
    for name in features:
        if (name.startswith("inst.") and name[5:] not in records) or name == "alias/ifunc":
            yield name, "parser"
        if not name.startswith(("air.", "llvm.")):
            continue
        op = name.split(".")[1].removeprefix("fast_").removeprefix("precise_")
        if op == "atomic" and (".cmpxchg." in name or not name.endswith(".i32")):
            yield name, "atomic"
        elif op.startswith(("quad_", "simd_")):
            if f'"{op[5:]}"' not in translator:
                yield name, "wave?"
        elif "_texture_" in op or "_depth_" in op:
            if not op.startswith(("get_", "is_null_texture", "read_", "write_", "gather_", "sample_")):
                yield name, "texture?"
        elif op not in translator:
            yield name, "intrinsic?"


def inventory(apps, sdk, index, host, missing):
    metal = metal_methods(sdk)
    clients = io_selectors()
    conditions = list(conditional_stops())
    hits = defaultdict(list)
    totals = defaultdict(Counter)
    for a in apps:
        images = a["images"].values()
        fields = {k: set().union(*(r[k] for r in images)) for k in
                  ("system", "classes", "frameworks", "selectors", "sysctls")}
        fields["arguments"] = {f"{name}({v})" for r in images for name, vals in r["arguments"].items() for v in vals}
        fields["air"] = set(a["air"])
        for field, names in fields.items():
            totals[field].update(names)
        for (protocol, name), flag in metal.items():
            if name in fields["selectors"]:
                hits["Metal", flag, protocol + "." + name].append(a["app"])
        for name in fields["sysctls"] & missing:
            hits["sysctl", "stop", name].append(a["app"])
        for kind, api, site in conditions:
            if "_" + api in fields["system"]:
                hits[kind, "conditional", f"{api} ({site})"].append(a["app"])
        for name in fields["system"]:
            for kind, table in host.items():
                key = name.strip("_") if kind == "BSD" else name.removeprefix("_")
                if key in table:
                    hits[kind, "dispatch?", f"{key} #{table[key]}"].append(a["app"])
            if name.startswith("_IOConnectCall"):
                values = set().union(*(r["arguments"].get(name, []) for r in images))
                if not values:
                    hits["IOKit", "client/selector unknown", name].append(a["app"])
                table = clients["async" if "Async" in name else "sync"]
                for value in values:
                    matches = [k for k, v in table.items() if value in v]
                    flag = "client unknown" if matches else "selector?"
                    hits["IOKit", flag, f"{name}({value})"].append(a["app"])
        for key, flag in air_gaps(a["air"]):
            hits["AIR", flag, key].append(a["app"])
    gaps = [dict(count=len(names), area=k, status=s, api=n, apps=names)
            for (k, s, n), names in sorted(hits.items(), key=lambda pair: (-len(pair[1]), pair[0]))]
    return dict(apps=apps, gaps=gaps, counts=totals, io_selectors=clients,
                headers={key: sorted(index[key]) for key in totals["selectors"]})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inputs", type=Path, nargs="+")
    parser.add_argument("--sdk", type=Path, default=os.getenv("IPHONEOS_SDK"), required=not os.getenv("IPHONEOS_SDK"))
    parser.add_argument("--xnu", type=Path, default=os.getenv("XNU"), required=not os.getenv("XNU"))
    parser.add_argument("--out", type=Path, help="optional per-image JSON inventory and full gap ranking")
    args = parser.parse_args()
    paths = sorted({p.resolve() for src in args.inputs for p in (src.glob("*.ipa") if src.is_dir() else [src])})
    if not paths or args.out and args.out.resolve() in paths:
        parser.error("no packages or output overlaps input")
    index = sdk_selectors(args.sdk)
    host, known, missing = host_inventory(args.sdk, args.xnu)
    apps = []
    for p in paths:
        try:
            a = package(p, index, known, metallib)
        except (OSError, KeyError, ValueError, zipfile.BadZipFile, plistlib.InvalidFileException) as error:
            a = dict(app=p.stem, images={}, errors=[["IPA", str(error)]], air={})
        apps.append(a)
        print(f"{p.name}: {len(a['images'])} images, {a['air'].get('modules', 0)} modules, "
              f"{len(a['errors'])} errors", file=sys.stderr, flush=True)
    report = inventory(apps, args.sdk, index, host, missing)
    if args.out:
        args.out.write_text(json.dumps(report, sort_keys=True, ensure_ascii=False, indent=1), encoding="utf-8")
    print("apps\tarea\tevidence\tAPI")
    for row in report["gaps"]:
        print(row["count"], row["area"], row["status"], row["api"], sep="\t")
    return int(any(a["errors"] for a in apps))


if __name__ == "__main__":
    raise SystemExit(main())
