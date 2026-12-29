"""Install conventional project-owned IPAs and check the Studio artwork it loads."""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import plistlib
import struct
import subprocess
import zlib
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

from verify_owned_counter_journey import ROOT, QT, REPORTS, digest, no_reparse, require, write_json
from verify_studio_import_conflicts import APPROOT, OWNED

RED, BLUE, GREEN, GOLD, PURPLE = "#dd291f", "#154bd3", "#12a754", "#e8aa21", "#642ea2"


def icon(size, color, text=b""):
    def chunk(name, content):
        return (struct.pack(">I", len(content)) + name + content +
                struct.pack(">I", zlib.crc32(name + content)))
    rows = (b"\0" + bytes.fromhex(color[1:]) * size) * size
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 2, 0, 0, 0)) +
            (chunk(b"tEXt", b"Comment\0" + text) if text else b"") +
            chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def modern(*files):
    return {"CFBundlePrimaryIcon": {"CFBundleIconFiles": list(files)}}


# Normally encoded plist and PNG resources only; no guest execution.
# Each crop is solid so the output remains identifiable after Studio's resize.
CASES = (
    ("modern-xml", plistlib.FMT_XML,
     {"CFBundleIcons": modern("Launch Tile60x60", "SmallBadge"), "CFBundleIconFiles": ["Legacy Tile"],
      "CFBundleIconFile": "Fallback.png"},
     {"Launch Tile60x60@3x.png": icon(180, BLUE), "Launch Tile60x60@2x.png": icon(120, RED, b"." * 5000),
      "SmallBadge@2x.png": icon(80, GREEN), "Legacy Tile.png": icon(192, GOLD),
      "Fallback.png": icon(240, PURPLE), "AppIconDummy.png": icon(300, RED)},
     RED, BLUE),
    ("modern-binary", plistlib.FMT_BINARY,
     {"CFBundleIcons": {**modern("\u5e94\u7528\u56fe60x60"), "CFBundleAlternateIcons": {"Other": modern("Other")["CFBundlePrimaryIcon"]}},
      "CFBundleIcons~ipad": modern("Tablet"), "CFBundleIconFiles": ["Legacy Tile"]},
     {"\u5e94\u7528\u56fe60x60@2x~iphone.png": icon(120, GREEN), "Other.png": icon(220, PURPLE),
      "Tablet.png": icon(240, RED), "Legacy Tile.png": icon(180, GOLD)},
     None, GREEN),
    ("legacy-array", plistlib.FMT_BINARY,
     {"CFBundleIconFiles": ["Retro Coat", "Portable.png"], "CFBundleIconFile": "Fallback.png"},
     {"Retro Coat.png": icon(57, GREEN), "Retro Coat@2x.png": icon(114, BLUE),
      "Portable.png": icon(80, PURPLE), "Portable@3x.png": icon(240, RED), "Fallback.png": icon(260, GOLD)},
     None, BLUE),
    ("legacy-file", plistlib.FMT_XML, {"CFBundleIconFile": "Pocket Tile.png"},
     {"Pocket Tile.png": icon(57, PURPLE), "Pocket Tile@2x.png": icon(114, RED)}, None, PURPLE),
    ("legacy-file-stem", plistlib.FMT_BINARY, {"CFBundleIconFile": "Pocket Tile"},
     {"Pocket Tile.png": icon(57, PURPLE), "Pocket Tile@2x.png": icon(114, RED)}, None, RED),
    ("prefer-available-legacy", plistlib.FMT_XML,
     {"CFBundleIcons": {"CFBundlePrimaryIcon": {"CFBundleIconName": "CatalogArt", "CFBundleIconFiles": ["Unavailable"]}},
      "CFBundleIconFiles": ["Available Legacy"], "CFBundleIconFile": "Fallback.png"},
     {"Available Legacy.png": icon(120, GREEN), "Fallback.png": icon(180, GOLD), "CatalogArt.png": icon(240, RED)},
     None, GREEN),
    ("heuristic-fallback", plistlib.FMT_XML, {"CFBundleIcons": modern("Unavailable")},
     {"Icon120.png": icon(120, GOLD), "AppIcon60x60@2x.png": icon(120, BLUE), "Unrelated.png": icon(512, RED)},
     BLUE, BLUE),
    ("no-artwork", plistlib.FMT_BINARY, {"CFBundleIcons~ipad": modern("Tablet")},
     {"Tablet.png": icon(240, RED), "Unrelated.png": icon(120, BLUE)}, None, None),
)


