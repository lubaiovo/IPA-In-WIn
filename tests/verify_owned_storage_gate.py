"""Offline gate for the staged Windows C++ volume probe. It creates only owned fixtures."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

import verify_owned_volume_migration as migration


def check_expected(observed, expected):
    assert observed == expected, (observed, expected)


def count_line(output, marker):
    line, = [line for line in output.splitlines() if line.startswith(marker + " ")]
    return {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", line)}


def execute(exe, stage, label, args):
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("IPA_")}
    env.update(TEMP=str(stage), TMP=str(stage))
    result = subprocess.run([exe, *args], cwd=stage, env=env, capture_output=True, timeout=60,
                            creationflags=subprocess.CREATE_NO_WINDOW | subprocess.IDLE_PRIORITY_CLASS)
    for channel, data in (("stdout", result.stdout), ("stderr", result.stderr)):
        with (stage / f"{label}.{channel}").open("xb") as f:
            f.write(data)
    assert result.returncode == 0, (label, result.returncode, result.stdout, result.stderr)
    return result.stdout.decode("ascii"), result.stderr.decode("ascii")


def run(exe, parent):
    def component(name):
        directory = parent / name
        directory.mkdir(exist_ok=False)
        return directory

    reopened, notes = execute(exe, component("save"), "save", ["--verify-owned-volume"])
    saved = count_line(reopened, "owned-volume")
    check_expected(saved, {"cases": 7, "isolated_reopens": 3, "reopens": 17, "injected": 6,
                           "cancellations": 3, "prior_saves_checked": 10, "queued_retries": 3,
                           "compared_bytes": 798382, "pending_diff": 0, "reopened_diff": 0})
    assert notes.count("application data commit failed: data file ") == 6
    resized_text, notes = execute(exe, component("resize"), "resize", ["--verify-owned-volume-resize"])
    resized = count_line(resized_text, "owned-volume-resize")
    check_expected(resized, {"cases": 6, "reopens": 24, "removed_bytes": 1154096,
                             "reopened_zero_bytes": 2498566, "compared_bytes": 14449467})
    assert not notes, notes
    migrated = migration.run(exe, component("migration"))
    checkpoint_dir = component("checkpoint")
    output, notes = execute(exe, checkpoint_dir, "checkpoint", ["--verify-owned-volume-checkpoint"])
    assert notes.count("application data commit failed: disk I/O error") == 2, notes
    checkpointed = count_line(output, "owned-checkpoint")
    check_expected(checkpointed, {"cases": 3, "injected": 2, "timed_updates": 1,
                                  "success_without_wal_sync": 0, "checkpointed_before_close": 3})
    print(output, end="")
    output, notes = execute(exe, checkpoint_dir, "fresh-process", ["--reopen-owned-volume-checkpoint"])
    assert not notes, notes
    new_process = count_line(output, "owned-checkpoint-reopen")
    check_expected(new_process, {"cases": 3, "exact_bytes": 235149})
    return {"save_failure_and_reopen": saved, "resize": resized, "legacy_migration": migrated["cases"],
            "deferred_checkpoint": checkpointed, "independent_process_reopen": new_process}


def main():
    if not __debug__:
        raise RuntimeError("do not disable fixture assertions")
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument("--probe", type=Path, required=True)
    args.add_argument("--stage", required=True)
    ns = args.parse_args()
    candidate = ns.probe.absolute()
    if not re.fullmatch(r"owned-volume-gate-[a-z0-9-]+", ns.stage):
        args.error("choose a fresh owned-volume-gate-* name")
    if (candidate.parent.parent != migration.REPORTS or not candidate.parent.name.startswith("owned-volume-") or
            candidate.name != "owned-data-volume-win-probe.exe"):
        args.error("choose only the staged project volume probe")
    for p in (migration.ROOT, migration.ROOT / ".build", migration.REPORTS, candidate.parent, candidate):
        migration.real(p)
    work = migration.REPORTS / ns.stage
    work.mkdir(exist_ok=False)
    report = run(candidate, work)
    report["candidate_sha256"] = hashlib.sha256(candidate.read_bytes()).hexdigest()
    report["scope"] = "Independently isolated Windows host volume components; no guest, Studio UI, release, real data or power-cut simulation."
    with (work / "result.json").open("x", encoding="utf8") as f:
        json.dump(report, f, indent=2)
    print("Passed isolated storage gate:", (work / "result.json").relative_to(migration.ROOT))


if __name__ == "__main__":
    main()
