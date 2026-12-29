"""Find coherent vertical motion in tap_drive captures, independently of RGB changes.

Only reports *captured* frames. The reference can precede the press by several
presents. An automatic animation or a refresh can coincide with the gesture,
so inspect the reported frame and its predecessor before inferring causality.
"""
from __future__ import annotations

import argparse
import csv
import json
from pathlib import Path
import struct

import numpy as np


def stripes(path):
    data = path.read_bytes()
    if len(data) < 54 or data[:2] != b"BM":
        raise ValueError(f"not a bitmap: {path}")
    at, size, w, h, planes, bits, compression = struct.unpack_from("<IIiiHHI", data, 10)
    if (at < 54 or size != 40 or w < 96 or h > -128 or (planes, bits, compression) != (1, 32, 0)
            or len(data) != at - h * w * 4):
        raise ValueError(f"expected a full top-down BGRA capture: {path}")
    pixels = np.frombuffer(data, np.uint8, offset=at).reshape(-h, w, 4)
    x = np.linspace(.04 * w, .96 * w, 64).astype(int)
    # Use separated columns and the vertical brightness gradient. A flat
    # background does not vote for any particular displacement.
    b, g, r = pixels[:, x, :3].astype(np.float32).transpose(2, 1, 0)
    y = .25 * b + .5 * g + .25 * r
    edge = np.zeros_like(y)
    edge[:, 2:-2] = (y[:, 3:-1] + y[:, 4:] - y[:, 1:-3] - y[:, :-4]) * .5
    return np.clip(edge, -52, 52), w


def displacement(before, after, direction):
    """Propose row offsets by correlation, then confirm on separate tiles."""
    if before.shape != after.shape or direction not in (-1, 1):
        raise ValueError("expected equally sized frames and a vertical drag")
    height = before.shape[1]
    # Ignore most status/navigation chrome. Pad enough to avoid wraparound.
    start, end = round(.08 * height), round(.92 * height)
    a, b = before[:, start:end], after[:, start:end]
    n = end - start
    if direction > 0:
        a, b = b, a
    length = 1 << (2*n-1).bit_length()
    cross = np.fft.rfft(a, length) * np.conj(np.fft.rfft(b, length))
    total = cross.sum(axis=0)
    corr = np.fft.irfft(total, length)[:n]
    # Look at both directions. A drag towards the top must not pick a
    # secondary, periodic peak when the content actually moved down.
    reverse = np.fft.irfft(total.conj(), length)[:n]
    low = max(3, round(.002 * height))
    high = round(.72 * n)
    best = int(np.argmax(corr[low:high])) + low
    if corr[best] <= 0 or corr[best] <= reverse[low:high].max():
        return None
    # Every vote needs real image detail and must improve on a static match.
    # Require separated regions in both axes, rejecting a changing badge or
    # a single scrolling line while the rest of the page stays stationary.
    band = max(8, n // 16)
    rows = (n - best) // band
    def tiles(array):
        return array[:, :rows * band].reshape(8, -1, rows, band)
    def dot(x, y):
        return (x * y).sum(axis=(1, 3))
    def similarity(x, y):
        return dot(x, y) / np.sqrt(np.maximum(1, dot(x, x) * dot(y, y)))
    source, dest, stationary = tiles(a[:, best:]), tiles(b), tiles(b[:, best:])
    score = similarity(source, dest)
    moving = ((score > .64) & (score > similarity(source, stationary) + .23)
              & (dot(source, source) > 16 * band * source.shape[1]))
    xs, ys = np.nonzero(moving)
    if (len(xs) < 9 or np.ptp(xs) < 4 or np.ptp(ys) < 2
            or len(np.unique(xs)) < 4 or len(np.unique(ys)) < 3):
        return None
    return {"dy_px": direction * best, "tiles": int(len(xs)), "total_tiles": int(moving.size),
            "median_correlation": round(float(np.median(score[moving])), 4)}


def analyze(folder):
    events = json.loads((folder / "events.json").read_bytes())
    with (folder / "timing.csv").open(encoding="ascii", newline="") as fp:
        rows = list(csv.DictReader(fp))
    if not rows or [int(row["frame"]) for row in rows] != list(range(1, len(rows)+1)):
        raise ValueError("missing or nonconsecutive presentation log")
    stamps = [int(row["dxgi_present_us"]) for row in rows]
    if stamps[0] <= 0 or stamps != sorted(stamps):
        raise ValueError("nonmonotonic presentation clock")
    captures = {("frame.bmp" if i == 1 else f"frame-{i}.bmp"): stamps[i-1]
                for i, row in enumerate(rows, 1) if row["captured"] == "1"}
    results = []
    for i, event in enumerate(events["events"]):
        end_x, end_y = event["end"]
        delta = end_y - event["y"]
        if abs(delta) <= abs(end_x - event["x"]):
            continue
        press = event["pressed_qpc_us"]
        stop = events["events"][i+1]["pressed_qpc_us"] if i+1 < len(events["events"]) else stamps[-1]+1
        ref = event["before"]
        if ref not in captures or captures[ref] > press:
            raise ValueError("missing or late reference capture")
        before, width = stripes(folder / ref)
        result = dict(event=i, reference=ref, reference_age_ms=(press-captures[ref])/1000,
                      skipped_before_press=sum(captures[ref] < t <= press for t in stamps),
                      checked=[], first_motion=None)
        previous = None
        for frame, stamp in captures.items():
            if not press < stamp < stop:
                continue
            after, w = stripes(folder / frame)
            if w != width:
                raise ValueError("capture dimensions changed")
            result["checked"].append(frame)
            # A feed refresh can replace all pictures between reference
            # and press. Report later consecutive evidence separately: the
            # start of scrolling may then have escaped the matching test.
            for base, source in ([(ref, before), previous] if previous else [(ref, before)]):
                match = displacement(source, after, -1 if delta < 0 else 1)
                if match:
                    result["first_motion"] = dict(frame=frame, elapsed_ms=(stamp-press)/1000,
                                                   from_frame=base, from_press_reference=base == ref, **match)
                    break
            if result["first_motion"]:
                break
            previous = frame, after
        results.append(result)
    return dict(captured_vertical_drags=results)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("directory", type=Path)
    cli.add_argument("--output", type=Path)
    args = cli.parse_args()
    report = json.dumps(analyze(args.directory), indent=2)
    if args.output:
        with args.output.open("x", encoding="utf8") as fp:
            fp.write(report + "\n")
    print(report)


if __name__ == "__main__":
    main()
