"""Exercise read-only joint CPU recovery with inert, temporary project fixtures."""
import json
from pathlib import Path
import subprocess
import unittest
from unittest.mock import patch

import verify_offline_cpu_report as fake
import inspect_joint_cpu_evidence as reader


class JointRecoveryTests(unittest.TestCase):
    def setUp(self):
        self.fixture = fake.JointCpuTests()
        self.fixture.setUp()
        self.addCleanup(self.fixture.doCleanups)
        self.root = self.fixture.root
        self.out = self.fixture.out
        self.path = self.out / "joint-result.json"
        self.report = self.fixture.run_case()
        self.assertTrue(self.report["passed"])

    def read(self):
        with patch.object(subprocess, "run", side_effect=AssertionError("reader started a child")), \
             patch.object(reader.joint, "checkpoint", side_effect=AssertionError("reader wrote a checkpoint")):
            return reader.inspect_joint(self.root, self.path)

    def save(self):
        self.path.write_text(json.dumps(self.report), encoding="utf-8")

    def read_child(self, role):
        return json.loads((self.out/role/"result.json").read_bytes())

    def save_child(self, role, value):
        f = self.out/role/"result.json"
        f.write_text(json.dumps(value), encoding="utf-8")
        self.report["suites"][role]["sha256"]=reader.file_sha256(f)
        self.save()

    def test_complete_report_checked_without_touching_files_or_processes(self):
        files = [p for p in self.root.rglob("*") if p.is_file()]
        before = {p:(p.stat().st_mtime_ns, p.read_bytes()) for p in files}
        r = self.read()
        self.assertEqual(r["state"],"verified joint CPU archive")
        self.assertEqual(r["committed_counts"],{"pointer":3,"audio":12,"preview":4})
        self.assertFalse(r["process_started"] or r["process_check_performed"])
        self.assertEqual(r["process_state"],"not inspected")
        self.assertEqual({p:(p.stat().st_mtime_ns,p.read_bytes()) for p in files},before)
        self.assertEqual(set(files),{p for p in self.root.rglob("*") if p.is_file()})

    def test_parent_pending_does_not_read_present_or_promote_child(self):
        self.report["suites"]={"pointer":self.report["suites"]["pointer"]}
        self.report.update(complete=False,passed=False,launch_attempts=3,
                           pending=dict(role="audio",report=str((self.out/"audio/result.json").relative_to(self.root))))
        self.save()
        real=reader.archive.text
        unused=self.out/"audio/result.json"
        def reject_pending(path):
            if path == unused:
                raise AssertionError("pending child inspected")
            return real(path)
        with patch.object(reader.archive,"text",reject_pending):
            r=self.read()
        self.assertEqual(r["state"],"incomplete; process state unknown")
        self.assertEqual(r["pending_role"],"audio")
        self.assertEqual(r["committed_counts"],{"pointer":3})

    def test_changed_child_summary_is_not_verified(self):
        f=self.out/"preview/result.json"
        f.write_bytes(f.read_bytes()+b"\n")
        r=self.read()
        self.assertEqual(r["state"],"evidence missing or changed")
        self.assertIn("committed result SHA-256 differs", r["issues"][0])

    def test_swapped_preview_parent_roles_are_not_verified(self):
        pins=self.report["artifact_pins"]
        pins["preview-sse2"],pins["preview-scalar-lut"]=pins["preview-scalar-lut"],pins["preview-sse2"]
        self.save()
        r=self.read()
        self.assertEqual(r["state"],"evidence missing or changed")
        self.assertIn("preview child identities differ",r["issues"][0])

    def test_wrong_committed_path_is_rejected_before_looking_outside(self):
        self.report["suites"]["audio"]["report"]="../external/result.json"
        self.save()
        with self.assertRaises(ValueError):
            self.read()

    def test_wrong_artifact_pins_and_claimed_device_proof_are_rejected(self):
        self.report["artifact_pins"]["audio"]["path"]="../audio-pcm-probe-window.exe"
        self.save()
        with self.assertRaises(ValueError):
            self.read()
        self.report["device_verified"]=True
        self.save()
        with self.assertRaisesRegex(ValueError,"offline-only"):
            self.read()

    def test_well_framed_pointer_record_with_matching_but_wrong_hash_is_rejected(self):
        child=self.read_child("pointer")
        case=child["checks"][0]
        fake_stdout="not the project baseline\n"
        log=self.out/"pointer"/case["log"]
        log.write_text("exit_code=0\nfailed=None\n[stdout]\n"+fake_stdout+"\n[stderr]\n\n",encoding="utf-8")
        import hashlib
        case["stdout_sha256"]=hashlib.sha256(fake_stdout.encode()).hexdigest()
        self.save_child("pointer",child)
        r=self.read()
        self.assertEqual(r["state"],"evidence missing or changed")
        self.assertIn("out-of-order baseline evidence",r["issues"][0])


    def test_individually_valid_pointer_repeats_must_keep_the_same_fingerprint(self):
        case=self.fixture
        self.out=case.out=case.out.parent/"repeat-fixture"
        self.path=self.out/"joint-result.json"
        self.report=reader.joint.run_joint(case.root,case.probes,case.out,repeats=2,invoke=case.invoke)
        self.assertTrue(self.report["passed"])
        child=self.read_child("pointer")
        check=next(r for r in child["checks"] if r["trial"]==2 and r["name"]=="cadence")
        log=self.out/"pointer"/check["log"]
        stdout,stderr=reader.archive.committed_output(log.read_text(encoding="utf-8"),0,None)
        changed=stdout.replace("balanced,legacy,2,2,2,1,2,3,2","balanced,legacy,2,2,2,0,2,3,2",1)
        self.assertNotEqual(changed,stdout)
        self.assertIsNone(reader.joint.pointer.evidence_issue("cadence",changed,stderr))
        log.write_text(f"exit_code=0\nfailed=None\n[stdout]\n{changed}\n[stderr]\n{stderr}\n",encoding="utf-8")
        import hashlib
        check["stdout_sha256"]=hashlib.sha256(changed.encode()).hexdigest()
        self.save_child("pointer",child)
        r=self.read()
        self.assertEqual(r["state"],"evidence missing or changed")
        self.assertIn("repeat fingerprint differs",r["issues"][0])

    def test_genuine_recorded_failure_and_contradictory_parent_pass(self):
        case=self.fixture
        # This is a separate inert output with an intentional, valid child failure.
        self.out=case.out=case.out.parent/"recorded-failure"
        self.path=self.out/"joint-result.json"
        self.report=case.run_case(expected_default_audio_path="scalar")
        self.assertTrue(self.report["complete"])
        r=self.read()
        self.assertEqual(r["state"],"recorded joint CPU failure")
        self.assertEqual(r["committed_counts"]["audio"],11)
        self.report["passed"]=True
        self.save()
        with self.assertRaisesRegex(ValueError,"overall pass flag"):
            self.read()

    def test_completed_output_cannot_claim_an_uncommitted_pending_suite(self):
        self.report["pending"]={"role":"audio","report":str((self.out/"audio/result.json").relative_to(self.root))}
        self.save()
        with self.assertRaisesRegex(ValueError,"pending or missing suites"):
            self.read()


    def test_clock_profile_missing_on_either_side_is_a_mismatch_with_matching_sha(self):
        self.report["expected_clock_profile"]="phase-ns-v2"
        self.save()
        result=self.read()
        self.assertIn("profile differs",result["issues"][0])
        del self.report["expected_clock_profile"]
        child=self.read_child("audio")
        child["expected_clock_profile"]="phase-ns-v2"
        self.save_child("audio",child)
        result=self.read()
        self.assertIn("profile differs",result["issues"][0])

    def test_qualified_joint_clock_and_invalid_explicit_null(self):
        case=self.fixture
        self.out=case.out=case.out.parent/"qualified-clock"
        self.path=self.out/"joint-result.json"
        self.report=case.run_case(expected_clock_profile="phase-ns-v2")
        result=self.read()
        self.assertEqual(result["state"],"verified joint CPU archive")
        self.assertEqual(result["expected_clock_profile"],"phase-ns-v2")
        self.report["expected_clock_profile"]=None
        self.save()
        with self.assertRaisesRegex(ValueError,"unsupported audio clock evidence profile"):
            self.read()


if __name__ == "__main__":
    unittest.main()
