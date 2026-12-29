"""Lower a post-tessellation MSL vertex entry to a D3D12 VS/HS/DS set.

Pipeline specialization requires the MTLVertexDescriptor and the draw's
control point count (optional in an iOS [[patch]] declaration). No default
layout can be inferred from a library. See d3d12_tessellation.h for bindings.
"""
from dataclasses import dataclass
import hashlib
import re
import subprocess

from compile_metal_library import CompilationError, link_stage_interface, system_headers
from compile_native_msl import find_dxc, has_dxil
from msl_to_hlsl import Unsupported, closing, split_args, translate


@dataclass(frozen=True)
class Attribute:
    slot: int
    format: int
    offset: int
    stride: int
    step: int
    rate: int = 1


@dataclass(frozen=True)
class Pipeline:
    points: int
    partition: int
    maximum: int
    winding: int
    step: int
    index_type: int = 0
    scale_enabled: bool = False
    factor_format: int = 0


# One D3D patch per Metal patch. Only its identity passes through the
# control-point phase. All stage_in data is pulled by the domain shader.
COMMON = """
cbuffer IPAPatchDraw : register(b0, space5) {
    uint ipa_first, ipa_base, ipa_stride; float ipa_scale;
    uint ipa_factor_offset, ipa_index_offset, ipa_patch_offset, ipa_args_offset;
    uint ipa_points, ipa_bias0, ipa_bias1;
};
ByteAddressBuffer ipa_patches : register(t33, space5);
ByteAddressBuffer ipa_args : register(t34, space5);
struct IPAIdentity { uint3 ids : IPA_IDS; };
IPAIdentity ipa_vs(uint id : SV_VertexID, uint instance : SV_InstanceID) {
    IPAIdentity result;
    // SV_VertexID and SV_InstanceID are relative to the D3D draw.
    uint2 start = uint2(ipa_first, ipa_base);
    if (ipa_args_offset != 0xffffffffu) start = ipa_args.Load2(ipa_args_offset + 8);
    uint pid = start.x + id;
    if (ipa_patch_offset != 0xffffffffu) pid = ipa_patches.Load(ipa_patch_offset + pid * 4u);
    result.ids = uint3(pid, start.y + instance, start.y);
    return result;
}
"""


def hull(p, triangle):
    # MTLRenderCommandEncoder.h: packed edge halves followed by inside halves.
    edges, inside, size = (3, 1, 8) if triangle else (4, 2, 12)
    mode = ("integer", "integer", "fractional_odd", "fractional_even")[p.partition]
    winding = ("triangle_cw", "triangle_ccw")[p.winding]
    domain = "tri" if triangle else "quad"
    address = "ipa_factor_offset"
    if p.step & 1:
        address += f" + ids.x * {size}u"
    if p.step & 2:
        address += " + ids.y * ipa_stride"
    scale = " * ipa_scale" if p.scale_enabled else ""
    # D3D's pow2 partitioning is not available on every adapter. Round
    # positive values up exactly by clearing the IEEE mantissa after adding
    # its mask. In particular do not round log2(x) near a power of two.
    rounding = ("v = asfloat((asuint(max(v, 1.0f)) + 0x7fffffu) & 0xff800000u);"
                if p.partition == 0 else "")
    return f"""
struct IPAFactors {{
    float edges[{edges}] : SV_TessFactor;
    float inside[{inside}] : SV_InsideTessFactor;
}};
ByteAddressBuffer ipa_factors : register(t0, space5);
float ipa_factor(uint at, uint lane, bool edge) {{
    uint word = ipa_factors.Load(at + (lane >> 1) * 4);
    float v = f16tof32(word >> ((lane & 1u) * 16)){scale};
    if (!(v > 0)) return edge ? 0.0f : 1.0f;
    v = min(v, {p.maximum}.0f);
    {rounding}
    return v;
}}
IPAFactors ipa_constants(InputPatch<IPAIdentity, 1> points) {{
    uint3 ids = points[0].ids;
    uint at = {address};
    IPAFactors f;
    [unroll] for (uint i = 0; i < {edges}; ++i) f.edges[i] = ipa_factor(at, i, true);
    [unroll] for (uint j = 0; j < {inside}; ++j) f.inside[j] = ipa_factor(at, j + {edges}, false);
    return f;
}}
[domain("{domain}")]
[partitioning("{mode}")]
[outputtopology("{winding}")]
[outputcontrolpoints(1)]
[patchconstantfunc("ipa_constants")]
IPAIdentity ipa_hs(InputPatch<IPAIdentity, 1> points, uint id : SV_OutputControlPointID) {{
    return points[id];
}}
"""


