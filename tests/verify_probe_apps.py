"""Offline probe classification checks: no runner, app, or device needed."""
import hashlib
import json
import os
import plistlib
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from probe_apps import (App, classify, command, completed_runs, fingerprint, parser,
                        path_key, renderer_env, result_row, summary, write_json)
from dev.compare_probes import compare


class StopPriority(unittest.TestCase):
    shutdown = "[exec] stopped: bootstrap service late shutdown is not implemented"

    def test_client_before_service(self):
        for fault, expected in [("read fault at 0x10 size 8", ("fault", "read fault")),
                                ("unimplemented MIG routine 3421", ("unsupported", "unimplemented MIG routine 3421")),
                                ("unimplemented BSD syscall #482", ("unsupported", "unimplemented BSD syscall #482")),
                                ("unsupported instruction 0xDEAD", ("jit-instruction", "JIT 未支持指令 0xdead"))]:
            with self.subTest(fault=fault):
                report = {"client": {"fault": fault}, "server": {"fault": self.shutdown}}
                self.assertEqual(classify(report, self.shutdown, 134), expected)

    def test_first_stop_without_json_fault(self):
        log = "[exec] stopped: IPAShim unsupported: -[Library newFunction:]\n" + self.shutdown
        self.assertEqual(classify({}, log, 134), ("unsupported", "IPAShim -[Library newFunction:]"))

    def test_timeout_ignores_teardown(self):
        for count, kind in [(0, "timeout-no-frame"), (1, "timeout-single-frame"), (7, "timeout-multiple-frames")]:
            report = {"client": {"exit_code": 124, "presented_frames": count}}
            self.assertEqual(classify(report, self.shutdown, 124), (kind, f"{count} 帧"))
        self.assertEqual(classify({"client": {"exit_code": 124}}, "", 124), ("timeout-unknown", "帧数未知"))

    def test_explicit_fault_before_host_timeout(self):
        report = {"client": {"fault": "write fault at 0x8"}}
        self.assertEqual(classify(report, self.shutdown, 124, True), ("fault", "write fault"))


