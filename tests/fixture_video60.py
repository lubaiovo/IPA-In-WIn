"""Small 60 Hz AVC clips without an encoder. See fixture_avc for the box helpers."""
import struct
from fixture_avc import bits, box, full, u32, ue


def stream(width, height, profile=100, seconds=20):
    # H.264 7.3.2.1.1, 7.3.3, 7.3.5. Progressive CAVLC, POC type 2,
    # IDR every second. The middle macroblock changes luma every frame.
    cols, rows = width // 16, (height + 15) // 16
    assert width % 16 == 0 and height % 2 == 0 and profile in (66, 77, 100, 110)
    crop = rows * 16 - height
    extra = ue(1) + ue(2 if profile == 110 else 0)*2 + "00" if profile >= 100 else ""
    tail = "1" + ue(0)*3 + ue(crop // 2) if crop else "0"
    # VUI timing_info: 60 Hz, no reordering, one reference picture.
    vui = "100001" + f"{1:032b}{120:032b}" + "100011" + ue(0)*2 + ue(10)*2 + ue(0) + ue(1)
    def escape(data):
        out = bytearray()
        for b in data:
            if b < 4 and out[-2:] == b"\0\0":
                out.append(3)
            out.append(b)
        return bytes(out)
    sps = bytes([103, profile, 192 if profile == 66 else 0, 42 if height <= 1080 else 52])
    sps += escape(bits("1" + extra + "1" + ue(2) + ue(1) + "0" + ue(cols-1) + ue(rows-1) + "11" + tail + vui + "1"))
    pps = b"\x68" + bits("11001110001111001")
    config = b"\1" + sps[1:4] + b"\xff\xe1" + struct.pack(">H", len(sps)) + sps + b"\1" + struct.pack(">H", len(pps)) + pps
    if profile == 110:
        config += b"\xfd\xfa\xfa\0"
    at = (height // 32) * cols + cols // 2
    after = rows * cols - at - 1
    frames = []
    for k in range(60 * seconds):
        n = k % 60
        pcm = bytes([16 + k % 220])*256 + b"\x80"*128
        if profile == 110:
            pcm = bits("".join(f"{v*4:010b}" for v in pcm))
        if n == 0:
            # Intra16x16 DC with zero coefficients.
            header = "1" + ue(7) + "10000" + ue(k // 60) + "001" + ue(1)
            dc = ue(3) + "111"
            # After PCM, nC = (16 + 0 + 1) / 2 for the right and bottom
            # neighbours, so coeff_token(0,0) uses the six-bit code there.
            next_dc = ue(3) + "11" + "000011"
            body = bits(header + dc*at + ue(25)) + pcm
            body += bits(next_dc + dc*(cols-2) + next_dc + dc*(after-cols) + "1")
            data = b"\x65" + escape(body)
        else:
            # P_Skip on both sides of a P-slice I_PCM macroblock.
            header = "1" + ue(5) + "1" + f"{n%16:04b}" + "0001" + ue(1)
            data = b"\x41" + escape(bits(header + ue(at) + ue(30)) + pcm + bits(ue(after) + "1"))
        frames.append(u32(len(data)) + data)
    return config, frames


def av1_config(height, deep):
    # AV1 section 5.5, ISOBMFF section 2.3. Single operating point,
    # no decoder model, profile 0, 4:2:0. Only for probing session
    # creation; this sample contains no tile data or decodable picture.
    width = height*16//9
    level = 9 if height == 1080 else 13
    seq = "00000" + "00" + "00000" + "0"*12 + f"{level:05b}0"
    seq += "10111011" + f"{width-1:012b}{height-1:012b}" + "0"
    seq += "000" + "00000" + "00" + "000"
    seq += str(int(deep)) + "00" + "000" + "00" + "1"
    payload = bits(seq)
    obu = bytes([0x0a, len(payload)]) + payload
    config = box("av1C", bytes([0x81, level, 0x4c if deep else 0x0c, 0]) + obu)
    return movie(width, height, seconds=1, custom=("av01", config, [obu]*60))


def vp9(height, webm=False, fragments=False):
    # VP9 profile 0, one tile, lossless. A zero boolean stream chooses
    # PARTITION_NONE where available, DC_PRED and immediate EOB.
    width = height*16//9
    level = 42 if height == 1080 else 52
    header = "10000011" + f"{0x498342:024b}" + "0100"
    header += f"{width-1:016b}{height-1:016b}" + "000"
    header += "0"*10 + "0"*11 + "000" + f"{16:016b}"
    key = bits(header) + bytes(16 + width*height//16)
    # Repeat the displayed reference, slot zero.
    frames = [key] + [b"\x88"]*59
    if webm:
        # Matroska element IDs, one cluster, 1 ms timecode scale.
        def uint(n):
            return n.to_bytes(max(1, (n.bit_length()+7)//8), "big")

        def element(tag, data):
            size = len(data)
            n = max(1, ((size+1).bit_length()+6)//7)
            return uint(tag) + ((1 << (n*7)) | size).to_bytes(n, "big") + data

        header = element(0x1a45dfa3, element(0x4282, b"webm") + element(0x4287, b"\x04") +
                         element(0x4285, b"\x02"))
        info = element(0x1549a966, element(0x2ad7b1, uint(1000000)) + element(0x4d80, b"test") +
                       element(0x5741, b"test") + element(0x4489, struct.pack(">d", 1000)))
        video = element(0xe0, element(0xb0, uint(width)) + element(0xba, uint(height)))
        track = element(0xae, element(0xd7, b"\1") + element(0x73c5, b"\1") + element(0x83, b"\1") +
                        element(0x86, b"V_VP9") + element(0x23e383, uint(16666667)) + video)
        init = header + uint(0x18538067) + b"\xff" + info + element(0x1654ae6b, track)
        blocks = [element(0xa3, struct.pack(">BhB", 0x81, round(i*1000/60), 0 if i else 128) + frame)
                  for i, frame in enumerate(frames)]
        return init + element(0x1f43b675, element(0xe7, b"\0") + b"".join(blocks))
    config = full("vpcC", bytes([0, level, 0x82, 1, 1, 1, 0, 0]), flags=1 << 24)
    return movie(width, height, seconds=1, fragments=fragments, custom=("vp09", config, frames))


def simple_profile():
    # ISO/IEC 14496-2 Simple Profile. A grey 64x64 picture made of
    # intra macroblocks with zero DC differences and no AC coefficients.
    def align(s):
        return bits(s + "0" + "1"*((-len(s)-1)%8))
    def desc(tag, data):
        return bytes([tag, len(data)]) + data
    def start(code):
        return bytes([0, 0, 1, code])
    vol = "0" + "00000001" + "0" + "0001" + "0" + "00" + "1"
    vol += f"{60:016b}" + "10" + f"1{64:013b}1{64:013b}1" + "010001100"
    extra = start(0xb0) + b"\x01" + start(0xb5) + b"\x09" + start(0) + start(0x20) + align(vol)
    decoder = desc(4, b"\x20\x11\0\x40\0" + u32(64000, 24000) + desc(5, extra))
    config = full("esds", desc(3, b"\0\1\0" + decoder + desc(6, b"\x02")))
    mb = "100011" + "011"*4 + "11"*2
    frames = [start(0xb6) + align(f"0001{i:06b}1100000100" + mb*16) for i in range(60)]
    return movie(64, 64, seconds=1, custom=("mp4v", config, frames))


def movie(width, height, profile=100, seconds=20, fragments=False, custom=None):
    if custom:
        tag, extension, frames = custom
    else:
        tag = "avc1"
        config, frames = stream(width, height, profile, seconds)
        extension = box("avcC", config)
    head = box("ftyp", b"iso6", u32(512), b"isomiso6avc1mp41")
    matrix = u32(65536, 0, 0, 0, 65536, 0, 0, 0, 1 << 30)
    n = 0 if fragments else len(frames)
    mvhd = full("mvhd", u32(0, 0, 60, n, 65536, 1 << 24), bytes(8), matrix, bytes(24), u32(2))
    tkhd = full("tkhd", u32(0, 0, 1, 0, n), bytes(16), matrix, u32(width << 16, height << 16), flags=7)
    mdhd = full("mdhd", u32(0, 0, 60, n, 0x55c40000))
    handler = full("hdlr", u32(0), b"vide", bytes(12), b"VideoHandler\0")
    ref = box("dinf", full("dref", u32(1), full("url ", flags=1)))
    avc = box(tag, bytes(6), b"\0\1", bytes(16), struct.pack(">HH", width, height),
              u32(72 << 16, 72 << 16, 0), b"\0\1", bytes(32), b"\0\x18\xff\xff", extension)

    def metadata(offset):
        tables = (full("stts", u32(0)), full("stsc", u32(0)), full("stsz", u32(0, 0)), full("stco", u32(0))) if fragments else (
            full("stts", u32(1, n, 1)), full("stss", u32(seconds, *range(1, n+1, 60))),
            full("stsc", u32(1, 1, n, 1)), full("stsz", u32(0, n, *map(len, frames))), full("stco", u32(1, offset)))
        stbl = box("stbl", full("stsd", u32(1), avc), *tables)
        minf = box("minf", full("vmhd", bytes(8), flags=1), ref, stbl)
        ext = box("mvex", full("trex", u32(1, 1, 1, 0, 0x01010000))) if fragments else b""
        return box("moov", mvhd, box("trak", tkhd, box("mdia", mdhd, handler, minf)), ext)

    if not fragments:
        return head + metadata(len(head) + len(metadata(0)) + 8) + box("mdat", *frames)
    parts = [head + metadata(0)]
    for i in range(seconds):
        samples = frames[i*60:i*60+60]
        def fragment(offset):
            return box("moof", full("mfhd", u32(i+1)), box("traf", full("tfhd", u32(1), flags=0x020000),
                       full("tfdt", u32(i*60)), full("trun", u32(60, offset, 0x02000000, *map(len, samples)), flags=0x205)))
        parts.append(fragment(len(fragment(0))+8) + box("mdat", *samples))
    return parts
