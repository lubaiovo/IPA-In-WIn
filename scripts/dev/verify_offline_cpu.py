"""Run a pinned set of four existing test EXEs for joint offline CPU acceptance."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import subprocess

import inspect_offline_cpu_evidence as archive
import verify_offline_audio as audio
import verify_offline_pointer as pointer
import verify_offline_preview_cpu as preview
from verify_host_graphics import ROOT, checkpoint, file_sha256, unchanged, utc


ROLES = {
    "pointer": "pointer-motion-probe",
    "audio": "audio-pcm-probe",
    "preview-sse2": "frame-preview-cpu-probe",
    "preview-scalar-lut": "frame-preview-cpu-probe",
}
SUITES = {
    "pointer": "offline-pointer",
    "audio": "offline-audio",
    "preview": "offline-CPU-preview",
}


class ArtifactChanged(RuntimeError):
    """An input changed after preflight; do not invoke another child."""


def preflight(root, probes, out):
    root = root.resolve(strict=True)
    build = archive.bounded(root / ".build", root)
    reports = archive.bounded(build / "reports", build)
    target = archive.bounded(root / Path(out), reports)
    if not target.parent.is_dir():
        raise ValueError("joint output requires an existing parent under .build/reports")
    if target.exists():
        raise FileExistsError(f"joint output already exists: {target}")
    if set(probes) != set(ROLES):
        raise ValueError("pass the exact four standalone CPU probe roles")
    checked = {}
    for role, prefix in ROLES.items():
        name, pin = probes[role]
        digest = audio.normalize_sha256(pin)
        p = archive.bounded(root / Path(name), build)
        if not (p.is_file() and p.name.casefold().startswith(prefix) and p.suffix.casefold() == ".exe"):
            raise ValueError(f"{role}: expected a project-built standalone CPU probe under .build")
        if file_sha256(p) != digest:
            raise ValueError(f"{role}: probe SHA-256 does not match the supplied identity")
        checked[role] = (p, digest)
    if len({p for p, _ in checked.values()}) != 4 or len({d for _, d in checked.values()}) != 4:
        raise ValueError("the four CPU artifacts must be distinct")
    return root, checked, target


def planned_counts(repeats):
    return {
        "pointer": repeats * len(pointer.CHECKS),
        "audio": 2 * len(audio.CHECKS),
        "preview": len(preview.VARIANTS) * repeats * len(preview.MODES),
    }


def confirm_child_inputs(role, result, artifacts, default_audio_path, clock_profile=None):
    if role == "preview":
        actual = result.get("probes")
        expected = {v: dict(path=str(artifacts[f"preview-{v}"][0]), sha256=artifacts[f"preview-{v}"][1])
                    for v in preview.VARIANTS}
        if actual != expected:
            raise ValueError("preview child identities differ from the joint plan")
        return
    p, digest = artifacts[role]
    if Path(result.get("probe_path", "")) != p or result.get("sha256") != digest:
        raise ValueError(f"{role} child identity differs from the joint plan")
    if role == "audio" and (result.get("expected_sha256") != digest or
                            result.get("expected_default_path") != default_audio_path):
        raise ValueError("audio child identity or PCM path pin omitted")
    if role == "audio":
        present = "expected_clock_profile" in result
        actual = audio.validate_clock_profile(result["expected_clock_profile"]) if present else None
        if present != (clock_profile is not None) or clock_profile != actual:
            raise ValueError("audio clock profile differs from the joint plan")


def recheck_child(root, path, role, count, result, artifacts, default_audio_path, clock_profile=None):
    confirm_child_inputs(role, result, artifacts, default_audio_path, clock_profile)
    digest = file_sha256(path)
    saved = json.loads(archive.text(path))
    if saved != result:
        raise ValueError("child output and durable result differ")
    info = archive.inspect(root, path)
    if file_sha256(path) != digest:
        raise ValueError("child result changed during readback")
    if info["suite"] != SUITES[role] or info["planned_checks"] != count:
        raise ValueError("child CPU evidence does not match the joint plan")
    if info["state"] not in ("verified CPU archive", "recorded CPU failure"):
        raise ValueError(f"child CPU evidence is incomplete or changed: {info['state']}")
    return {
        "suite": info["suite"], "report": str(path.relative_to(root)),
        "sha256": digest, "planned_checks": count, "recorded_checks": info["recorded_checks"],
        "passed_checks": info["passed_checks"], "passed": info["state"] == "verified CPU archive",
        "archive_state": info["state"],
    }


def run_joint(root, probes, out, repeats=3, timeout=35, *, expected_default_audio_path="SSE2",
              expected_clock_profile=None, invoke=subprocess.run, progress=lambda _role, _entry: None):
    if type(repeats) is not int or not 1 <= repeats <= 5:
        raise ValueError("repeat must be between 1 and 5")
    if type(timeout) is not int or not 1 <= timeout <= 120:
        raise ValueError("timeout must be between 1 and 120 seconds")
    if expected_default_audio_path not in audio.DEFAULT_PCM_PATHS:
        raise ValueError("default audio PCM path must be SSE2 or scalar")
    if expected_clock_profile is not None:
        audio.validate_clock_profile(expected_clock_profile)
    root, artifacts, out = preflight(root, probes, out)
    count = planned_counts(repeats)
    out.mkdir(exist_ok=False)
    dst = out / "joint-result.json"
    result = dict(
        schema=1, suite="joint-offline-cpu", started_utc=utc(), complete=False, passed=False,
        scope="synthetic CPU only; no device, window, real IPA, or product acceptance",
        device_verified=False, real_ipa_verified=False, build_performed=False,
        artifact_pins={r: dict(path=str(p.relative_to(root)), sha256=d) for r, (p, d) in artifacts.items()},
        planned_checks=count, repeats=repeats, timeout_seconds=timeout,
        expected_default_audio_path=expected_default_audio_path,
        pending=None, suites={}, launch_attempts=0,
    )
    if expected_clock_profile is not None:
        result["expected_clock_profile"] = expected_clock_profile
    checkpoint(dst, result)

    def check_inputs():
        for role, (p, digest) in artifacts.items():
            if not unchanged(p, digest):
                raise ArtifactChanged(f"{role}: pinned CPU probe changed after preflight")

    def guarded_invoke(*args, **kw):
        check_inputs()
        result["launch_attempts"] += 1
        return invoke(*args, **kw)

    def execute(role, subdir, callback):
        if role == "pointer":
            p, digest = artifacts["pointer"]
            return pointer.run_suite(p, subdir, repeats, timeout, expected_sha256=digest,
                                     invoke=guarded_invoke, progress=callback)
        if role == "audio":
            p, digest = artifacts["audio"]
            return audio.run_suite(p, subdir, timeout, expected_sha256=digest,
                                   expected_default_path=expected_default_audio_path,
                                   expected_clock_profile=expected_clock_profile,
                                   invoke=guarded_invoke, progress=callback)
        return preview.run_suite({v: artifacts[f"preview-{v}"] for v in preview.VARIANTS},
                                 subdir, repeats, timeout, invoke=guarded_invoke, progress=callback)

    try:
        for role, planned in count.items():
            subdir = out / role
            child_file = subdir / "result.json"
            result["pending"] = dict(role=role, report=str(child_file.relative_to(root)),
                                     started_utc=utc(), process_state="unknown from checkpoint")
            checkpoint(dst, result)
            check_inputs()
            child = execute(role, subdir, lambda entry: progress(role, entry))
            result["suites"][role] = recheck_child(root, child_file, role, planned, child,
                                                          artifacts, expected_default_audio_path, expected_clock_profile)
            result["pending"] = None
            checkpoint(dst, result)
        check_inputs()
        for entry in result["suites"].values():
            if file_sha256(root / Path(entry["report"])) != entry["sha256"]:
                raise ValueError("a child CPU report changed after readback")
        if result["launch_attempts"] != sum(count.values()):
            raise ValueError("CPU process attempt count differs from completed plan")
        result.update(complete=True, passed=all(r["passed"] for r in result["suites"].values()),
                      all_artifacts_unchanged=True, finished_utc=utc())
    except KeyboardInterrupt:
        result.update(interrupted_utc=utc())
        checkpoint(dst, result)
        raise
    except ArtifactChanged as exc:
        result.update(blocker=str(exc), all_artifacts_unchanged=False, blocked_utc=utc())
    except (ValueError, OSError) as exc:
        result.update(blocker=str(exc), blocked_utc=utc())
    checkpoint(dst, result)
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for role in ROLES:
        p.add_argument(f"--{role}-probe", type=Path, required=True)
        p.add_argument(f"--{role}-sha256", required=True)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--repeat", type=int, choices=range(1, 6), default=3)
    p.add_argument("--timeout", type=int, default=35)
    p.add_argument("--default-audio-path", choices=audio.DEFAULT_PCM_PATHS, default="SSE2")
    p.add_argument("--clock-profile", choices=audio.CLOCK_PROFILES)
    args = p.parse_args()
    probes = {r: (getattr(args, r.replace("-", "_")+"_probe"),
                  getattr(args, r.replace("-", "_")+"_sha256")) for r in ROLES}
    try:
        result = run_joint(ROOT, probes, args.out, args.repeat, args.timeout,
                           expected_default_audio_path=args.default_audio_path,
                           expected_clock_profile=args.clock_profile,
                           progress=lambda role, row: print(
                               f"{role}: {'PASS' if row['passed'] else 'FAIL'} {row.get('name',row.get('check'))}",
                               flush=True))
    except KeyboardInterrupt:
        print("Joint CPU verification interrupted. Check the saved pending suite; process state is not inferred.")
        return 130
    except (OSError, ValueError) as exc:
        p.exit(2, f"Joint CPU preflight: {exc}\n")
    for role, planned in result["planned_checks"].items():
        r = result["suites"].get(role)
        print(f"{role}: {r['passed_checks']}/{planned} committed passes" if r else f"{role}: no committed suite result")
    if result.get("blocker"):
        print(result["blocker"])
    print(f"Joint CPU checkpoint: {args.out / 'joint-result.json'}")
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
