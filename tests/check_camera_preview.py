"""Verify the presented, aspect-fit preview in the runner's top-down BGRX BMP."""
from pathlib import Path
import struct
import sys


def check(path):
    data = path.read_bytes()
    offset, _, width, neg_height, planes, bits = struct.unpack_from("<IIiiHH", data, 10)
    height = -neg_height
    if data[:2] != b"BM" or planes != 1 or bits != 32 or height <= 0 or width <= 0:
        raise ValueError("expected top-down BGRX")
    scale = min(width/640, height/480)

    def pixel(x, y):
        px = int(width/2 + (x-320)*scale)
        py = int(height/2 + (y-240)*scale)
        start = offset + (py*width+px)*4
        return tuple(data[start:start+3])

    def matches(actual, color):
        target = tuple(255 if color & mask else 0 for mask in (1, 4, 2))
        return len(actual) == 3 and all(abs(a-b) < 38 for a, b in zip(actual, target))

    # Decode the actual visible frame number. It predicts the horizontal
    # offset of the eight bars, independently of the host's frame counter.
    digits = [0o75557, 0o26227, 0o71747, 0o71717, 0o55711, 0o74717, 0o74757, 0o71111, 0o75757, 0o75717]
    number = 0
    for d in range(10):
        shape = 0
        for y in range(5):
            for x in range(3):
                color = pixel(78 + 48*d + x*12, 396 + y*12)
                if not matches(color, 7) and not matches(color, 0):
                    raise ValueError(f"bad number pixel {color}")
                shape = shape*2 + matches(color, 7)
        number = number*10 + digits.index(shape)
    for bar in range(8):
        for y in (16, 48, 368):
            for dx in (16, 40, 64):
                color = pixel((80*bar + dx - 2*number) % 640, y)
                if not matches(color, 7-bar):
                    raise ValueError(f"bar {bar} contains {color}")
    print(f"{path.name} {width}x{height} frame={number} 8 bars OK")


if __name__ == "__main__":
    for filename in sys.argv[1:]:
        check(Path(filename))
