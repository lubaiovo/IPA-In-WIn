#!/usr/bin/env python3
"""Check static root constant loads in the project's own compiled overlay shaders."""
import argparse
import json
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
EXPECTED = {
    "vertex": ("vs_5_0",736,(),0),
    "pixel": ("ps_5_0",1640,(8,),36),
    "masked": ("ps_5_0",1776,(8,),36),
    "backdrop": ("ps_5_0",2784,(0,1,6,7,9,10,11,12),49),
    "reduce": ("ps_5_0",2168,(0,1),8),
    "blur": ("ps_5_0",2408,(0,1,2,3,4,5),24),
    "xr": ("ps_5_0",2728,(0,8),36),
    "linearBitmap": ("ps_5_0",None,(8,),36),
    "linearMasked": ("ps_5_0",None,(8,),36),
}
WORD_ALLOW = {
    "vertex": set(),
    "pixel": set(range(32,36)),
    "masked": set(range(32,36)),
    "backdrop": set(range(4)) | {6,7} | set(range(24,30)) | set(range(36,49)),
    "reduce": set(range(4)) | {7},
    "blur": set(range(6)) | set(range(8,24)),
    "linearBitmap": set(range(32,36)),
    "linearMasked": set(range(32,36)),
    "xr": set(range(4)) | set(range(32,36)),
}
DECL = re.compile(r"dcl_constantbuffer\s+cb(\d+)\s*\[(\d+)\]\s*,\s*(immediateindexed|dynamicindexed)",re.I)
CB_HEAD = re.compile(r"(?<![\w])cb[0-9]+(?![\w])",re.I)
CB_USE = re.compile(r"cb(\d+)\s*\[\s*(\d+)\s*\](?:\.([xyzw]{1,4})(?!\w))?",re.I)


def require(condition,message):
    if not condition:
        raise ValueError(message)


def static_operands(section,allowed=None):
    declared = []
    accesses = []
    referenced = set()
    for raw in section:
        line = raw.split("//",1)[0].strip()
        if not line:
            continue
        if line.lower().startswith("dcl_constantbuffer"):
            m=DECL.fullmatch(line)
            require(m is not None, "malformed constant-buffer declaration")
            b,n,kind=m.groups()
            require(int(b)==0 and 0<int(n)<=13 and kind.casefold()=="immediateindexed",
                    "non-b0 or non-immediate constant-buffer declaration")
            declared.append(int(n))
            continue
        for start in CB_HEAD.finditer(line):
            m=CB_USE.match(line,start.start())
            require(m is not None and line[m.end():m.end()+1]!=".",
                    "relative or unrecognized constant-buffer operand")
            b,r,swizzle=m.groups()
            require(int(b)==0, "non-b0 constant operand")
            lanes=swizzle.lower() if swizzle else "xyzw"
            words=[4*int(r)+"xyzw".index(lane) for lane in lanes]
            require(max(words)<49, "operand accesses undeclared root-constant DWORD")
            require(allowed is None or all(w in allowed for w in words),"operand references a word not used/uploaded for this entry")
            referenced.update(words)
            accesses.append((int(r),max(words)+1))
    require(len(declared)==bool(accesses), "constant buffer declarations versus accesses")
    if declared:
        require(max(r for r,w in accesses)<declared[0], "operand exceeds declared registers")
    return {
        "declared_registers": declared[0] if declared else 0,
        "accessed_registers": sorted({r for r,w in accesses}),
        "operand_count": len(accesses),
        "referenced_words": sorted(referenced),
        "max_root_dwords": max((w for r,w in accesses),default=0),
    }


