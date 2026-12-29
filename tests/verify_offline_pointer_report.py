"""Test the CPU pointer runner with simulated process and file results."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts" / "dev"))
import verify_offline_pointer as suite


class PointerEvidenceTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name).resolve()
        self.probe = self.root / ".build/pointer-motion-probe-test.exe"
        self.out = self.root / ".build/reports/run"
        self.out.parent.mkdir(parents=True)
        self.probe.write_bytes(b"fake candidate, never executed")

    def result(self):
        return json.loads((self.out / "result.json").read_bytes())

    def mock_pass(self, cmd, **kwargs):
        pending = self.result()["pending"]
        mode = pending["name"]
        self.assertFalse(self.result()["complete"])
        self.assertEqual(Path(cmd[0]), self.probe)
        self.assertEqual(kwargs["cwd"], self.probe.parent)
        self.assertEqual(Path(kwargs["env"]["TEMP"]), self.out / "temp")
        if mode == "baseline":
            lines = suite.BASELINE
        else:
            header, candidates, _, tail = suite.CSV[mode]
            cells = "10,8,4,100,200,25,25" if mode == "cadence" else "10,8,0.000000000"
            lines = [header, *(f"{c},{p},{cells}" for c in candidates for p in suite.POLICIES), tail]
        return subprocess.CompletedProcess(cmd, 0, "\n".join(lines)+"\n", "")

    def test_repeats_and_checkpoint(self):
        result = suite.run_suite(self.probe, self.out, invoke=self.mock_pass)
        self.assertEqual(result, self.result())
        self.assertTrue(result["passed"])
        self.assertEqual(result["planned_checks"], 9)
        self.assertEqual([(q["trial"],q["name"],q["argument"]) for q in result["checks"]],
                         [(i,n,list(a)) for i in range(1,4) for n,a in suite.CHECKS])
        self.assertIsNone(result["pending"])
        self.assertEqual(len(list(self.out.glob("*.log"))),9)

    def test_mixed_or_incomplete_output_is_not_a_pass(self):
        def invoke(cmd, **kwargs):
            p = self.mock_pass(cmd, **kwargs)
            mode = self.result()["pending"]["name"]
            if mode == "baseline":
                p.stdout = suite.BASELINE[-2]+"\n"+p.stdout
            if mode == "cadence":
                lines = p.stdout.splitlines()
                p.stdout = "\n".join([lines[0], *lines[2:]])
            if mode == "fidelity":
                p.stdout = p.stdout.replace("0.000000000","nan",1)
            return p
        result = suite.run_suite(self.probe, self.out, repeats=1, invoke=invoke)
        self.assertFalse(result["passed"])
        self.assertEqual([q["failure"] for q in result["checks"]],
                         ["missing, conflicting or out-of-order baseline evidence",
                          "missing or out-of-order timing/trajectory evidence","invalid pointer CSV metrics"])

    def test_timeout_cannot_pass_with_a_complete_log(self):
        def invoke(cmd, **kwargs):
            p = self.mock_pass(cmd, **kwargs)
            if not cmd[1:]:
                raise subprocess.TimeoutExpired(cmd, kwargs["timeout"], output=p.stdout)
            return p
        result = suite.run_suite(self.probe, self.out, repeats=1, invoke=invoke)
        self.assertFalse(result["passed"])
        self.assertEqual(result["checks"][0]["failure"], "process timeout")
        self.assertIn(suite.BASELINE[-1], (self.out / "1-baseline.log").read_text(encoding="utf-8"))

    def test_valid_but_inconsistent_repeat_is_not_a_pass(self):
        def invoke(cmd, **kwargs):
            p = self.mock_pass(cmd, **kwargs)
            pending = self.result()["pending"]
            if pending["trial"] == 2 and pending["name"] == "cadence":
                p.stdout = p.stdout.replace(",100,200,",",100,201,",1)
            return p
        result = suite.run_suite(self.probe, self.out, repeats=2, invoke=invoke)
        self.assertFalse(result["passed"])
        self.assertEqual([q["failure"] for q in result["checks"] if q["failure"]],
                         ["synthetic output changed across repeats"])

    def test_mutated_probe_is_not_started_again(self):
        calls = []
        def invoke(cmd, **kwargs):
            p = self.mock_pass(cmd, **kwargs)
            calls.append(cmd)
            self.probe.write_bytes(b"changed fake, not executed")
            return p
        result = suite.run_suite(self.probe, self.out, invoke=invoke)
        self.assertEqual(len(calls),1)
        self.assertFalse(result["passed"])
        self.assertFalse(result["probe_unchanged"])

    def test_last_probe_mutation_keeps_run_nonpassing(self):
        def invoke(cmd, **kwargs):
            p = self.mock_pass(cmd, **kwargs)
            if self.result()["pending"]["name"] == "fidelity":
                self.probe.write_bytes(b"last fake mutation, never executed")
            return p
        result = suite.run_suite(self.probe, self.out, repeats=1, invoke=invoke)
        self.assertEqual(len(result["checks"]),3)
        self.assertFalse(result["passed"])
        self.assertFalse(result["probe_unchanged"])

    def test_digest_and_paths_before_running(self):
        self.assertEqual(suite.project_paths(self.root,self.probe,self.out,probe_prefix="pointer-motion-probe"),
                         (self.probe,self.out))
        wrong = self.probe.with_name("audio-pcm-probe-test.exe")
        wrong.write_bytes(b"wrong fake candidate")
        for probe,out in ((wrong,self.out),(self.probe,self.root/"wrong-output")):
            with self.subTest(probe=probe,out=out), self.assertRaises(ValueError):
                suite.project_paths(self.root,probe,out,probe_prefix="pointer-motion-probe")
        with self.assertRaises(ValueError):
            suite.run_suite(self.probe, self.out, expected_sha256="0"*64, invoke=self.mock_pass)
        self.assertFalse(self.out.exists())
        self.out.mkdir()
        with self.assertRaises(FileExistsError):
            suite.run_suite(self.probe, self.out, invoke=self.mock_pass)
        self.assertEqual(list(self.out.iterdir()),[])


if __name__ == "__main__":
    unittest.main()
