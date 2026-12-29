"""Exercise host probe evidence and interruption without running graphics."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts" / "dev"))
import verify_host_graphics as suite


class HostGraphicsReportTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.reports = self.root / ".build/reports"
        self.reports.mkdir(parents=True)
        self.probe = self.root / ".build/d3d12-surface-probe-test.exe"
        self.probe.write_bytes(b"fixture")
        self.out = self.reports / "r1"
        self.scope = patch.object(suite, "CHECKS", (("first", ("--first",), "ready first"),
                                                  ("second", ("--second",), "ready second")))
        self.scope.start()
        self.addCleanup(self.scope.stop)

    def read_report(self):
        return json.loads((self.out / "result.json").read_bytes())

    def passing(self, cmd, **kwargs):
        self.assertEqual(Path(cmd[0]), self.probe)
        self.assertEqual(kwargs["cwd"], self.probe.parent)
        self.assertEqual(Path(kwargs["env"]["TMP"]), self.out / "temp")
        arg = cmd[-1].removeprefix("--")
        self.assertEqual(self.read_report()["pending"]["name"], arg)
        self.assertFalse(self.read_report()["complete"])
        return subprocess.CompletedProcess(cmd, 0, "ready " + arg, "")

    def test_checkpoint_before_and_after_each_run(self):
        devices = []
        def invoke(cmd, **kwargs):
            devices.append(kwargs["env"].get("IPA_D3D12_WARP"))
            return self.passing(cmd, **kwargs)
        res = suite.run_suite(self.probe, self.out, ("warp", "default"), invoke=invoke, check_busy=lambda: [])
        self.assertEqual(devices, ["1", "1", None, None])
        self.assertTrue(res["passed"])
        self.assertEqual(res, self.read_report())
        self.assertTrue(res["probe_unchanged"])
        self.assertEqual(list(self.out.glob("*.tmp")), [])
        self.assertEqual(len(list(self.out.glob("*.log"))), 4)

    def test_skipped_device_not_reported_as_passing(self):
        res = suite.run_suite(self.probe, self.out, ("warp","default"), invoke=self.passing,
                              check_busy=lambda: ["ipastudio.exe"])
        self.assertEqual(len(res["checks"]), 2)
        self.assertTrue(res["complete"])
        self.assertFalse(res["passed"])
        self.assertEqual(res["skipped"][0]["device"], "default")

    def test_timeout_and_empty_success_are_evidence_failures(self):
        def invoke(cmd, **kwargs):
            if cmd[-1] == "--first":
                raise subprocess.TimeoutExpired(cmd, kwargs["timeout"], output=b"partial")
            return subprocess.CompletedProcess(cmd, 0, "", "")
        res = suite.run_suite(self.probe, self.out, ("warp",), invoke=invoke)
        self.assertFalse(res["passed"])
        self.assertEqual([e["failure"] for e in res["checks"]], ["timeout", "missing completion marker"])
        self.assertIn("partial", (self.out/"warp-first.log").read_text())

    def test_interruption_leaves_last_check_and_in_progress_marker(self):
        def invoke(cmd, **kwargs):
            if cmd[-1] == "--second":
                raise KeyboardInterrupt
            return self.passing(cmd, **kwargs)
        with self.assertRaises(KeyboardInterrupt):
            suite.run_suite(self.probe, self.out, ("warp",), invoke=invoke)
        res = self.read_report()
        self.assertFalse(res["complete"])
        self.assertFalse(res["passed"])
        self.assertEqual(res["pending"]["name"], "second")
        self.assertEqual([e["name"] for e in res["checks"]], ["first"])
        self.assertIn("interrupted_utc", res)

    def test_opt_in_software_growth_is_counted_and_runs_last(self):
        name, argument, marker = suite.SOFTWARE_GROWTH
        def invoke(cmd, **kwargs):
            if cmd[-1] == argument[0]:
                self.assertEqual(self.read_report()["pending"]["name"], name)
                return subprocess.CompletedProcess(cmd, 0, marker, "")
            return self.passing(cmd, **kwargs)
        res = suite.run_suite(self.probe, self.out, ("warp",), invoke=invoke, software_growth=True)
        self.assertTrue(res["passed"])
        self.assertTrue(res["software_growth"])
        self.assertEqual(res["planned_checks"], 3)
        self.assertEqual([entry["name"] for entry in res["checks"]], ["first", "second", name])

    def test_candidate_graphics_includes_growth_once(self):
        optional = (suite.SOFTWARE_GROWTH, *suite.CANDIDATE_GRAPHICS)
        flags = {args[0]: (name, marker) for name, args, marker in optional}
        def invoke(cmd, **kwargs):
            if cmd[-1] not in flags:
                return self.passing(cmd, **kwargs)
            name, marker = flags[cmd[-1]]
            self.assertEqual(self.read_report()["pending"]["name"], name)
            return subprocess.CompletedProcess(cmd, 0, marker, "")
        res = suite.run_suite(self.probe, self.out, ("warp",), invoke=invoke,
                              software_growth=True, candidate_graphics=True)
        self.assertTrue(res["passed"])
        self.assertTrue(res["candidate_graphics"])
        self.assertTrue(res["software_growth"])
        self.assertEqual(res["planned_checks"], 2 + len(optional))
        self.assertEqual([c["name"] for c in res["checks"]].count("software-growth"), 1)
        self.assertEqual([c["name"] for c in res["checks"]][-16:],
                         ["metal-mipmap-content", "metal-mipmap-order", "metal-release", "metal-release-threads",
                          "metal-array-mipmap-content",
                          "metal-array-mipmap-policy", "metal-volume-mipmap-content", "metal-volume-mipmap-order",
                          "metal-1d-uav", "metal-fp16-resolve", "metal-depth-to-shared", "metal-depth-to-private",
                          "metal-stencil-to-shared", "metal-stencil-to-private", "metal-volume-padded-blits",
                          "metal-present-coordinator"])
        self.assertEqual([entry["argument"] for entry in res["checks"][-14:-12]],
                         [["--verify-metal-release-after-upload"], ["--verify-metal-release-threads"]])
        self.assertEqual([entry["argument"] for entry in res["checks"][-8:]],
                         [["--verify-metal-1d-uav"], ["--verify-metal-fp16-resolve"], ["--verify-metal-depth-to-shared"],
                          ["--verify-metal-depth-to-private"], ["--verify-metal-stencil-to-shared"],
                          ["--verify-metal-stencil-to-private"], ["--verify-metal-volume-padded-blits"],
                          ["--verify-metal-present-coordinator"]])

    def test_debug_validation_error_fails_even_with_marker(self):
        def invoke(cmd, **kwargs):
            observed = self.passing(cmd, **kwargs)
            self.assertEqual(kwargs["env"]["IPA_D3D12_DEBUG"], "1")
            if cmd[-1] == "--first":
                observed.stderr = "[D3D12] error 987: synthetic validation error"
            return observed
        res = suite.run_suite(self.probe, self.out, ("warp",), invoke=invoke, debug_layer=True)
        self.assertTrue(res["debug_layer"])
        self.assertTrue(res["complete"])
        self.assertFalse(res["passed"])
        self.assertEqual(res["checks"][0]["failure"], "D3D12 validation error")
        self.assertTrue(res["checks"][1]["passed"])

    def test_mismatched_version_is_not_a_pass(self):
        def invoke(cmd, **kwargs):
            proc = self.passing(cmd, **kwargs)
            self.probe.write_bytes(b"modified")
            return proc
        res = suite.run_suite(self.probe, self.out, ("warp",), invoke=invoke)
        self.assertFalse(res["probe_unchanged"])
        self.assertFalse(res["passed"])

    _SOFTWARE = "--verify-hidden-hwnd-software-resize"
    _METAL = "--verify-hidden-hwnd-metal-snapshots"
    _COORDINATOR = "--verify-hidden-metal-coordinator"
    _STDOUT = {
        _SOFTWARE: (
            "[hidden-surface] before-first empty=1",
            "[hidden-surface] first width=37 height=19",
            "[hidden-surface] after-logical-shrink-before-next width=37 height=19",
            "[hidden-surface] after-shrink width=17 height=11",
            "[hidden-surface] after-capacity-grow-before-next empty=1",
            "[hidden-surface] after-grow width=43 height=21",
            "Owned hidden HWND software resize: 5 frames, retained pixels, "
            "dimensions and retirement verified; visible=0",
        ),
        _METAL: (
            "[hidden-metal] frozen-red mode=capture visible=0",
            "[hidden-metal] second-queue-green mode=deferred visible=0",
            "[hidden-metal] frozen-red-again mode=deferred visible=0",
            "Owned hidden HWND Metal snapshots: 3 GPU frames, "
            "two queues and frozen pixels verified; visible=0",
        ),
        _COORDINATOR: (
            "[metal-hidden-coordinator] red-first 64x48 mode=capture pixels=3072",
            "[metal-hidden-coordinator] green-second-queue 32x24 mode=deferred pixels=768",
            "[metal-hidden-coordinator] restore-plus-overlay 64x48 mode=deferred pixels=3072",
            "[metal-hidden-coordinator] restore-without-overlay 32x24 mode=capture pixels=768",
            "Owned hidden Metal coordinator: 4 frames, stable attached swap chain, restore and capture verified; visible=0",
        ),
    }

    def hidden_result(self, cmd, **kwargs):
        self.assertEqual(Path(cmd[0]), self.probe)
        self.assertEqual(kwargs["cwd"], self.probe.parent)
        self.assertEqual(self.read_report()["pending"]["log"].removesuffix(".log"),
                         f"warp-{cmd[-1].removeprefix('--verify-')}")
        stderr = "[capture] surface has no retained presentation\n" * 2 if cmd[-1] == self._SOFTWARE else ""
        return subprocess.CompletedProcess(cmd, 0, "\n".join(self._STDOUT[cmd[-1]]) + "\n", stderr)

    def test_hidden_hwnd_selects_only_the_three_owned_paths(self):
        data = suite.run_suite(self.probe, self.out, ("warp",), invoke=self.hidden_result,
                               hidden_hwnd_integration=True)
        self.assertEqual(data, self.read_report())
        self.assertTrue(data["passed"])
        self.assertTrue(data["probe_unchanged"])
        self.assertTrue(data["hidden_hwnd_integration"])
        self.assertEqual(data["planned_checks"], 3)
        self.assertEqual([c["argument"] for c in data["checks"]], [[self._SOFTWARE], [self._METAL], [self._COORDINATOR]])

    def test_hidden_hwnd_rejects_out_of_order_and_debug_errors(self):
        def invoke(cmd, **kwargs):
            sub = self.hidden_result(cmd, **kwargs)
            if cmd[-1] in (self._SOFTWARE,self._COORDINATOR):
                lines = sub.stdout.splitlines()
                lines[1], lines[2] = lines[2], lines[1]
                sub.stdout = "\n".join(lines)
            else:
                sub.stderr = "[D3D12] error 987: synthetic validation error"
            return sub
        data = suite.run_suite(self.probe, self.out, ("warp",), invoke=invoke, hidden_hwnd_integration=True)
        self.assertFalse(data["passed"])
        self.assertEqual([c["failure"] for c in data["checks"]],
                         ["hidden HWND milestones missing or out of order", "D3D12 validation error",
                          "hidden HWND milestones missing or out of order"])

    def test_hidden_hwnd_completion_must_follow_milestones(self):
        def invoke(cmd, **kwargs):
            sub = self.hidden_result(cmd, **kwargs)
            lines = sub.stdout.splitlines()
            sub.stdout = "\n".join((lines[-1], *lines[:-1]))
            return sub
        data = suite.run_suite(self.probe, self.out, ("warp",), invoke=invoke, hidden_hwnd_integration=True)
        self.assertFalse(data["passed"])
        self.assertTrue(data["complete"])
        self.assertEqual([c["failure"] for c in data["checks"]],
                         ["hidden HWND milestones missing or out of order"] * 3)

    def test_hidden_hwnd_rejects_same_complete_logs_if_last_run_mutates_probe(self):
        def invoke(cmd, **kwargs):
            sub = self.hidden_result(cmd, **kwargs)
            if cmd[-1] == self._COORDINATOR:
                self.probe.write_bytes(b"changed mock after last invocation")
            return sub
        data = suite.run_suite(self.probe, self.out, ("warp",), invoke=invoke, hidden_hwnd_integration=True)
        self.assertTrue(data["complete"])
        self.assertTrue(all(c["passed"] for c in data["checks"]))
        self.assertFalse(data["passed"])
        self.assertFalse(data["probe_unchanged"])
        self.assertEqual(data["blocker"], "probe changed before report completion")

    def test_hidden_hwnd_honors_known_no_desktop_without_launching(self):
        def unexpected(*_args, **_kwargs):
            self.fail("known no-desktop case must not launch or query processes")
        data = suite.run_suite(self.probe, self.out, ("warp", "default"),
                               invoke=unexpected, check_busy=unexpected, hidden_hwnd_integration=True, no_desktop=True)
        self.assertTrue(data["complete"])
        self.assertFalse(data["passed"])
        self.assertEqual(data["planned_checks"], 6)
        self.assertEqual(data["checks"], [])
        self.assertEqual([c["device"] for c in data["skipped"]], ["warp", "default"])

    def test_hidden_hwnd_launch_error_and_extra_diagnostic_do_not_skip(self):
        def invoke(cmd, **kwargs):
            if cmd[-1] == self._SOFTWARE:
                return subprocess.CompletedProcess(cmd, 3, "", "could not create private hidden DXGI window")
            sub = self.hidden_result(cmd, **kwargs)
            sub.stderr = "[capture] surface has no retained presentation"
            return sub
        data = suite.run_suite(self.probe, self.out, ("warp",), invoke=invoke, hidden_hwnd_integration=True)
        self.assertFalse(data["passed"])
        self.assertEqual(data["skipped"], [])
        self.assertEqual([c["failure"] for c in data["checks"]],
                         ["nonzero exit", "unexpected hidden HWND diagnostics", "unexpected hidden HWND diagnostics"])

    def test_hidden_hwnd_never_launches_again_after_probe_change(self):
        calls = []
        def invoke(cmd, **kwargs):
            calls.append(cmd[-1])
            self.probe.write_bytes(b"changed mock, never executed")
            return self.hidden_result(cmd, **kwargs)
        data = suite.run_suite(self.probe, self.out, ("warp",), invoke=invoke, hidden_hwnd_integration=True)
        self.assertEqual(calls, [self._SOFTWARE])
        self.assertFalse(data["complete"])
        self.assertFalse(data["probe_unchanged"])
        self.assertFalse(data["passed"])
        self.assertEqual(data["blocker"], "probe changed before next check")

    def test_hidden_hwnd_mode_excludes_offscreen_options(self):
        for mode in (dict(candidate_graphics=True, hidden_hwnd_integration=True),
                     dict(software_growth=True, hidden_hwnd_integration=True), dict(no_desktop=True)):
            with self.subTest(mode=mode):
                with self.assertRaises(ValueError):
                    suite.run_suite(self.probe, self.out, ("warp",), invoke=self.passing, **mode)
        self.assertFalse(self.out.exists())

    def test_project_paths_and_no_output_overwrite(self):
        self.assertEqual(suite.project_paths(self.root, self.probe, self.out), (self.probe,self.out))
        unknown = self.root / "arbitrary.exe"
        unknown.write_bytes(b"fixture")
        with self.assertRaisesRegex(ValueError, "project-built"):
            suite.project_paths(self.root, unknown, self.out)
        with self.assertRaisesRegex(ValueError, "reports"):
            suite.project_paths(self.root, self.probe, self.root / "unrelated")
        self.out.mkdir()
        with self.assertRaises(FileExistsError):
            suite.run_suite(self.probe, self.out, ("warp",), invoke=self.passing)


if __name__ == "__main__":
    unittest.main()
