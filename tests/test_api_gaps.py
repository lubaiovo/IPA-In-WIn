"""Synthetic input only. Run with python tests/test_api_gaps.py."""
from pathlib import Path
import plistlib
import struct
import sys
import tempfile
import unittest
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts/dev"))
import api_gaps as gaps


def image():
    # One undefined class, one reference and one unreferenced method name.
    d = bytearray(1024)
    lib = b"/System/Library/Frameworks/Metal.framework/Metal\0"
    string = b"_OBJC_CLASS_$_MTLTextureDescriptor\0"
    struct.pack_into("<8I", d, 0, 0xfeedfacf, 0x100000c, 0, 2, 4, 312 + 80 + 24 + 80, 0, 0)
    struct.pack_into("<II16sQQQQIII", d, 32, 25, 312, b"__TEXT", 0x100000000, 1024, 0, 1024, 0, 0, 3)
    for i, (name, off, val) in enumerate([
        (b"__objc_methname", 600, b"newBuffer\0newTexture\0"),
        (b"__objc_selrefs", 640, struct.pack("<Q", 600 | 2 << 51)),
        (b"__cstring", 660, b"hw.model\0xhw.machine\0")
    ]):
        struct.pack_into("<16s16sQQI", d, 104 + i * 80, name, b"__TEXT", 0x100000000 + off, len(val), off)
        d[off:off + len(val)] = val
    struct.pack_into("<III", d, 344, 12, 80, 24)
    d[368:368 + len(lib)] = lib
    struct.pack_into("<6I", d, 424, 2, 24, 700, 1, 720, len(string) + 1)
    struct.pack_into("<II", d, 448, 11, 80)
    struct.pack_into("<II", d, 472, 0, 1)
    struct.pack_into("<IBBHQ", d, 700, 1, 1, 0, 256, 0)
    d[721:721 + len(string)] = string
    return bytes(d)


class ApiGaps(unittest.TestCase):
    def test_package(self):
        with tempfile.TemporaryDirectory() as dest:
            p = Path(dest) / "test.ipa"
            root = "Payload/Test.app/"
            fat = struct.pack(">7I", 0xcafebabe, 1, 0x100000c, 0, 28, 1024, 0) + image()
            with zipfile.ZipFile(p, "w") as z:
                z.writestr(root + "Info.plist", plistlib.dumps({
                    "CFBundleExecutable": "Main", "UIRequiredDeviceCapabilities": {"gps": False},
                    "NSCameraUsageDescription": "not exported"}))
                z.writestr(root + "Main", fat)
                z.writestr(root + "Frameworks/Test.framework/Test", image())
                z.writestr(root + "PlugIns/Test.appex/Bad.dylib", b"")
            result = gaps.package(p, {"newBuffer", "newTexture"}, {"hw.model", "hw.machine"}, gaps.metallib)
            self.assertFalse(result["errors"])
            self.assertEqual(2, len(result["images"]))
            self.assertEqual({"gps": False}, result["required"])
            self.assertEqual(["NSCameraUsageDescription"], result["usage"])
            for r in result["images"].values():
                self.assertEqual(["newBuffer"], r["selectors"])
                self.assertEqual(["MTLTextureDescriptor"], r["classes"])
                self.assertEqual(["hw.model"], r["sysctls"])

    def test_immediate(self):
        sections = {b"__text": (0, 12, 0), b"__stubs": (32, 12, 0, 0, 12)}
        indirect = struct.pack("<I", 5)
        for move, expected in [(0xaa0003e2, {"_task_info": [22]}), (0xaa0003e1, {})]:
            data = struct.pack("<III", 0x528002c1, move, 0x94000006)
            self.assertEqual(expected, gaps.arguments(data, sections, {5: "_task_info"}, indirect))

    def test_headers_and_air(self):
        self.assertIn("setTextures:withRange:", set(gaps.declarations(
            "- (void)setTextures:(id __nullable [__nonnull])textures withRange:(NSRange)range;")))
        with self.assertRaises(ValueError):
            gaps.Bitcode(b"BC\xc0\xde\xff").features()
        self.assertEqual([("inst.999", "parser")], list(gaps.air_gaps(["inst.2", "inst.999"])))


if __name__ == "__main__":
    unittest.main()
