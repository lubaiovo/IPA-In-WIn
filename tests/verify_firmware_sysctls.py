"""Check preparation and recovery using just a local 21D61 kernel IM4P."""

import argparse
import hashlib
import json
import plistlib
import sys
import tempfile
import zipfile
from pathlib import Path
from unittest.mock import patch, Mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import build_release
import firmware_sysctls as table
import prepare_system_files as prepare
import setup_ios
from long_task import Cancelled


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel", type=Path)
    args = parser.parse_args()
    # Match the same restore identity across install variants. An unrelated
    # device in the manifest must not affect selection.
    def identity(model, path):
        return {"Info": {"DeviceClass": model}, "Manifest": {"KernelCache": {"Info": {"Path": path}}}}
    selected = identity("d84ap", "kernel")
    manifest = {"BuildIdentities": [identity("other", "absent"), selected, selected]}

    def cancel():
        raise Cancelled

    # Exercise the upgrade path with the same manifest and a local kernel.
    # Only the outer IPSW checks are mocked for this synthetic archive.
    with tempfile.TemporaryDirectory(dir=ROOT / ".build") as temp:
        space = setup_ios.Workspace(Path(temp))
        space.runner.mkdir(parents=True)
        for name in setup_ios.BESIDE:
            if name != table.FILENAME:
                (space.runner / name).write_bytes(b"fixture")
        space.system.mkdir(parents=True)
        sample = Path(temp) / "fixture.zip"
        with zipfile.ZipFile(sample, "w") as archive:
            archive.writestr("BuildManifest.plist", plistlib.dumps(manifest))
            archive.writestr("kernel", args.kernel.read_bytes())
            try:
                table.from_firmware(archive, cancel)
            except Cancelled:
                pass
            else:
                raise AssertionError("decompression ignored cancellation")
        with patch.object(setup_ios, "inspect") as inspect, patch.object(prepare, "verify") as verify:
            task = Mock(spec=prepare.Task)
            assert not setup_ios.restore_catalogue(space, sample, task)
            inspect.assert_called_once_with(sample)
            verify.assert_called_once_with(sample, task)
        payload = (space.runner / table.FILENAME).read_bytes()
        assert (space.system / "runner" / table.FILENAME).read_bytes() == payload
    assert hashlib.sha256(payload).hexdigest() == table.SHA256
    assert table.FILENAME.lower() in build_release.FORBIDDEN_NAMES
    assert Path(table.__file__).name in build_release.SETUP_SCRIPTS
    assert (build_release.DEPS / build_release.LICENSES["xbyak.txt"]).is_file()
    with tempfile.TemporaryDirectory(dir=ROOT / ".build") as temp:
        space = setup_ios.Workspace(Path(temp))
        space.runner.mkdir(parents=True)
        beside = space.pending / "runner"
        beside.mkdir(parents=True)
        for name in setup_ios.BESIDE:
            if name != table.FILENAME:
                (beside / name).write_bytes(b"fixture")
        prepare.record(space.pending)
        assert setup_ios.place_beside(space.pending, space.runner) == [table.FILENAME]
        (beside / table.FILENAME).write_bytes(payload)
        (space.pending / prepare.RECORD).unlink()
        prepare.record(space.pending)
        sizes = json.loads((space.pending / prepare.RECORD).read_bytes())["files"]
        assert sizes["runner/" + table.FILENAME] == len(payload)
        assert not setup_ios.missing(space.pending)
        setup_ios.publish(space)
        target = space.runner / table.FILENAME
        assert target.read_bytes() == payload
        target.unlink()
        assert not setup_ios.place_beside(space.system, space.runner) and target.read_bytes() == payload
        (space.system / "runner" / table.FILENAME).write_bytes(payload[:-1])
        assert setup_ios.missing(space.system) == ["runner/" + table.FILENAME]
    print("PASS: kernel selection, cancel, digest, package lists, old/missing, record, publish, restore, truncation")


if __name__ == "__main__":
    main()
