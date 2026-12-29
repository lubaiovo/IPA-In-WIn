"""Build the owned patch shaders for metal_tessellation_warp.cpp under the build lock."""
import ast
import json
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

from compile_metal_library import compile_library
from metal_tessellation import Attribute, Pipeline, Unsupported, compile_patch, lower


def fixture(name):
    text = (ROOT / "samples/native/metal_tessellation.h").read_text(encoding="utf8")
    lines = text.split(f"char {name}[] =\n")[1].split("\n\n")[0].splitlines()
    return "".join(ast.literal_eval(line.rstrip(";")) for line in lines)


def main():
    base = ROOT / ".build/s900"
    attributes = {0: Attribute(0, 29, 0, 8, 4), 1: Attribute(1, 28, 0, 4, 3)}
    interface = None
    for n in (3, 4):
        source = fixture("inputs") + fixture("triangle" if n == 3 else "quad")
        for mode in range(4):
            directory = base / (("tri" if n == 3 else "quad") + str(mode))
            directory.mkdir(parents=True, exist_ok=True)
            p = Pipeline(n, mode, 15 if mode == 2 else 16, 0, 3, n - 2)
            meta = compile_patch(source, p, attributes, directory)
            if interface is not None and interface != meta["interface"]:
                raise AssertionError("post outputs")
            interface = meta["interface"]
        direct = base / ("tri-direct" if n == 3 else "quad-direct")
        direct.mkdir(exist_ok=True)
        compile_patch(source, Pipeline(n, 1, 16, 0, 3, scale_enabled=True), attributes, direct)
        for bad in (source.replace("position_in_patch", "vertex_id"),
                    source.replace("float3 uv" if n == 3 else "float2 uv", "float4 uv"),
                    source.replace("attribute(1)", "attribute(0)")):
            try:
                lower(bad, p, attributes)
            except Unsupported:
                continue
            raise AssertionError("accepted invalid patch")
    # Normal library compiler: shared declarations, a runtime-sized array
    # and a fragment in the same source. The first pass has no vertex layout.
    source = fixture("inputs") + fixture("quad") + fixture("fragment").split("\n", 1)[1]
    (base / "source.metal").write_text(source, encoding="utf8")
    (base / "options.json").write_text("{}", encoding="utf8")
    entries = compile_library(base, shader_model=0x62)["functions"]
    assert entries[0]["patch"] == [2, -1] and entries[1]["entry"] == "paint"
    settings = dict(linkEntry="post", tessellation=[1,16,0,3,2,0,0],
                    patchAttributes=[[0,0,29,0,8,4,1],[1,1,28,0,4,3,1]])
    (base / "options.json").write_text(json.dumps(settings), encoding="utf8")
    patch, = compile_library(base, shader_model=0x62)["functions"]
    program = (base / "0.dxil").read_bytes()
    for start in (0, patch["hull_offset"], patch["domain_offset"]):
        assert program[start:start+4] == b"DXBC"
    (base / "source.metal").write_text(fixture("fragment"), encoding="utf8")
    (base / "options.json").write_text(json.dumps({"vertexOutputs": interface}), encoding="utf8")
    compile_library(base, shader_model=0x62)
    print("11 VS/HS/DS sets, combined library, linked fragment, 6 rejection cases OK")


if __name__ == "__main__":
    main()
