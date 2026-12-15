"""Synchronize the source-only publication checkout (dry-run by default).

Usage: python scripts/sync_open_source.py [--apply] [--release-dir PATH]
Only the explicit source scopes below are synchronized. Release-owned files
are preserved; SOURCE_MANIFEST.json is regenerated only after --apply.
No Git commands are run, including through check_release.py: its checks use
a filesystem inventory supplied here instead of its Git-based inventory.
"""
from __future__ import annotations

import argparse
from datetime import date
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import sys
from types import ModuleType


ROOT = Path(__file__).resolve().parents[1]
SCOPES = (
    "native/src", "native/guest", "native/dynarmic_ext", "native/tools",
    "native/CMakeLists.txt", "src", "samples", "tests", "scripts",
)
OWNED_FILES = {
    "README.md", "AGENTS.md", "CHANGELOG.md", "CONTRIBUTING.md", "FILE_INDEX.md", "LICENSE",
    "NOTICE.md", "THIRD_PARTY.md", "requirements.txt", "requirements-legacy.txt",
    "SOURCE_MANIFEST.json", ".gitignore", ".gitattributes", "native/README.md",
    "scripts/check_release.py", "scripts/pack_system_root.py",
    "scripts/prepare_ios_inputs.py", "scripts/prepare_source_deps.py",
    "scripts/build_zbitmap.ps1",
}
OWNED_DIRS = {"docs", "LICENSES", ".git"}
EXCLUDED_FILES = {"scripts/backup_source.ps1", "scripts/open_pubg.ps1"}


def linked(path: Path) -> bool:
    # Junctions can leave the checkout just like symbolic links on Windows.
    return path.is_symlink() or (hasattr(path, "is_junction") and path.is_junction())


def load_checker(release: Path) -> ModuleType:
    path = release / "scripts" / "check_release.py"
    if linked(path.parent) or linked(path):
        raise ValueError(f"release checker must be a regular file: {path}")
    spec = importlib.util.spec_from_file_location("_publication_checker", path)
    if spec is None or spec.loader is None:
        raise ValueError(f"cannot load release checker: {path}")
    module = importlib.util.module_from_spec(spec)
    previous = sys.dont_write_bytecode
    try:
        sys.dont_write_bytecode = True  # Even a dry-run must not create caches.
        spec.loader.exec_module(module)
    finally:
        sys.dont_write_bytecode = previous
    return module


def owned(relative: Path) -> bool:
    return relative.as_posix() in OWNED_FILES or relative.parts[0] in OWNED_DIRS


def excluded(relative: Path, checker: ModuleType) -> bool:
    return (
        relative.as_posix() in EXCLUDED_FILES
        or relative.parts[:2] == ("scripts", "dev")
        or any(part in checker.SKIP or part.endswith((".app", ".framework", ".xcframework"))
               for part in relative.parts)
        or relative.suffix.lower() in checker.FORBIDDEN | {".pyo"}
        or relative.name.startswith(("dyld_shared_cache", ".env"))
        or relative.name in ("rootfs.tar", "rootfs.index")
    )


def walk_files(base: Path, start: Path, prune) -> list[Path]:
    """Return regular files without following links or pruned directories."""
    start.relative_to(base)
    for path in (start, *start.parents):
        if linked(path):
            raise ValueError(f"refusing linked path: {path}")
        if path == base:
            break
    if not start.exists():
        return []
    if start.is_file():
        return [start]
    files = []

    def walk_error(error: OSError) -> None:
        raise error

    for directory, dirs, names in os.walk(start, followlinks=False, onerror=walk_error):
        parent = Path(directory)
        keep = []
        for name in sorted(dirs):
            path = parent / name
            if prune(path.relative_to(base)):
                continue
            if linked(path):
                raise ValueError(f"refusing linked directory: {path}")
            keep.append(name)
        dirs[:] = keep
        for name in sorted(names):
            path = parent / name
            if prune(path.relative_to(base)):
                continue
            if linked(path):
                raise ValueError(f"refusing linked file: {path}")
            files.append(path)
    return files


def text_bytes(data: bytes) -> bytes | None:
    if (b"\0" in data or data.startswith((b"\x7fELF", b"\xcf\xfa\xed\xfe", b"\xfe\xed\xfa\xcf", b"MZ"))
            or any(byte < 32 and byte not in (9, 10, 12, 13) for byte in data)):
        return None
    try:
        data.decode("utf-8")
    except UnicodeDecodeError:
        return None
    data = data.replace(b"\r\n", b"\n").replace(b"\r", b"\n")
    return re.sub(rb"[ \t]+(?=\n|\Z)", b"", data)


