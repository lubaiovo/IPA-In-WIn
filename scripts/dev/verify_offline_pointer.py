"""Verify the project-built pointer-only CPU probe without opening a window."""
from __future__ import annotations

import argparse
import csv
import hashlib
import io
import os
from pathlib import Path
import re
import subprocess

from verify_host_graphics import HIDDEN, ROOT, as_text, checkpoint, file_sha256, project_paths, unchanged, utc

BASELINE = (
    "4,096 incoming moves: median pending packets legacy=256 compact=165; final=256/84",
    "Pointer viewport: 5 scenarios, release on invalid viewport and single cancellation verified",
    "Pointer capture: 3 scenarios, denied and synchronous capture checked",
    "Pointer layout: 5 scenarios; stale child blocked, cancel once before release, restored contact intact",
    "Pointer terminal compression: both end types, contact identity, extrema and recent 64 preserved",
    "Pointer deferred cancel backlog: 6 cases; 128=129/129/70; 127=128/128/128",
    "Pointer motion backlog: short bursts, boundaries, reversals and recent tail verified",
)
POLICIES = ("legacy", "compact", "terminal")
CADENCE = ("balanced", "short-host-stall", "burst-slow-drain", "burst-fast-recovery", "frozen-through-release")
FIDELITY = ("straight", "local-bend", "two-contacts-partial-drain")
CSV = {
    "cadence": (
        "case,policy,moves_in,moves_out,peak,move_p50_us,move_p95_us,release_us,tap_us",
        CADENCE, 9,
        "Pointer cadence: 5 cases, contact boundaries preserved; compact earlier release in 2, terminal better than compact in 1",
    ),
    "fidelity": (
        "case,policy,events_in,events_out,max_normalized_distance",
        FIDELITY, 5,
        "Pointer fidelity: 3 deterministic paths and 3 policies, exact boundaries and no cross-contact interpolation",
    ),
}
CHECKS = (("baseline", ()), ("cadence", ("--verify-pointer-cadence",)),
          ("fidelity", ("--verify-pointer-fidelity",)))


def evidence_issue(name, stdout, stderr):
    if stderr:
        return "unexpected standard error"
    lines = stdout.splitlines()
    if name == "baseline":
        return None if tuple(lines) == BASELINE else "missing, conflicting or out-of-order baseline evidence"
    header, cases, columns, marker = CSV[name]
    if len(lines) != len(cases)*len(POLICIES)+2 or lines[0] != header or lines[-1] != marker:
        return "missing or out-of-order timing/trajectory evidence"
    try:
        rows = list(csv.reader(io.StringIO("\n".join(lines[1:-1])), strict=True))
    except csv.Error:
        return "invalid pointer CSV"
    expected = [(case, policy) for case in cases for policy in POLICIES]
    if len(rows) != len(expected):
        return "invalid pointer CSV row count"
    incoming = {}
    for row, pair in zip(rows, expected):
        if len(row) != columns or tuple(row[:2]) != pair:
            return "invalid pointer CSV ordering or columns"
        integer_fields = row[2:] if name == "cadence" else row[2:4]
        if any(re.fullmatch(r"[0-9]{1,12}", value) is None for value in integer_fields):
            return "invalid pointer CSV metrics"
        count, kept = int(row[2]), int(row[3])
        if (not 0 < kept <= count or incoming.setdefault(row[0], count) != count or
            (name == "cadence" and int(row[5]) > int(row[6]))):
            return "inconsistent pointer CSV metrics"
        if name == "fidelity" and not re.fullmatch(r"[0-9]{1,5}\.[0-9]{9}", row[4]):
            return "invalid pointer CSV metrics"
    return None


