"""Read back a paused Metal window as layer order, clips and masks change."""
import hashlib
import json
from pathlib import Path
import re
import struct


def inspect_delayed_tile(directory: Path, trace: str):
    """Every pixel, including the unclipped child and the software sRGB frame."""
    report = directory / "run.json"
    if not report.is_file():
        return False, {"error": "missing delayed tile report"}
    client = json.loads(report.read_bytes())["client"]
    if client.get("presented_frames") != 9 or client.get("fault") or client.get("exit_code") != 0:
        return False, {"frames": client.get("presented_frames"), "fault": client.get("fault")}
    colors = dict(Y="00ffffff", K="000000ff", B="ff0000ff", G="00ff00ff", R="0000ffff")
    hashes = []
    for i in range(1, 10):
        frame = directory / ("frame.bmp" if i == 1 else f"frame-{i}.bmp")
        if not frame.is_file():
            return False, {"missing": i}
        data = frame.read_bytes()
        if (len(data) != 54 + 4*1170*2532 or data[:2] != b"BM" or
                struct.unpack_from("<ii", data, 18) != (1170, -2532)):
            return False, {"invalid_frame": i, "size": len(data)}
        expected = bytearray.fromhex(colors["Y"]) * (1170*2532)

        def rect(x, y, w, h, color):
            line = bytes.fromhex(colors[color]) * (3*w)
            for row in range(3*y, 3*(y+h)):
                offset = (row*1170 + 3*x)*4
                expected[offset:offset+len(line)] = line

        rect(60, 150, 120, 120, "R")
        rect(230, 150, 100, 100, "K" if i == 1 else "G")
        if 5 <= i <= 8:
            rect(30, 300, 80, 80, "G" if i == 7 else "R")
        if i < 9:
            rect(90, 320, 20 if i == 3 else 40, 40, "B" if i <= 5 else "K")
        pixels = memoryview(data)[54:]
        if pixels != expected:
            pos = next(k for k, (a, b) in enumerate(zip(pixels, expected)) if a != b) // 4
            return False, {"mismatch": i, "x": pos % 1170, "y": pos // 1170,
                           "got": pixels[4*pos:4*pos+4].hex(), "want": expected[4*pos:4*pos+4].hex()}
        hashes.append(hashlib.sha256(pixels).hexdigest())
    # The first presentation is staged until the base is attached. Frame
    # seven must fall back; the empty queue in 2..4 must not force a readback.
    planes = [(int(i), int(n)) for i, n in re.findall(r"\[overlay\] pid=\d+ frame=(\d+) slots=\d+ textures=(\d+)", trace)]
    return (planes == [(2, 0), (3, 0), (4, 0), (5, 1), (6, 1), (8, 1), (9, 0)],
            {"hashes": hashes, "planes": planes})


