"""Offline audio composition report contracts; all processes are faked."""
from pathlib import Path
import json
import os
from unittest.mock import patch
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts/dev"))
import verify_offline_audio_composition as suite
import inspect_offline_cpu_evidence as archive


class CompositionTests(unittest.TestCase):
    def setUp(self):
        t=tempfile.TemporaryDirectory()
        self.addCleanup(t.cleanup)
        self.root=Path(t.name).resolve()
        self.out=self.root/".build/reports/composition"
        self.out.parent.mkdir(parents=True)
        self.probe=self.root/".build/audio-pcm-composition-probe-unit.exe"
        self.probe.write_bytes(b"inert test data")
        self.sha=suite.file_sha256(self.probe)

    def report(self):
        return json.loads((self.out/"result.json").read_bytes())

    def fake(self, cmd, **kwargs):
        state=self.report()
        pending=state["pending"]
        mode=pending["mode"]
        self.assertFalse(state["complete"])
        self.assertEqual(cmd,[str(self.probe),*suite.MODES[mode]])
        self.assertEqual(kwargs["cwd"],self.out/"temp")
        self.assertEqual(kwargs["env"].get("IPA_AUDIO_PCM_FORCE_SCALAR"),"1" if mode=="scalar" else None)
        self.assertEqual(Path(kwargs["env"]["TEMP"]),self.out/"temp")
        return subprocess.CompletedProcess(cmd,0,"\n".join(suite.expected(mode))+"\n","")

    def run_suite(self, **kwargs):
        return suite.run_suite(self.probe,self.out,self.sha,**{"invoke":self.fake,**kwargs})

    def test_two_modes_exact_and_read_only_archive(self):
        with patch.dict(os.environ,{"IPA_AUDIO_PCM_FORCE_SCALAR":"original local setting"}):
            r=self.run_suite()
        self.assertTrue(r["passed"])
        self.assertEqual(r,self.report())
        self.assertEqual(r["completed_internal_cases"],8)
        info=archive.inspect(self.root,self.out/"result.json")
        self.assertEqual(info["state"],"verified CPU archive")
        self.assertEqual(info["passed_checks"],2)
        self.assertFalse(info["process_started"])
        self.assertEqual(info["composition_counts"],dict(planned_mode_checks=2,recorded_mode_checks=2,
                                                        planned_internal_cases=8,recorded_internal_cases=8,
                                                        verified_internal_cases=8))

    def test_wrong_pcm_marker_or_reordered_cases_rejected(self):
        def invoke(cmd, **kwargs):
            reply=self.fake(cmd,**kwargs)
            if self.report()["pending"]["mode"]=="SSE2":
                reply.stdout=reply.stdout.replace("; SSE2 conversion","; scalar conversion")
            else:
                lines=reply.stdout.splitlines()
                lines[0],lines[1]=lines[1],lines[0]
                reply.stdout="\n".join(lines)+"\n"
            return reply
        r=self.run_suite(invoke=invoke)
        self.assertTrue(r["complete"])
        self.assertFalse(r["passed"])
        self.assertEqual(r["completed_internal_cases"],0)

    def test_blank_stderr_rejected_and_visible(self):
        def invoke(cmd,**kwargs):
            p=self.fake(cmd,**kwargs)
            p.stderr="\n"
            return p
        self.assertFalse(self.run_suite(invoke=invoke)["passed"])

    def test_wrong_hash_causes_no_output_and_no_invocation(self):
        with self.assertRaises(ValueError):
            suite.run_suite(self.probe,self.out,"0"*64,invoke=lambda *a,**kw:self.fail("called on wrong hash"))
        self.assertFalse(self.out.exists())

    def test_interrupted_pending_not_completed(self):
        with self.assertRaises(KeyboardInterrupt):
            self.run_suite(invoke=lambda *a,**kw:(_ for _ in ()).throw(KeyboardInterrupt))
        r=self.report()
        self.assertFalse(r["complete"])
        self.assertEqual(r["pending"]["mode"],"SSE2")
        self.assertFalse(r["checks"])

    def test_timeout_keeps_partial_log(self):
        def timeout(*args,**kwargs):
            raise subprocess.TimeoutExpired(args[0],kwargs["timeout"],output=b"partial mock output")
        r=self.run_suite(invoke=timeout)
        self.assertFalse(r["passed"])
        self.assertTrue(r["complete"])
        self.assertIn("partial mock output",(self.out/"SSE2.log").read_text("utf-8"))

    def test_archive_rechecks_meaning_of_success_log(self):
        self.assertTrue(self.run_suite()["passed"])
        log=self.out/"SSE2.log"
        changed=log.read_text("utf-8").replace("scans=2","scans=3",1)
        log.write_text(changed,encoding="utf-8")
        got=archive.inspect(self.root,self.out/"result.json")
        self.assertEqual(got["state"],"evidence missing or changed")
        self.assertEqual(got["composition_counts"]["recorded_internal_cases"],8)
        self.assertIsNone(got["composition_counts"]["verified_internal_cases"])

    def test_mid_suite_probe_change_blocks_next_invocation(self):
        def mutate(cmd,**kwargs):
            reply=self.fake(cmd,**kwargs)
            self.probe.write_bytes(b"changed inert fixture")
            return reply
        r=self.run_suite(invoke=mutate)
        self.assertEqual(len(r["checks"]),1)
        self.assertFalse(r["complete"])
        self.assertFalse(r["passed"])
        self.assertFalse(r["probe_unchanged"])


    def test_partial_only_counts_committed_mode_cases(self):
        def interrupt_second(cmd,**kwargs):
            if self.report()["pending"]["mode"]=="scalar":
                raise KeyboardInterrupt
            return self.fake(cmd,**kwargs)
        with self.assertRaises(KeyboardInterrupt):
            self.run_suite(invoke=interrupt_second)
        info=archive.inspect(self.root,self.out/"result.json")
        self.assertEqual(info["state"],"incomplete; process state unknown")
        self.assertEqual(info["composition_counts"],dict(planned_mode_checks=2,recorded_mode_checks=1,
                                                        planned_internal_cases=8,recorded_internal_cases=4,
                                                        verified_internal_cases=4))

    def test_recorded_start_error_is_not_a_completed_internal_case_or_process_observation(self):
        def could_not_start(*_args,**_kw):
            raise OSError("inert fake fixture")
        result=self.run_suite(invoke=could_not_start)
        self.assertTrue(result["complete"])
        self.assertFalse(result["passed"])
        info=archive.inspect(self.root,self.out/"result.json")
        self.assertEqual(info["state"],"recorded CPU failure")
        self.assertFalse(info["process_started"])
        self.assertEqual(info["composition_counts"]["recorded_mode_checks"],2)
        self.assertEqual(info["composition_counts"]["verified_internal_cases"],0)

    def test_no_device_scope_must_be_explicit(self):
        good=self.run_suite()
        for options in (dict(device_verified=True),dict(product_verified=True),dict(device_verified=None)):
            with self.subTest(options=options):
                changed=dict(good,**options)
                (self.out/"result.json").write_text(json.dumps(changed),encoding="utf-8")
                with self.assertRaisesRegex(ValueError,"not limited to synthetic CPU"):
                    archive.inspect(self.root,self.out/"result.json")


if __name__=="__main__":
    unittest.main()
