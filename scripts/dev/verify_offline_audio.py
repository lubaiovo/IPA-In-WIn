"""Repeat the project-owned CPU-only audio probe with durable evidence."""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import subprocess
from time import perf_counter

from verify_host_graphics import HIDDEN, ROOT, as_text, checkpoint, file_sha256, project_paths, utc

RING_REJECTION_EVIDENCE = '[offline-ring-rejection] zero=2 oversized=2 retained=1 wrapped=1 grown=1 guards=ok'
CLOCK_CATCHUP_EVIDENCE = '[offline-clock-catchup] waits=2 due_publications=1 latest_wrap=84375 stop_no_write=1 boundaries=5'
PCM_BOUNDARY_EVIDENCE = '[offline-pcm-boundaries] 96 exact cases; saturating neighbors, mute, silence and guards'
REFILL_REJECTED = '[offline-recollect] first refill rejected; accepted=4 dropped=4 refill=0; next accepted=4 refill=1'
WRAPPED_RETRY = '[offline-recollect] wrapped scratch reused; O/A/B ordered, accepted=4/4 dropped=0/0 extra_scans=1/1'
RECOLLECT_EVIDENCE = (
    "[offline-recollect] late completion accepted=8 dropped=0 extra_scans=1 refill=0",
    "[offline-recollect] no completion accepted=4 dropped=4 extra_scans=1 refill=0",
    "[offline-recollect] rebuilt empty queue accepted=8 dropped=0 extra_scans=1 refill=1",
    "[offline-recollect] rejected packet retained; repeated rejection no scan; accepted before new",
    REFILL_REJECTED,
    WRAPPED_RETRY,
)

CHECKS = (
    ("pcm", (), "Offline PCM16: golden boundaries, muted stereo and 608 layouts verified"),
    ("packets", ("--verify-audio-queue",), "Offline audio packets: 5 scenarios including preroll failure, drops, retry and ordering verified"),
    ("resume", ("--verify-audio-resume",), "Offline audio resumes: 3 scenarios with successful restart and unchanged packet order verified"),
    ("ring", ("--verify-audio-ring",), "Offline audio ring: 7 cycles, 50190 PCM source samples, reuse and reset verified"),
    ("clock", ("--verify-audio-clock",), "Offline audio clock: startup, rollback, immediate stop and wrap schedule verified"),
    ("recollect", ("--verify-audio-recollect",), "Offline audio recollect: 6 scenarios; one bounded sweep and unchanged retry order verified"),
)


CLOCK_PHASE_EVIDENCE = "[offline-clock-phase] 8h-before=84374 8h-edge=84375 stop_no_write=1"
CLOCK_PROFILES = ("phase-ns-v2",)
DEFAULT_PCM_PATHS = ("SSE2", "scalar")
MARKERS = {name: marker for name, _args, marker in CHECKS}


def normalize_sha256(value):
    if not isinstance(value, str) or not re.fullmatch(r"[a-fA-F0-9]{64}", value):
        raise ValueError("expected the full SHA-256 of the staged CPU audio probe")
    return value.lower()


def validate_clock_profile(profile):
    if not isinstance(profile, str) or profile not in CLOCK_PROFILES:
        raise ValueError("unsupported audio clock evidence profile")
    return profile


def evidence_result(name, mode, stdout, stderr, expected_default_path=None, *, expected_clock_profile=None):
    """Return (problem, verified PCM path); used for both stored and live stdout."""
    marker = MARKERS[name]
    if stderr.strip():
        return "unexpected standard error", None
    if marker not in stdout:
        return "missing completion marker", None
    lines = stdout.splitlines()
    if name in ("packets", "resume"):
        if lines != [marker]:
            return "missing or conflicting audio scenario summary", None
    elif name == "recollect":
        sequence = tuple(line for line in lines if line.startswith("[offline-recollect]"))
        if (lines[-7:] != [*RECOLLECT_EVIDENCE, marker] or
            sequence != RECOLLECT_EVIDENCE or lines.count(marker) != 1):
            return "missing or unordered refill and wrapped retry evidence", None
    elif name == "ring":
        if lines != [RING_REJECTION_EVIDENCE, marker]:
            return "missing or conflicting ring rejection evidence", None
    elif name == "clock":
        if expected_clock_profile is not None:
            validate_clock_profile(expected_clock_profile)
            if lines != [CLOCK_PHASE_EVIDENCE, CLOCK_CATCHUP_EVIDENCE, marker]:
                return "missing or conflicting precise audio clock phase evidence", None
            return None, None
        inputs = [line for line in lines if line.startswith("[offline-clock-catchup]")]
        if (lines[-2:] != [CLOCK_CATCHUP_EVIDENCE, marker] or
            inputs != [CLOCK_CATCHUP_EVIDENCE] or lines.count(marker) != 1):
            return "missing or unordered clock catch-up evidence", None
    elif name == "pcm":
        tail = lines[-3:]
        paths = [line for line in lines if line.startswith("Offline PCM16 path:")]
        if (len(tail) != 3 or tail[0] != PCM_BOUNDARY_EVIDENCE or
            tail[1] not in ("Offline PCM16 path: SSE2", "Offline PCM16 path: scalar") or
            tail[2] != marker or lines.count(PCM_BOUNDARY_EVIDENCE) != 1 or
            lines.count(marker) != 1 or paths != tail[1:2]):
            return "missing or unordered adjacent PCM boundary evidence", None
        path = tail[1].partition(": ")[2]
        if mode == "scalar" and path != "scalar":
            return "scalar path not verified", None
        if mode == "default" and expected_default_path is not None and path != expected_default_path:
            return f"default PCM path does not match {expected_default_path}", None
        return None, path
    return None, None


