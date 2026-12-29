"""Regression tests for the owned serial input probe's offline trace join."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts" / "dev"))
from keyboard_trace import analyze


def fixture(deferred=False, paths=False):
    rows = []

    def emit(kind, fields, active=0):
        rows.append(f"[text-input-keys] seq={len(rows)} kind={kind} thread=1 cycle={cycle} "
                    f"active={active} {fields}")

    for cycle in range(1, 13):
        for i, (xy, code) in enumerate([("232,81", "68"), ("290,27", "69"), ("232,81", "68"),
                                        ("361,137", ""), ("338,191", "0a")]):
            down, up = 2*i+1, 2*i+2
            key = code or "delete"
            if paths:
                emit("hid_child", f"xy={xy} tick=148 hid_time=100 touching=0")
                emit("key_variant", f"xy={xy} key=0 parent_call={down} object=7", down)
                emit("key_containing", f"xy={xy} key={key} parent_call={down} object=7", down)
            emit("key_hit_return", f"xy={xy} key={key} call={down} object=7", down)
            emit("key_set_enter", f"info={i+1} key={key}", up if deferred else down)
            if not code:
                emit("change", "replacement_range=2,1 text_hex=", up)
                continue
            emit("key_create_enter", f"info={i+1} key={key} nominal_key={key} string_utf16=00{code}",
                 0 if deferred else up)
            if code == "0a":
                emit("return", "", up)
            else:
                emit("change", f"replacement_range={i},0 text_hex={code}", 0 if deferred else up)
        emit("done", "text_hex=6869")
    return ("[text-input-keys] hit_path=1 methods=3\n" if paths else "") + "\n".join(rows)


class SerialKeyTrace(unittest.TestCase):
    def test_hit_path_and_timestamps(self):
        source = fixture(paths=True)
        result = analyze(source)
        self.assertEqual(result["errors"], [])
        self.assertEqual(len(result["paths"]), 60)
        self.assertEqual(result["paths"][0]["winner"], "key_containing")
        self.assertEqual(result["releases"][0]["delay_us"], 2)
        for old, new in [("parent_call=1", "parent_call=9"), ("object=7", "object=8"),
                         ("key=0", "key=69"), ("tick=148", "tick=99"),
                         ("xy=290,27 key=0", "xy=232,81 key=0")]:
            with self.subTest(old=old):
                self.assertIn(old, source)
                self.assertTrue(analyze(source.replace(old, new, 1))["errors"])

    def test_immediate_and_deferred(self):
        for deferred in (False, True):
            result = analyze(fixture(deferred))
            self.assertEqual(result["errors"], [])
            self.assertEqual(len(result["actions"]), 48)

    def test_mismatch_rejected(self):
        source = fixture(True)
        for old, new in [("xy=290,27", "xy=232,81"), ("info=2 key=69", "info=2 key=68"),
                         ("nominal_key=69", "nominal_key=68"), ("string_utf16=0069", "string_utf16=0068"),
                         ("text_hex=69", "text_hex=68"), ("info=2 key=69 nominal", "info=1 key=69 nominal"),
                         ("kind=key_set_enter thread=1", "kind=key_set_enter thread=2"),
                         ("xy=361,137", "xy=232,81"), ("replacement_range=2,1", "replacement_range=0,0"),
                         ("seq=1 ", "seq=2 "), ("kind=key_hit_return", "kind=other")]:
            with self.subTest(old=old):
                self.assertIn(old, source)
                self.assertTrue(analyze(source.replace(old, new, 1))["errors"])
        self.assertTrue(analyze(source + "\n[text-input-trace] dropped=1")["errors"])
        self.assertTrue(analyze(source.rsplit("\n", 1)[0])["errors"])


if __name__ == "__main__":
    unittest.main()
