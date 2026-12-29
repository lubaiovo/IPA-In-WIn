"""Focused Int64 checks. Run under the build lock, with THEOS_HOME set for AIR/guest tests."""
import argparse
import ast
from pathlib import Path
import re
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT/".build/metal-int64"
sys.path.insert(0, str(ROOT/"scripts"))
from compile_metal_library import compile_library, specialize
from msl_to_hlsl import Unsupported, translate


def check_int64(data):
    assert data[:4] == b"DXBC"
    for offset in struct.unpack_from("<%dI" % struct.unpack_from("<I", data, 28), data, 32):
        if data[offset:offset+4] == b"SFI0":
            assert struct.unpack_from("<Q", data, offset+8)[0] & 0x8000, "Int64Ops missing"
            return
    raise AssertionError("no SFI0")


def msl():
    text = (ROOT/"samples/native/metal_int64.m").read_text(encoding="utf8")
    source = "".join(ast.literal_eval(token) for token in re.findall(r'"(?:[^"\\]|\\.)*"', text.split("typedef")[0]))
    for atomic in ("atomic_ulong", "atomic_long", "atomic<ulong>"):
        try:
            translate(source.replace("device Output", "device " + atomic), [8, 1, 1])
        except Unsupported as exc:
            assert "64-bit Metal atomics" in str(exc)
        else:
            raise AssertionError(atomic)
    constant = specialize("constant ulong n [[function_constant(1)]];",
                          {"indexed": {"1": {"bits": 2**64 - 1, "type": 85}}}, False)
    extra = constant + """
    kernel void wide(device uint64_t3 *a [[buffer(0)]], device long4 *b [[buffer(1)]],
                     constant long4 &c [[buffer(2)]], uint i [[thread_position_in_grid]]) {
        ulong3 x = a[i];
        ulong bits = as_type<ulong>(as_type<uint2>(x.y));
        a[i] = rotate(reverse_bits(x), ulong3(n)) ^ mad(x, x, ulong3(bits));
        b[i] = (b[i] / long4(7)) ^ (c % long4(17)) ^ long4(x.xy, x.yz);
    }"""
    for name, shader, strides, sm in [("sample", source, {"0":48, "1":176}, 0x62),
                                      ("vectors", extra, {"0":32, "1":32}, 0x68)]:
        folder = WORK/name
        folder.mkdir(exist_ok=True)
        (folder/"source.metal").write_text(shader, encoding="utf8")
        (folder/"options.json").write_text('{"threadsPerThreadgroup":[8,1,1]}', encoding="utf8")
        meta, = compile_library(folder, sm)["functions"]
        assert meta["buffer_strides"] == strides
        if name == "sample":
            assert "Load<uint64_t>(8)" in (folder/"0.hlsl").read_text()
        check_int64((folder/"0.dxil").read_bytes())
    print("MSL SM6.2 and 6.8, strides, SFI0, atomic rejection OK")


AIR = """
target triple = "spir64"
declare i64 @llvm.ctpop.i64(i64)
declare i64 @llvm.ctlz.i64(i64, i1)
declare i64 @air.ctz.i64(i64)
declare i64 @air.mul_hi.s.i64(i64, i64)
define void @test(ptr addrspace(1) %p, i32 %idx) {
  %addr = getelementptr <2 x i64>, ptr addrspace(1) %p, i32 %idx
  %v = load <2 x i64>, ptr addrspace(1) %addr, align 16
  %u = mul <2 x i64> %v, <i64 -1, i64 9223372036854775807>
  %x = extractelement <2 x i64> %u, i32 0
  %y = extractelement <2 x i64> %u, i32 1
  %a = call i64 @llvm.ctpop.i64(i64 %x)
  %b = call i64 @llvm.ctlz.i64(i64 %x, i1 false)
  %c = call i64 @air.ctz.i64(i64 %x)
  %h = call i64 @air.mul_hi.s.i64(i64 %x, i64 %y)
  %f = sitofp i64 %x to float
  %s = fptosi float %f to i64
  %e = sext i32 %idx to i64
  %d = udiv i64 %h, 19
  %t = ashr i64 %y, 48
  %r = add i64 %e, %d
  %z = xor i64 %s, %t
  %m = icmp slt i64 %x, %y
  %q = select i1 %m, i64 %z, i64 %r
  %l = add i64 %a, %b
  %k = xor i64 %l, %c
  %one = insertelement <2 x i64> undef, i64 %q, i32 0
  %two = insertelement <2 x i64> %one, i64 %k, i32 1
  store <2 x i64> %two, ptr addrspace(1) %addr, align 16
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @test, !{}, !{!1, !2}}
!1 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.arg_type_name", !"ulong2"}
!2 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint"}
"""