class RunEvidence(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.app = App(self.root / "case.ipa", "dev.sample", "sample", "1.0")
        self.app.path.write_bytes(b"sample")
        self.folder = self.root / "run"
        self.folder.mkdir()
        self.args = parser().parse_args([])
        self.args.scene_host = self.root / "Scene.app"
        self.args.scene_host.mkdir()
        (self.args.scene_host / "Info.plist").write_bytes(plistlib.dumps({"CFBundleExecutable": "Scene"}))
        (self.args.scene_host / "Scene").write_bytes(b"host")
        self.args.runner, self.args.shim = self.root / "runner", self.root / "shim"
        self.args.runner.write_bytes(b"v1")
        self.args.shim.write_bytes(b"v2")
        write_json(self.folder / "command.json", ["--client-app", str(self.app.path)])
        write_json(self.folder / "run.json", {"client": {"exit_code": 124, "presented_frames": 1,
                                                         "first_present_after_start_us": 1250000,
                                                         "first_present_us": 9999}})

    def test_first_frame_is_measured_from_launch(self):
        row = result_row(self.app, self.folder, 124)
        self.assertEqual(row["category"], "timeout-single-frame")
        self.assertIsNone(row["fingerprint"])
        self.assertIsNone(row["software_duplicates"])
        summary(self.root, [row])
        self.assertIn("| 1.250 |", (self.root / "summary.md").read_text(encoding="utf8"))

    def test_software_duplicates_are_not_counted_as_presents(self):
        write_json(self.folder / "run.json", {"client": {"exit_code": 124, "presented_frames": 1,
                                                         "software_duplicates": 75}})
        row = result_row(self.app, self.folder, 124)
        self.assertEqual(row["category"], "timeout-single-frame")
        summary(self.root, [row])
        self.assertIn("| 1 | 75 | — |", (self.root / "summary.md").read_text(encoding="utf8"))

    def test_bad_reports_are_not_complete(self):
        for data in ("{", "null", "{}", '{"client":{}}'):
            (self.folder / "run.json").write_text(data)
            self.assertEqual(completed_runs(self.root), {})
            self.assertEqual(result_row(self.app, self.folder)["status"], "incomplete")

    def test_distinguish_job_exit_before_stop_signal_and_timeout(self):
        job = dict(kind="daemon", label="probe", pid=42, fault=None, shutdown_signal=9,
                   exit_code=137, deadline_kill=False, unscheduled=False, signal_to_finish_us=222)
        jobs = [job, dict(job, pid=43, shutdown_signal=15, deadline_kill=True, signal_to_finish_us=3000023),
                dict(job, pid=44, shutdown_signal=0, signal_to_finish_us=None, fault="named stop", exit_code=134)]
        evidence = dict(elapsed_us=3001024, jobs=jobs)
        write_json(self.folder / "run.json", dict(client=dict(exit_code=124, presented_frames=1),
                                                  service_shutdown=evidence))
        row = result_row(self.app, self.folder, 124)
        self.assertEqual(row["service_shutdown"], evidence)
        self.assertEqual(row["category"], "timeout-single-frame")
        summary(self.root, [row])
        self.assertIn("| 3001.024 | 3 | probe (43) | 0 | probe (44) |",
                      (self.root / "summary.md").read_text(encoding="utf8"))

    def test_unknown_shutdown_does_not_mean_zero(self):
        job = dict(kind="xpc", label="sample", pid=10, fault=None, shutdown_signal=9, exit_code=137,
                   deadline_kill=False, unscheduled=False, signal_to_finish_us=5)
        for jobs in (None, {}, [None], [job, job], [dict(job, deadline_kill=True)],
                     [dict(job, signal_to_finish_us=200)], [dict(job, unscheduled=1)], []):
            write_json(self.folder / "run.json", dict(client=dict(exit_code=0),
                                                       service_shutdown=dict(elapsed_us=100, jobs=jobs)))
            row = result_row(self.app, self.folder)
            self.assertEqual(row["service_shutdown"], dict(elapsed_us=100, jobs=[]) if jobs == [] else None)

    def test_resource_run_needs_its_own_samples(self):
        old = fingerprint(self.args, self.app)
        self.args.resources = True
        new = fingerprint(self.args, self.app)
        self.assertNotEqual(old, new)
        write_json(self.folder / "fingerprint.json", new)
        self.assertEqual(completed_runs(self.root), {})
        path = self.folder / "resources.json"
        for invalid in ("{", "{}", "null", '{"samples":[]}'):
            path.write_text(invalid)
            self.assertEqual(completed_runs(self.root), {})
        write_json(path, {"samples": [{"peak_working_set": 4 << 20, "private_bytes": 2 << 20},
                                     {"peak_working_set": 5 << 20, "private_bytes": 1 << 20}],
                          "final_cpu_s": 2.125})
        self.assertIn(path_key(self.app.path), completed_runs(self.root))
        summary(self.root, [result_row(self.app, self.folder, 124)])
        self.assertIn("| 2.125 | 5.0 | 2.0 |", (self.root / "summary.md").read_text(encoding="utf8"))

    def test_resume_evidence_matches_original_inputs(self):
        original = fingerprint(self.args, self.app)
        self.assertEqual(original["input_sha256"], hashlib.sha256(b"sample").hexdigest())
        write_json(self.folder / "fingerprint.json", original)
        self.assertEqual(completed_runs(self.root)[path_key(self.app.path)]["fingerprint"], original)
        self.args.network = True
        self.assertNotEqual(fingerprint(self.args, self.app), original)
        self.args.network = False
        self.args.runner.write_bytes(b"v3")
        self.assertNotEqual(fingerprint(self.args, self.app), original)
        self.assertEqual(result_row(self.app, self.folder)["fingerprint"], original)
        (self.folder / "fingerprint.json").write_text("{")
        self.assertEqual(completed_runs(self.root), {})

    def test_bundle_hash_is_for_main_binary(self):
        metadata = fingerprint(self.args, App(self.args.scene_host))
        self.assertEqual(metadata["input_kind"], "executable")
        self.assertEqual(metadata["input_sha256"], hashlib.sha256(b"host").hexdigest())
        self.assertEqual(json.loads(json.dumps(metadata)), metadata)

    def test_device_and_hashes_are_explicit(self):
        initial = fingerprint(self.args, self.app)
        self.assertEqual(initial["renderer"], "WARP")
        self.assertNotIn("frame_hashes", initial)
        with patch.dict(os.environ, IPA_D3D12_WARP="1", IPA_METAL_LOCK_TIMING="1"):
            self.assertNotIn("IPA_METAL_LOCK_TIMING", renderer_env(self.args))
            self.assertNotIn("--frame-hashes", command(self.args, self.app, self.folder))
            self.args.frame_hashes = True
            diagnostic = fingerprint(self.args, self.app)
            self.assertNotEqual(diagnostic, initial)
            self.assertEqual(renderer_env(self.args)["IPA_D3D12_WARP"], "1")
            self.args.default_adapter = True
            self.assertNotEqual(diagnostic, fingerprint(self.args, self.app))
            self.assertNotIn("IPA_D3D12_WARP", renderer_env(self.args))
            self.assertEqual(renderer_env(self.args)["IPA_METAL_LOCK_TIMING"], "1")
            cmd = command(self.args, self.app, self.folder)
            self.assertIn("--frame-hashes", cmd)
            self.assertEqual(cmd[cmd.index("--frame-timings") + 1], str(self.folder / "timing.csv"))

    def record_frames(self):
        self.args.frame_hashes = self.args.default_adapter = True
        write_json(self.folder / "fingerprint.json", fingerprint(self.args, self.app))
        (self.folder / "run.log").write_text('[metal-adapter] pid=41 name="Test GPU" luid=0x0001\n')
        write_json(self.folder / "run.json", dict(client=dict(exit_code=124, presented_frames=4,
                   first_present_after_start_us=90000, captured_frame_times=[dict(source="UIWindow")])))
        header = struct.pack("<2sI4xIIiiHHI20x", b"BM", 58, 54, 40, 1, -1, 1, 32, 0)
        (self.folder / "frame.bmp").write_bytes(header + b"\x03\x02\x01\xff")
        rows = ["frame,source,dxgi_present_us,captured,width,height,rgb_sha256,hash_us,changed"]
        for i, value in enumerate([1, 1, 2, 1], 1):
            digest = hashlib.sha256(bytes([value, 2, 3])).hexdigest()
            rows.append(f"{i},UIWindow,{i*10000},{int(i==1)},1,1,{digest},30,-1")
        (self.folder / "timing.csv").write_text("\n".join(rows) + "\n")
        return result_row(self.app, self.folder, 124, fresh=True)

    def test_repeats_and_returns_and_device_mismatch(self):
        row = self.record_frames()
        self.assertEqual(row["status"], "complete", row)
        self.assertTrue((self.folder / "frame.bmp").is_file())
        self.assertTrue((self.folder / "frame.png").is_file())
        self.assertEqual(row["content"]["content_frames"], 3)
        self.assertEqual(row["content"]["distinct"], 2)
        self.assertEqual(row["adapters"], [dict(pid=41, name="Test GPU", luid="0x0001")])
        self.assertIn(path_key(self.app.path), completed_runs(self.root))
        summary(self.root, [row])
        self.assertIn("Test GPU (0x0001) | 3 | 2 | 2 | 15.000 | 19.500 | 19.900 | 20.000 | 0.030",
                      (self.root / "summary.md").read_text(encoding="utf8"))
        self.assertIn("1/1", compare([row], [row]))
        for changes in (dict(adapters=[]), dict(adapters=[dict(name="Test GPU", luid="0x0002")]),
                        dict(fingerprint=dict(row["fingerprint"], renderer="WARP")),
                        dict(fingerprint=dict(row["fingerprint"], frame_hashes=False))):
            self.assertIn("0/1", compare([row], [dict(row, **changes)]))

    def test_invalid_frames_never_resume(self):
        self.record_frames()
        for name in ("content.json", "run.json", "frame.bmp", "timing.csv"):
            with self.subTest(name=name):
                p = self.folder / name
                saved = p.read_bytes()
                p.unlink()
                self.assertEqual(completed_runs(self.root), {})
                p.write_bytes(saved[:-12])
                self.assertEqual(completed_runs(self.root), {})
                self.assertEqual(result_row(self.app, self.folder)["status"], "incomplete")
                p.write_bytes(saved)
        path = self.folder / "timing.csv"
        path.write_bytes(path.read_bytes().replace(b",30,-1", b",31,-1", 1))
        self.assertEqual(completed_runs(self.root), {})
        write_json(self.folder / "run.json", dict(client=dict(exit_code=134, presented_frames=0, fault="test")))
        row = result_row(self.app, self.folder, 134, fresh=True)
        self.assertEqual(row["category"], "fault")
        self.assertEqual(row["status"], "incomplete")
        self.assertIn("error", row["content"])

    def test_compare_uses_archive_digest_and_conditions(self):
        fp = fingerprint(self.args, self.app)
        old = dict(result_row(self.app, self.folder, 124), fingerprint=fp)
        new = dict(old, first_present_after_start_us=500000,
                   fingerprint=dict(fp, resource_interval_seconds=1, runner_sha256="f" * 64))
        self.assertIn("1/1。候选减基线的配对中位差为 -0.750", compare([old], [new]))
        self.assertIn("0/1", compare([old], [new, new]))
        self.assertIn("0/1", compare([old], [dict(new, presented_frames=0)]))
        self.assertIn("0/1", compare([old], [dict(new, status="incomplete")]))
        new["fingerprint"]["seconds"] += 1
        self.assertIn("0/1", compare([old], [new]))
        new["fingerprint"]["input_sha256"] = "a" * 64
        self.assertIn("0/2", compare([old], [new]))
        new["fingerprint"]["input_kind"] = "executable"
        with self.assertRaises(ValueError):
            compare([old], [new])


if __name__ == "__main__":
    unittest.main()
