"""Compare the four shipping scripts with a git revision. Run under the build lock."""
import ast
import collections
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MODULES = ("msl_to_hlsl", "compile_metal_library", "metal_tessellation", "compile_native_msl")
STRING = r'"(?:[^"\\]|\\.)*"'
STAGE = re.compile(r"\b(?:kernel|vertex|fragment)\s+\w+\s+\w+\s*\(")


def fixture(name):
    text = (ROOT/"samples/native/metal_tessellation.h").read_text(encoding="utf8")
    body = text.split(f"char {name}[] =\n")[1].split("\n\n")[0]
    return "".join(ast.literal_eval(token) for token in re.findall(STRING, body))


def shaders():
    candidates = subprocess.check_output(["git", "grep", "-lzE", r"metal_stdlib|"
        r"(kernel|vertex|fragment)[[:space:]]+[[:alnum:]_]+[[:space:]]+[[:alnum:]_]+[[:space:]]*\(",
        "--", "tests", "samples"], cwd=ROOT)
    for filename in candidates.decode().split("\0"):
        if not filename or filename.endswith(("metal_int64.m", "metal_tessellation.h")):
            continue
        path = ROOT / filename
        text = path.read_text(encoding="utf8")
        if path.suffix == ".metal":
            yield filename, text
        elif path.suffix in (".m", ".mm", ".h", ".c", ".cpp"):
            # Comments between C literals do not break concatenation.
            text = re.sub(STRING + r"|//[^\n]*|/\*.*?\*/", lambda m: m[0] if m[0][0] == '"' else
                          " " + "\n" * m[0].count("\n"), text, flags=re.S)
            for group in re.finditer(r'(?:@?' + STRING + r'\s*)+', text):
                if STAGE.search(group[0].replace("\\n", "\n")):
                    shader = "".join(ast.literal_eval(token) for token in re.findall(STRING, group[0]))
                    if path.name == "metal_source_modules.m":
                        shader = shader % 1
                    yield f"{filename} line {text.count(chr(10), 0, group.start())+1}", shader


def capture(scripts, directory, sources):
    for module in MODULES:
        sys.modules.pop(module, None)
    sys.path.insert(0, str(scripts))
    import compile_metal_library as compiler
    import metal_tessellation as tess
    sys.path.pop(0)
    outputs = {}
    for key, source in sources:
        # A failure in one entry must not hide the remaining entries.
        try:
            entries = list(compiler.stage_sources(source))
        except ValueError as exc:
            outputs[key] = ("error", str(exc))
            continue
        for name, entry in entries:
            ident = key + " " + name
            options = {"languageVersion": 0x30001}
            if "COMPONENT" in source:
                options["macros"] = {"COMPONENT": 1}
            if "USER_VALUE" in source:
                options["macros"] = {"USER_VALUE": 25}
            (directory/"source.metal").write_text(entry, encoding="utf8")
            (directory/"options.json").write_text(json.dumps(options), encoding="utf8")
            hlsl, dxil = directory/"0.hlsl", directory/"0.dxil"
            hlsl.unlink(missing_ok=True)
            dxil.unlink(missing_ok=True)
            (directory/"conditionals.i").unlink(missing_ok=True)
            try:
                meta = compiler.compile_library(directory)
                outputs[ident] = ("dxil", hlsl.read_bytes(), dxil.read_bytes(), json.dumps(meta).encode())
            except (ValueError, FileNotFoundError) as exc:
                if isinstance(exc, FileNotFoundError) and Path(exc.filename).name != "conditionals.i":
                    raise
                outputs[ident] = ("error", type(exc).__name__, str(exc), hlsl.read_bytes() if hlsl.exists() else None)
    attrs = {0: tess.Attribute(0, 29, 0, 8, 4), 1: tess.Attribute(1, 28, 0, 4, 3)}
    for n in (3, 4):
        source = fixture("inputs") + fixture("triangle" if n == 3 else "quad")
        for mode, direct in [(k, False) for k in range(4)] + [(1, True)]:
            pipeline = tess.Pipeline(n, mode, 15 if mode == 2 else 16, 0, 3, n-2, scale_enabled=direct)
            meta = tess.compile_patch(source, pipeline, attrs, directory)
            programs = tuple((directory/(stage + ".dxil")).read_bytes() for stage in ("vs", "hs", "ds"))
            outputs[f"patch {n} {mode} {direct}"] = ("patch", (directory/"patch.hlsl").read_bytes(), json.dumps(meta).encode(), programs)
    # Also exercise the combined, specialized and linked library requests
    # in tests/metal_tessellation.py, including the reflection-only pass.
    combined = fixture("inputs") + fixture("quad") + fixture("fragment").split("\n", 1)[1]
    patch = dict(linkEntry="post", tessellation=[1,16,0,3,2,0,0],
                 patchAttributes=[[0,0,29,0,8,4,1],[1,1,28,0,4,3,1]])
    for key, source, options in (("reflection", combined, {}), ("specialized", combined, patch),
                                 ("linked", fixture("fragment"), {"vertexOutputs": meta["interface"]})):
        (directory/"source.metal").write_text(source, encoding="utf8")
        (directory/"options.json").write_text(json.dumps(options), encoding="utf8")
        library = compiler.compile_library(directory, shader_model=0x62)
        programs = tuple((directory/f"{i}.dxil").read_bytes() for i in range(len(library["functions"])))
        outputs[key] = ("link", json.dumps(library).encode(), programs)
    return outputs


