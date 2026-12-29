"""Unit tests using only file fixtures; no child process or devices."""
import json
import hashlib
import stat
from types import SimpleNamespace
from unittest.mock import patch
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0,str(Path(__file__).resolve().parents[1]/"scripts"/"dev"))
import inspect_offline_cpu_evidence as suite


class RecoveryTests(unittest.TestCase):
    def setUp(self):
        scratch=tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root=Path(scratch.name).resolve()
        self.build=self.root/".build"
        self.path=self.build/"reports/r/result.json"
        self.path.parent.mkdir(parents=True)
        self.executable=self.build/"pointer-motion-probe-fixture.exe"
        self.executable.write_bytes(b"non-executable file fixture")
        self.report=dict(schema=1,suite="offline-pointer",repeats=1,planned_checks=3,
                         complete=True,passed=True,pending=None,probe_unchanged=True,
                         probe_path=str(self.executable),sha256=suite.file_sha256(self.executable),checks=[])
        for plan in suite.plan(self.report):
            self.report["checks"].append(dict(plan,exit_code=0,passed=True,failure=None,
                                              stdout_sha256=hashlib.sha256(b"mock\n").hexdigest()))
            self.log(plan,"mock\n")

    def log(self, case, stdout, stderr="", code=0, failure=None):
        (self.path.parent/case["log"]).write_text(
            f"exit_code={code}\nfailed={failure}\n[stdout]\n{stdout}\n[stderr]\n{stderr}\n",
            encoding="utf-8")

    def audio_fixture(self, default_path="SSE2", *, pinned=False):
        executable=self.build/"audio-pcm-probe-fixture.exe"
        executable.write_bytes(b"audio file fixture; no executable code")
        report=dict(schema=1,suite="offline-audio",planned_checks=12,complete=True,
                    passed=True,pending=None,probe_unchanged=True,probe_path=str(executable),
                    sha256=suite.file_sha256(executable),checks=[])
        if pinned:
            report.update(expected_sha256=report["sha256"],expected_default_path=default_path)
        for case in suite.plan(report):
            row=dict(case,exit_code=0,failure=None,passed=True)
            name=case["name"]
            marker=suite.audio.MARKERS[name]
            if name=="pcm":
                path="scalar" if case["mode"]=="scalar" else default_path
                row["observed_path"]=path
                lines=(suite.audio.PCM_BOUNDARY_EVIDENCE,f"Offline PCM16 path: {path}",marker)
            elif name=="ring": lines=(suite.audio.RING_REJECTION_EVIDENCE,marker)
            elif name=="clock": lines=(suite.audio.CLOCK_CATCHUP_EVIDENCE,marker)
            elif name=="recollect": lines=(*suite.audio.RECOLLECT_EVIDENCE,marker)
            else: lines=(marker,)
            self.log(case,"\n".join(lines)+"\n")
            report["checks"].append(row)
        self.report=report

    def preview_fixture(self):
        probes={}
        for v in suite.preview.VARIANTS:
            executable=self.build/f"frame-preview-cpu-probe-{v}-fixture.exe"
            executable.write_text(f"{v} plain fixture; not executable",encoding="utf-8")
            probes[v]=dict(path=str(executable),sha256=suite.file_sha256(executable))
        report=dict(schema=1,suite="offline-CPU-preview",probes=probes,repeats=1,planned_checks=4,
                    complete=True,passed=True,pending=None,probes_unchanged=True,checks=[])
        for case in suite.plan(report):
            row=dict(case,exit_code=0,failure=None,passed=True)
            lines=(suite.preview.FORMATS if case["check"]=="formats"
                   else (suite.preview.expected_path(case["variant"]), suite.preview.PATH_FINISH))
            self.log(case,"\n".join(lines)+"\n")
            report["checks"].append(row)
        self.report=report

    def inspect(self):
        self.path.write_text(json.dumps(self.report),encoding="utf-8")
        return suite.inspect(self.root,self.path)

    def test_verified_archive_not_a_process_or_product_pass(self):
        result=self.inspect()
        self.assertEqual(result["state"],"verified CPU archive")
        self.assertFalse(result["process_started"])
        self.assertEqual(result["passed_checks"],3)

    def test_interrupt_reports_pending_without_running_claim(self):
        previous=self.report["checks"].pop()
        plan=suite.plan(self.report)
        self.report.update(complete=False,passed=False,pending=plan[-1])
        r=self.inspect()
        self.assertEqual(r["state"],"incomplete; process state unknown")
        self.assertEqual(r["pending_log"],previous["log"])
        self.assertEqual(r["recorded_checks"],2)
        self.assertFalse(r["process_started"])

    def test_recorded_failure_distinct_from_incomplete(self):
        row=self.report["checks"][0]
        row.update(exit_code=2,passed=False,failure="nonzero exit")
        self.log(row,"","mock rejected",2,"nonzero exit")
        self.report["passed"]=False
        self.assertEqual(self.inspect()["state"],"recorded CPU failure")

    def test_missing_log_and_changed_artifact_are_evidence_problem(self):
        (self.path.parent/self.report["checks"][0]["log"]).unlink()
        self.executable.write_bytes(b"altered staged-only file fixture")
        result=self.inspect()
        self.assertEqual(result["state"],"evidence missing or changed")
        self.assertEqual(len(result["issues"]),2)

    def test_truncated_log_and_pass_flag_inconsistency(self):
        row=self.report["checks"][1]
        (self.path.parent/row["log"]).write_text("exit_code=0\nfailed=None\n[stdout]\npartial",encoding="utf-8")
        self.assertEqual(self.inspect()["state"],"evidence missing or changed")
        self.report["passed"]=False
        with self.assertRaises(ValueError):
            self.inspect()

    def test_outside_artifact_or_wrong_log_not_read(self):
        outside=self.root/"pointer-motion-probe-other.exe"
        outside.write_bytes(b"other file fixture, not read by inspector")
        with self.assertRaises(ValueError):
            suite.inspect(self.root,self.root/"result.json")
        self.report["probe_path"]=str(outside)
        with self.assertRaises(ValueError):
            self.inspect()
        self.report["probe_path"]=str(self.executable)
        self.report["checks"][0]["log"]="../some-other.log"
        with self.assertRaises(ValueError):
            self.inspect()

    def test_correct_log_name_reparse_is_not_followed_or_opened(self):
        log=self.path.parent/self.report["checks"][0]["log"]
        original=Path.lstat
        def metadata(path):
            if path==log:
                return SimpleNamespace(st_mode=stat.S_IFREG,st_file_attributes=stat.FILE_ATTRIBUTE_REPARSE_POINT)
            return original(path)
        real_text=suite.text
        def not_link(path):
            if path==log:
                self.fail("untrusted log target opened")
            return real_text(path)
        with patch.object(Path,"lstat",metadata),patch.object(suite,"text",not_link),self.assertRaises(ValueError):
            self.inspect()

    def test_pointer_stdout_changed_without_changing_status_is_visible(self):
        self.log(self.report["checks"][1],"changed\n")
        self.assertEqual(self.inspect()["state"],"evidence missing or changed")

    def test_reserved_device_component_rejected_before_access(self):
        bad=self.path.parent/"NUL"/"result.json"
        with self.assertRaises(ValueError):
            suite.bounded(bad,self.path.parent)

    def test_unsupported_report_is_not_inferred(self):
        self.report["suite"]="interactive"
        with self.assertRaises(ValueError):
            self.inspect()

    def test_audio_legacy_plan_and_exact_archived_output(self):
        self.audio_fixture("scalar")
        self.assertNotIn("expected_default_path",self.report)
        self.assertEqual(self.inspect()["state"],"verified CPU archive")
        case=self.report["checks"][1]
        self.log(case,"nonempty but not its scenario summary\n")
        r=self.inspect()
        self.assertEqual(r["state"],"evidence missing or changed")
        self.assertIn(case["log"],r["issues"][0])

    def test_audio_pinned_path_and_log_json_must_agree(self):
        self.audio_fixture(pinned=True)
        self.assertEqual(self.inspect()["state"],"verified CPU archive")
        case=self.report["checks"][0]
        case["observed_path"]="scalar"
        r=self.inspect()
        self.assertIn("saved PCM path differs",r["issues"][0])
        self.log(case,"\n".join((suite.audio.PCM_BOUNDARY_EVIDENCE,"Offline PCM16 path: scalar",
                                  suite.audio.MARKERS["pcm"]))+"\n")
        r=self.inspect()
        self.assertIn("default PCM path does not match SSE2",r["issues"][0])

    def test_audio_invalid_expectation_is_not_equivalent_to_absent(self):
        self.audio_fixture(pinned=True)
        valid=self.report.copy()
        for field,value in (("expected_sha256",None),("expected_sha256","0"*64),
                            ("expected_sha256",valid["sha256"].upper()),
                            ("expected_default_path",None),("expected_default_path","Auto")):
            with self.subTest(field=field,value=value):
                self.report=dict(valid)
                self.report[field]=value
                with self.assertRaises(ValueError):
                    self.inspect()

    def test_preview_role_marker_and_blank_stderr_are_revalidated(self):
        self.preview_fixture()
        self.assertEqual(self.inspect()["state"],"verified CPU archive")
        path=self.report["checks"][1]
        self.log(path,suite.preview.expected_path("scalar-lut")+"\n"+suite.preview.PATH_FINISH+"\n")
        formats=self.report["checks"][2]
        self.log(formats,"\n".join(suite.preview.FORMATS)+"\n","\n")
        r=self.inspect()
        self.assertEqual(r["state"],"evidence missing or changed")
        self.assertEqual(len(r["issues"]),2)
        self.assertIn("wrong CPU path",r["issues"][0])
        self.assertIn("unexpected standard error",r["issues"][1])

    def test_audio_failed_or_pending_does_not_require_a_pass_marker(self):
        self.audio_fixture(pinned=True)
        case=self.report["checks"][0]
        case.update(exit_code=None,failure="timeout",passed=False,observed_path=None)
        self.log(case,"partial child output\n","",None,"timeout")
        self.report["passed"]=False
        self.assertEqual(self.inspect()["state"],"recorded CPU failure")
        pending=self.report["checks"].pop()
        (self.path.parent/pending["log"]).unlink()
        self.report.update(complete=False,pending={k:pending[k] for k in ("name","mode","log")})
        r=self.inspect()
        self.assertEqual(r["state"],"incomplete; process state unknown")
        self.assertFalse(r["process_started"])

    def test_committed_output_preserves_real_stderr_newlines(self):
        real="exit_code=0\nfailed=None\n[stdout]\nstdout\n\n[stderr]\n\n\n"
        self.assertEqual(suite.committed_output(real,0,None),("stdout\n","\n"))
        with self.assertRaises(ValueError):
            suite.committed_output(real+"[stderr]\n",0,None)


    def test_clock_profile_exact_only_when_explicitly_required(self):
        self.audio_fixture(pinned=True)
        cases=[r for r in self.report["checks"] if r["name"]=="clock"]
        self.assertEqual(self.inspect()["state"],"verified CPU archive")
        a=suite.audio
        lines=(a.CLOCK_PHASE_EVIDENCE,a.CLOCK_CATCHUP_EVIDENCE,a.MARKERS["clock"])
        for case in cases:
            self.log(case,"\n".join(lines)+"\n")
        result=self.inspect()
        self.assertEqual(result["state"],"verified CPU archive")
        self.assertIsNone(result["expected_clock_profile"])
        self.report["expected_clock_profile"]="phase-ns-v2"
        self.assertEqual(self.inspect()["expected_clock_profile"],"phase-ns-v2")
        self.log(cases[1],"\n".join((lines[1],lines[0],lines[2]))+"\n")
        result=self.inspect()
        self.assertEqual(result["state"],"evidence missing or changed")
        self.assertIn("phase evidence",result["issues"][0])

    def test_invalid_archive_clock_profile_cannot_be_treated_as_legacy(self):
        self.audio_fixture()
        for value in (None,"",[],12,"phase-v1"):
            with self.subTest(value=value):
                self.report["expected_clock_profile"]=value
                with self.assertRaisesRegex(ValueError,"unsupported audio clock evidence profile"):
                    self.inspect()


if __name__=="__main__":
    unittest.main()
