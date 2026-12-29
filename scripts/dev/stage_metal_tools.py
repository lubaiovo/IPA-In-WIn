"""Assemble and verify a private Windows shader toolchain for a local test run.

Uses files already installed on this machine. No installer or redistribution.
"""
import hashlib
import json
from pathlib import Path
import shutil
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
from build_cpu import run_build
from compile_native_msl import find_dxc, has_dxil


def stage(native: Path, check: Path):
    base = Path(sys.base_prefix)
    python = native / "python"
    scripts = native / "scripts"
    dxc = native / ".build/native-deps/dxc/bin/x64"
    for directory in (python, scripts, dxc, check):
        directory.mkdir(parents=True, exist_ok=False)
    tag = "python%d%d" % sys.version_info[:2]
    for name in ("python.exe", tag + ".dll", "python3.dll", "LICENSE.txt", "vcruntime140.dll", "vcruntime140_1.dll"):
        shutil.copyfile(base / name, python / name)
    for pattern in ("_hashlib.pyd", "_queue.pyd", "select.pyd", "libcrypto*.dll", "zlib*.dll"):
        for src in (base / "DLLs").glob(pattern):
            shutil.copyfile(src, python / src.name)
    # _pth ignores the registry, PYTHONPATH, site packages and the current
    # working directory. Use a plain zip so importing doesn't require zlib.
    (python / (tag + "._pth")).write_text(f".\n{tag}.zip\n../scripts\n", encoding="ascii")
    with zipfile.ZipFile(python / (tag + ".zip"), "x") as stdlib:
        for src in sorted((base / "Lib").glob("*.py")):
            stdlib.write(src, src.name)
        for package in ("collections", "concurrent", "encodings", "importlib", "json", "pathlib", "re", "urllib",
                        "logging", "string", "compression"):
            for src in sorted((base / "Lib" / package).rglob("*.py")):
                stdlib.write(src, src.relative_to(base / "Lib"))
    for name in ("compile_metal_library.py", "compile_native_msl.py", "msl_to_hlsl.py", "metal_tessellation.py"):
        shutil.copyfile(ROOT / "scripts" / name, scripts / name)
    source = find_dxc().parent
    for name in ("dxc.exe", "dxcompiler.dll", "dxil.dll"):
        shutil.copyfile(source / name, dxc / name)
    shutil.copyfile(ROOT / "samples/native/shader_probe.metal", check / "source.metal")
    (check / "options.json").write_text("{}", encoding="ascii")
    with (check / "translate.log").open("xb") as log:
        result = run_build([python / "python.exe", "-E", "-s", scripts / "compile_metal_library.py",
                            check, "98", "0"], stdout=log, stderr=log, cwd=check, timeout=70)
    if result.returncode:
        raise RuntimeError(f"staged Metal translator failed, see {check / 'translate.log'}")
    response = json.loads((check / "result.json").read_bytes())
    if not response.get("functions") or not Path(response["compiler"][0]).samefile(dxc / "dxc.exe"):
        raise RuntimeError(f"expected a local DXC compilation, see {check / 'result.json'}")
    data = (check / "0.dxil").read_bytes()
    if not has_dxil(data) or hashlib.sha256(data).hexdigest() != response["functions"][0]["dxil_sha256"]:
        raise RuntimeError("invalid DXIL output")
    files = {p.relative_to(native).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
             for directory in (python, scripts, dxc) for p in sorted(directory.iterdir()) if p.is_file()}
    (check / "files.json").write_text(json.dumps(files, indent=2), encoding="utf8")
    return files