def paths(root, probe, out=None):
    return project_paths(root, probe, out, probe_prefix="audio-pcm-probe", report_prefix="offline-audio")


def unchanged(probe, digest):
    try:
        return file_sha256(probe) == digest
    except OSError:
        return False


def run_suite(probe, out, timeout=35, *, expected_sha256=None, expected_default_path=None, expected_clock_profile=None,
              invoke=subprocess.run, progress=lambda _entry: None):
    if expected_sha256 is not None:
        expected_sha256 = normalize_sha256(expected_sha256)
    if expected_default_path is not None and expected_default_path not in DEFAULT_PCM_PATHS:
        raise ValueError("expected default PCM path must be SSE2 or scalar")
    if expected_clock_profile is not None:
        validate_clock_profile(expected_clock_profile)
    digest = file_sha256(probe)
    if expected_sha256 is not None and digest != expected_sha256:
        raise ValueError("audio probe SHA-256 does not match the supplied candidate")
    out.mkdir(exist_ok=False)
    scratch = out / "temp"
    scratch.mkdir()
    evidence = out / "result.json"
    result = dict(schema=1, suite="offline-audio", probe=probe.name, probe_path=str(probe), sha256=digest,
                  planned_checks=2 * len(CHECKS), complete=False, passed=False, pending=None,
                  started_utc=utc(), checks=[], scope="synthetic CPU PCM only", device_verified=False)
    if expected_sha256 is not None:
        result["expected_sha256"] = expected_sha256
    if expected_default_path is not None:
        result["expected_default_path"] = expected_default_path
    if expected_clock_profile is not None:
        result["expected_clock_profile"] = expected_clock_profile
    checkpoint(evidence, result)
    try:
        for mode in ("default", "scalar"):
            env = dict(os.environ, TEMP=str(scratch), TMP=str(scratch), TMPDIR=str(scratch))
            env.pop("IPA_AUDIO_PCM_FORCE_SCALAR", None)
            if mode == "scalar":
                env["IPA_AUDIO_PCM_FORCE_SCALAR"] = "1"
            for name, args, _marker in CHECKS:
                if not unchanged(probe, digest):
                    result["blocker"] = "probe changed before next check"
                    result["probe_unchanged"] = False
                    checkpoint(evidence, result)
                    return result
                log = out / f"{mode}-{name}.log"
                result["pending"] = dict(mode=mode, name=name, log=log.name)
                checkpoint(evidence, result)
                before = perf_counter()
                rc, stdout, stderr, failure = None, "", "", None
                pcm_path = None
                try:
                    sub = invoke([str(probe), *args], cwd=probe.parent, env=env, timeout=timeout,
                                 capture_output=True, encoding="utf-8", errors="replace", creationflags=HIDDEN)
                    rc, stdout, stderr = sub.returncode, as_text(sub.stdout), as_text(sub.stderr)
                    if rc != 0:
                        failure = "nonzero exit"
                    else:
                        failure, pcm_path = evidence_result(name, mode, stdout, stderr, expected_default_path,
                                                            expected_clock_profile=expected_clock_profile)
                except subprocess.TimeoutExpired as exc:
                    failure, stdout, stderr = "timeout", as_text(exc.stdout), as_text(exc.stderr)
                except OSError as exc:
                    failure, stderr = "could not start probe", str(exc)
                with log.open("x", encoding="utf-8", newline="\n") as file:
                    file.write(f"exit_code={rc}\nfailed={failure}\n[stdout]\n{stdout}\n[stderr]\n{stderr}\n")
                    file.flush()
                    os.fsync(file.fileno())
                entry = dict(mode=mode, name=name, argument=list(args), log=log.name, exit_code=rc,
                             elapsed_ms=round((perf_counter() - before) * 1000, 1),
                             passed=failure is None, failure=failure)
                if name == "pcm":
                    entry["observed_path"] = pcm_path
                result["checks"].append(entry)
                result["pending"] = None
                checkpoint(evidence, result)
                progress(entry)
    except KeyboardInterrupt:
        result["interrupted_utc"] = utc()
        checkpoint(evidence, result)
        raise
    result["probe_unchanged"] = unchanged(probe, digest)
    result["complete"] = True
    result["passed"] = result["probe_unchanged"] and len(result["checks"]) == result["planned_checks"] and all(
        entry["passed"] for entry in result["checks"])
    result["finished_utc"] = utc()
    checkpoint(evidence, result)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", required=True, type=Path)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--expected-sha256", help="full known SHA-256 of this staged audio probe")
    parser.add_argument("--expected-default-path", choices=DEFAULT_PCM_PATHS,
                        help="PCM path required for the default mode; scalar mode is always checked")
    parser.add_argument("--clock-profile", choices=CLOCK_PROFILES,
                        help="require exactly the selected synthetic phase evidence in both clock modes")
    parser.add_argument("--timeout", type=int, default=35)
    args = parser.parse_args()
    if not 1 <= args.timeout <= 300:
        parser.error("--timeout must be 1–300 seconds")
    try:
        probe, out = paths(ROOT, args.probe, args.out)
        print(f"Reports: {out}", flush=True)
        result = run_suite(probe, out, args.timeout, expected_sha256=args.expected_sha256,
                           expected_default_path=args.expected_default_path,
                           expected_clock_profile=args.clock_profile,
                           progress=lambda e: print(f"{'PASS' if e['passed'] else 'FAIL'} {e['mode']} {e['name']}", flush=True))
    except (OSError, ValueError) as exc:
        parser.exit(2, f"Offline audio: {exc}\n")
    print(f"{sum(e['passed'] for e in result['checks'])}/{result['planned_checks']} checks passed")
    if result.get("blocker"):
        print(result["blocker"])
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
