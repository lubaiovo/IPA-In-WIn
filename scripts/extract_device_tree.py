"""Extract the 21D61 D84AP (iPhone16,2) device tree from Apple's firmware.

Usage:
  python scripts/extract_device_tree.py IPSW_OR_IM4P [--output PATH]

The input is the Apple restore IPSW (a ZIP: the tree is the member that
BuildManifest.plist names under the d84ap identity's DeviceTree entry,
Firmware/all_flash/DeviceTree.d84ap.im4p for 21D61), that member on its own,
or an IMG4 that wraps it (the device's usr/standalone/firmware/devicetree.img4).
The IM4P payload is LZFSE compressed; it is decompressed here and written only
if its SHA-256 is the one the runner pins (native/src/device_tree.cpp).
Placed beside ipa-runner.exe as DeviceTree.d84ap, the runner loads it.

The LZFSE decoder is a Python rewrite of Apple's reference implementation
(lzfse 1.0: src/lzfse_decode_base.c, lzfse_fse.h, lzfse_internal.h), whose
constant tables it takes. That code is Copyright (c) 2015-2016, Apple Inc.,
under the BSD-3-Clause license (LICENSES/lzfse-BSD-3-Clause.txt in the
release). Blocks bvx2, bvx- and bvx$; others (bvx1, bvxn) stop with an error.
"""
from __future__ import annotations

import argparse
import hashlib
import plistlib
import struct
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
EXPECTED_SHA256 = "5db21ffa9d49a70abf09706f12e1dd64cf8eff17df7371431b5a21de28689245"
DEVICE_CLASS = "d84ap"

# lzfse_internal.h
L_SYMBOLS, M_SYMBOLS, D_SYMBOLS, LITERAL_SYMBOLS = 20, 20, 64, 256
L_STATES, M_STATES, D_STATES, LITERAL_STATES = 64, 64, 256, 1024
L_EXTRA_BITS = [0] * 16 + [2, 3, 5, 8]
L_BASE_VALUE = list(range(16)) + [16, 20, 28, 60]
M_EXTRA_BITS = [0] * 16 + [3, 5, 8, 11]
M_BASE_VALUE = list(range(16)) + [16, 24, 56, 312]
D_EXTRA_BITS = [0, 0, 0, 0] + [n for n in range(1, 16) for _ in range(4)]
D_BASE_VALUE = [
    0, 1, 2, 3, 4, 6, 8, 10, 12, 16, 20, 24, 28, 36, 44, 52, 60, 76, 92, 108, 124, 156, 188, 220, 252, 316,
    380, 444, 508, 636, 764, 892, 1020, 1276, 1532, 1788, 2044, 2556, 3068, 3580, 4092, 5116, 6140, 7164,
    8188, 10236, 12284, 14332, 16380, 20476, 24572, 28668, 32764, 40956, 49148, 57340, 65532, 81916, 98300,
    114684, 131068, 163836, 196604, 229372]
FREQ_NBITS = [2, 3, 2, 5, 2, 3, 2, 8, 2, 3, 2, 5, 2, 3, 2, 14] * 2
FREQ_VALUE = [0, 2, 1, 4, 0, 3, 1, -1, 0, 2, 1, 5, 0, 3, 1, -1, 0, 2, 1, 6, 0, 3, 1, -1, 0, 2, 1, 7, 0, 3, 1, -1]


class LzfseError(ValueError):
    pass


class BackwardBits:
    """fse_in_stream64: bits read from the end of a buffer towards its start."""

    def __init__(self, data: bytes, start: int, end: int, n: int):
        self.data, self.start = data, start
        if n:
            if end < start + 8: raise LzfseError("bit stream too short")
            end -= 8
            self.accum = int.from_bytes(data[end:end + 8], "little")
            self.nbits = n + 64
        else:
            if end < start + 7: raise LzfseError("bit stream too short")
            end -= 7
            self.accum = int.from_bytes(data[end:end + 7], "little")
            self.nbits = 56
        if not 56 <= self.nbits < 64 or self.accum >> self.nbits:
            raise LzfseError("invalid bit stream start")
        self.at = end
        # Refills may load bytes before the payload (lzfse_decode_base.c
        # bounds them by the start of the whole input); those bits are never
        # pulled by a valid stream.
        self.start = 0

    def flush(self) -> None:
        nbits = (63 - self.nbits) & ~7
        at = self.at - (nbits >> 3)
        if at < self.start: raise LzfseError("bit stream overrun")
        self.at = at
        incoming = int.from_bytes(self.data[at:at + 8].ljust(8, b"\0"), "little") & ((1 << nbits) - 1)
        self.accum = ((self.accum << nbits) | incoming) & ((1 << 64) - 1)
        self.nbits += nbits

    def pull(self, n: int) -> int:
        if n > self.nbits: raise LzfseError("bit stream underflow")
        self.nbits -= n
        result = self.accum >> self.nbits
        self.accum &= (1 << self.nbits) - 1
        return result


