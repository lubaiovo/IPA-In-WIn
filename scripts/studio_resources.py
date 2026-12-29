"""Draw the IPA Studio mark as an icon and write the Windows resources of the Studio and the installer.

studio_resources.py FOLDER    writes studio.ico and studio.rc there. The mark is drawBrand in src/studio/theme.cpp.
"""
from pathlib import Path
import struct
import sys
import zlib

VERSION = "0.640"  # the stage of the last entry in CHANGELOG.md; shown on the About page and in the file's properties


def coverage(size: int, inside) -> bytes:
    """RGBA rows of a square picture in the mark's own 32 units, 4 x 4 samples for each pixel."""
    out = bytearray()
    step = 32 / size / 4
    for y in range(size):
        out.append(0)  # no PNG filter for this row
        for x in range(size):
            back = front = 0
            for j in range(4):
                for i in range(4):
                    a, b = inside((4 * x + i + .5) * step, (4 * y + j + .5) * step)
                    back += a
                    front += a and b
            t = (x + y + 1) / (2 * size)
            colour = [low + (high - low) * t for low, high in ((94, 28), (200, 96), (255, 226))]
            white = front / back if back else 0
            out += bytes(round(c + (255 - c) * white) for c in colour) + bytes([round(back / 16 * 255)])
    return bytes(out)


def mark(x: float, y: float) -> tuple[int, int]:
    def squircle(left, top, side):
        half = side / 2
        return abs((x - left - half) / half) ** 5 + abs((y - top - half) / half) ** 5 <= 1

    def near(ax, ay, bx, by):
        dx, dy = bx - ax, by - ay
        t = max(0, min(1, ((x - ax) * dx + (y - ay) * dy) / (dx * dx + dy * dy)))
        return (x - ax - t * dx) ** 2 + (y - ay - t * dy) ** 2 <= 1.35 ** 2
    line = [(14, 8.5), (8.5, 8.5), (8.5, 23.5), (23.5, 23.5), (23.5, 18)]
    return squircle(0, 0, 32), squircle(15.4, 7, 9.6) or any(near(*a, *b) for a, b in zip(line, line[1:]))


def png(size: int) -> bytes:
    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(coverage(size, mark), 9)) + chunk(b"IEND", b""))


def icon(sizes=(16, 20, 24, 32, 40, 48, 64, 256)) -> bytes:
    pictures = [png(size) for size in sizes]
    head, at = struct.pack("<HHH", 0, 1, len(sizes)), 6 + 16 * len(sizes)
    for size, picture in zip(sizes, pictures):
        head += struct.pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32, len(picture), at)
        at += len(picture)
    return head + b"".join(pictures)


def version_block(description: str, name: str) -> str:
    major, minor = VERSION.split(".")
    return f'''1 VERSIONINFO
FILEVERSION {major},{minor},0,0
PRODUCTVERSION {major},{minor},0,0
FILEOS 0x40004
FILETYPE 1
{{
  BLOCK "StringFileInfo"
  {{
    BLOCK "080404B0"
    {{
      VALUE "CompanyName", "lubaiovo"
      VALUE "FileDescription", "{description}"
      VALUE "FileVersion", "{VERSION}"
      VALUE "OriginalFilename", "{name}"
      VALUE "ProductName", "IPA Studio"
      VALUE "ProductVersion", "{VERSION}"
      VALUE "LegalCopyright", "Copyright (c) 2026 lubaiovo, MIT License"
    }}
  }}
  BLOCK "VarFileInfo" {{ VALUE "Translation", 0x0804, 0x04B0 }}
}}
'''


def write(folder: Path) -> None:
    folder.mkdir(parents=True, exist_ok=True)
    made, script = folder / "studio.rc", Path(__file__)
    if made.is_file() and made.stat().st_mtime > script.stat().st_mtime:
        return
    for name, body in (("studio.ico", icon()),
                       ("studio.rc", ('#pragma code_page(65001)\n1 ICON "studio.ico"\n' +
                                      version_block("IPA Studio", "IPAStudio.exe")).encode("utf8"))):
        if not (folder / name).is_file() or (folder / name).read_bytes() != body:
            (folder / name).write_bytes(body)


if __name__ == "__main__":
    write(Path(sys.argv[1]))
    print(VERSION)