def inspect_bitmap_refresh(directory: Path, trace: str):
    """Same bytes in a new image and one changed pixel at three offsets."""
    report = directory / "run.json"
    if not report.is_file():
        return False, {"error": "missing bitmap refresh report"}
    client = json.loads(report.read_bytes())["client"]
    if client.get("presented_frames") != 13 or client.get("fault") or client.get("exit_code") != 0:
        return False, {"frames": client.get("presented_frames"), "fault": client.get("fault")}
    hashes = []
    for i in range(1, 14):
        frame = directory / ("frame.bmp" if i == 1 else f"frame-{i}.bmp")
        if not frame.is_file():
            return False, {"missing": i}
        data = frame.read_bytes()
        if (len(data) != 54 + 4*1170*2532 or data[:2] != b"BM" or
                struct.unpack_from("<ii", data, 18) != (1170, -2532)):
            return False, {"invalid_frame": i}
        pixels = memoryview(data)[54:]
        hashes.append(hashlib.sha256(pixels).hexdigest())
        if i == 1:
            ref = bytearray(pixels)
        if i in (2, 4, 6):
            at = 4*(3*96*1170+3*84)
            if pixels[at:at+4].hex() != "000000ff" or hashes[-1] != hashes[1]:
                return False, {"chip": i}
            continue
        k = {9: 870*2232-1, 10: 870*2232-1, 11: 16384, 12: 0}.get(i, 0)
        at = 4*((150+k//870)*1170+150+k%870)
        if ref[at:at+4].hex() != "ffffffff":
            return False, {"invalid_background": i}
        if 9 <= i <= 12:
            ref[at:at+4] = bytes.fromhex("ff0000ff")
        if pixels != ref:
            return False, {"different_image": i}
        ref[at:at+4] = bytes.fromhex("ffffffff")
    large, chip = 870*2232*4, 48*48*4
    sizes = [(int(i), int(n), int(s)) for i, n, s in re.findall(
        r"\[overlay\] pid=\d+ frame=(\d+) [^\r\n]*?upload_bytes=(\d+) [^\r\n]*?unchanged_bytes=(\d+)", trace)]
    expected = [(i, chip, large) for i in range(2, 8)] + [(8, 0, large), (9, large, 0), (10, 0, large)]
    expected += [(i, large, 0) for i in range(11, 14)]
    return sizes == expected, {"hashes": hashes, "bytes": sizes}


def inspect_paint(directory: Path, trace: str):
    """Five backgrounds below a drawable, changing child and selective corner masks."""
    report = directory / "run.json"
    if not report.is_file():
        return False, {"error": "missing paint report"}
    client = json.loads(report.read_bytes())["client"]
    if client.get("presented_frames") != 27 or client.get("fault") or client.get("exit_code") != 0:
        return False, {"frames": client.get("presented_frames"), "fault": client.get("fault")}
    colors = {"ff0000": "B", "0000ff": "R", "00ff00": "G", "00ffff": "Y",
              "000000": "K", "ffffff": "W"}
    points = ((1, 1), (12, 12), (51, 51), (338, 51), (51, 792), (338, 792),
              (100, 55), (84, 96), (140, 160), (121, 141), (158, 141), (121, 178), (158, 178), (78, 74))
    expected = ["BWWWWWWRY", "BWWWWWWKY"]*4 + [
        "BWWWWWWRY", "BKWWWWWRY", "BKRRRRWRY", "BKBBBBWRY", "BKBBGGWWY", "BKBBGBWWY",
        "BKBBGGWWY", "BKBBBBWRY", "BKWWWWWRY", "BWWWWWWRY", "BWGGGGWRY", "BWGWWWWRY",
        "BWWWWWWRY", "BWWWWWWRY", "BWWWWWWRY", "BWWWWWWRY", "BWGWWWWWY", "BWRWWGWWY", "BWWWWWWRY"]
    hashes = {}
    for i, want in enumerate(expected, 1):
        # In 13..15 the panel (including its tile) moved up ten points.
        want += {13: "YYWWW", 14: "YYWWW", 15: "YYWWW", 22: "YYWYW", 23: "YWYYW",
                 25: "YYYYR", 26: "YYYYR"}.get(i, "YYYYW")
        frame = directory / ("frame.bmp" if i == 1 else f"frame-{i}.bmp")
        if not frame.is_file():
            return False, {"missing": i}
        data = frame.read_bytes()
        if (len(data) != 54 + 4*1170*2532 or data[:2] != b"BM" or
                struct.unpack_from("<ii", data, 18) != (1170, -2532)):
            return False, {"invalid_frame": i}
        offsets = (54 + 4*((3*y+1)*1170 + 3*x+1) for x, y in points)
        got = "".join(colors.get(data[o:o+3].hex(), "?") for o in offsets)
        if got != want:
            return False, {"frame": i, "want": want, "got": got}
        digest = hashlib.sha256(memoryview(data)[54:]).hexdigest()
        if hashes.setdefault(want, digest) != digest:
            return False, {"restored_image_changed": i, "state": want}
    uploads = [(int(frame), int(size)) for frame, size in re.findall(
        r"\[overlay\] pid=\d+ frame=(\d+) [^\r\n]*?upload_bytes=(\d+)", trace)]
    return (uploads[:8] == [(i, 48*48*4) for i in range(2, 10)],
            {"hashes": hashes, "uploads": uploads})


def inspect_hidden_overlay(directory: Path):
    """Paused base, live upper texture, scrolling, and hidden CALayer commits."""
    expected = ("RKRW YKYW YKYR YBYR YYBR YBYR GBGR YBYR YBYG YRYG YRYB "
                "BRBB YRYB KRKB YRYB RRRB YRYB GRGB").split()
    colors = {"ff0000": "B", "0000ff": "R", "00ff00": "G", "00ffff": "Y",
              "000000": "K", "ffffff": "W"}
    report = directory / "run.json"
    if not report.is_file():
        return False, {"error": "missing capture report"}
    client = json.loads(report.read_bytes()).get("client", {})
    seen, hashes = [], {}
    for i in range(1, len(expected) + 1):
        f = directory / ("frame.bmp" if i == 1 else f"frame-{i}.bmp")
        if not f.is_file():
            return False, {"missing": i, "seen": seen}
        b = f.read_bytes()
        if (len(b) != 54 + 4*1170*2532 or b[:2] != b"BM" or
                struct.unpack_from("<ii", b, 18) != (1170, -2532)):
            return False, {"invalid_window_frame": i, "size": len(b)}
        offsets = (54 + 12*(y*1170+x) for x, y in ((100, 200), (270, 200), (160, 200), (70, 340)))
        state = "".join(colors.get(b[at:at+3].hex(), "?") for at in offsets)
        seen.append(state)
        digest = hashlib.sha256(memoryview(b)[54:]).hexdigest()
        if hashes.setdefault(state, digest) != digest:
            return False, {"changed_restored_bitmap": i, "seen": seen}
    total = client.get("presented_frames")
    return (seen == expected and total == len(expected) and not client.get("fault") and client.get("exit_code") == 0,
            {"states": seen, "frames": total, "hashes": hashes})


def inspect_planes(directory: Path):
    colors = {"ff0000": "B", "0000ff": "R", "00ff00": "G", "00ffff": "Y",
              "000000": "K", "ffffff": "W"}
    samples = ((3, 3), (25, 60), (55, 60), (65, 60), (80, 60), (135, 60), (165, 60), (175, 60))
    # The layer order and colours here follow the 16 transactions in plane_reuse.m.
    expected = ["BBBBBBBB", "RRRRRBBB", "RRRRRGBB", "RRRGGGBB", "BRRGGGBB",
                "BYYGGGBB", "BYYYYBBB", "YYYYYBBB", "BBYYYYYB", "BBBBBBBB",
                "BBRRRRRB", "BBRGGGRB", "KBBRGGGR", "BWWWWGRB", "WWWWWGRB",
                "BWWWWGRB", "BBRGGGRB"]
    report = directory / "run.json"
    if not report.is_file():
        return False, {"error": "missing capture report"}
    client = json.loads(report.read_bytes()).get("client", {})
    sources = [frame["source"] for frame in client.get("captured_frame_times", [])]
    if not sources or len(sources) != client.get("presented_frames") or len(sources) > 32:
        return False, {"sources": sources, "total": client.get("presented_frames")}
    seen, hashes, intermediate = [], [], []
    for i, source in enumerate(sources, 1):
        f = directory / ("frame.bmp" if i == 1 else f"frame-{i}.bmp")
        if not f.is_file():
            return False, {"missing": i}
        b = f.read_bytes()
        offset = struct.unpack_from("<I", b, 10)[0]
        w, h = struct.unpack_from("<ii", b, 18)
        if (w, h) not in ((390, -844), (1170, -2532)) or len(b) < offset + 4*w*(-h):
            return False, {"frame": i, "size": [w, h]}
        scale = w // 390
        offsets = (offset + 4*(y*w+x)*scale for x, y in samples)
        state = "".join(colors.get(b[at:at+3].hex(), "?") for at in offsets)
        digest = hashlib.sha256(b[offset:]).hexdigest()
        if hashes and digest == hashes[-1]:
            continue
        # Moving the entire base switches between a full drawable and a
        # partial one. A base-only present may precede the UIKit commit.
        if source == "CAMetalLayer" and (len(seen), state) in ((12, "KKRGGGRK"), (13, "BBBRGGGR")):
            intermediate.append((i, state))
            continue
        seen.append(state)
        hashes.append(digest)
    return (seen == expected and hashes[13] == hashes[15] and hashes[11] == hashes[16],
            {"states": seen, "hashes": hashes, "sources": sources, "base_only": intermediate})
