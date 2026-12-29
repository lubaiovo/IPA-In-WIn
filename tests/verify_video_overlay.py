"""A movie over Metal must keep advancing across an unrelated layer change."""
import hashlib
import re
import struct


def inspect_overlay(directory, log):
    def index(path):
        return 1 if path.stem == "frame" else int(path.stem.split("-")[1])

    red, green, blue = (255, 0, 0), (0, 255, 0), (0, 0, 255)
    frames = {red: set(), green: set()}
    outside, marker, clear = 0, None, False
    for path in sorted(directory.glob("frame*.bmp"), key=index):
        bmp = path.read_bytes()
        if len(bmp) < 54 or bmp[:2] != b"BM":
            return False, f"invalid BMP {path.name}"
        offset = struct.unpack_from("<I", bmp, 10)[0]
        w, h = struct.unpack_from("<ii", bmp, 18)
        if (w, h) not in {(390, -844), (1170, -2532)} or len(bmp) < offset + w * -h * 4:
            return False, f"unexpected frame {path.name} {w} x {h}"
        scale = w // 390

        def pixel(x, y):
            at = offset + (y * w + x) * 4 * scale
            return tuple(bmp[at:at + 3][::-1])

        marker = pixel(60, 115)
        outside += sum(pixel(x, y) != blue for x in (25, 90, 305, 370) for y in range(300, 540, 10))
        grid = [pixel(x, y) for y in range(330, 517, 4) for x in range(100, 290, 4)]
        lit = sum(rgb != blue for rgb in grid)
        clear = marker == blue and not lit
        if marker in frames and lit > len(grid) // 10:
            frames[marker].add(hashlib.sha256(bytes(c for rgb in grid for c in rgb)).digest())

    events = re.findall(r"\[render-slot\] (import|retire) frame=(\d+) slot=(\d+) live=(\d+)", log)
    balanced = (len(events) == 2 and events[0][0] == "import" and events[1][0] == "retire" and
                0 < int(events[0][1]) < int(events[1][1]) and events[0][2] == events[1][2] and
                events[0][3] == "1" and events[1][3] == "0")
    return (balanced and not outside and clear and len(frames[red]) >= 1 and len(frames[green]) >= 2 and
            "video overlay complete" in log), {
        "queue": events, "before": len(frames[red]), "after": len(frames[green]),
        "outside": outside, "cleared": clear,
    }
