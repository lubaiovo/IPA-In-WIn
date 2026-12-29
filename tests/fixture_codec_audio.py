"""Synthetic short audio streams for the 21D61 decoder probe. No input files."""
import struct
from fixture_avc import bits, box, full, u32


def crc(data, width, polynomial):
    x = 0
    for b in data:
        x ^= b << (width - 8)
        for _ in range(8):
            x = (x << 1) ^ (polynomial if (x >> (width-1)) & 1 else 0)
    return (x & ((1 << width) - 1)).to_bytes(width//8, "big")


def flac():
    # FLAC STREAMINFO, fixed 1024-sample blocks, 48 kHz 16-bit mono.
    # Constant subframes alternate signs to check the decoded sample count.
    info = struct.pack(">HH", 1024, 1024) + bytes(6) + ((48000 << 44) | (15 << 36) | 49152).to_bytes(8, "big") + bytes(16)
    data = b"fLaC\x80\0\0\x22" + info
    for i in range(48):
        header = b"\xff\xf8\xaa\x08" + bytes([i])
        frame = header + crc(header, 8, 7) + b"\0" + struct.pack(">h", 2048 if i%2 else -2048)
        data += frame + crc(frame, 16, 0x8005)
    return data


def sound(tag, config, packet, block, count, channels, fragments=False):
    ftyp = box("ftyp", b"iso6" if fragments else b"isom", u32(512), b"isomiso2mp41")
    matrix = u32(65536, 0, 0, 0, 65536, 0, 0, 0, 1 << 30)
    duration = 0 if fragments else block * count
    mvhd = full("mvhd", u32(0, 0, 48000, duration, 65536, 1 << 24), bytes(8), matrix, bytes(24), u32(2))
    tkhd = full("tkhd", u32(0, 0, 1, 0, duration), bytes(8), u32(1, 1 << 24), matrix, u32(0, 0), flags=7)
    mdhd = full("mdhd", u32(0, 0, 48000, duration, 0x55c40000))
    hdlr = full("hdlr", u32(0), b"soun", bytes(12), b"SoundHandler\0")
    ref = box("dinf", full("dref", u32(1), full("url ", flags=1)))
    desc = box(tag, bytes(6), b"\0\1", bytes(8), struct.pack(">HHHHI", channels, 16, 0, 0, 48000 << 16), config)
    if fragments:
        table = box("stbl", full("stsd", u32(1), desc), full("stts", u32(0)), full("stsc", u32(0)),
                    full("stsz", u32(0, 0)), full("stco", u32(0)))
        info = box("minf", full("smhd", u32(0)), ref, table)
        ext = box("mvex", full("trex", u32(1, 1, block, len(packet), 0x02000000)))
        init = ftyp + box("moov", mvhd, box("trak", tkhd, box("mdia", mdhd, hdlr, info)), ext)

        def fragment(i, offset):
            # Exercise both trex defaults and explicit per-sample fields.
            trun = (full("trun", u32(count, offset), flags=1) if fragments == 1 else
                    full("trun", u32(count, offset), u32(block, len(packet))*count, flags=0x301))
            return box("moof", full("mfhd", u32(i+1)), box("traf", full("tfhd", u32(1), flags=0x020000),
                       full("tfdt", u32(i*block*count)), trun))
        offset = len(fragment(0, 0)) + 8
        return [init] + [fragment(i, offset) + box("mdat", packet*count) for i in range(int(fragments))]

    def metadata(offset):
        table = box("stbl", full("stsd", u32(1), desc), full("stts", u32(1, count, block)),
                    full("stsc", u32(1, 1, count, 1)), full("stsz", u32(len(packet), count)), full("stco", u32(1, offset)))
        info = box("minf", full("smhd", u32(0)), ref, table)
        return box("moov", mvhd, box("trak", tkhd, box("mdia", mdhd, hdlr, info)))
    return ftyp + metadata(len(ftyp)+len(metadata(0))+8) + box("mdat", packet*count)


def dolby(enhanced, fragments=False):
    # ATSC A/52, syncframe at 48 kHz, 192 kbit/s. Mono, six audio
    # blocks, no coupling, zero SNR offset, no dither or mantissas.
    sync = b"\x0b\x77"
    exponent = "000000" + "1111" + "0111110"*6 + "00"  # D45, 73 bins
    if enhanced:
        header = "00000" + f"{383:011b}" + "00110010" + "10000" + "11111" + "00000"
        # AC-3 style exponent strategy and SNR offsets for the whole frame.
        frame = "1" + "00" + "00000000" + "11" + "00"*5 + "0" + "0"*10 + "0"
        body = bits(header + frame + "0" + exponent + "0"*5)
        data = body.ljust(764, b"\0")
        config = box("dec3", bits(f"{192:013b}000" + "00" + "10000" + "000000" + "0010" + "0000000"))
        return sound("ec-3", config, sync + data + crc(data, 16, 0x8005), 1536, 32, 1, fragments)
    header = "00010100" + "01000000" + "001" + "11111" + "00001000"
    block = "00010" + "11" + exponent + "1" + "1010011110" + "1" + "0000000000100" + "00"
    body = bits(header + block + "0000000000"*5).ljust(764, b"\0")
    # CRC1 precedes the data. Undo one polynomial step for each bit of
    # the first protected region, including the CRC field itself.
    first = body[:476]
    value = int.from_bytes(crc(first, 16, 0x8005), "big")
    for _ in range((len(first)+2)*8):
        value = ((value ^ 0x18005) if value & 1 else value) >> 1
    prefix = value.to_bytes(2, "big") + first
    assert crc(prefix, 16, 0x8005) == bytes(2)
    packet = sync + prefix + body[476:] + crc(body[476:], 16, 0x8005)
    config = box("dac3", bits("00" + "01000000" + "0010" + "01010" + "00000"))
    return sound("ac-3", config, packet, 1536, 32, 1, fragments)


def streams(fragments=False):
    yield "silent-ac3.mp4", dolby(False, fragments)
    yield "silent-eac3.mp4", dolby(True, fragments)
    # MPEG-1 Layer III, 128 kbit/s, 48 kHz. Empty main data.
    yield "silent.mp3", (b"\xff\xfb\x94\x00" + bytes(380))*42
    yield "pulse.flac", flac()
    # AAC-LC silent single_channel_element, max_sfb=0, no tools.
    def desc(tag, data):
        return bytes([tag, len(data)]) + data
    decoder = desc(4, b"\x40\x15\0\x06\0" + u32(64000, 64000) + desc(5, b"\x11\x88"))
    esds = full("esds", desc(3, b"\0\1\0" + decoder + desc(6, b"\x02")))
    aac = bits("0000000" + "01100100" + "00000000000" + "000111")
    yield "silent.m4a", sound("mp4a", esds, aac, 1024, 48, 1, fragments)
    # ALAC uncompressed mono element: 3-bit ID, instance, 12 reserved,
    # full block, no shifted bytes, escape flag, raw signed PCM, ID_END.
    cookie = full("alac", u32(1024), bytes([0, 16, 40, 10, 14, 1, 0, 255]), u32(4096, 768000, 48000))
    frame = bits("0"*22 + "1" + ("0000100000000000"*32 + "1111100000000000"*32)*16 + "111")
    yield "pulse.m4a", sound("alac", cookie, frame, 1024, 48, 1, fragments)
    # Opus in ISO BMFF, mapping family 0. A 20 ms CELT silence packet.
    dops = box("dOps", struct.pack(">BBHIhB", 0, 1, 0, 48000, 0, 0))
    yield "silent-opus.mp4", sound("Opus", dops, b"\xf8\xff\xfe", 960, 50, 1, fragments)