def plan(source: Path, release: Path, checker: ModuleType):
    changes = []
    unchanged = 0
    prune = lambda relative: owned(relative) or excluded(relative, checker)
    for scope in SCOPES:
        origin = source / scope
        destination = release / scope
        if not origin.exists():
            raise ValueError(f"source scope is missing; refusing deletions: {origin}")
        # Reject file/directory mismatches before applying any part of the plan.
        if destination.exists() and origin.is_dir() != destination.is_dir():
            raise ValueError(f"file/directory conflict: {destination}")
        expected = {}
        for path in walk_files(source, origin, prune):
            relative = path.relative_to(source)
            if prune(relative):
                continue
            payload = text_bytes(path.read_bytes())
            if payload is not None:
                expected[relative] = payload
        existing = {path.relative_to(release): path
                    for path in walk_files(release, destination, prune)
                    if not prune(path.relative_to(release))}
        for relative, payload in sorted(expected.items()):
            target = release / relative
            for parent in (target, *target.parents):
                if parent == release:
                    break
                if linked(parent):
                    raise ValueError(f"refusing linked target: {parent}")
                if parent != target and parent.exists() and not parent.is_dir():
                    raise ValueError(f"file/directory conflict: {parent}")
            if target.exists():
                if not target.is_file():
                    raise ValueError(f"file/directory conflict: {target}")
                current = target.read_bytes()
                # This known publication-only difference is intentionally ignored.
                end_blanks_only = (relative.as_posix() == "scripts/build_studio.ps1"
                                   and payload.rstrip(b"\n") == current.rstrip(b"\n"))
                if current == payload or end_blanks_only:
                    unchanged += 1
                else:
                    changes.append(("UPDATE", relative, payload))
            else:
                changes.append(("ADD", relative, payload))
        for relative, path in sorted(existing.items()):
            # Excluded/binary source files are not evidence of source deletion.
            if not (source / relative).exists() and text_bytes(path.read_bytes()) is not None:
                changes.append(("DELETE", relative, None))
    return sorted(changes, key=lambda change: change[1].as_posix()), unchanged


def publication_files(release: Path, checker: ModuleType) -> list[Path]:
    # Match the checker's non-Git fallback. Keep files with forbidden suffixes
    # in this inventory so its checks can still reject them.
    return sorted(walk_files(release, release,
                             lambda relative: any(part in checker.SKIP for part in relative.parts)))


def run_check(checker: ModuleType, verify: bool = False) -> int:
    previous = sys.argv
    try:
        sys.argv = [str(checker.__file__)] + (["--verify-manifest"] if verify else [])
        print("check_release.py" + (" --verify-manifest" if verify else "") + ":", flush=True)
        return int(checker.main())
    finally:
        sys.argv = previous


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--apply", action="store_true", help="apply the printed synchronization plan")
    parser.add_argument("--release-dir", type=Path, default=ROOT / "开源文件夹")
    args = parser.parse_args()
    release = args.release_dir.expanduser().resolve(strict=True)
    if (ROOT.is_relative_to(release)
            or any(release.is_relative_to(ROOT / scope) for scope in SCOPES)):
        raise ValueError("release directory overlaps the source scopes")
    checker = load_checker(release)
    changes, unchanged = plan(ROOT, release, checker)
    mode = "APPLY" if args.apply else "DRY-RUN"
    print(f"{mode}: {release}")
    for action, relative, _ in changes:
        print(f"{action} {relative.as_posix()}")
    counts = {action: sum(change[0] == action for change in changes)
              for action in ("ADD", "UPDATE", "DELETE")}
    print(f"{mode} summary: add={counts['ADD']} update={counts['UPDATE']} "
          f"delete={counts['DELETE']} unchanged={unchanged}")
    if not args.apply:
        print("No files changed; manifest/checks run only with --apply.")
        return 0
    for action, relative, payload in changes:
        target = release / relative
        if action == "DELETE":
            target.unlink()
        else:
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(payload)
    checker.publication_files = lambda: publication_files(release, checker)
    check_result = run_check(checker)
    manifest_path = release / checker.MANIFEST
    if linked(manifest_path):
        raise ValueError(f"refusing linked manifest: {manifest_path}")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if manifest["format"] != 1 or manifest["algorithm"] != "SHA-256":
        raise ValueError("unsupported release manifest format")
    manifest["release_date"] = date.today().isoformat()
    manifest["files"] = {
        path.relative_to(release).as_posix(): hashlib.sha256(path.read_bytes()).hexdigest()
        for path in checker.publication_files() if path.name != checker.MANIFEST
    }
    manifest_path.write_bytes((json.dumps(manifest, ensure_ascii=False, indent=2) + "\n").encode("utf-8"))
    print(f"Manifest refreshed: {len(manifest['files'])} files; date={manifest['release_date']}")
    verify_result = run_check(checker, verify=True)
    return check_result or verify_result


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError, ImportError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        raise SystemExit(1)