def air(tool):
    from build_native_samples import BIN, run
    for name, operation in [("wide", ""), ("rmw", "%old = atomicrmw add ptr addrspace(1) %addr, i64 1 monotonic"),
                            ("load", "%old = load atomic i64, ptr addrspace(1) %addr monotonic, align 8"),
                            ("store", "store atomic i64 1, ptr addrspace(1) %addr monotonic, align 8")]:
        ll, bc = WORK/(name + ".ll"), WORK/(name + ".bc")
        ll.write_text(AIR.replace("  ret void", f"  {operation}\n  ret void"), encoding="utf8")
        run([str(BIN/"clang.exe"), "-x", "ir", "-target", "spir64", "-c", "-emit-llvm", str(ll), "-o", str(bc)])
        proc = subprocess.run([tool, bc, "--dump", WORK, "0"], capture_output=True)
        log = proc.stdout + proc.stderr
        if operation:
            assert b"64-bit atomic" in log, log
        else:
            assert proc.returncode == 0, log
            check_int64((WORK/"0.dxil").read_bytes())
    print("AIR assembled and validated, 64-bit atomic load/store/rmw rejected")


def guest(args):
    from build_native_dyld_sample import build_system_sample
    def sample(name, source):
        return build_system_sample(name, source, "-framework", "Foundation", "-framework", "Metal",
                                   "-lobjc", "-fobjc-arc", output_dir=WORK)
    extra = []
    if args.static_trust_cache:
        extra.extend(["--static-trust-cache", args.static_trust_cache])
    if args.cryptex_trust_cache:
        extra.extend(["--cryptex-trust-cache", args.cryptex_trust_cache])
    # The source translator leaves the sign of mixed long and uint operands to HLSL, which differs in "rules".
    for name, source, modes in (("MetalInt64", "metal_int64.m", ("air", "source")),
                                ("MetalInt64Rules", "metal_int64_rules.m", ("air",)),
                                ("MetalInt64Edges", "metal_wide_edges.m", ("air", "source")),
                                ("MetalInt64Float", "metal_int64_float.m", ("air",)),
                                ("MetalLongLiteral", "metal_long_literal.m", ("air", "source"))):
        app = sample(name, source)
        for mode in modes:
            flags = ["--exec-env", "IPA_METAL_SOURCE_TRANSLATOR=1"] if mode == "source" else []
            proc = subprocess.run([args.runner, app, "--dyld-start", "--dyld-cache", args.cache, "--shim", args.shim,
                                   "--exec-timeout-ms", "100000", "--fast-faults", "--mute-audio",
                                   "--host-cache", WORK/"host-cache", "--device-state", WORK/"device-state",
                                   *extra, *flags], capture_output=True, timeout=150)
            log = proc.stdout + proc.stderr
            print(name, mode, proc.returncode, proc.stdout.decode(errors="replace")[-500:])
            assert not proc.returncode and (name != "MetalInt64" or b"PASS Metal int64" in log), log[-1800:]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path)
    parser.add_argument("--shim", type=Path)
    parser.add_argument("--cache", type=Path)
    parser.add_argument("--static-trust-cache", type=Path)
    parser.add_argument("--cryptex-trust-cache", type=Path)
    parser.add_argument("--air-tool", type=Path)
    args = parser.parse_args()
    WORK.mkdir(parents=True, exist_ok=True)
    if args.air_tool:
        air(args.air_tool)
    if args.runner:
        guest(args)
    if not args.air_tool and not args.runner:
        msl()