def attribute_load(a, typ, step, index):
    # MTLVertexFormatFloat..Float4, Int..Int4, UInt..UInt4. Require an
    # exact match until widening, missing lanes and conversion are supported.
    if not a or not 28 <= a.format <= 39 or a.step != step or a.rate != 1 or not 0 <= a.slot < 31:
        raise Unsupported("patch vertex format, step function, rate or buffer slot")
    group, n = divmod(a.format - 28, 4)
    suffix = ("", "2", "3", "4")[n]
    base = ("float", "int", "uint")[group]
    if typ != base + suffix or a.offset < 0 or a.offset % 4 or a.stride % 4 or not (
            a.offset + 4 * (n + 1) <= a.stride <= 2048):
        raise Unsupported("patch attribute layout for " + typ)
    bias = f"((ipa_bias{a.slot // 16} >> {(a.slot % 16)*2}u) & 3u) * 4u"
    load = f"ipa_attr{a.slot}.Load{suffix}(({index}) * {a.stride}u + {a.offset}u + {bias})"
    return load if base == "uint" else f"as{base}({load})"


def validate(p):
    if (not -1 <= p.points <= 32 or p.partition not in range(4) or p.winding not in range(2)
            or p.step not in range(4) or p.index_type not in range(3) or p.factor_format != 0
            or not 1 <= p.maximum <= 64 or (p.partition == 0 and p.maximum & (p.maximum - 1))
            or (p.partition == 2 and p.maximum % 2 == 0) or (p.partition == 3 and p.maximum % 2)):
        raise Unsupported("Metal tessellation pipeline settings")