def symbol_table(nstates: int, freq: list[int]) -> list[tuple[int, int, int]]:
    """fse_init_decoder_table: per state (k, delta, symbol)."""
    table, total = [], 0
    for symbol, f in enumerate(freq):
        if not f: continue
        total += f
        if total > nstates: raise LzfseError("frequency table exceeds the state count")
        k = nstates.bit_length() - f.bit_length()
        j0 = ((2 * nstates) >> k) - f
        for j in range(f):
            if j < j0: table.append((k, ((f + j) << k) - nstates, symbol))
            else: table.append((k - 1, (j - j0) << (k - 1), symbol))
    return table


def value_table(nstates: int, freq: list[int], vbits: list[int], vbase: list[int]) -> list[tuple[int, int, int, int]]:
    """fse_init_value_decoder_table: per state (total_bits, value_bits, delta, vbase)."""
    table = []
    for symbol, f in enumerate(freq):
        if not f: continue
        k = nstates.bit_length() - f.bit_length()
        j0 = ((2 * nstates) >> k) - f
        for j in range(f):
            if j < j0: table.append((k + vbits[symbol], vbits[symbol], ((f + j) << k) - nstates, vbase[symbol]))
            else: table.append((k - 1 + vbits[symbol], vbits[symbol], (j - j0) << (k - 1), vbase[symbol]))
    return table


def decode_v2_block(data: bytes, at: int, out: bytearray) -> int:
    n_raw, f0, f1, f2 = struct.unpack_from("<I3Q", data, at + 4)
    field = lambda v, offset, nbits: (v >> offset) & ((1 << nbits) - 1)
    n_literals, n_literal_payload = field(f0, 0, 20), field(f0, 20, 20)
    n_matches, literal_bits = field(f0, 40, 20), field(f0, 60, 3) - 7
    literal_states = [field(f1, 10 * i, 10) for i in range(4)]
    n_lmd_payload, lmd_bits = field(f1, 40, 20), field(f1, 60, 3) - 7
    header_size = field(f2, 0, 32)
    l_state, m_state, d_state = field(f2, 32, 10), field(f2, 42, 10), field(f2, 52, 10)
    if n_literals % 4 or header_size < 32 or at + header_size + n_literal_payload + n_lmd_payload > len(data):
        raise LzfseError("invalid bvx2 header")

    # lzfse_decode_v1: the frequency tables, variable-length coded.
    freq, src, end = [], at + 32, at + header_size
    accum = accum_nbits = 0
    if src != end:
        for _ in range(L_SYMBOLS + M_SYMBOLS + D_SYMBOLS + LITERAL_SYMBOLS):
            while src < end and accum_nbits + 8 <= 32:
                accum |= data[src] << accum_nbits
                accum_nbits += 8
                src += 1
            nbits = FREQ_NBITS[accum & 31]
            if nbits == 8: value = 8 + ((accum >> 4) & 0xf)
            elif nbits == 14: value = 24 + ((accum >> 4) & 0x3ff)
            else: value = FREQ_VALUE[accum & 31]
            if nbits > accum_nbits: raise LzfseError("frequency table truncated")
            freq.append(value)
            accum >>= nbits
            accum_nbits -= nbits
        if accum_nbits >= 8 or src != end: raise LzfseError("frequency table does not end with the header")
    else:
        freq = [0] * (L_SYMBOLS + M_SYMBOLS + D_SYMBOLS + LITERAL_SYMBOLS)
    l_freq, m_freq = freq[:20], freq[20:40]
    d_freq, literal_freq = freq[40:104], freq[104:]

    # Literals: four interleaved FSE states, read backwards.
    literal_table = symbol_table(LITERAL_STATES, literal_freq)
    payload = at + header_size
    bits = BackwardBits(data, payload, payload + n_literal_payload, literal_bits)
    literals = bytearray()
    for _ in range(0, n_literals, 4):
        bits.flush()
        for i in range(4):
            state = literal_states[i]
            if state >= len(literal_table): raise LzfseError("literal state out of range")
            k, delta, symbol = literal_table[state]
            literal_states[i] = delta + bits.pull(k)
            literals.append(symbol)

    # L, M, D: copy L literals, then M bytes from D back (D 0 repeats the last).
    l_table = value_table(L_STATES, l_freq, L_EXTRA_BITS, L_BASE_VALUE)
    m_table = value_table(M_STATES, m_freq, M_EXTRA_BITS, M_BASE_VALUE)
    d_table = value_table(D_STATES, d_freq, D_EXTRA_BITS, D_BASE_VALUE)
    lmd = payload + n_literal_payload
    bits = BackwardBits(data, lmd, lmd + n_lmd_payload, lmd_bits)
    start, literal_at, distance = len(out), 0, -1

    def value(table, state):
        if state >= len(table): raise LzfseError("match state out of range")
        total, vbits, delta, base = table[state]
        raw = bits.pull(total)
        return delta + (raw >> vbits), base + (raw & ((1 << vbits) - 1))

    for _ in range(n_matches):
        bits.flush()
        l_state, length = value(l_table, l_state)
        m_state, match = value(m_table, m_state)
        d_state, new_distance = value(d_table, d_state)
        distance = new_distance or distance
        if literal_at + length > len(literals): raise LzfseError("literal run past the literals")
        out += literals[literal_at:literal_at + length]
        literal_at += length
        if match:
            if not 0 < distance <= len(out): raise LzfseError("match distance out of range")
            for _ in range(match):
                out.append(out[-distance])
    if len(out) - start != n_raw: raise LzfseError(f"block decoded to {len(out) - start} bytes, header says {n_raw}")
    return payload + n_literal_payload + n_lmd_payload


