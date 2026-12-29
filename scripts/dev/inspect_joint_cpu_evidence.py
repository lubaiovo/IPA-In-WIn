"""Read a saved joint synthetic CPU checkpoint without running a probe."""
from __future__ import annotations

import sys
sys.dont_write_bytecode = True

import argparse
import json
from pathlib import Path
import re

import inspect_offline_cpu_evidence as archive
import verify_offline_cpu as joint
from verify_host_graphics import ROOT, file_sha256


HEX = re.compile(r"[a-f0-9]{64}")


def valid_digest(value):
    return isinstance(value, str) and HEX.fullmatch(value) is not None


def artifact_expectations(root, r):
    build = archive.bounded(root / ".build", root)
    pins = r.get("artifact_pins")
    if not isinstance(pins, dict) or set(pins) != set(joint.ROLES):
        raise ValueError("invalid joint CPU artifact roles")
    table = {}
    for role, prefix in joint.ROLES.items():
        item = pins[role]
        if (not isinstance(item, dict) or not isinstance(item.get("path"), str) or
            not valid_digest(item.get("sha256"))):
            raise ValueError(f"{role}: malformed CPU artifact identity")
        path = archive.bounded(root / Path(item["path"]), build)
        if path.suffix.casefold() != ".exe" or not path.name.casefold().startswith(prefix):
            raise ValueError(f"{role}: incorrect CPU artifact role")
        table[role] = (path, item["sha256"])
    if len({p for p, _ in table.values()}) != 4 or len({d for _, d in table.values()}) != 4:
        raise ValueError("CPU artifact identities must remain distinct")
    return table


def pointer_contents(path, child):
    # The older archive reader checks stored hashes. Reparse committed logs
    # independently as well, and retain the original repeat consistency rule.
    problems = []
    fingerprints = {}
    for row in child["checks"]:
        if not row["passed"]:
            continue
        log = archive.bounded(path.parent / row["log"], path.parent)
        stdout, stderr = archive.committed_output(archive.text(log), row["exit_code"], row["failure"])
        issue = joint.pointer.evidence_issue(row["name"], stdout, stderr)
        if issue:
            problems.append(f"{row['log']}: {issue}")
        previous = fingerprints.setdefault(row["name"], row["stdout_sha256"])
        if previous != row["stdout_sha256"]:
            problems.append(f"{row['log']}: pointer repeat fingerprint differs")
    return problems


