"""Build the 21D61 sysctl catalogue from the verified restore kernel, never from a live device."""

import hashlib
import plistlib
import re
import struct
import zipfile

from extract_device_tree import DEVICE_CLASS, im4p_payload

FILENAME = "sysctl-21D61.tsv"
SIZE = 73_245
SHA256 = "8539321ef2d8148170a1bc0e46b22c0795dd93b9095a267a735d752b3e38bb32"
# 21D61 BuildManifest.plist, both d84ap identities, Manifest.KernelCache.
KERNEL = "kernelcache.release.iphone16"
KERNEL_SIZE = 17_703_912
KERNEL_SHA384 = ("cad8df90663bb3eae08f1e58adf228fbe63dc7f9dbbb8cd2"
                 "f16e122bc4b79741f305a868586321958bc6a2f70a11bf3f")
NODE, OID2 = 1, 0x00400000


def catalogue(data: bytes) -> bytes:
    # Mach-O LC_SEGMENT_64. DYLD_CHAINED_PTR_64_KERNEL_CACHE uses a
    # 30-bit offset from the first mapped segment for these pointers.
    segments, at = [], 32
    for _ in range(struct.unpack_from("<I", data, 16)[0]):
        command, size = struct.unpack_from("<II", data, at)
        if command == 0x19:
            address, _, offset, length = struct.unpack_from("<QQQQ", data, at + 24)
            segments.append((data[at + 8:at + 24].rstrip(b"\0"), address, offset, length))
        at += size
    base = min(a for _, a, _, length in segments if length)

    spelling = re.compile(rb"[A-Za-z0-9_.,\-]{1,80}\0")

    def text(pointer):
        address = base + (pointer & 0x3fffffff)
        for _, a, offset, length in segments:
            if a <= address < a + length:
                # Struct formats include a comma, e.g. S,timeval.
                found = spelling.match(data, offset + address - a)
                return found[0][:-1].decode() if found else None
        return None

    # xnu-10002.81.5 bsd/sys/sysctl.h struct sysctl_oid. A node's
    # oid_arg1 is the sysctl_oid_list named by each child's oid_parent.
    entries, above = [], {}
    for segment, _, start, length in segments:
        if segment not in (b"__DATA", b"__DATA_CONST"):
            continue
        for at in range(start, start + length - 79, 8):
            parent, _, number, arg, _, label, handler, fmt, _, version = struct.unpack_from("<10Q", data, at)
            kind = number >> 32
            if version & 0xffffffff != 1 or not parent or not label or not kind & OID2 or kind & 15 > 6:
                continue
            if name := text(label):
                parent &= 0x3fffffff
                if kind & 15 == NODE and not handler and arg:
                    above[arg & 0x3fffffff] = (parent, name)
                entries.append((parent, name, kind, text(fmt) if fmt else None))
    roots = {parent for parent, name, *_ in entries if name in ("kern", "hw", "vm", "net", "debug") and parent not in above}
    if len(roots) != 1:
        raise ValueError("ambiguous sysctl root")
    rows = {}
    for parent, name, kind, fmt in entries:
        seen = set()
        while parent in above:
            if parent in seen:
                raise ValueError("cyclic sysctl parent")
            seen.add(parent)
            parent, prefix = above[parent]
            name = prefix + "." + name
        if parent in roots:
            rows[name] = f"{name}\t{kind:08x}\t{fmt or ''}\n"
    return "".join(rows[key] for key in sorted(rows)).encode("ascii")


def from_firmware(archive: zipfile.ZipFile, check=None) -> bytes:
    # prepare_system_files.verify has already checked the whole IPSW.
    manifest = plistlib.loads(archive.read("BuildManifest.plist"))
    paths = {identity["Manifest"]["KernelCache"]["Info"]["Path"] for identity in manifest["BuildIdentities"]
             if identity.get("Info", {}).get("DeviceClass", "").lower() == DEVICE_CLASS and "KernelCache" in identity.get("Manifest", {})}
    if len(paths) != 1:
        raise ValueError("expected one D84AP KernelCache path")
    return from_kernel(archive.read(paths.pop()), check)


def from_kernel(kernel: bytes, check=None) -> bytes:
    if len(kernel) != KERNEL_SIZE or hashlib.sha384(kernel).hexdigest() != KERNEL_SHA384:
        raise ValueError("unexpected 21D61 kernel cache")
    result = catalogue(im4p_payload(kernel, b"krnl", check))
    if hashlib.sha256(result).hexdigest() != SHA256:
        raise ValueError("unexpected 21D61 sysctl catalogue")
    return result
