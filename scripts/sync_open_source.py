"""Synchronize the source-only publication checkout (dry-run by default).

Usage: python scripts/sync_open_source.py [--apply] [--release-dir PATH]
Only the explicit source scopes below are synchronized. Release-owned files
are preserved; SOURCE_MANIFEST.json is regenerated only after --apply.
No Git commands are run, including through check_release.py: its checks use
a filesystem inventory supplied here instead of its Git-based inventory.
"""
from __future__ import annotations

import argparse
import ast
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
# Keep the source and binary notices in sync. Other release documentation
# and unrelated files in LICENSES remain under the publisher's control.
LEGAL_FILES = (
    "LICENSE", "NOTICE.md", "THIRD_PARTY.md", "LICENSES/dynarmic-0BSD.txt",
    "LICENSES/lzfse-BSD-3-Clause.txt", "LICENSES/boost-1.0.txt", "LICENSES/qtbase-6.8.3.txt",
)
SCOPES = (
    *LEGAL_FILES,
    "native/src", "native/guest", "native/dynarmic_ext", "native/tools",
    "native/CMakeLists.txt", "src", "samples", "tests", "scripts",
)
OWNED_FILES = {
    "README.md", "AGENTS.md", "CHANGELOG.md", "CONTRIBUTING.md", "FILE_INDEX.md",
    "requirements.txt", "requirements-legacy.txt",
    "SOURCE_MANIFEST.json", ".gitignore", ".gitattributes", "native/README.md",
    "scripts/check_release.py", "scripts/pack_system_root.py",
    "scripts/prepare_ios_inputs.py", "scripts/prepare_source_deps.py",
    "scripts/build_zbitmap.ps1",
}
OWNED_DIRS = {"docs", "LICENSES", ".git"}
EXCLUDED_FILES = {"scripts/backup_source.ps1", "scripts/open_pubg.ps1"}
# These local fixtures have already been published to the working tree.
# Retire only the reviewed copies. Never delete a release editor's changes.
RETIRED = {
    "tests/app_matrix.json": "1e703f9581b83b2efb99ab4e31b73fda323316aef9309c065ab91cc75f743331",
    # The absolute lock path was removed from this benchmark; retire the
    # reviewed copy that still matches the tree after that cleanup.
    "tests/bench_host_sched.cpp": "637270a7d2f149c75f35ab4853a416ef5c7e82f444c9b7b6780319094d9fb716",
    "tests/studio_language.json": "f783a7f2a49c2d7bc2a1b1c80507fb2a4a87bf772a5c98d054d0b717ab717bf7",
}
# UTF-8 alone also admits logs, device dumps, certificates and encoded assets.
SOURCE_SUFFIXES = {".c", ".cpp", ".h", ".inc", ".m", ".s", ".swift", ".py", ".ps1", ".cmake"}
EXTRA_FILES = {
    "native/CMakeLists.txt", "native/src/display_profiles.h.in", "src/studio/CMakeLists.txt",
    "src/display_profiles.json", "tests/studio_coverage_fixture_matrix.json",
    "samples/frameworks/resources/io-fixture.bin", "samples/native/jsc_bench.js",
    "samples/native/air/constant_switch.ll", "samples/native/air/probe.cl",
    "samples/native/air/stages.cl", "samples/native/shader_probe.metal",
    "samples/native/web_scroll.html",
}
LOCAL_DIRS = {"deriveddata", "node_modules", "payload", "firmware", "dyld-cache", "host-cache",
              "system-code", "reports", "logs", "sandboxes", "installed", "rootfs"}
# scripts/dev holds local experiments. Only what the published scripts and tests import or start is
# published, after reading it for local paths and names; local_only() reports a missing entry.
DEV = Path("scripts/dev")
DEV_FILES = {
    "analyze_frame_content.py", "api_gaps.py", "analyze_host_cadence.py", "analyze_interaction.py", "analyze_ipc_holds.py",
    "analyze_main_calls.py", "analyze_present_trace.py", "analyze_scroll.py", "compare_probes.py", "d3d12_messages.py",
    "hidden_desktop.py", "hidden_frame_probe.py", "inspect_host_capture.py", "inspect_joint_cpu_evidence.py",
    "inspect_offline_cpu_evidence.py", "inspect_owned_texture.py", "inspect_windows_checkpoint.py",
    "keyboard_trace.py", "metal_retire.py", "report_studio_coverage.py", "shim_staged.py",
    "stage_metal_tools.py", "tap_drive.py",
    "verify_host_capture.py", "verify_host_graphics.py", "verify_offline_audio.py",
    "verify_offline_audio_composition.py", "verify_offline_cpu.py", "verify_offline_pointer.py",
    "verify_offline_preview_cpu.py", "verify_owned_audio_telemetry_cpu.py", "verify_owned_overlay_cpu.py",
}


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
    name = relative.as_posix()
    return name not in LEGAL_FILES and (name in OWNED_FILES or relative.parts[0] in OWNED_DIRS)


