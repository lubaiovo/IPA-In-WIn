"""Run the dedicated, project-built CPU audio composition probe twice."""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess

from verify_offline_audio import normalize_sha256
from verify_host_graphics import HIDDEN, ROOT, as_text, checkpoint, file_sha256, project_paths, unchanged, utc


SUITE = "offline-audio-composition"
PREFIX = "audio-pcm-composition-probe"
MODES = {"SSE2": (), "scalar": ("--expect-scalar",)}
CASE_LINES = (
    "channels=1 policy=completion-during-retry phase=84374,84375 stores=2 reclaimed=2 scans=2 owned_pcm=exact",
    "channels=2 policy=completion-during-retry phase=84374,84375 stores=2 reclaimed=2 scans=2 owned_pcm=exact",
    "channels=1 policy=completion-late phase=84374,84375 stores=2 reclaimed=2 scans=3 owned_pcm=exact",
    "channels=2 policy=completion-late phase=84374,84375 stores=2 reclaimed=2 scans=3 owned_pcm=exact",
)


def expected(mode):
    return (*CASE_LINES, f"Audio composition: four synthetic phase-ring-PCM cases verified; {mode} conversion")


def evidence_issue(mode, stdout, stderr):
    if stderr:
        return "unexpected standard error"
    if tuple(stdout.splitlines()) != expected(mode):
        return "unexpected composition case, actual PCM path, or order"
    return None


def planned():
    return [dict(mode=mode, argument=list(args), log=f"{mode}.log") for mode, args in MODES.items()]


def run_suite(probe, out, expected_sha256, timeout=35, *, invoke=subprocess.run, progress=lambda _entry: None):
    known = normalize_sha256(expected_sha256)
    if type(timeout) is not int or not 1 <= timeout <= 120:
        raise ValueError("timeout must be between 1 and 120 seconds")
    if file_sha256(probe) != known:
        raise ValueError("composition probe SHA-256 does not match the supplied identity")
    out.mkdir(exist_ok=False)
    scratch = out / "temp"
    scratch.mkdir()
    dst = out / "result.json"
    items = planned()
    report = dict(schema=1, suite=SUITE, probe_path=str(probe), sha256=known,
                  planned_checks=len(items), complete=False, passed=False, pending=None,
                  checks=[], started_utc=utc(), scope="synthesized PCM and clock only",
                  device_verified=False, product_verified=False)
    checkpoint(dst, report)
    base = {k:v for k,v in os.environ.items() if k.casefold() != "ipa_audio_pcm_force_scalar"}
    base.update(TEMP=str(scratch), TMP=str(scratch), TMPDIR=str(scratch))
    try:
        for item in items:
            if not unchanged(probe, known):
                report.update(blocker="composition probe changed before next check",
                              probe_unchanged=False, blocked_utc=utc())
                checkpoint(dst, report)
                return report
            mode = item["mode"]
            env = dict(base)
            if mode == "scalar":
                env["IPA_AUDIO_PCM_FORCE_SCALAR"] = "1"
            report["pending"] = item
            checkpoint(dst, report)
            code, stdout, stderr, issue = None, "", "", None
            try:
                p = invoke([str(probe), *item["argument"]], cwd=scratch, env=env, timeout=timeout,
                           capture_output=True, encoding="utf-8", errors="replace", creationflags=HIDDEN)
                code, stdout, stderr = p.returncode, as_text(p.stdout), as_text(p.stderr)
                issue = "nonzero exit" if code != 0 else evidence_issue(mode, stdout, stderr)
            except subprocess.TimeoutExpired as exc:
                stdout, stderr, issue = as_text(exc.stdout), as_text(exc.stderr), "timeout"
            except OSError as exc:
                stderr, issue = str(exc), "could not start probe"
            with (out / item["log"]).open("x", encoding="utf-8", newline="\n") as f:
                f.write(f"exit_code={code}\nfailed={issue}\n[stdout]\n{stdout}\n[stderr]\n{stderr}\n")
                f.flush()
                os.fsync(f.fileno())
            row = dict(item, exit_code=code, passed=issue is None, failure=issue, internal_cases_passed=4 if issue is None else 0)
            report["checks"].append(row)
            report["pending"] = None
            checkpoint(dst, report)
            progress(row)
    except KeyboardInterrupt:
        report["interrupted_utc"] = utc()
        checkpoint(dst, report)
        raise
    report["probe_unchanged"] = unchanged(probe, known)
    report["complete"] = True
    report["completed_internal_cases"] = sum(r["internal_cases_passed"] for r in report["checks"])
    report["passed"] = report["probe_unchanged"] and len(report["checks"]) == len(items) and all(r["passed"] for r in report["checks"])
    report["finished_utc"] = utc()
    checkpoint(dst, report)
    return report


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--probe", type=Path, required=True)
    p.add_argument("--expected-sha256", required=True)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--timeout", type=int, default=35)
    args = p.parse_args()
    try:
        probe,out = project_paths(ROOT,args.probe,args.out,probe_prefix=PREFIX,report_prefix=SUITE)
        r = run_suite(probe,out,args.expected_sha256,args.timeout,
                      progress=lambda row: print(f"{row['mode']}: {'PASS' if row['passed'] else 'FAIL'}",flush=True))
    except KeyboardInterrupt:
        return 130
    except (ValueError,OSError) as exc:
        p.exit(2,f"Offline audio composition: {exc}\n")
    print(f"{sum(x['passed'] for x in r['checks'])}/2 CPU composition invocations passed")
    return 0 if r["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