def run_case(probe, output, case, expect):
    name, fmt, metadata, pngs, old, fixed = case
    case_root = output / name
    case_root.mkdir()
    executable, _, _, _, pin = OWNED["base"]
    parent = APPROOT / (executable + ".app")
    no_reparse(parent)
    stub = parent / executable
    no_reparse(stub)
    require(digest(stub) == pin, "owned reference executable changed")
    ipa = case_root / ("Owned-" + name + ".ipa")
    bundle = "dev.ipaworkbench.studioart." + name
    plist = dict(CFBundleIdentifier=bundle, CFBundleExecutable=executable, CFBundleDisplayName="Owned icon " + name,
                 CFBundleShortVersionString="1.0", CFBundleVersion="1", CFBundlePackageType="APPL",
                 CFBundleSupportedPlatforms=["iPhoneOS"], **metadata)
    prefix = "Payload/" + executable + ".app/"
    data = {**pngs, "Info.plist": plistlib.dumps(plist, fmt=fmt), executable: stub.read_bytes()}
    with ZipFile(ipa, "x", ZIP_DEFLATED) as archive:
        for file, content in data.items():
            archive.writestr(ZipInfo(prefix + file, (2024, 1, 2, 3, 4, 6)), content, compress_type=ZIP_DEFLATED)
    with ZipFile(ipa) as archive:
        require(archive.testzip() is None, "generated IPA did not round-trip")
    ipa_sha = digest(ipa)
    workspace, tmp = case_root/"library", case_root/"tmp"
    (workspace/"app"/"apps").mkdir(parents=True)
    (workspace/".studio-launch-fixture").touch()
    tmp.mkdir()
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("IPA_", "QT_"))}
    env.update(QT_QPA_PLATFORM="offscreen", QT_PLUGIN_PATH=str(QT/"plugins"), TEMP=str(tmp), TMP=str(tmp))
    env["PATH"] = str(QT/"bin") + os.pathsep + env["PATH"]
    with (case_root/"studio-import.log").open("xb") as log:
        p = subprocess.run([str(probe), str(workspace), str(ipa), "--inspect-import"], cwd=workspace, env=env,
                           stdout=log, stderr=subprocess.STDOUT, timeout=50, creationflags=subprocess.CREATE_NO_WINDOW)
    require(p.returncode == 0, f"{name}: Studio returned {p.returncode}")
    info = json.loads((workspace/"inspection.json").read_bytes())
    art = info["artwork"]
    expected = old if expect == "baseline" else fixed
    require(info["id"] == bundle and info["title"] == plist["CFBundleDisplayName"], f"{name}: missing imported metadata")
    require(art == ({"width":720,"height":720,"center":expected} if expected else {}),
            f"{name}: artwork {art!r}, expected {expected!r}")
    require(digest(ipa) == ipa_sha and not (workspace/"launch.json").exists() and
            not (workspace/"app"/"sandboxes").exists() and not (workspace/"app"/"logs").exists(),
            f"{name}: not a read-only artwork scan of the installed resources")
    require(info["files"] == {f:sha256(content).hexdigest() for f,content in data.items()},
            f"{name}: Studio changed packaged contents")
    return dict(case=name, mode=fmt.name, baseline=old, expected=fixed, observed=art.get("center"), ipa_sha256=ipa_sha)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--probe", type=Path, required=True)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--expect", choices=("baseline","fixed"), required=True)
    a = p.parse_args()
    require(os.name == "nt", "Windows Studio fixture")
    probe, out = a.probe.absolute(), a.out.absolute()
    for d in (ROOT, ROOT/".build", REPORTS, APPROOT.parent, APPROOT):
        no_reparse(d)
    require(out.parent == REPORTS and out.name.startswith("studio-icons-owned-") and
            probe.name == "StudioLaunchProbe.exe" and probe.is_relative_to(REPORTS),
            "use a staged Studio probe and a new owned icon report directory")
    for d in probe.parents:
        if d == REPORTS:
            break
        no_reparse(d)
    no_reparse(probe)
    out.mkdir(exist_ok=False)
    rows = [run_case(probe,out,case,a.expect) for case in CASES]
    write_json(out/"result.json", dict(scope="owned_offscreen_studio_installed_artwork", expect=a.expect,
               passed=True, guest_started=False, probe_sha256=digest(probe), cases=rows))
    for row in rows:
        print(f"{a.expect} {row['case']}: {row['observed'] or 'no artwork (placeholder)'}")


if __name__ == "__main__":
    main()