def excluded(relative: Path, checker: ModuleType) -> bool:
    return (
        relative.as_posix().lower() in EXCLUDED_FILES
        or relative.as_posix().lower() in RETIRED
        or (relative.is_relative_to(DEV) and relative != DEV
            and relative.relative_to(DEV).as_posix() not in DEV_FILES)
        or any(part.startswith(".") or part in checker.SKIP or part in LOCAL_DIRS
               or part.endswith((".app", ".appex", ".bundle", ".framework", ".xcframework", ".sdk", ".dsym"))
               for part in relative.as_posix().lower().split("/"))
        or relative.suffix.lower() in checker.FORBIDDEN | {".pyo"}
        or relative.name.lower().startswith(("dyld_shared_cache", "devicetree.", "rootfs."))
    )


def source_file(relative: Path) -> bool:
    return relative.as_posix() in LEGAL_FILES or relative.suffix.lower() in SOURCE_SUFFIXES or relative.as_posix() in EXTRA_FILES


def review_content(relative: Path, data: bytes, checker: ModuleType) -> None:
    # Match the release checker's content rules before the first write, also
    # during dry-run. Never print the matching line (it may contain a key).
    if text_bytes(data) is None:
        raise ValueError(f"expected UTF-8 text: {relative}")
    for number, line in enumerate(data.decode("utf-8").splitlines(), 1):
        if checker.PERSONAL_PATH.search(line) or any(pattern.search(line) for pattern in checker.SECRETS):
            raise ValueError(f"review personal path or credential: {relative}:{number}")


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


def local_only(name: str, payload: bytes, unpublished: set[str]) -> set[str]:
    """The unpublished scripts/dev files that a published Python file imports or names as a path."""
    used = set()
    for node in ast.walk(ast.parse(payload.decode("utf-8-sig"), name)):
        if isinstance(node, ast.Import):
            used.update(alias.name.split(".")[-1] + ".py" for alias in node.names)
        elif isinstance(node, ast.ImportFrom):
            used.update([(node.module or "").split(".")[-1] + ".py", *(alias.name + ".py" for alias in node.names)])
        elif isinstance(node, ast.Constant) and isinstance(node.value, str):
            used.add(node.value.replace("\\", "/").rpartition("/")[2])
    return used & unpublished


def plan(source: Path, release: Path, checker: ModuleType):
    changes = []
    unchanged = 0
    prune = lambda relative: owned(relative) or excluded(relative, checker)
    # A reduced development checkout can contain src/display_profiles.json
    # but neither of the two source trees. It must not erase both of them.
    for entry in ("src/studio/CMakeLists.txt", "src/runtime/__init__.py"):
        if not (source / entry).is_file():
            raise ValueError(f"incomplete source checkout; refusing deletions: {entry}")
    absent = sorted(name for name in DEV_FILES if not (source / DEV / name).is_file())
    if absent:
        raise ValueError(f"listed in DEV_FILES but not in {DEV.as_posix()}: {', '.join(absent)}")
    unpublished = {path.name for path in (source / DEV).glob("*.py")} - DEV_FILES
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
            if prune(relative) or not source_file(relative):
                continue
            payload = text_bytes(path.read_bytes())
            if payload is None:
                raise ValueError(f"expected UTF-8 source: {relative}")
            missing = local_only(str(relative), payload, unpublished) if relative.suffix.lower() == ".py" else ()
            if missing:
                raise ValueError(f"{relative.as_posix()} uses files of {DEV.as_posix()} that are not published: "
                                 f"{', '.join(sorted(missing))}; read them and add them to DEV_FILES")
            expected[relative] = payload
        existing = {path.relative_to(release): path
                    for path in walk_files(release, destination, prune)
                    if not prune(path.relative_to(release)) and source_file(path.relative_to(release))}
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
    changed = set()
    for _, relative, payload in changes:
        changed.add(relative)
        if payload is not None:
            review_content(relative, payload, checker)
    for path in publication_files(release, checker):
        relative = path.relative_to(release)
        if relative in changed:
            continue
        name = relative.as_posix()
        if name in RETIRED:
            if hashlib.sha256(path.read_bytes()).hexdigest() != RETIRED[name]:
                raise ValueError(f"review modified local fixture before removal: {relative}")
            changes.append(("DELETE", relative, None))
            continue
        if relative.parts[0] in {"docs", "LICENSES"}:
            allowed = not excluded(relative, checker) and relative.suffix.lower() in {".md", ".txt"}
        else:
            allowed = owned(relative) or (not prune(relative) and source_file(relative)
                                          and any(relative.is_relative_to(scope) for scope in SCOPES))
        if not allowed:
            raise ValueError(f"unexpected release file; review before publishing: {relative}")
        review_content(relative, path.read_bytes(), checker)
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
        print("No files changed; full release checks and manifest refresh run only with --apply.")
        return 0
    for action, relative, payload in changes:
        target = release / relative
        if action == "DELETE":
            target.unlink()
        else:
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(payload)
    checker.publication_files = lambda: publication_files(release, checker)
    if run_check(checker):
        return 1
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
    return run_check(checker, verify=True)


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError, ImportError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        raise SystemExit(1)
