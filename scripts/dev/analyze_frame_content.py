"""Validate DXGI RGB hashes against captured BMPs and separate changes from presents.

One run directory per invocation. A transition includes a return to an earlier
image, whereas a distinct image is counted only once. Neither implies that a
particular touch caused the change. Press windows end before the next press.
Full readback is diagnostic overhead, and DXGI acceptance is not scanout.
"""
import argparse
from bisect import bisect_left, bisect_right
import csv
import hashlib
import json
from pathlib import Path
import re
import struct

if __package__:
    from .analyze_present_trace import distribution
else:
    from analyze_present_trace import distribution


def bmp_identity(data):
    if len(data) < 54 or data[:2] != b"BM":
        raise ValueError("invalid BMP header")
    file_size, reserved1, reserved2 = struct.unpack_from("<IHH", data, 2)
    if file_size != len(data) or reserved1 or reserved2:
        raise ValueError("inconsistent BMP file size or reserved fields")
    offset, size, w, h, planes, depth, compression = struct.unpack_from("<IIiiHHI", data, 10)
    if (offset < 54 or size != 40 or w <= 0 or h >= 0 or (planes, depth, compression) != (1, 32, 0)
            or len(data) != offset + w * -h * 4):
        raise ValueError("expected complete top-down 32-bit BGRA bitmap")
    image_size = struct.unpack_from("<I", data, 34)[0]
    # BI_RGB can omit its explicit image size; the actual payload was checked above.
    if image_size not in (0, w * -h * 4):
        raise ValueError("inconsistent BMP image byte count")
    rgb = bytearray(w * -h * 3)
    for channel in range(3):
        rgb[channel::3] = data[offset + 2 - channel::4]
    return w, -h, hashlib.sha256(rgb).hexdigest()


def intervals(times):
    return distribution([(b - a) / 1000 for a, b in zip(times, times[1:])])


def summarize_presses(events, times, change_frames):
    """Describe RGB evidence in disjoint, open press windows, not input causality."""
    if not isinstance(events, list):
        raise ValueError("invalid input timeline: expected an events list")
    presses = []
    for i, event in enumerate(events, 1):
        stamp = event.get("pressed_qpc_us") if isinstance(event, dict) else None
        if type(stamp) is not int or stamp <= 0 or (presses and stamp <= presses[-1]):
            raise ValueError(f"invalid input timeline: press {i} needs a positive, increasing QPC timestamp")
        presses.append(stamp)

    windows = []
    for i, press in enumerate(presses):
        upper = presses[i + 1] if i + 1 < len(presses) else None
        # QPC is rounded to integer microseconds. A present with the same timestamp
        # as a press cannot be reliably placed before or after that input.
        reference = bisect_left(times, press) - 1
        start = bisect_right(times, press)
        stop = bisect_left(times, upper) if upper is not None else len(times)
        stamps = times[start:stop]
        # Index 0 is the initial image, not a transition. A return to older
        # content *is* a transition, even when its RGB digest is not new.
        left = bisect_left(change_frames, max(1, start))
        right = bisect_left(change_frames, stop)
        changed = change_frames[left:right]
        first_change = changed[0] if reference >= 0 and changed else None
        initial = int(start == 0 and bool(stamps))

        if reference < 0:
            status = "no_reference_frame"
        elif not stamps:
            status = "no_post_press_present"
        elif first_change is None:
            status = "no_rgb_change_in_window"
        else:
            status = "observed_rgb_change"
        windows.append(dict(
            pressed_qpc_us=press, next_press_qpc_us=upper, status=status,
            reference_frame=reference + 1 if reference >= 0 else None,
            last_presented_qpc_us=stamps[-1] if stamps else None,
            first_present_after_press_ms=(stamps[0] - press) / 1000 if stamps else None,
            next_rgb_change_frame=first_change + 1 if first_change is not None else None,
            next_rgb_change_ms=(times[first_change] - press) / 1000 if first_change is not None else None,
            presented=len(stamps), rgb_transitions=len(changed),
            consecutive_repeats=len(stamps) - len(changed) - initial,
            presentation_intervals=intervals(stamps),
            content_change_intervals=intervals([times[j] for j in changed]),
        ))
    return windows


def analyze(folder, *, stem="frame", timing="timing.csv"):
    report = json.loads((folder / "run.json").read_bytes())
    client = report.get("client", report.get("result", {}))
    with (folder / timing).open(encoding="ascii", newline="") as stream:
        rows = list(csv.DictReader(stream))
    if not rows or len(rows) != client.get("presented_frames"):
        raise ValueError("missing or truncated presentation log")
    checked, captures, times, images, change_frames, hash_cost, sampled = [], [], [], [], [], [], []
    for i, row in enumerate(rows, 1):
        stamp = int(row["dxgi_present_us"])
        if (None in row or str(i) != row["frame"] or stamp <= 0 or (times and stamp < times[-1])
                or row["captured"] not in ("0", "1") or row["source"] not in ("UIWindow", "CAMetalLayer")):
            raise ValueError(f"invalid presentation {i}")
        identity = int(row["width"]), int(row["height"]), row["rgb_sha256"]
        if min(identity[:2]) <= 0 or not re.fullmatch("[0-9a-f]{64}", identity[2]) or int(row["hash_us"]) < 0:
            raise ValueError(f"invalid RGB digest or dimensions at {i}")
        fraction = float(row["changed"])
        if fraction != -1 and not 0 <= fraction <= 1:
            raise ValueError(f"invalid sample fraction at {i}")
        if fraction >= 0:
            sampled.append(fraction)
        path = folder / (stem + ("" if i == 1 else f"-{i}") + ".bmp")
        if row["captured"] == "1":
            captures.append(row["source"])
        # capture_last_frame may append the last bitmap at shutdown without
        # amending timing.csv. Validate that bitmap too if it is available.
        if row["captured"] == "1" or (i == len(rows) and path.is_file()):
            if bmp_identity(path.read_bytes()) != identity:
                raise ValueError(f"readback and RGB digest disagree at {i}")
            checked.append(i)
        if not images or identity != images[-1]:
            change_frames.append(i - 1)
        times.append(stamp)
        images.append(identity)
        hash_cost.append(int(row["hash_us"]) / 1000)
    if captures != [record["source"] for record in client["captured_frame_times"]]:
        raise ValueError("capture count or source differs from runner report")
    changes = [times[i] for i in change_frames]
    result = dict(exit=client["exit_code"], fault=client.get("fault"), presented=len(times),
                  distinct=len(set(images)), content_frames=len(changes), consecutive_repeats=len(times)-len(changes),
                  checked_bitmaps=checked, sampled_frames=len(sampled), changed_center_samples=sum(f > 0 for f in sampled),
                  presentation_intervals=intervals(times), content_intervals=intervals(changes),
                  hash_cost=distribution(hash_cost), diagnostic_readback=True)
    if (folder / "events.json").is_file():
        evidence = json.loads((folder / "events.json").read_bytes())
        events = evidence.get("events") if isinstance(evidence, dict) else None
        result["presses"] = summarize_presses(events, times, change_frames)
    return result


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("directory", type=Path)
    cli.add_argument("--output", type=Path)
    args = cli.parse_args()
    try:
        data = analyze(args.directory)
    except (OSError, TypeError, ValueError, KeyError, csv.Error) as exc:
        cli.error(str(exc))
    text = json.dumps(data, indent=2)
    if args.output:
        with args.output.open("x", encoding="utf8") as stream:
            stream.write(text + "\n")
    print(text)


if __name__ == "__main__":
    main()
