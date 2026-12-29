"""Compare precompiled 21D61 AIR with the runtime MSL tessellation path."""
import ast
from pathlib import Path
import re
import struct

from build_air_library import pack
from build_native_dyld_sample import build_system_sample


def shaders():
    header = (Path(__file__).resolve().parents[1] / "samples/native/metal_tessellation.h").read_text(encoding="utf8")

    def fixture(name):
        lines = header.split(f"char {name}[] =\n")[1].split("\n\n")[0].splitlines()
        return "".join(ast.literal_eval(line.rstrip(";")) for line in lines)

    entries = fixture("triangle").replace("post(", "postT(") + fixture("quad").replace("post(", "postQ(")
    source = fixture("inputs") + entries + fixture("fragment").split("\n", 1)[1]
    # The two half-width viewports reproduce the single full-width MSL
    # reference. View 17 must rasterize in viewport 1 but reach the PS as 17.
    source += "struct MV { float4 pos [[position]]; float4 color; uint view [[viewport_array_index]]; };\n"
    source += (entries.replace("V post", "MV post").replace("(Input a", "View(Input a")
               .replace("V v;", "MV v; v.view = a.cp[pid].p.x == 0 ? 0u : 17u;")
               .replace("p.x - 1.0", "(p.x - float(pid)) * 2.0 - 1.0"))
    source += """fragment float4 paintView(MV a [[stage_in]]) {
        return a.view == (a.color.x > 0.1 ? 17u : 0u) ? a.color : float4(1);
    }
    [[patch(quad)]] vertex V emptyQuad() { return V{float4(0,0,0,1), float4(1)}; }
    """
    return source


def library(stdout):
    # MetalFrontend.m metallibFromReply: each entry contains the offset
    # of a length-prefixed wrapped bitcode module in the code section.
    reply = bytes.fromhex(re.search(r"REPLYHEX ([0-9A-Fa-f]+)", stdout)[1])

    def word(at):
        return struct.unpack_from("<I", reply, at)[0]

    at, code = word(0x10) + 12, word(0x28)
    functions = []
    for _ in range(word(at - 4)):
        end = reply.index(0, at + 28)
        pos = code + word(at + 16)
        functions.append((reply[at + 28:end].decode(), word(at), reply[pos + 4:pos + 4 + word(pos)]))
        at = end + 1
    return pack(functions)


def verify(check, execute, cache, shim):
    opts = ("--dyld-cache", cache, "--dyld-start", "--shim", shim, "--exec-timeout-ms", "90000")
    probe = build_system_sample("NativeMetalFrontendProbe", "metal_frontend_probe.m", "-framework", "Foundation", "-fobjc-arc")
    result = execute("metal-patch-frontend", probe, *opts, "--exec-env", "REPLYHEX=1", "--", shaders())
    ok = result.returncode == 0 and "REPLYHEX " in result.stdout
    check("guest-metal-patch-frontend", ok, result.stdout[:300] + result.stderr[-500:])
    if not ok:
        return
    app = build_system_sample("NativeMetalTessellation", "metal_tessellation.m", "-framework", "Metal",
                              "-framework", "Foundation", "-framework", "QuartzCore", "-fobjc-arc")
    (app / "default.metallib").write_bytes(library(result.stdout))
    result = execute("metal-tessellation", app, *opts)
    check("guest-metal-tessellation", result.returncode == 0 and "4608 RGBA pixels verified" in result.stdout,
          result.stdout + result.stderr[-800:])
