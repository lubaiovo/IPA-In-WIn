"""The daemons of the system that an App asked for start with it at its next launch, and the App need not wait for them."""
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

NAME = "dev.ipaworkbench.native.nativeservicesahead"
ASKED = "com.apple.audiomxd"
# Not started for anybody that only had them in a file: a daemon that does not exist, one that is not started on this
# device at all, and the one that brings the user's pictures along.
NEVER = ("com.example.nothing", "com.apple.lsd", "com.apple.assetsd")


def launch(runner, scene, app, cache, shim, host, device, every, **more):
    run = subprocess.run([str(v) for v in (
        runner, scene, "--client-app", app, "--dyld-cache", cache, "--dyld-start", "--launchd-service",
        "com.apple.frontboard.systemappservices", "--shim", shim, "--hidden-window", "--mute-audio", "--fast-faults",
        "--host-cache", host, "--device-state", device, "--exec-timeout-ms", 120000, "--", NAME)],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, creationflags=0x08000000, env=os.environ | more)
    every.write(run.stdout)
    text = run.stdout.decode("utf8", "replace").replace("\r\n", "\n")
    assert run.returncode == 0 and "services asked" in text, text[-1500:]
    ahead = re.search(r"^\[services\] started with the App: (.*)$", text, re.M)
    return {"ahead": ahead[1].split() if ahead else [],
            "steps": re.findall(r"^\[services\] (ahead|up|not waited for): (\S+) (?:at|after) (\d+) ms$", text, re.M),
            "answer_ms": int(re.search(r"^audio session: category 1, \d+ Hz, (\d+) ms$", text, re.M)[1])}


def known(file):
    lines = file.read_text("utf8").splitlines()
    assert lines[0] == "services 1", lines[:1]
    return {label: (int(after), int(unused)) for label, after, unused in map(str.split, lines[1:])}


def verify(runner, scene, app, cache, shim, log):
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp, Path(log).open("wb") as every:
        host, file = Path(tmp) / "host", Path(tmp) / "host/services" / (NAME + ".txt")
        run = lambda name, **more: launch(runner, scene, app, cache, shim, host, Path(tmp) / name, every, **more)
        first = run("first")
        assert not first["ahead"], first
        learned = known(file)
        assert ASKED in learned and all(unused == 0 for _, unused in learned.values()), learned
        second = run("second")
        assert ASKED in second["ahead"] and set(second["ahead"]) <= set(learned), (second, learned)
        # What a file claims is no reason to start anything else, and a file that cannot be read is none to fail.
        file.write_text("services 1\n" + "".join(f"{label} 10 0\n" for label in (*NEVER, ASKED)), encoding="utf8")
        third = run("third")
        assert third["ahead"] == [ASKED], third
        file.write_bytes(b"services 1\n\xff\xfe 1 2 3\n" + b"x" * 5000)
        fourth = run("fourth")
        assert not fourth["ahead"] and ASKED in known(file), fourth
        # IPA_SERVICES_AHEAD=0 is the App alone, as before.
        fifth = run("fifth", IPA_SERVICES_AHEAD="0")
        assert not fifth["ahead"] and ASKED in known(file), fifth
        # They start one after the other (IPA_SERVICES_AT_ONCE=1, as on a host with few processors): the next one when
        # the last has taken its endpoints, or has not within a second, so that they do not take the processors from the
        # App's own launch. One that another daemon asked for in the meantime is not started twice.
        before = known(file)
        assert len(before) >= 2, before
        sixth = run("sixth", IPA_SERVICES_AT_ONCE="1")
        steps = sixth["steps"]
        tried = [(i, label) for i, (step, label, _) in enumerate(steps) if step == "ahead"]
        assert ASKED in sixth["ahead"] and len(sixth["ahead"]) >= 2 and set(sixth["ahead"]) <= set(before), (sixth, before)
        order = sorted(before, key=lambda label: (before[label][0], label))
        assert [label for _, label in tried] == order[:len(tried)], (steps, before)  # all of them unless the App has left
        for (_, last), (at, _) in zip(tried, tried[1:]):
            assert last not in sixth["ahead"] or any(step != "ahead" and label == last for step, label, _ in steps[:at]), steps
        return {"first": first, "second": second, "third": third, "fourth": fourth, "fifth": fifth, "sixth": sixth,
                "learned": sorted(learned)}


def build(output_dir=None):
    root = Path(__file__).resolve().parents[1]
    sys.path[:0] = [str(root / "scripts")]
    from build_native_dyld_sample import build_system_sample, entitle
    flags = "-framework UIKit -framework Foundation -framework AVFoundation -lobjc -fobjc-arc".split()
    return entitle(build_system_sample("NativeServicesAhead", "services_ahead.m", *flags,
                                       **({"output_dir": output_dir} if output_dir else {})), NAME)


if __name__ == "__main__":
    import argparse
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--shim", type=Path, required=True)
    parser.add_argument("--scene", type=Path, required=True)
    parser.add_argument("--cache", type=Path, default=root / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    parser.add_argument("--out", type=Path, required=True, help="a new folder")
    args = parser.parse_args()
    args.out.mkdir(parents=True)
    print(json.dumps(verify(args.runner, args.scene, build(args.out.resolve()), args.cache, args.shim, args.out / "run.log"),
                     ensure_ascii=False, indent=1))
