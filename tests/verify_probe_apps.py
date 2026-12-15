"""Offline probe classification checks: no runner, app, or device needed."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from probe_apps import classify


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
        for count, kind in [(1, "timeout-blank"), (7, "timeout-running")]:
            report = {"client": {"exit_code": 124, "presented_frames": count}}
            self.assertEqual(classify(report, self.shutdown, 124), (kind, f"{count} 帧"))

    def test_explicit_fault_before_host_timeout(self):
        report = {"client": {"fault": "write fault at 0x8"}}
        self.assertEqual(classify(report, self.shutdown, 124, True), ("fault", "write fault"))


if __name__ == "__main__":
    unittest.main()