def inspect_joint(root, source):
    root = root.resolve(strict=True)
    build = archive.bounded(root / ".build", root)
    report_base = archive.bounded(build / "reports", build)
    path = archive.bounded(root / Path(source), report_base)
    if path.name != "joint-result.json":
        raise ValueError("read an explicit joint-result.json in .build/reports")
    identity = file_sha256(path)
    r = json.loads(archive.text(path))
    if (not isinstance(r, dict) or type(r.get("schema")) is not int or r["schema"] != 1 or
        r.get("suite") != "joint-offline-cpu"):
        raise ValueError("unsupported joint CPU checkpoint")
    repeats = r.get("repeats")
    default = r.get("expected_default_audio_path")
    clock_profile = (joint.audio.validate_clock_profile(r["expected_clock_profile"])
                     if "expected_clock_profile" in r else None)
    if type(repeats) is not int or not 1 <= repeats <= 5 or default not in joint.audio.DEFAULT_PCM_PATHS:
        raise ValueError("invalid joint CPU plan settings")
    expected = joint.planned_counts(repeats)
    counts = r.get("planned_checks")
    if not isinstance(counts, dict) or counts != expected or any(type(n) is not int for n in counts.values()):
        raise ValueError("joint check counts do not match the plan")
    complete, passed = r.get("complete"), r.get("passed")
    if type(complete) is not bool or type(passed) is not bool:
        raise ValueError("invalid joint CPU checkpoint status")
    if any(r.get(k) is not False for k in ("device_verified", "real_ipa_verified", "build_performed")):
        raise ValueError("not an offline-only CPU checkpoint")
    pending = r.get("pending")
    roles = tuple(expected)
    suites = r.get("suites")
    if not isinstance(suites, dict) or set(suites) != set(roles[:len(suites)]):
        raise ValueError("committed CPU roles are not a prefix of the joint plan")
    if (complete and (pending is not None or set(suites) != set(expected))) or (passed and not complete):
        raise ValueError("joint completion is inconsistent with pending or missing suites")
    if pending is not None:
        if (not isinstance(pending, dict) or len(suites) >= len(roles) or
            pending.get("role") != roles[len(suites)] or not isinstance(pending.get("report"), str)):
            raise ValueError("pending CPU suite is not the next role")
        wanted = path.parent / roles[len(suites)] / "result.json"
        if root / Path(pending["report"]) != wanted:
            raise ValueError("pending CPU result is not the fixed child path")
        # No stat/open for pending evidence. Existing material is not committed.
    attempts = r.get("launch_attempts")
    if type(attempts) is not int or not 0 <= attempts <= sum(expected.values()):
        raise ValueError("invalid committed process attempt count")
    if complete and (attempts != sum(expected.values()) or r.get("all_artifacts_unchanged") is not True):
        raise ValueError("complete CPU result lacks artifact or attempt-count evidence")

    artifacts = artifact_expectations(root, r)
    issues = []
    checked = {}
    for role, (artifact, digest) in artifacts.items():
        if not artifact.is_file():
            issues.append(f"{role}: pinned CPU artifact missing")
        elif file_sha256(artifact) != digest:
            issues.append(f"{role}: pinned CPU artifact SHA-256 differs")

    for role in roles[:len(suites)]:
        entry = suites[role]
        path_expected = path.parent / role / "result.json"
        if (not isinstance(entry, dict) or entry.get("suite") != joint.SUITES[role] or
            not isinstance(entry.get("report"), str) or root / Path(entry["report"]) != path_expected or
            not valid_digest(entry.get("sha256")) or type(entry.get("passed")) is not bool):
            raise ValueError("committed CPU suite has an invalid role, path, or identity")
        nums = [entry.get(k) for k in ("planned_checks", "recorded_checks", "passed_checks")]
        if (any(type(n) is not int for n in nums) or nums[0] != expected[role] or nums[1] != nums[0] or
            not 0 <= nums[2] <= nums[1] or entry["passed"] != (nums[2] == nums[1]) or
            entry.get("archive_state") != ("verified CPU archive" if entry["passed"] else "recorded CPU failure")):
            raise ValueError("committed CPU counts or outcome contradict the joint plan")
        f = archive.bounded(path_expected, path.parent)
        if not f.is_file():
            issues.append(f"{role}: committed result missing")
            continue
        if file_sha256(f) != entry["sha256"]:
            issues.append(f"{role}: committed result SHA-256 differs")
            continue
        child = json.loads(archive.text(f))
        if not isinstance(child, dict):
            raise ValueError("committed CPU result must be an object")
        try:
            joint.confirm_child_inputs(role, child, artifacts, default, clock_profile)
            info = archive.inspect(root, f)
            if info["suite"] != entry["suite"] or info["planned_checks"] != expected[role]:
                raise ValueError("committed child type or plan differs")
            if info["passed_checks"] != nums[2] or info["recorded_checks"] != nums[1]:
                raise ValueError("committed child counts differ")
            if info["state"] != entry["archive_state"]:
                desc = "; ".join(info["issues"]) or info["state"]
                raise ValueError(f"committed child status differs: {desc}")
            if role == "pointer":
                failures = pointer_contents(f, child)
                if failures:
                    raise ValueError("; ".join(failures))
            if file_sha256(f) != entry["sha256"]:
                raise ValueError("committed child changed during inspection")
        except (ValueError, OSError) as ex:
            issues.append(f"{role}: {ex}")
        else:
            checked[role] = info["passed_checks"]

    recorded = sum(entry["recorded_checks"] for entry in suites.values())
    if attempts < recorded or passed != (complete and all(entry["passed"] for entry in suites.values())):
        raise ValueError("joint process count or overall pass flag contradicts committed suites")
    if file_sha256(path) != identity:
        issues.append("joint checkpoint changed during inspection")
    state = ("evidence missing or changed" if issues else
             "incomplete; process state unknown" if not complete else
             "verified joint CPU archive" if passed else "recorded joint CPU failure")
    return dict(report=str(path.relative_to(root)), state=state,
                planned_checks=expected, committed_counts=checked,
                expected_clock_profile=clock_profile, pending_role=pending["role"] if pending else None,
                issues=issues, process_started=False, process_check_performed=False, process_state="not inspected",
                scope="archived synthetic CPU evidence only; no device or real IPA validation")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("report", type=Path)
    args = p.parse_args()
    try:
        result = inspect_joint(ROOT, args.report)
    except (ValueError, OSError) as exc:
        result = dict(report=str(args.report), state="invalid or unreadable joint CPU evidence",
                      issue=str(exc), process_started=False, process_check_performed=False, process_state="not inspected")
        print(json.dumps(result, ensure_ascii=False, indent=2))
        return 2
    print(json.dumps(result, ensure_ascii=False, indent=2))
    return 0 if result["state"] == "verified joint CPU archive" else 1


if __name__ == "__main__":
    raise SystemExit(main())
