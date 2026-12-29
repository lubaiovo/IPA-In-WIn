"""Exercise the coverage CLI with project-owned synthetic matrix/archive data only."""

from copy import deepcopy
from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
FIXTURE = ROOT / "tests" / "studio_coverage_fixture_matrix.json"
TOOL = ROOT / "scripts" / "dev" / "report_studio_coverage.py"
MATRIX_BYTES = FIXTURE.read_bytes()
MATRIX = json.loads(MATRIX_BYTES)


def successful_row(index):
    source = MATRIX[index - 1]
    return dict(index=index, name=source["name"], bundle=source["bundle_id"], version=source["version"],
                sha256=source["fingerprint"]["input_sha256"], passed=True,
                exit=0, probe_exit=0, failed_jobs=0, fault=None, server_fault=None,
                frames=1, timings=1, first_us=8000, shutdown_us=2000, muted=True,
                network=False, close_sent=True, captures={"frame.bmp": "1" * 64},
                hashes={k: "2" * 64 for k in ("runner", "shim", "scene", "probe", "warp")})


def report(rows, passed=False):
    return dict(applications=rows, passed=passed, matrix=sha256(MATRIX_BYTES).hexdigest(),
                profile="iphone13", renderer="WARP", count=len(MATRIX), network=False)


def run_cli(data=None, *, require_complete=False):
    args = [sys.executable, "-B", "-I", str(TOOL), "--matrix", str(FIXTURE)]
    if data is not None:
        args.extend(("--result", "-"))
    if require_complete:
        args.append("--require-complete-startup")
    return subprocess.run(args, input=data if isinstance(data, str) else json.dumps(data) if data is not None else "",
                          text=True, encoding="utf8", capture_output=True, cwd=ROOT, timeout=10,
                          creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)


class StudioCoverageTests(unittest.TestCase):
    def test_plan_retains_every_expected_app(self):
        result = run_cli()
        self.assertEqual(result.returncode, 0, result.stderr)
        data = json.loads(result.stdout)
        self.assertEqual(data["matrix_total"], 4)
        self.assertEqual(data["counts"]["not_recorded"], 4)
        self.assertIsNone(data["archive_passed_flag"])

    def test_partial_archive_preserves_failure_incomplete_and_missing(self):
        rows = [successful_row(1),
                dict(index=2, name=MATRIX[1]["name"], passed=False, error="owned startup failed"),
                dict(index=3, name=MATRIX[2]["name"], passed=False)]
        result = run_cli(report(rows), require_complete=True)
        self.assertEqual(result.returncode, 1, result.stderr)
        data = json.loads(result.stdout)
        self.assertEqual(data["counts"], dict(startup_recorded=1, startup_failed=1, incomplete=1, not_recorded=1))
        self.assertEqual([x["version"] for x in data["applications"]], ["1.0", "2.0", "3.0", "4.0"])

    def test_terminal_startup_claim_does_not_imply_any_product_usability(self):
        result = run_cli(report([successful_row(i) for i in range(1, 5)], passed=True), require_complete=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        data = json.loads(result.stdout)
        self.assertEqual(data["counts"]["startup_recorded"], 4)
        self.assertEqual(data["product_usability_not_assessed"], 4)
        self.assertTrue(all(x["product_usability"] == "not_assessed" for x in data["applications"]))

    def test_partial_archive_cannot_claim_completion(self):
        result = run_cli(report([successful_row(1)], passed=True))
        self.assertEqual(result.returncode, 2)
        self.assertIn("contradicts", result.stderr)

    def test_early_frame_cannot_hide_bad_close_or_missing_logs(self):
        for patch in (dict(exit=124), dict(close_sent=False), dict(timings=0), dict(captures={}),
                      dict(failed_jobs=1), dict(network=True), dict(probe_exit=False)):
            with self.subTest(patch=patch):
                row = successful_row(1) | patch
                result = run_cli(report([row]))
                self.assertEqual(result.returncode, 2)
                self.assertEqual(result.stdout, "")

    def test_identity_must_match_for_both_success_and_failure(self):
        for patch in (dict(version="0.9"), dict(sha256="f" * 64), dict(index=2),
                      dict(passed=False, error="failed", bundle="org.example.wrong")):
            with self.subTest(patch=patch):
                result = run_cli(report([successful_row(1) | patch]))
                self.assertEqual(result.returncode, 2)
        wrong = report([])
        wrong["matrix"] = "a" * 64
        self.assertEqual(run_cli(wrong).returncode, 2)

    def test_conflicting_shapes_and_mixed_runtime_builds_are_rejected(self):
        row = deepcopy(successful_row(2))
        row["hashes"]["shim"] = "3" * 64
        self.assertIn("mix different", run_cli(report([successful_row(1), row])).stderr)
        raw = json.dumps(report([]))
        duplicate = run_cli('{"passed": true, ' + raw[1:])
        self.assertEqual(duplicate.returncode, 2)
        self.assertIn("duplicate JSON key", duplicate.stderr)
        wrong = report([])
        wrong["count"] = 4.0
        self.assertEqual(run_cli(wrong).returncode, 2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
