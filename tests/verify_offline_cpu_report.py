"""Check the joint CPU entry using plain files and fake completions, not EXEs."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts" / "dev"))
import verify_offline_cpu as suite


class JointCpuTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name).resolve()
        self.build = self.root / ".build"
        self.out = self.build / "reports/testing"
        self.out.parent.mkdir(parents=True)
        self.probes = {}
        for role, prefix in suite.ROLES.items():
            binary = self.build / f"{prefix}-{role}-fixture.exe"
            binary.write_text(f"{role}: inert plain-text fixture", encoding="utf-8")
            self.probes[role] = (binary, suite.file_sha256(binary))
        self.calls = []

    def report(self):
        return json.loads((self.out / "joint-result.json").read_bytes())

    def child(self, role):
        return json.loads((self.out / role / "result.json").read_bytes())

    def invoke(self, command, **_options):
        r = self.report()
        self.assertFalse(r["complete"])
        role = r["pending"]["role"]
        self.assertEqual(r["pending"]["process_state"], "unknown from checkpoint")
        self.assertEqual(r["pending"]["report"], str((self.out / role / "result.json").relative_to(self.root)))
        pending = self.child(role)["pending"]
        self.calls.append(role)
        if role == "pointer":
            self.assertEqual([str(self.probes[role][0]), *pending["argument"]], command)
            name = pending["name"]
            if name == "baseline":
                lines = suite.pointer.BASELINE
            else:
                header, cases, _columns, marker = suite.pointer.CSV[name]
                metrics = "2,2,2,1,2,3,2" if name == "cadence" else "2,2,0.000000000"
                lines = (header, *(f"{c},{p},{metrics}" for c in cases for p in suite.pointer.POLICIES), marker)
        elif role == "audio":
            self.assertEqual(str(self.probes[role][0]), command[0])
            name, mode = pending["name"], pending["mode"]
            marker = suite.audio.MARKERS[name]
            path = "SSE2" if mode == "default" else "scalar"
            lines = {
                "pcm": (suite.audio.PCM_BOUNDARY_EVIDENCE, f"Offline PCM16 path: {path}", marker),
                "recollect": (*suite.audio.RECOLLECT_EVIDENCE, marker),
                "ring": (suite.audio.RING_REJECTION_EVIDENCE, marker),
                "clock": (suite.audio.CLOCK_CATCHUP_EVIDENCE, marker),
            }.get(name, (marker,))
            if name=="clock" and r.get("expected_clock_profile")=="phase-ns-v2":
                lines=(suite.audio.CLOCK_PHASE_EVIDENCE,*lines)
        else:
            self.assertEqual(str(self.probes[f"preview-{pending['variant']}"][0]), command[0])
            lines = (suite.preview.FORMATS if pending["check"] == "formats" else
                     (suite.preview.expected_path(pending["variant"]), suite.preview.PATH_FINISH))
        return subprocess.CompletedProcess(command, 0, "\n".join(lines) + "\n", "")

    def run_case(self, **kw):
        return suite.run_joint(self.root, self.probes, self.out, repeats=1,
                               **{"invoke":self.invoke, **kw})

    def test_real_child_wrappers_form_one_pinned_joint_report(self):
        r = self.run_case()
        self.assertEqual(r, self.report())
        self.assertTrue(r["complete"] and r["passed"] and r["all_artifacts_unchanged"])
        self.assertEqual(r["launch_attempts"], 19)
        self.assertEqual(r["planned_checks"], {"pointer":3, "audio":12, "preview":4})
        self.assertEqual(suite.planned_counts(3), {"pointer":9, "audio":12, "preview":12})
        self.assertEqual(self.calls, ["pointer"]*3 + ["audio"]*12 + ["preview"]*4)
        self.assertFalse(r["device_verified"] or r["real_ipa_verified"] or r["build_performed"])
        self.assertIsNone(r["pending"])
        for role, item in r["suites"].items():
            self.assertEqual(item["sha256"], suite.file_sha256(self.out / role / "result.json"))

    def test_bad_fourth_pin_does_not_create_an_output_or_launch(self):
        p, _ = self.probes["preview-scalar-lut"]
        self.probes["preview-scalar-lut"] = (p, "0"*64)
        with self.assertRaises(ValueError):
            self.run_case()
        self.assertEqual(self.calls, [])
        self.assertFalse(self.out.exists())

    def test_same_preview_file_and_outside_report_are_rejected(self):
        old = self.probes["preview-scalar-lut"]
        self.probes["preview-scalar-lut"] = self.probes["preview-sse2"]
        with self.assertRaises(ValueError):
            self.run_case()
        self.probes["preview-scalar-lut"] = old
        with self.assertRaises(ValueError):
            suite.run_joint(self.root, self.probes, self.build/"outside", invoke=self.invoke)
        self.assertEqual(self.calls, [])
        self.assertFalse(self.out.exists())

    def test_refuse_to_overwrite_an_existing_checkpoint(self):
        self.out.mkdir()
        p = self.out/"joint-result.json"
        p.write_bytes(b"prior evidence")
        with self.assertRaises(FileExistsError):
            self.run_case()
        self.assertEqual(p.read_bytes(), b"prior evidence")
        self.assertEqual(self.calls, [])

    def test_ordinary_failure_records_all_compatible_suites_without_joint_pass(self):
        def refuse_audio(command, **kwargs):
            child = self.invoke(command, **kwargs)
            if self.calls[-1] == "audio" and self.child("audio")["pending"]["name"] == "pcm":
                child.stdout = child.stdout.replace("Offline PCM16 path: SSE2", "Offline PCM16 path: scalar")
            return child
        r = self.run_case(invoke=refuse_audio)
        self.assertTrue(r["complete"])
        self.assertFalse(r["passed"])
        self.assertEqual(r["suites"]["audio"]["archive_state"], "recorded CPU failure")
        self.assertEqual(r["suites"]["audio"]["passed_checks"], 11)
        self.assertTrue(r["suites"]["preview"]["passed"])
        self.assertTrue((self.out/"audio/default-pcm.log").is_file())

    def test_interruption_preserves_parent_and_child_pending_states(self):
        def interrupt_audio(command, **kwargs):
            if self.report()["pending"]["role"] == "audio":
                raise KeyboardInterrupt
            return self.invoke(command, **kwargs)
        with self.assertRaises(KeyboardInterrupt):
            self.run_case(invoke=interrupt_audio)
        r = self.report()
        self.assertIn("interrupted_utc", r)
        self.assertFalse(r["complete"] or r["passed"])
        self.assertEqual(set(r["suites"]), {"pointer"})
        self.assertEqual(r["pending"]["role"], "audio")
        self.assertEqual(self.child("audio")["pending"]["name"], "pcm")
        self.assertFalse((self.out/"preview").exists())

    def test_unstarted_fourth_artifact_change_aborts_before_next_child_call(self):
        def modify(command, **kwargs):
            good = self.invoke(command, **kwargs)
            self.probes["preview-scalar-lut"][0].write_bytes(b"changed inert fixture")
            return good
        r = self.run_case(invoke=modify)
        self.assertEqual(self.calls, ["pointer"])
        self.assertEqual(r["launch_attempts"], 1)
        self.assertIn("preview-scalar-lut", r["blocker"])
        self.assertFalse(r["complete"] or r["passed"] or r["all_artifacts_unchanged"])
        self.assertFalse((self.out/"audio").exists())

    def test_changed_archived_child_summary_does_not_get_joint_pass(self):
        def mangle(role, _entry):
            if role == "audio":
                path = self.out/"pointer/result.json"
                if not path.read_bytes().endswith(b"\n\n"):
                    path.write_bytes(path.read_bytes()+b"\n")
        r = self.run_case(progress=mangle)
        self.assertIn("child CPU report changed", r["blocker"])
        self.assertFalse(r["complete"] or r["passed"])
        self.assertEqual(len(r["suites"]), 3)
        self.assertEqual(r["launch_attempts"], 19)


    def test_opt_in_clock_profile_is_pinned_by_parent_and_audio_child(self):
        r=self.run_case(expected_clock_profile="phase-ns-v2")
        self.assertTrue(r["passed"])
        self.assertEqual(r["expected_clock_profile"],"phase-ns-v2")
        self.assertEqual(self.child("audio")["expected_clock_profile"],r["expected_clock_profile"])
        self.assertEqual(r["launch_attempts"],19)
        for mode in ("default","scalar"):
            self.assertIn(suite.audio.CLOCK_PHASE_EVIDENCE,(self.out/f"audio/{mode}-clock.log").read_text("utf-8"))


if __name__ == "__main__":
    unittest.main()