def lzfse_decode(data: bytes, check=None) -> bytes:
    out, at = bytearray(), 0
    while True:
        if check:
            check()
        if at + 4 > len(data): raise LzfseError("stream ends without bvx$")
        magic = data[at:at + 4]
        if magic == b"bvx$":
            return bytes(out)
        if magic == b"bvx2":
            at = decode_v2_block(data, at, out)
        elif magic == b"bvx-":
            n_raw = struct.unpack_from("<I", data, at + 4)[0]
            if at + 8 + n_raw > len(data): raise LzfseError("truncated bvx- block")
            out += data[at + 8:at + 8 + n_raw]
            at += 8 + n_raw
        else:
            raise LzfseError(f"LZFSE block {magic!r} is not implemented")


def der(data: bytes, at: int) -> tuple[int, int, int]:
    """One DER element: (tag, content offset, content length)."""
    if at + 2 > len(data): raise ValueError("truncated DER")
    tag, n = data[at], data[at + 1]
    at += 2
    if n & 0x80:
        count = n & 0x7f
        if not 1 <= count <= 4: raise ValueError("unsupported DER length")
        n = int.from_bytes(data[at:at + count], "big")
        at += count
    if at + n > len(data): raise ValueError("truncated DER")
    return tag, at, n


def der_items(data: bytes, at: int, length: int) -> list[tuple[int, int, int]]:
    items, end = [], at + length
    while at < end:
        item = der(data, at)
        items.append(item)
        at = item[1] + item[2]
    return items


def im4p_payload(data: bytes, expected: bytes = b"dtre", check=None) -> bytes:
    tag, at, n = der(data, 0)
    items = der_items(data, at, n)
    if tag == 0x30 and items and data[items[0][1]:items[0][1] + items[0][2]] == b"IMG4":
        if len(items) < 2: raise ValueError("IMG4 without an IM4P")
        _, at, n = items[1]
        items = der_items(data, at, n)
    if len(items) < 4 or data[items[0][1]:items[0][1] + items[0][2]] != b"IM4P":
        raise ValueError("not an IM4P")
    kind = data[items[1][1]:items[1][1] + items[1][2]]
    if kind != expected: raise ValueError(f"IM4P type {kind!r}, expected {expected!r}")
    _, at, n = items[3]
    payload = data[at:at + n]
    return lzfse_decode(payload, check) if payload[:3] == b"bvx" else payload


def tree_member(archive: zipfile.ZipFile) -> str:
    manifest = plistlib.loads(archive.read("BuildManifest.plist"))
    if manifest.get("ProductBuildVersion") != "21D61" or "iPhone16,2" not in manifest.get("SupportedProductTypes", []):
        raise ValueError("expected the iPhone16,2 / iOS 17.3.1 / 21D61 IPSW")
    paths = {identity["Manifest"]["DeviceTree"]["Info"]["Path"] for identity in manifest["BuildIdentities"]
             if identity.get("Info", {}).get("DeviceClass", "").lower() == DEVICE_CLASS
             and "DeviceTree" in identity.get("Manifest", {})}
    if len(paths) != 1: raise ValueError(f"expected one {DEVICE_CLASS} DeviceTree path, found {sorted(paths)}")
    return paths.pop()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("input", type=Path, help="the 21D61 IPSW, its DeviceTree.d84ap.im4p, or devicetree.img4")
    parser.add_argument("--output", type=Path, default=ROOT / ".build/firmware/21D61/DeviceTree.d84ap")
    args = parser.parse_args()
    if zipfile.is_zipfile(args.input):
        with zipfile.ZipFile(args.input) as archive:
            member = tree_member(archive)
            print("Reading", member, flush=True)
            raw = archive.read(member)
    else:
        raw = args.input.read_bytes()
    tree = im4p_payload(raw)
    digest = hashlib.sha256(tree).hexdigest()
    if digest != EXPECTED_SHA256:
        sys.exit(f"the device tree's SHA-256 is {digest}, not the 21D61 D84AP tree the runner expects")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    pending = args.output.with_name(args.output.name + ".partial")
    try:
        pending.write_bytes(tree)
        pending.replace(args.output)
    finally:
        pending.unlink(missing_ok=True)
    print(f"Wrote {args.output} ({len(tree)} bytes, SHA-256 verified)")


if __name__ == "__main__":
    main()
