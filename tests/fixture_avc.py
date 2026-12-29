"""Small deterministic 6s MP4 clip for the native media and WebKit tests.

ISO BMFF with one avc1 track, or QuickTime with an additional PCM
track when audio=True. Like samples/native/video_decode.c, use H.264
Baseline I_PCM macroblocks (ITU-T H.264 7.3.5) so the only color conversion
is in the decoder. Every frame is an independent seek point. No encoder,
external media, network access or platform-specific codec is needed.
With reordered=True it is one Main profile group, decoded 0 2 1 4 3 ...: the
first green and the first blue frame are decoded before the last one of the
color before them, so a player that shows them as they come flickers there.
"""
import math
import struct


def u32(*values):
    return struct.pack(f">{len(values)}I", *values)


def box(tag, *parts):
    data = b"".join(parts)
    return u32(len(data) + 8) + tag.encode("ascii") + data


def full(tag, *parts, flags=0):
    return box(tag, u32(flags), *parts)


def ue(value):
    n = bin(value + 1)[2:]
    return "0" * (len(n) - 1) + n


def bits(s):
    s += "0" * (-len(s) % 8)
    return int(s, 2).to_bytes(len(s)//8, "big")


def picture(index):
    # Limited-range Rec.601 red, green, blue. All samples exceed 3 so I_PCM
    # payloads contain no emulation-prevention sequences.
    channels = [(81, 90, 240), (145, 54, 34), (41, 240, 110)]
    y, cb, cr = channels[index // 20]
    header = ue(0) + ue(7) + ue(0) + "0000" + ue(index) + "00" + ue(0) + ue(1)
    pixels = bytes([y])*256 + bytes([cb])*64 + bytes([cr])*64
    data = b"\x65" + bits(header + ue(25)) + pixels + (bits(ue(25)) + pixels)*15 + b"\x80"
    assert b"\0\0" not in data
    return u32(len(data)) + data


def shown(k):
    return k if not k or k == 59 else k + 1 if k % 2 else k - 1


def group_picture(k, frame_num):
    # 7.3.3: I slices after the IDR picture, the odd ones kept as references.
    channels = [(81, 90, 240), (145, 54, 34), (41, 240, 110)]
    y, cb, cr = channels[shown(k) // 20]
    header = ue(0) + ue(7) + ue(0) + f"{frame_num % 16:04b}" + ("" if k else ue(0)) + f"{shown(k) * 2:08b}"
    header += ("0" if k % 2 else "") if k else "00"
    pixels = bytes([y])*256 + bytes([cb])*64 + bytes([cr])*64
    data = bytes([(0x61 if k % 2 else 0x01) if k else 0x65]) + bits(header + ue(0) + ue(1) + ue(25))
    data += pixels + (bits(ue(25)) + pixels)*15 + b"\x80"
    assert not any(bytes([0, 0, n]) in data for n in range(4))
    return u32(len(data)) + data


def movie(*, audio=False, reordered=False):
    frames = [group_picture(k, (k + 1) // 2) for k in range(60)] if reordered else [picture(i) for i in range(60)]
    duration = 6000
    sps = b"\x67\x42\xc0\x1e" + bits(ue(0)*2 + ue(2) + ue(1) + "0" + ue(3)*2 + "11001")
    if reordered:
        sps = b"\x67\x4d\x00\x1e" + bits(ue(0)*2 + ue(0) + ue(4) + ue(1) + "0" + ue(3)*2 + "11001")
    pps = b"\x68" + bits("11001110001111001")
    config = box("avcC", b"\1" + sps[1:4] + b"\xff\xe1", struct.pack(">H", len(sps)), sps,
                 b"\1", struct.pack(">H", len(pps)), pps)
    file_type = box("ftyp", b"isom", u32(512), b"isomiso2avc1mp41")
    matrix = u32(65536, 0, 0, 0, 65536, 0, 0, 0, 1 << 30)
    mvhd = full("mvhd", u32(0, 0, 1000, duration, 65536, 1 << 24), bytes(8), matrix, bytes(24), u32(3 if audio else 2))
    tkhd = full("tkhd", u32(0, 0, 1, 0, duration), bytes(16), matrix, u32(64 << 16, 64 << 16), flags=7)
    mdhd = full("mdhd", u32(0, 0, 1000, duration, 0x55c40000))
    handler = full("hdlr", u32(0), b"vide", bytes(12), b"VideoHandler\0")
    reference = box("dinf", full("dref", u32(1), full("url ", flags=1)))
    avc = box("avc1", bytes(6), b"\0\1", bytes(16), struct.pack(">HH", 64, 64),
              u32(72 << 16, 72 << 16, 0), b"\0\1", bytes(32), b"\0\x18\xff\xff", config)

    # QuickTime sound sample description v0, 'sowt' signed little-endian
    # PCM. Six seconds of a 440 Hz sine, separate from the AVC samples.
    sound = b""
    if audio:
        file_type = box("ftyp", b"qt  ", u32(0), b"qt  ")
        sound = b"".join(struct.pack("<h", round(8192*math.sin(math.tau*440*i/48000)))
                         for i in range(48000)) * 6

    def audio_track(offset):
        count = len(sound) // 2
        track = full("tkhd", u32(0, 0, 2, 0, duration), bytes(8), u32(1, 1 << 24), matrix, u32(0, 0), flags=7)
        clock = full("mdhd", u32(0, 0, 48000, count, 0x55c40000))
        handle = full("hdlr", u32(0), b"soun", bytes(12), b"SoundHandler\0")
        pcm = box("sowt", bytes(6), b"\0\1", bytes(8), struct.pack(">HHHHI", 1, 16, 0, 0, 48000 << 16))
        table = box("stbl", full("stsd", u32(1), pcm), full("stts", u32(1, count, 1)),
                    full("stsc", u32(1, 1, count, 1)), full("stsz", u32(2, count)), full("stco", u32(1, offset)))
        info = box("minf", full("smhd", u32(0)), reference, table)
        return box("trak", track, box("mdia", clock, handle, info))

    def metadata(offset):
        order = b""
        if reordered: # composition offsets, the edit list below takes the first one away; one sync sample
            order = full("ctts", u32(len(frames), *(v for k in range(len(frames)) for v in (1, (shown(k) + 1 - k) * 100))))
            order += full("stss", u32(1, 1))
        stbl = box("stbl", full("stsd", u32(1), avc), full("stts", u32(1, len(frames), 100)), order,
                   full("stsc", u32(1, 1, len(frames), 1)), full("stsz", u32(0, len(frames), *map(len, frames))),
                   full("stco", u32(1, offset)))
        minf = box("minf", full("vmhd", bytes(8), flags=1), reference, stbl)
        edit = box("edts", full("elst", u32(1, duration, 100, 65536))) if reordered else b""
        return box("moov", mvhd, box("trak", tkhd, edit, box("mdia", mdhd, handler, minf)),
                   audio_track(offset + sum(map(len, frames))) if audio else b"")

    return file_type + metadata(len(file_type) + len(metadata(0)) + 8) + box("mdat", *frames, sound)
