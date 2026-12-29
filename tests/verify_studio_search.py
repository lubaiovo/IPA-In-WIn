"""Exercise Studio search and import lifecycle offscreen without launching any installed app."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess

from verify_owned_counter_journey import ROOT, QT, REPORTS, digest, no_reparse, require, write_json

SAMPLES = (
    ("ProbeColors.ipa", "Caf\u00e9 Lab.ipa", "120e5007703f50c30ae36c5f1e667ce8f0e11378aedf8671eaae9568fe8dc856"),
    ("ProbeUIKit.ipa", "Studio Tools.ipa", "f07dc8b8bc80c955a0d63246db1ba9de4db8ce763e69a2a7bfbfc9f6a6eef0f1"),
)
SCENARIOS = {
    "search": ("--inspect-library-search",
               b"PASS Studio drop/search: canonical original filename, combined terms, isolated matches and clear"),
    "queue": ("--inspect-import-queue",
              b"PASS Studio queues two sequential drops and installs both without launching"),
    "queue-failure": ("--inspect-import-queue-failure",
                      b"PASS Studio reports a missing IPA and installs both later queued drops"),
    "close-keep": ("--inspect-import-close-keep",
                   b"PASS Studio defaults to keeping imports and resumes the queue"),
    "close-discard": ("--inspect-import-close-discard",
                      b"PASS Studio pauses queued imports during close decision and discards only after confirmation"),
    "failure-list": ("--inspect-import-failure-list",
                     b"PASS Studio scrolls and copies all 40 import failures without full paths or blocking successful installs"),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--scenario", choices=SCENARIOS, default="search")
    args = parser.parse_args()
    mode, marker = SCENARIOS[args.scenario]
    require(os.name == "nt", "Windows Studio fixture")
    probe = args.probe.absolute()
    out = args.out.absolute()
    for parent in (ROOT, ROOT / ".build", REPORTS, ROOT / "app", ROOT / "app" / "apps"):
        no_reparse(parent)
    require(out.parent == REPORTS and out.name.startswith("studio-search-owned-")
            and probe.name == "StudioLaunchProbe.exe" and probe.is_relative_to(REPORTS),
            "use fresh .build/reports/studio-search-owned-* and an isolated built StudioLaunchProbe")
    for parent in probe.parents:
        if parent == REPORTS:
            break
        no_reparse(parent)
    no_reparse(probe)
    inputs = []
    for name, alias, sha in SAMPLES:
        source = ROOT / "app" / "apps" / name
        no_reparse(source)
        require(digest(source) == sha, "unexpected owned fixture: " + name)
        inputs.append((source, alias, sha))

    out.mkdir(exist_ok=False)
    workspace, incoming, tmp = (out / part for part in ("library", "incoming", "tmp"))
    (workspace / "app" / "apps").mkdir(parents=True)
    (workspace / ".studio-launch-fixture").touch()
    incoming.mkdir()
    tmp.mkdir()
    copies = []
    for source, alias, sha in inputs:
        target = incoming / alias
        shutil.copyfile(source, target)
        require(digest(target) == sha, "owned copy differs")
        copies.append(str(target))
    env = dict(os.environ, QT_QPA_PLATFORM="offscreen", QT_PLUGIN_PATH=str(QT / "plugins"),
               PATH=str(QT / "bin") + os.pathsep + os.environ.get("PATH", ""), TEMP=str(tmp), TMP=str(tmp))
    log = out / "studio-search.log"
    with log.open("xb") as stream:
        proc = subprocess.run([str(probe), str(workspace), copies[0], mode, copies[1]],
                              cwd=workspace, env=env, stdout=stream, stderr=subprocess.STDOUT,
                              creationflags=subprocess.CREATE_NO_WINDOW, timeout=45)
    passed = proc.returncode == 0 and marker in log.read_bytes()
    write_json(out / "result.json", dict(scope="owned_offscreen_studio_" + args.scenario, passed=passed,
                                         probe_sha256=digest(probe), exit=proc.returncode,
                                         inputs={source.name: sha for source, _, sha in inputs}))
    if passed:
        print(marker.decode())
    else:
        print(f"search probe exit {proc.returncode}; see {log}")
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
