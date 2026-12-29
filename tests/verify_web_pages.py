"""Pages of a site in an App (SFSafariViewController) and logins (ASWebAuthenticationSession), with a site inside the sample."""
import json
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from verify_window_keyboard import Window

PAGE, LOGIN, PRIVATE = (195, 140), (195, 420), (195, 700)  # what a tap on the sample opens
DONE, FIRST, SECOND, OK = (32, 69), (195, 171), (195, 311), (255, 476)  # on a page
CANCEL, ENTER = (40, 95), (195, 203)  # on a login
NOT_NOW, GO = (128, 488), (262, 488)  # on the question before it
REFUSED = r"^login answered none error com\.apple\.AuthenticationServices\.WebAuthenticationSession 1 on main 1$"
RETURNED = r"^login answered web-sample://login\?code=42&state=a%20b error none 0 on main 1$"
STEPS = [
    (PAGE, r"^page loaded 1$"), (FIRST, r"^site: /second cookie none$"), (SECOND, None), (OK, r"^site: /confirmed-true cookie none$"),
    (DONE, r"^page finished, still there 0$"),
    (LOGIN, r"^login private 0 started 1$"), (NOT_NOW, REFUSED),
    (LOGIN, r"^login private 0 started 1$"), (GO, r"^site: /login cookie none$"), (ENTER, RETURNED),
    (LOGIN, r"^login private 0 started 1$"), (GO, r"^site: /login cookie session=open$"), (CANCEL, REFUSED),  # the cookies of a login stay
    (PRIVATE, r"^site: /login cookie none$"), (ENTER, RETURNED),  # no question, no cookies
]


def run(runner, scene, app, cache, shim, log, steps, *, seconds, extra=()):
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
        settings = Path(tmp) / "display.json"
        settings.write_text(json.dumps({"profile": "iphone13", "orientation": "portrait", "languages": ["en"], "region": "US"}), encoding="utf8")
        with Path(log).open("wb") as file:
            process = subprocess.Popen([str(v) for v in (
                runner, scene, "--client-app", app, "--dyld-cache", cache, "--dyld-start", "--launchd-service",
                "com.apple.frontboard.systemappservices", "--shim", shim, "--hidden-window", "--mute-audio", "--device-state", Path(tmp) / "device",
                "--display-settings", settings, *extra, "--exec-timeout-ms", seconds * 1000,
                "--", "dev.ipaworkbench.native.nativewebpages")], stdout=file, stderr=subprocess.STDOUT, creationflags=0x08000000)
        try:
            w = Window(process, log, time.monotonic() + seconds)
            w.wait(r"^web sample ready$")
            time.sleep(1)
            for tapped, heard in steps:
                w.click(*tapped)
                if heard:
                    w.wait(heard)
                time.sleep(2.5)  # the page is drawn, or the sheet is gone
            w.post(w.frame, 0x10, 0, 0)
            process.wait(15)
        finally:
            process.kill()
            process.wait()
        text = w.text()
    assert process.returncode == 0, process.returncode
    assert not re.findall(r"unimplemented: a page of Safari.+", text), text[-3000:]
    return text


def verify(runner, scene, app, cache, shim, log, *, seconds=150, extra=()):
    text = run(runner, scene, app, cache, shim, log, STEPS, seconds=seconds, extra=extra)
    answers = re.findall(r"^login answered (\S+)", text, re.M)
    assert answers == ["none", "web-sample://login?code=42&state=a%20b", "none", "web-sample://login?code=42&state=a%20b"], answers
    # A site that cannot be reached, for the runner has no network: the App hears that nothing was loaded.
    text = run(runner, scene, app, cache, shim, Path(log).with_name("unreachable.log"), [(PAGE, r"^page loaded 0$"), (DONE, r"^page finished, still there 0$")],
               seconds=60, extra=[*extra, "--diag-env", "WEB_URL=https://example.com"])
    failures = re.findall(r"^\[web page\] .+", text, re.M)
    assert failures == ["[web page] NSURLErrorDomain -1009"], failures
    return {"answers": answers, "unreachable": failures}


def build(output_dir=None):
    root = Path(__file__).resolve().parents[1]
    sys.path[:0] = [str(root / "scripts")]
    from build_native_dyld_sample import build_system_sample
    frameworks = [flag for name in ("UIKit", "Foundation", "CoreGraphics", "SafariServices", "AuthenticationServices") for flag in ("-framework", name)]
    return build_system_sample("NativeWebPages", "web_pages.m", *frameworks, "-lobjc", "-fobjc-arc", **({"output_dir": output_dir} if output_dir else {}))


if __name__ == "__main__":
    import argparse
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--shim", type=Path, required=True)
    parser.add_argument("--scene", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, help="a new folder")
    args = parser.parse_args()
    args.out.mkdir(parents=True)
    print(json.dumps(verify(args.runner, args.scene, build(args.out.resolve()), root / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                            args.shim, args.out / "run.log"), ensure_ascii=False, indent=1))