def run_suite(probe, out, repeats=3, timeout=20, *, expected_sha256=None, invoke=subprocess.run,
              progress=lambda _entry: None):
    digest = file_sha256(probe)
    if expected_sha256 is not None and digest != expected_sha256:
        raise ValueError("pointer probe SHA-256 does not match the requested candidate")
    out.mkdir(exist_ok=False)
    scratch = out / "temp"
    scratch.mkdir()
    dst = out / "result.json"
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("IPA_")}
    env.update(TEMP=str(scratch), TMP=str(scratch), TMPDIR=str(scratch))
    evidence = dict(schema=1, suite="offline-pointer", probe=probe.name, probe_path=str(probe), sha256=digest,
                    planned_checks=repeats*len(CHECKS), repeats=repeats, timeout_seconds=timeout,
                    measured_unit="synthetic FIFO/logical schedule; not physical latency",
                    complete=False, passed=False, pending=None, checks=[], started_utc=utc())
    checkpoint(dst, evidence)
    fingerprints = {}
    for trial in range(1, repeats+1):
        for name, args in CHECKS:
            if not unchanged(probe, digest):
                evidence.update(blocker="probe changed before next check", probe_unchanged=False, finished_utc=utc())
                checkpoint(dst, evidence)
                return evidence
            log = out / f"{trial}-{name}.log"
            evidence["pending"] = dict(trial=trial, name=name, argument=list(args), log=log.name)
            checkpoint(dst, evidence)
            code, stdout, stderr, failure = None, "", "", None
            try:
                p = invoke([str(probe), *args], cwd=probe.parent, env=env, timeout=timeout,
                           capture_output=True, encoding="utf-8", errors="replace", creationflags=HIDDEN)
                code, stdout, stderr = p.returncode, as_text(p.stdout), as_text(p.stderr)
                failure = "nonzero exit" if code != 0 else evidence_issue(name, stdout, stderr)
            except subprocess.TimeoutExpired as ex:
                stdout, stderr, failure = as_text(ex.stdout), as_text(ex.stderr), "process timeout"
            except OSError as ex:
                stderr, failure = str(ex), "could not start probe"
            except KeyboardInterrupt:
                evidence["interrupted_utc"] = utc()
                checkpoint(dst, evidence)
                raise
            fingerprint = hashlib.sha256(("\n".join(stdout.splitlines())+"\n").encode("utf-8")).hexdigest()
            if failure is None:
                previous = fingerprints.setdefault(name, fingerprint)
                if fingerprint != previous:
                    failure = "synthetic output changed across repeats"
            with log.open("x", encoding="utf-8", newline="\n") as f:
                f.write(f"exit_code={code}\nfailed={failure}\n[stdout]\n{stdout}\n[stderr]\n{stderr}\n")
                f.flush()
                os.fsync(f.fileno())
            entry = dict(evidence["pending"], exit_code=code, passed=failure is None, failure=failure,
                         stdout_sha256=fingerprint)
            evidence["checks"].append(entry)
            evidence["pending"] = None
            checkpoint(dst, evidence)
            progress(entry)
    evidence["probe_unchanged"] = unchanged(probe, digest)
    evidence["complete"] = True
    evidence["passed"] = (evidence["probe_unchanged"] and len(evidence["checks"]) == evidence["planned_checks"]
                          and all(item["passed"] for item in evidence["checks"]))
    evidence["finished_utc"] = utc()
    if not evidence["probe_unchanged"]:
        evidence["blocker"] = "probe changed before report completion"
    checkpoint(dst, evidence)
    return evidence


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--repeat", type=int, default=3, choices=range(1, 6))
    parser.add_argument("--timeout", type=int, default=20)
    parser.add_argument("--expected-sha256", required=True, help="SHA-256 of your known compiled CPU probe")
    args = parser.parse_args()
    if not 1 <= args.timeout <= 120:
        parser.error("--timeout must be 1–120 seconds")
    if re.fullmatch(r"[a-fA-F0-9]{64}", args.expected_sha256) is None:
        parser.error("--expected-sha256 must be a SHA-256 hex digest")
    try:
        probe, out = project_paths(ROOT, args.probe, args.out, probe_prefix="pointer-motion-probe",
                                   report_prefix="offline-pointer")
        print(f"Reports: {out}", flush=True)
        result = run_suite(
            probe, out, args.repeat, args.timeout,
            expected_sha256=args.expected_sha256.lower(),
            progress=lambda e: print(f"{'PASS' if e['passed'] else 'FAIL'} {e['trial']} {e['name']}", flush=True))
    except (OSError, ValueError) as ex:
        parser.exit(2, f"Offline pointer: {ex}\n")
    print(f"{sum(item['passed'] for item in result['checks'])}/{result['planned_checks']} checks passed")
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
