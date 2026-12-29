"""Unit tests for dual-probe CPU evidence. No child executable is run."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0,str(Path(__file__).resolve().parents[1]/"scripts"/"dev"))
import verify_offline_preview_cpu as suite


class PreviewEvidenceTests(unittest.TestCase):
    def setUp(self):
        t=tempfile.TemporaryDirectory()
        self.addCleanup(t.cleanup)
        self.root=Path(t.name).resolve()
        self.build=self.root/".build"
        self.out=self.build/"reports/run"
        self.out.parent.mkdir(parents=True)
        self.probes={}
        for mode,tag in (("sse2","default"),("scalar-lut","forced")):
            p=self.build/f"frame-preview-cpu-probe-{tag}.exe"
            p.write_bytes(tag.encode())
            self.probes[mode]=(p,suite.file_sha256(p))

    def report(self):
        return json.loads((self.out/"result.json").read_bytes())

    def passing(self,cmd,**kwargs):
        current=self.report()["pending"]
        variant=current["variant"]
        probe,_=self.probes[variant]
        self.assertFalse(self.report()["complete"])
        self.assertEqual(Path(cmd[0]),probe)
        self.assertEqual(kwargs["cwd"],self.out/"temp"/variant)
        for name in ("TEMP","TMP","TMPDIR"):
            self.assertEqual(Path(kwargs["env"][name]),kwargs["cwd"])
        rows=suite.FORMATS if current["check"]=="formats" else (suite.expected_path(variant),suite.PATH_FINISH)
        return subprocess.CompletedProcess(cmd,0,"\n".join(rows)+"\n","")

    def test_two_distinct_exact_proofs_and_log_checkpoints(self):
        report=suite.run_suite(self.probes,self.out,invoke=self.passing)
        self.assertEqual(report,self.report())
        self.assertTrue(report["passed"])
        self.assertTrue(report["probes_unchanged"])
        self.assertEqual(len(report["checks"]),12)
        self.assertEqual(len(list(self.out.glob("*.log"))),12)
        self.assertFalse(report["device_verified"])
        self.assertIsNone(report["pending"])
        for mode in suite.VARIANTS:
            self.assertEqual([(x["trial"],x["argument"]) for x in report["checks"] if x["variant"]==mode],
                             [(i,list(a)) for i in range(1,4) for _,a in suite.MODES])

    def test_wrong_path_proof_cannot_pass_same_format_output(self):
        def invoke(cmd,**kwargs):
            p=self.passing(cmd,**kwargs)
            state=self.report()["pending"]
            if state["variant"]=="scalar-lut" and state["check"]=="path":
                p.stdout=p.stdout.replace("path=scalar-lut","path=sse2")
            return p
        result=suite.run_suite(self.probes,self.out,repeats=1,invoke=invoke)
        self.assertFalse(result["passed"])
        self.assertEqual([x["variant"] for x in result["checks"] if not x["passed"]],["scalar-lut"])

    def test_reports_require_unmixed_full_proof(self):
        def invoke(cmd,**kwargs):
            p=self.passing(cmd,**kwargs)
            state=self.report()["pending"]
            if state["check"]=="path":
                p.stdout=suite.expected_path("scalar-lut")+"\n"+p.stdout
            elif state["variant"]=="sse2":
                p.stdout="\n".join(p.stdout.splitlines()[1:])
            return p
        result=suite.run_suite(self.probes,self.out,repeats=1,invoke=invoke)
        self.assertFalse(result["passed"])
        self.assertEqual([x["failure"] for x in result["checks"] if not x["passed"]],
                         ["unexpected format or wrong CPU path evidence"]*3)

    def test_full_stdio_on_timeout_does_not_pass(self):
        def invoke(cmd,**kwargs):
            p=self.passing(cmd,**kwargs)
            if not cmd[1:]:
                raise subprocess.TimeoutExpired(cmd,kwargs["timeout"],output=p.stdout)
            return p
        result=suite.run_suite(self.probes,self.out,repeats=1,invoke=invoke)
        self.assertFalse(result["passed"])
        self.assertEqual(len([q for q in result["checks"] if q["failure"]=="process timeout"]),2)
        self.assertIn(suite.FORMATS[-1],(self.out/"sse2-1-formats.log").read_text("utf-8"))

    def test_changing_unstarted_variant_blocks_the_remaining_matrix(self):
        calls=[]
        def invoke(cmd,**kwargs):
            p=self.passing(cmd,**kwargs)
            calls.append(cmd)
            self.probes["scalar-lut"][0].write_bytes(b"changed mock, never executed")
            return p
        result=suite.run_suite(self.probes,self.out,repeats=1,invoke=invoke)
        self.assertEqual(len(calls),1)
        self.assertFalse(result["passed"])
        self.assertFalse(result["probes_unchanged"])

    def test_change_at_final_check_cannot_pass(self):
        def invoke(cmd,**kwargs):
            p=self.passing(cmd,**kwargs)
            state=self.report()["pending"]
            if state["variant"]=="scalar-lut" and state["check"]=="path":
                self.probes["sse2"][0].write_bytes(b"changed at last result")
            return p
        result=suite.run_suite(self.probes,self.out,repeats=1,invoke=invoke)
        self.assertEqual(len(result["checks"]),4)
        self.assertFalse(result["passed"])
        self.assertFalse(result["probes_unchanged"])

    def test_identity_checks_happen_before_any_launch(self):
        a=self.probes["sse2"]
        b=self.probes["scalar-lut"]
        for probes in ({"sse2":a,"scalar-lut":a}, {"sse2":a,"scalar-lut":(b[0],a[1])},
                       {"sse2":(a[0],"0"*64),"scalar-lut":b},
                       {"sse2":(b[0],a[1]),"scalar-lut":(a[0],b[1])}):
            with self.subTest(probes=probes), self.assertRaises(ValueError):
                suite.run_suite(probes,self.out,invoke=self.passing)
            self.assertFalse(self.out.exists())
        with self.assertRaises(ValueError):
            suite.project_paths(self.root,a[0],self.root/"elsewhere",probe_prefix="frame-preview-cpu-probe")
        with self.assertRaises(FileExistsError):
            self.out.mkdir()
            suite.run_suite(self.probes,self.out,invoke=self.passing)
        self.assertEqual(list(self.out.iterdir()),[])


if __name__=="__main__":
    unittest.main()