def lower(source, p, attributes):
    """Translate a single, already specialized post-tessellation vertex stage."""
    validate(p)
    source = system_headers(source)
    source = re.sub(r"/\*.*?\*/|//[^\n]*", " ", source, flags=re.S)
    source = re.sub(r"(?m)^\s*#include\s*<(?:metal_stdlib|metal_texture)>\s*$", "", source)
    if "#" in source or re.search(r"\b(?:ipa_|IPA)\w*", source):
        raise Unsupported("patch preprocessor directive or wrapper name collision")
    match = re.search(r"\[\[\s*patch\s*\(\s*(triangle|quad)\s*(?:,\s*(\d+)\s*)?\)\s*\]\]\s*"
                      r"(?:vertex|\[\[vertex\]\])\s+(\w+)\s+(\w+)\s*\(", source)
    if not match:
        raise Unsupported("expected [[patch(triangle|quad [, N])]] vertex")
    domain, count, result, name = match.groups()
    if count is not None and int(count) != p.points:
        raise Unsupported("draw control point count disagrees with [[patch]]")
    # An omitted count is a draw parameter on iOS. Only the live prefix
    # of the local control-point array is fetched and visible to size().
    capacity = 32 if p.points == -1 else p.points
    length = "ipa_points" if p.points == -1 else f"{p.points}u"
    triangle = domain == "triangle"
    coord = "float3" if triangle else "float2"
    end = closing(source, match.end() - 1)
    before, body = source[:match.start()], source[end + 1:]
    params = split_args(source[match.end():end]) if source[match.end():end].strip() else []
    args, values, setup = [], [], []
    seen, slots, used, input_names = set(), {}, set(), set()
    cp = r"patch_control_point\s*<\s*(\w+)\s*>"

    def fields(typ):
        input_names.add(typ)
        decl = re.search(r"\bstruct\s+" + re.escape(typ) + r"\s*\{([^{}]*)\}\s*;", before)
        if not decl:
            raise Unsupported("patch input structure " + typ)
        return [s.strip() for s in decl[1].split(";") if s.strip()]

    def populate(typ, dest, control):
        if control:
            if not p.points:
                raise Unsupported("zero-sized patch_control_point")
            loop = "[loop]" if p.points == -1 else "[unroll]"
            setup.append(f"{loop} for (uint ipa_i = 0; ipa_i < {length}; ++ipa_i) {{")
            setup.append(f"uint ipa_cp = ipa_pid * {length} + ipa_i;")
            if p.index_type == 1:
                setup.append("uint ipa_at = ipa_index_offset + ipa_cp * 2u;")
                setup.append("ipa_cp = (ipa_indices.Load(ipa_at & ~3u) >> ((ipa_at & 2u) * 8)) & 65535u;")
            if p.index_type == 2:
                setup.append("ipa_cp = ipa_indices.Load(ipa_index_offset + ipa_cp * 4u);")
            dest += "[ipa_i]"
        for field in fields(typ):
            item = re.fullmatch(r"(\w+)\s+(\w+)\s*\[\[\s*attribute\((\d+)\)\s*\]\]", field)
            if not item:
                raise Unsupported("patch attribute " + field)
            location = int(item[3])
            if location >= 31 or location in used:
                raise Unsupported("duplicate or invalid patch attribute")
            used.add(location)
            a = attributes.get(location)
            load = attribute_load(a, item[1], 4 if control else 3, "ipa_cp" if control else "ipa_pid")
            if slots.setdefault(a.slot, (a.stride, a.step)) != (a.stride, a.step):
                raise Unsupported("conflicting patch buffer layouts")
            setup.append(f"{dest}.{item[2]} = {load};")
        if control:
            setup.append("}")

    # Replace the patch container by a fixed array only after checking the
    # count. Preserve dynamic subscripting and size() (MSL 5.2.2).
    containers, aliases, builtins = [], [], {}
    for param in params:
        arg = re.fullmatch(r"(.+?)\s+(\w+)\s*\[\[\s*(\w+)\s*\]\]", param, re.S)
        if not arg or arg[3] in seen:
            raise Unsupported("post-tessellation argument " + param)
        typ, ident, kind = arg.groups()
        seen.add(kind)
        if kind == "stage_in":
            if direct := re.fullmatch(cp, typ):
                populate(direct[1], "ipa_input", True)
                setup.insert(0, f"{direct[1]} ipa_input[{capacity}];")
                containers.append(ident)
                # The helper uses an array parameter; the wrapper owns its storage.
                aliases.append(f"typedef {direct[1]} IPAControlPoints[{capacity}];")
                typ = "IPAControlPoints"
            else:
                setup.append(f"{typ} ipa_input;")
                members = fields(typ)
                if all("[[" in member for member in members):
                    populate(typ, "ipa_input", False)
                else:
                    for member in members:
                        if part := re.fullmatch(cp + r"\s+(\w+)", member):
                            populate(part[1], "ipa_input." + part[2], True)
                            containers.append(ident + r"\s*\.\s*" + part[2])
                        elif part := re.fullmatch(r"(\w+)\s+(\w+)", member):
                            populate(part[1], "ipa_input." + part[2], False)
                        else:
                            raise Unsupported("patch stage_in member " + member)
                    before = re.sub(cp + r"\s+(\w+)\s*;", rf"\1 \2[{capacity}];", before)
            value = "ipa_input"
        elif kind == "position_in_patch" and typ == coord:
            value = "ipa_coord"
        elif kind in ("base_instance", "instance_id", "patch_id") and typ in ("uint", "ushort"):
            builtins[kind] = typ
            expr = {"base_instance": "points[0].ids.z", "instance_id": "points[0].ids.y",
                    "patch_id": "ipa_pid"}[kind]
            value = f"({typ})({expr})"
        else:
            raise Unsupported("post-tessellation argument " + param)
        args.append(f"{typ} {ident} [[stage_in]]")
        values.append(value)
    for container in containers:
        body = re.sub(r"\b" + container + r"\s*\.\s*size\s*\(\s*\)", length, body)
    # Reuse the source translator's output semantics, expressions and
    # designated returns. Keep patch input structs out of constant layout.
    if set(attributes) != used:
        raise Unsupported("unused patch attribute descriptor")
    input_types = []

    def remove_input(m):
        if m[1] in input_names:
            input_types.append(re.sub(r"\[\[\s*attribute\(\d+\)\s*\]\]", "", m[0]))
            return ""
        return m[0]

    before = re.sub(r"\bstruct\s+(\w+)\s*\{[^{}]*\}\s*;", remove_input, before)
    if builtins.get("instance_id") == "ushort" and builtins.get("base_instance") == "uint":
        raise Unsupported("inconsistent Metal instance ID types (MSL table 5.3)")
    helper, meta = translate(before + f"\nvertex {result} ipa_body(" + ", ".join(args) + ") " + body)
    link_stage_interface(helper, meta, None)
    declarations = [f"ByteAddressBuffer ipa_attr{s} : register(t{s+2}, space5);" for s in slots]
    if p.index_type:
        declarations.append("ByteAddressBuffer ipa_indices : register(t1, space5);")
    ds = "\n".join([*declarations, *input_types, *aliases, helper, f"""
[domain("{'tri' if triangle else 'quad'}")]
{result} ipa_ds(IPAFactors f, {coord} ipa_coord : SV_DomainLocation,
                const OutputPatch<IPAIdentity, 1> points) {{
    uint ipa_pid = points[0].ids.x;
    {chr(10).join(setup)}
    return ipa_body({', '.join(values)});
}}
"""])
    return COMMON + hull(p, triangle) + ds, dict(entry=name, domain=domain, interface=meta["interface"],
                                                 buffers=sorted(slots))