def compare_air(work, old, new):
    sys.path.insert(0, str(ROOT/"scripts"))
    from build_air_library import AIR, BIN, FUNCTIONS, build, run
    library = build(work/"sample.metallib", work/"objects")
    switch = work/"constant_switch.bc"
    run([str(BIN/"clang.exe"), "-x", "ir", "-target", "spir64", "-O0", "-Wno-override-module",
         "-c", "-emit-llvm", str(AIR/"constant_switch.ll"), "-o", str(switch)])
    def dump(tool, file, index, folder, *args):
        folder.mkdir(exist_ok=True)
        proc = subprocess.run([Path(tool).resolve(), file, "--dump", folder, str(index), *args], capture_output=True)
        if proc.returncode:
            raise AssertionError((file, index, proc.stdout, proc.stderr))
        return tuple((folder/f"{index}.{suffix}").read_bytes() for suffix in ("ll", "dxil"))
    for i, name in enumerate(FUNCTIONS):
        opts = ["--threadgroup-memory", "0=256", "--threadgroup-memory", "1=256", "--advanced-texture-ops"]
        assert dump(old, library, i, work/"before", *opts) == dump(new, library, i, work/"after", *opts), name
    assert dump(old, switch, 0, work/"before", "--any-constants", "1") == dump(new, switch, 0, work/"after", "--any-constants", "1")
    print(len(FUNCTIONS) + 1, "AIR entries identical (IR and DXIL)")


if __name__ == "__main__":
    revision = sys.argv[1] if len(sys.argv) > 1 else "base"
    with tempfile.TemporaryDirectory(dir=ROOT/".build") as tmp:
        work = Path(tmp)
        if revision == "--air":
            compare_air(work, *sys.argv[2:])
            sys.exit()
        old = work/"scripts"
        old.mkdir()
        for module in MODULES:
            name = module + ".py"
            (old/name).write_bytes(subprocess.check_output(["git", "show", f"{revision}:scripts/{name}"], cwd=ROOT))
        sources = list(shaders())
        sources.append(("metal_tessellation.h", fixture("fragment")))
        before = capture(old, work, sources)
        after = capture(ROOT/"scripts", work, sources)
        assert before and any(k.startswith("samples/native/shader_probe.metal") for k in before)
        changes = [k for k in before.keys() | after.keys() if before.get(k) != after.get(k)]
        print(len(sources), "sources", collections.Counter(v[0] for v in before.values()), "changes", changes)
        assert not changes
