"""HEVC intra-only grey frames, 32x32 CTUs, one slice, no residual.
ITU-T H.265 sections 7.3, 9.3. For decoder negotiation, not speed tests."""
from fixture_avc import ue, bits, box, u32
from fixture_video60 import movie

# Table of rangeTabLPS, indexed by probability state and qCodIRangeIdx.
LPS = [
    (128,176,208,240),(128,167,197,227),(128,158,187,216),(123,150,178,205),
    (116,142,169,195),(111,135,160,185),(105,128,152,175),(100,122,144,166),
    (95,116,137,158),(90,110,130,150),(85,104,123,142),(81,99,117,135),
    (77,94,111,128),(73,89,105,122),(69,85,100,116),(66,80,95,110),
    (62,76,90,104),(59,72,86,99),(56,69,81,94),(53,65,77,89),
    (51,62,73,85),(48,59,69,80),(46,56,66,76),(43,53,63,72),
    (41,50,59,69),(39,48,56,65),(37,45,54,62),(35,43,51,59),
    (33,41,48,56),(32,39,46,53),(30,37,43,50),(29,35,41,48),
    (27,33,39,45),(26,31,37,43),(24,30,35,41),(23,28,33,39),
    (22,27,32,37),(21,26,30,35),(20,24,29,33),(19,23,27,31),
    (18,22,26,30),(17,21,25,28),(16,20,23,27),(15,19,22,25),
    (14,18,21,24),(14,17,20,23),(13,16,19,22),(12,15,18,21),
    (12,14,17,20),(11,14,16,19),(11,13,15,18),(10,12,15,17),
    (10,12,14,16),(9,11,13,15),(9,11,12,14),(8,10,12,14),
    (8,9,11,13),(7,9,11,12),(7,9,10,12),(7,8,10,11),
    (6,8,9,11),(6,7,9,10),(6,7,8,9)]


def gray(count):
    # At QP 32 only cbf_luma starts with MPS=1. LPS transitions
    # stop when it flips to zero. All other contexts code their MPS.
    states = {}
    for init in (139, 184, 63, 94, 141):
        pre = 2*(5*(init >> 4)-45) + 8*(init & 15)-16
        states[init] = (pre-64 if pre >= 64 else 63-pre, pre >= 64)
    low, size, n = 0, 510, 9
    for i in range(count):
        # split_cu_flag, prev_intra_luma_pred_flag, rem_intra_luma_pred_mode,
        # intra_chroma_pred_mode, cbf_cb, cbf_cr, cbf_luma, end_of_slice_segment.
        for ctx in (139, 184, None, 63, 94, 94, 141, 0):
            if ctx is None:
                low <<= 5
                n += 5
                continue
            if not ctx:
                size -= 2
                if i+1 == count:
                    return bits(f"{low+size:0{n}b}1")
            else:
                state, mps = states[ctx]
                lps = LPS[state][(size >> 6) & 3]
                size -= lps
                if mps:
                    low += size
                    size = lps
                    states[ctx] = ([0,0,1,2,2,4,4,5,6,7,8,9,9,11,11][state], state != 0)
                else:
                    states[ctx] = (min(62, state+1), False)
            if size < 256:
                shift = 9 - size.bit_length()
                size <<= shift
                low <<= shift
                n += shift


def clip(height, deep, fragments=False):
    width = height*16//9
    rows = (height+31)//32
    profile, level = (2 if deep else 1), (123 if height == 1080 else 153)
    ptl = bytes([profile, 0x80 >> profile]) + bytes(3) + b"\xb0" + bytes(5) + bytes([level])

    def nal(kind, rbsp):
        data = bytearray([kind*2, 1])
        for b in rbsp:
            if b < 4 and data[-2:] == b"\0\0":
                data.append(3)
            data.append(b)
        return bytes(data)

    # Single layer, one temporal sublayer, no reorder, no VUI.
    vps = nal(32, b"\x0c\x01\xff\xff" + ptl + bits("01110000001001"))
    depth = 2 if deep else 0
    s = "1" + ue(1) + ue(width) + ue(rows*32)
    s += "1" + "111" + ue((rows*32-height)//2)
    s += ue(depth)*2 + ue(4) + "0111"
    s += "1" + ue(2) + "1" + ue(3) + "11" + "0000" + "1000001"
    sps = nal(33, b"\x01" + ptl + bits(s))
    p = "11000000" + "0111" + "00011" + "000000" + "0" + "101" + "0" + "0" + "1" + "001"
    pps = nal(34, bits(p))
    hvcc = b"\1" + ptl + b"\xf0\0\xfc\xfd" + bytes([248+depth]*2) + b"\0\0\x0f\3"
    for kind, unit in enumerate([vps, sps, pps], 32):
        hvcc += bytes([0x80 | kind, 0, 1]) + len(unit).to_bytes(2, "big") + unit
    # I slice, QP delta +6, byte_alignment().
    idr = nal(20, bits("101" + ue(2) + ue(11) + "1") + gray(width//32*rows))
    frames = [u32(len(idr)) + idr]*60
    return movie(width, height, seconds=1, custom=("hvc1", box("hvcC", hvcc), frames), fragments=fragments)