def patch_entry(metal, name, options, directory, i, model, template):
    masked = re.sub(r"/\*.*?\*/|//[^\n]*", " ", metal, flags=re.S)
    match = re.search(r"\[\[\s*patch\s*\(\s*(triangle|quad)\s*(?:,\s*(\d+)\s*)?\)\s*\]\]\s*"
                      r"vertex\s+\w+\s+" + re.escape(name) + r"\s*\(", masked)
    if not match:
        if re.search(r"\[\[\s*patch\b", masked):
            raise Unsupported("invalid Metal patch declaration")
        return None
    count = int(match[2]) if match[2] else -1
    if count > 32 or options.get("macros") or template:
        raise Unsupported("Metal patch point count, macros or function constants")
    patch = [1 if match[1] == "triangle" else 2, count]
    profile = f"vs_6_{model & 15}"
    output = directory / f"{i}.dxil"
    if "tessellation" not in options:
        # The library supplies reflection, never a placeholder executable.
        output.write_bytes(b"")
        return dict(entry=name, profile=profile, patch=patch)
    pipeline = Pipeline(count, *options["tessellation"])
    attributes = {row[0]: Attribute(*row[1:]) for row in options["patchAttributes"]}
    meta = compile_patch(metal, pipeline, attributes, directory, model)
    vs, hs, ds = [(directory / (stage + ".dxil")).read_bytes() for stage in ("vs", "hs", "ds")]
    data = vs + hs + ds
    output.write_bytes(data)
    return dict(meta, profile=profile, patch=patch, hull_offset=len(vs), domain_offset=len(vs)+len(hs),
                resources=[], static_samplers=[], arguments=[], dxil_sha256=hashlib.sha256(data).hexdigest())


def compile_patch(source, pipeline, attributes, directory, shader_model=0x62):
    if not 0x62 <= shader_model <= 0x68:
        raise Unsupported("patch shader model")
    hlsl, meta = lower(source, pipeline, attributes)
    compile_stages(hlsl, directory, shader_model, ("vs", "hs", "ds"))
    return meta


# IPA_AIR_PATCH_STAGES_V1 (metal_library.cpp).
def compile_prefix(directory, domain, partition, maximum, winding, step, scale):
    p = Pipeline(-1, partition, maximum, winding, step, scale_enabled=scale)
    validate(p)
    if domain not in (1, 2):
        raise Unsupported("patch domain")
    compile_stages(COMMON + hull(p, domain == 1), directory, 0x62, ("vs", "hs"))


def compile_stages(hlsl, directory, shader_model, stages):
    path = directory / "patch.hlsl"
    path.write_text(hlsl, encoding="utf8")
    for stage in stages:
        output = directory / (stage + ".dxil")
        cmd = [str(find_dxc()), "-HV", "2021", "-enable-16bit-types", "-O3", "-Ges", "-Gis",
               "-T", f"{stage}_6_{shader_model & 15}", "-E", "ipa_" + stage, "-Fo", str(output), str(path)]
        proc = subprocess.run(cmd, capture_output=True, timeout=40,
                              creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        if proc.returncode:
            raise CompilationError(proc.stderr.decode("utf8", "replace")[:4096])
        if not has_dxil(output.read_bytes()):
            raise CompilationError("patch " + stage + " lacks DXIL")