def parser_controls():
    # Any of these false inputs surviving would make the audit unusable.
    valid=["dcl_constantBuffer CB0[13], immediateIndexed",
           "mov r0.x, cb0[12].x", "// cb0[r7.x + 1].x (not an instruction)"]
    require(static_operands(valid)=={"declared_registers":13,"accessed_registers":[12],
                                    "operand_count":1,"referenced_words":[48],"max_root_dwords":49},
            "known safe direct operand rejected")
    negatives=[
        [valid[0],"mov r0.x, cb0[r1.x + 1].x"],
        [valid[0],"mov r0.x, cb0[12].y"],
        [valid[0],"mov r0, cb0[12]"],
        [valid[0],"mov r0.x, cb1[0].x"],
        ["dcl_constantBuffer CB0[13], dynamicIndexed",valid[1]],
        [valid[0],"mov r0.x, cb0[0].xzywv"],
    ]
    for n in negatives:
        try:
            static_operands(n)
        except ValueError:
            continue
        raise ValueError("bad parser fixture was accepted: "+" / ".join(n))
    limited = [
        ("backdrop",[valid[0],"mov r0.x, cb0[7].z"]),
        ("pixel",[valid[0],"mov r0.x, cb0[0].x"]),
    ]
    for entry,shape in limited:
        try:
            static_operands(shape,WORD_ALLOW[entry])
        except ValueError:
            continue
        raise ValueError("per-entry root operand guard accepted "+entry)
    return len(negatives)+len(limited)


def assess(lines,candidate_lengths=None):
    if lines and lines[0].startswith("\ufeff"):
        lines[0]=lines[0].lstrip("\ufeff")
    evidence={}
    i=0
    for name,(profile,archived_length,registers,live) in EXPECTED.items():
        # The pinned s348 archive predates XR. Current builder headers
        # must contain all nine entries, including the XR constant loads.
        if name in ("xr", "linearBitmap", "linearMasked") and candidate_lengths is None:
            continue
        length=archived_length if candidate_lengths is None else candidate_lengths[name]
        require(i<len(lines) and lines[i]==f"owned-shader-start {name} bytes={length}","wrong pinned blob header")
        i+=1
        start=i
        end=f"owned-shader-end {name}"
        while i<len(lines) and lines[i]!=end:
            i+=1
        require(i<len(lines),"incomplete disassembly stream")
        block=lines[start:i]
        i+=1
        instructions=[line.split("//",1)[0].strip().casefold() for line in block]
        require(instructions.count(profile)==1 and "ret" in instructions,"missing shader profile or return instruction")
        got=static_operands(block,WORD_ALLOW[name])
        require(got["accessed_registers"]==list(registers) and got["max_root_dwords"]==live,
                f"{name}: actual operand extent or registers differ from independent fixture: {got}")
        evidence[name]={"profile":profile,"archived_blob_bytes":length,**got}
    require(all(not line.strip() for line in lines[i:]),"unexpected trailing disassembler output")
    return evidence


def own_report(path):
    final=path.resolve()
    require(final.is_relative_to((ROOT/".build"/"reports").resolve()) and final.is_file(),"owned project report required")
    return final


def candidate_lengths(path):
    text=own_report(path).read_text("utf-8-sig")
    blobs=re.findall(r"inline constexpr std::uint8_t program_(\d+)\[\] = \{(.*?)\};",text,re.S)
    require([i for i,_ in blobs]==[str(i) for i in range(len(EXPECTED))],"unexpected candidate blob order")
    sizes={}
    for name,(_,payload) in zip(EXPECTED,blobs):
        require(re.fullmatch(r"[\d,\s]+",payload) is not None,"malformed candidate byte array")
        data=bytes(int(n) for n in re.findall(r"\d+",payload))
        require(len(data)>=4 and data[:4]==b"DXBC","candidate header is not DXBC")
        sizes[name]=len(data)
    return sizes


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("disassembly",type=Path)
    p.add_argument("--generated-header",type=Path,
                   help="only derive blob lengths from a newly verified project-owned header; all address goals stay fixed")
    args=p.parse_args()
    q=own_report(args.disassembly)
    lengths=None if args.generated_header is None else candidate_lengths(args.generated_header)
    controls=parser_controls()
    programs=assess(q.read_text("utf-8-sig").splitlines(),lengths)
    print(json.dumps({"programs":programs,"parser_negatives":controls,"relative_operand_seen":False,
                      "candidate_header":lengths is not None,"gfx_device_or_runtime":False},indent=2))
    return 0


if __name__=="__main__":
    try:
        sys.exit(main())
    except ValueError as e:
        print(f"overlay operand audit failed: {e}",file=sys.stderr)
        sys.exit(1)
