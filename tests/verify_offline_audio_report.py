"""Test audio evidence, interruption and containment without executing a probe."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts" / "dev"))
import verify_offline_audio as suite


class OfflineAudioEvidenceTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.reports = self.root / ".build/reports"
        self.reports.mkdir(parents=True)
        self.probe = self.root / ".build/audio-pcm-probe-test.exe"
        self.probe.write_bytes(b"mock fixture")
        self.out = self.reports / "run"

    def report(self):
        return json.loads((self.out / "result.json").read_bytes())

    def passing(self, cmd, **kwargs):
        pending = self.report()["pending"]
        self.assertFalse(self.report()["complete"])
        self.assertEqual(Path(cmd[0]), self.probe)
        self.assertEqual(kwargs["cwd"], self.probe.parent)
        self.assertEqual(Path(kwargs["env"]["TEMP"]), self.out / "temp")
        self.assertEqual(kwargs["env"].get("IPA_AUDIO_PCM_FORCE_SCALAR"), "1" if pending["mode"] == "scalar" else None)
        marker = next(x[2] for x in suite.CHECKS if x[0] == pending["name"])
        if pending["name"] == "ring":
            return subprocess.CompletedProcess(cmd, 0, suite.RING_REJECTION_EVIDENCE+"\n"+marker, "")
        path = "scalar" if pending["mode"] == "scalar" else "SSE2"
        expected = "\n".join((*suite.RECOLLECT_EVIDENCE, marker)) if pending["name"] == "recollect" else marker
        if pending["name"] == "clock":
            expected = suite.CLOCK_CATCHUP_EVIDENCE + "\n" + expected
        if pending["name"] == "pcm":
            expected = f"{suite.PCM_BOUNDARY_EVIDENCE}\nOffline PCM16 path: {path}\n{expected}"
        return subprocess.CompletedProcess(cmd, 0, expected, "")

    def test_all_checks_and_mode_isolation(self):
        with patch.dict(os.environ, {"IPA_AUDIO_PCM_FORCE_SCALAR": "user setting"}):
            result = suite.run_suite(self.probe, self.out, invoke=self.passing)
        self.assertEqual(result, self.report())
        self.assertTrue(result["passed"])
        self.assertEqual(len(result["checks"]), 12)
        self.assertTrue(result["probe_unchanged"])
        self.assertFalse(list(self.out.glob(".*.tmp")))
        self.assertEqual(len(list(self.out.glob("*.log"))), 12)
        self.assertEqual([(x["mode"], x["argument"]) for x in result["checks"] if x["name"]=="clock"],
                         [("default", ["--verify-audio-clock"]), ("scalar", ["--verify-audio-clock"])])
        self.assertEqual([(x["mode"], x["argument"]) for x in result["checks"] if x["name"]=="recollect"],
                         [("default", ["--verify-audio-recollect"]), ("scalar", ["--verify-audio-recollect"])])
        self.assertEqual([x["observed_path"] for x in result["checks"] if x["name"]=="pcm"], ["SSE2", "scalar"])

    def test_exit_zero_without_marker_or_with_stderr_does_not_pass(self):
        def invoke(cmd, **kwargs):
            p = self.passing(cmd, **kwargs)
            name = self.report()["pending"]["name"]
            if name == "resume":
                p.stdout = ""
            if name == "ring":
                p.stderr = "unexpected output"
            return p
        result = suite.run_suite(self.probe, self.out, invoke=invoke)
        self.assertFalse(result["passed"])
        self.assertEqual([x["failure"] for x in result["checks"] if not x["passed"]],
                         ["missing completion marker", "unexpected standard error"]*2)

    def test_recollect_requires_wrapped_retry_before_completion(self):
        def invoke(cmd, **kwargs):
            p = self.passing(cmd, **kwargs)
            pending = self.report()["pending"]
            if pending["name"] == "recollect":
                marker = next(x[2] for x in suite.CHECKS if x[0] == "recollect")
                p.stdout = marker if pending["mode"] == "default" else marker + "\n" + suite.WRAPPED_RETRY
            return p
        result = suite.run_suite(self.probe, self.out, invoke=invoke)
        self.assertFalse(result["passed"])
        self.assertEqual([x["failure"] for x in result["checks"] if not x["passed"]],
                         ["missing or unordered refill and wrapped retry evidence"] * 2)

    def test_pcm_requires_adjacent_boundary_evidence_before_path(self):
        def invoke(cmd, **kwargs):
            p = self.passing(cmd, **kwargs)
            pending = self.report()["pending"]
            if pending["name"] == "pcm":
                lines = p.stdout.splitlines()
                p.stdout = "\n".join(lines[1:] if pending["mode"] == "default" else [lines[1],lines[0],lines[2]])
            return p
        result = suite.run_suite(self.probe, self.out, invoke=invoke)
        self.assertFalse(result["passed"])
        self.assertEqual([x["failure"] for x in result["checks"] if not x["passed"]],
                         ["missing or unordered adjacent PCM boundary evidence"] * 2)

    def test_pcm_records_only_a_unique_verified_execution_path(self):
        def invoke(cmd, **kwargs):
            p = self.passing(cmd, **kwargs)
            pending = self.report()["pending"]
            if pending["name"] == "pcm":
                if pending["mode"] == "default":
                    p.stdout = "Offline PCM16 path: scalar\n" + p.stdout
                else:
                    p.stdout = p.stdout.replace("Offline PCM16 path: scalar", "Offline PCM16 path: SSE2")
            return p
        result = suite.run_suite(self.probe, self.out, invoke=invoke)
        self.assertFalse(result["passed"])
        pcm = [x for x in result["checks"] if x["name"] == "pcm"]
        self.assertEqual([x["failure"] for x in pcm],
                         ["missing or unordered adjacent PCM boundary evidence","scalar path not verified"])
        self.assertEqual([x["observed_path"] for x in pcm], [None, None])

    def test_clock_requires_catchup_after_completing_baseline_schedule(self):
        def invoke(cmd, **kwargs):
            p = self.passing(cmd, **kwargs)
            pending = self.report()["pending"]
            if pending["name"] == "clock":
                baseline = "[offline-clock-catchup] waits=84376 due_publications=84375 latest_wrap=84375 stop_no_write=1"
                if pending["mode"] == "default":
                    p.stdout = p.stdout.replace(suite.CLOCK_CATCHUP_EVIDENCE, baseline)
                else:
                    p.stdout = baseline + "\n" + p.stdout
            return p
        result = suite.run_suite(self.probe, self.out, invoke=invoke)
        self.assertFalse(result["passed"])
        self.assertEqual([x["failure"] for x in result["checks"] if not x["passed"]],
                         ["missing or unordered clock catch-up evidence"] * 2)

    def test_recollect_rejects_incomplete_or_conflicting_scenario_log(self):
        def invoke(cmd, **kwargs):
            p = self.passing(cmd, **kwargs)
            pending = self.report()["pending"]
            if pending["name"] == "recollect":
                if pending["mode"] == "default":
                    p.stdout = p.stdout.replace(suite.RECOLLECT_EVIDENCE[0] + "\n", "")
                else:
                    p.stdout = "[offline-recollect] first refill unexpectedly accepted\n" + p.stdout
            return p
        result = suite.run_suite(self.probe, self.out, invoke=invoke)
        self.assertFalse(result["passed"])
        self.assertEqual([x["failure"] for x in result["checks"] if not x["passed"]],
                         ["missing or unordered refill and wrapped retry evidence"] * 2)

    def test_ring_requires_rejection_and_completion_in_order(self):
        def invoke(cmd, **kwargs):
            p = self.passing(cmd, **kwargs)
            pending = self.report()["pending"]
            if pending["name"] == "ring":
                if pending["mode"] == "default":
                    p.stdout = p.stdout.splitlines()[-1]
                else:
                    p.stdout += "\n[offline-ring-rejection] unexpected"
            return p
        result = suite.run_suite(self.probe, self.out, invoke=invoke)
        self.assertFalse(result["passed"])
        self.assertEqual([x["failure"] for x in result["checks"] if not x["passed"]],
                         ["missing or conflicting ring rejection evidence"] * 2)

    def test_timeout_preserves_partial_output(self):
        def invoke(cmd, **kwargs):
            if cmd[-1] == "--verify-audio-ring":
                raise subprocess.TimeoutExpired(cmd, kwargs["timeout"], output=b"partial")
            return self.passing(cmd, **kwargs)
        result = suite.run_suite(self.probe, self.out, invoke=invoke)
        self.assertEqual(result["checks"][3]["failure"], "timeout")
        self.assertIn("partial", (self.out / "default-ring.log").read_text("utf-8"))

    def test_keyboard_interrupt_keeps_pending_marker(self):
        def invoke(cmd, **kwargs):
            if cmd[-1] == "--verify-audio-queue":
                raise KeyboardInterrupt
            return self.passing(cmd, **kwargs)
        with self.assertRaises(KeyboardInterrupt):
            suite.run_suite(self.probe, self.out, invoke=invoke)
        result = self.report()
        self.assertFalse(result["complete"])
        self.assertEqual(result["pending"]["name"], "packets")
        self.assertEqual(len(result["checks"]), 1)

    def test_replaced_probe_is_not_started_again(self):
        hits = []
        def invoke(cmd, **kwargs):
            p = self.passing(cmd, **kwargs)
            hits.append(cmd)
            self.probe.write_bytes(b"changed mock, never executed")
            return p
        r = suite.run_suite(self.probe, self.out, invoke=invoke)
        self.assertEqual(len(hits), 1)
        self.assertFalse(r["probe_unchanged"])
        self.assertFalse(r["passed"])
        self.assertEqual(r["blocker"], "probe changed before next check")

    def test_path_selection_rejects_wrong_target_and_report_escape(self):
        self.assertEqual(suite.paths(self.root,self.probe,self.out),(self.probe,self.out))
        other=self.root/".build/d3d12-surface-probe-test.exe"
        other.write_bytes(b"not the audio probe")
        outside=self.root/"audio-pcm-probe-outside.exe"
        outside.write_bytes(b"outside staged folder")
        for p,out in ((other,self.out),(outside,self.out),(self.probe,self.root/"outside")):
            with self.subTest(p=p,out=out), self.assertRaises(ValueError):
                suite.paths(self.root,p,out)

    def test_bad_expected_identity_never_starts_or_creates_report(self):
        for pin in ("0"*64, "0"*12, "", 42):
            with self.subTest(pin=pin), self.assertRaises(ValueError):
                suite.run_suite(self.probe, self.out, expected_sha256=pin,
                                invoke=lambda *a, **kw: self.fail("probe invoked with bad pin"))
            self.assertFalse(self.out.exists())

    def test_checked_identity_and_path_are_recorded_canonically(self):
        pinned=suite.file_sha256(self.probe)
        result=suite.run_suite(self.probe,self.out,expected_sha256=pinned.upper(),
                               expected_default_path="SSE2",invoke=self.passing)
        self.assertTrue(result["passed"])
        self.assertEqual(result["expected_sha256"],pinned)
        self.assertEqual(result["expected_default_path"],"SSE2")
        self.assertFalse(result["device_verified"])

    def test_wrong_default_backend_is_not_a_pass_even_when_scalar_is(self):
        result=suite.run_suite(self.probe,self.out,expected_default_path="scalar",invoke=self.passing)
        self.assertFalse(result["passed"])
        rows=[r for r in result["checks"] if r["name"]=="pcm"]
        self.assertEqual([r["passed"] for r in rows],[False,True])
        self.assertEqual(rows[0]["failure"],"default PCM path does not match scalar")
        self.assertEqual(rows[1]["observed_path"],"scalar")

    def test_unpinned_default_can_be_scalar_in_legacy_mode(self):
        def invoke(cmd, **kwargs):
            p=self.passing(cmd,**kwargs)
            p.stdout=p.stdout.replace("Offline PCM16 path: SSE2", "Offline PCM16 path: scalar")
            return p
        result=suite.run_suite(self.probe,self.out,invoke=invoke)
        self.assertTrue(result["passed"])
        self.assertNotIn("expected_sha256",result)
        self.assertNotIn("expected_default_path",result)
        self.assertEqual([r["observed_path"] for r in result["checks"] if r["name"]=="pcm"],
                         ["scalar","scalar"])

    def test_invalid_default_expectation_never_creates_report(self):
        with self.assertRaises(ValueError):
            suite.run_suite(self.probe,self.out,expected_default_path="automatic",
                            invoke=lambda *a, **kw: self.fail("probe invoked with bad path"))
        self.assertFalse(self.out.exists())

    def test_packets_and_resume_require_exact_scenario_summary(self):
        def invoke(cmd, **kwargs):
            p=self.passing(cmd,**kwargs)
            pending=self.report()["pending"]
            if pending["name"] in ("packets","resume"):
                p.stdout="placeholder"+p.stdout
            return p
        result=suite.run_suite(self.probe,self.out,invoke=invoke)
        self.assertFalse(result["passed"])
        self.assertEqual([r["name"] for r in result["checks"] if not r["passed"]],
                         ["packets","resume"]*2)


    def test_precise_clock_profile_accepts_exact_transcript_in_both_modes(self):
        def invoke(cmd,**kwargs):
            res=self.passing(cmd,**kwargs)
            if self.report()["pending"]["name"]=="clock":
                res.stdout=suite.CLOCK_PHASE_EVIDENCE+"\n"+res.stdout
            return res
        r=suite.run_suite(self.probe,self.out,expected_clock_profile="phase-ns-v2",invoke=invoke)
        self.assertTrue(r["passed"])
        self.assertEqual(r["expected_clock_profile"],"phase-ns-v2")

    def test_precise_clock_profile_does_not_downgrade_on_partial_evidence(self):
        def invoke(cmd,**kwargs):
            res=self.passing(cmd,**kwargs)
            if self.report()["pending"]=={"name":"clock","mode":"scalar","log":"scalar-clock.log"}:
                res.stdout=suite.CLOCK_PHASE_EVIDENCE+"\n"+res.stdout+"\n"+suite.CLOCK_PHASE_EVIDENCE
            return res
        r=suite.run_suite(self.probe,self.out,expected_clock_profile="phase-ns-v2",invoke=invoke)
        self.assertFalse(r["passed"])
        self.assertEqual([q["failure"] for q in r["checks"] if not q["passed"]],
                         ["missing or conflicting precise audio clock phase evidence"]*2)

    def test_invalid_clock_profile_never_starts(self):
        for value in ("",12,"phase-v1"):
            with self.subTest(value=value),self.assertRaises(ValueError):
                suite.run_suite(self.probe,self.out,expected_clock_profile=value,
                                invoke=lambda *a,**kw: self.fail("ran a probe with invalid profile"))
            self.assertFalse(self.out.exists())


if __name__ == "__main__":
    unittest.main()
