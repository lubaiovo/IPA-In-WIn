#!/usr/bin/env python3
"""Read the linked Windows stage and its surviving local evidence; never replay work."""
import argparse
import hashlib
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[2]
STAGE = re.compile(r"s([0-9]{3,5})-[a-z0-9]+(?:-[a-z0-9]+)*")
LATEST = re.compile(r"^\*\*最新开发检查点：\*\*\s+\[(s[0-9]{3,5}) [^\]]+\]\(analysis/([^()]+)\.md\)")
SHA = re.compile(r"[0-9a-f]{64}")


def contained(base, relative):
    if not isinstance(relative, str) or "\\" in relative or ":" in relative or any(
            part in ("", ".", "..") for part in relative.split("/")):
        raise ValueError("expected an explicit project-relative path")
    anchor = base.resolve()
    dest = anchor.joinpath(*relative.split("/"))
    resolved = dest.resolve()
    if not resolved.is_relative_to(anchor) or resolved != dest:
        raise ValueError("project-relative path leaves its directory or uses an alias")
    return dest


def hex_digest(path):
    with path.open("rb") as handle:
        return hashlib.file_digest(handle, "sha256").hexdigest()


def no_duplicate_pairs(items):
    result = {}
    for key,value in items:
        if key in result:
            raise ValueError("duplicate evidence field")
        result[key] = value
    return result


def map_digests(base, claims):
    if not isinstance(claims, dict) or not claims:
        raise ValueError("empty or invalid path digest map")
    # Validate all names before reading the first named file.
    paths = []
    for name, expected in claims.items():
        if not isinstance(expected, str) or not SHA.fullmatch(expected):
            raise ValueError("invalid file digest")
        paths.append((name, contained(base,name), expected))
    good = 0
    missing, changed = [], []
    for name,path,expected in paths:
        if not path.is_file():
            missing.append(name)
        elif hex_digest(path) != expected:
            changed.append(name)
        else:
            good += 1
    return dict(checked=good, missing=missing, changed=changed)


def get_latest(handoff_bytes, selection):
    lines=handoff_bytes.decode("utf-8-sig").splitlines()
    markers = [line for line in lines if line.startswith("**最新开发检查点：**")]
    if len(markers)!=1:
        raise ValueError("need exactly one latest Markdown checkpoint marker")
    match=LATEST.match(markers[0])
    if not match or not STAGE.fullmatch(match[2]) or not match[2].startswith(match[1]+"-"):
        raise ValueError("latest checkpoint title and stage link do not match")
    chosen=match[2] if selection is None else selection
    if not STAGE.fullmatch(chosen):
        raise ValueError("invalid stage key")
    return match[2], chosen


def newer_notes(root,latest):
    floor=int(STAGE.fullmatch(latest)[1])
    notes=[]
    for note in contained(root,"docs/analysis").glob("s*.md"):
        match=STAGE.fullmatch(note.stem)
        if not match or int(match[1])<=floor:
            continue
        expected=contained(root,f".build/reports/{note.stem}/stage-verification.json")
        notes.append(dict(stage=note.stem, proof_present=expected.is_file(), counted=False))
    return sorted(notes,key=lambda n:(int(STAGE.fullmatch(n["stage"])[1]),n["stage"]))


def inspect_checkpoint(root, selection=None, *, check_sources=False, require_current_sources=False):
    check_sources = check_sources or require_current_sources
    root=root.resolve()
    handoff=contained(root,"docs/HANDOFF_GPT.md")
    handoff_bytes=handoff.read_bytes()
    latest,stage=get_latest(handoff_bytes,selection)
    link=f"docs/analysis/{stage}.md"
    origin=f".build/reports/{stage}/stage-verification.json"
    note=contained(root,link)
    proof=contained(root,origin)
    data=dict(stage=stage,latest_link=latest,note=link,evidence=origin,process_state="not_checked",
              unlinked_newer=newer_notes(root,latest) if selection is None else [])
    if require_current_sources:
        data["current_source_requirement"]="not_checked"
    def incomplete(reason):
        data.update(state="incomplete",reason=reason)
        return 1,data
    if not note.is_file():
        return incomplete("linked stage Markdown missing")
    note_bytes=note.read_bytes()
    lines=note_bytes.decode("utf-8-sig").splitlines()
    # Look only for the exact same-stage evidence reference followed by a digest
    # on its own line. Do not infer completion from a timestamp or generic progress text.
    exact_link=f"\x60{origin}\x60"
    records=[line.partition(exact_link)[2] for line in lines if exact_link in line]
    digests=[digest for suffix in records for digest in re.findall(r"(?<![0-9a-fA-F])[0-9a-f]{64}(?![0-9a-fA-F])",suffix)]
    if not digests or not proof.is_file():
        return incomplete("no surviving same-stage evidence file and digest")
    if len(records)!=1 or len(digests)!=1:
        raise ValueError("ambiguous evidence association in stage Markdown")
    proof_bytes=proof.read_bytes()
    if hashlib.sha256(proof_bytes).hexdigest()!=digests[0]:
        return incomplete("same-stage evidence bytes differ from Markdown digest")
    record=json.loads(proof_bytes,object_pairs_hook=no_duplicate_pairs)
    if not isinstance(record,dict):
        raise ValueError("expected a stage evidence object")
    if "artifacts" in record:
        claims=record["artifacts"]
        boundary=proof.parent
    elif stage=="s377-graphics-geometry-gate" and "new_archive_files" in record:
        claims=record["new_archive_files"]
        boundary=contained(proof.parent,"suite-run")
    else:
        data["historical_evidence_sha256"]=digests[0]
        return incomplete("this stage has no supported artifact inventory; verify it with its own inspector")
    data["historical_evidence_sha256"]=digests[0]
    data["artifacts"]=map_digests(boundary,claims)
    data["current_source_checked"]=check_sources and "sources" in record
    data["current_sources"]=map_digests(root,record["sources"]) if data["current_source_checked"] else None
    try:
        stable=(handoff.read_bytes()==handoff_bytes and note.read_bytes()==note_bytes and proof.read_bytes()==proof_bytes)
    except OSError:
        stable=False
    if not stable:
        return incomplete("checkpoint pointer or evidence changed during read")
    if data["artifacts"]["missing"] or data["artifacts"]["changed"]:
        return incomplete("recorded stage artifacts missing or changed")
    data.update(state="verified-historical", measured_runtime=False)
    if require_current_sources:
        sources=data["current_sources"]
        if sources is None:
            data["current_source_requirement"]="unavailable"
            return 3,data
        if sources["missing"] or sources["changed"]:
            data["current_source_requirement"]="mismatch"
            return 3,data
        data["current_source_requirement"]="matched"
    return 0,data


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stage",help="optional explicit stage key, not a path")
    parser.add_argument("--check-sources",action="store_true",help="compare current project source files separately")
    parser.add_argument("--require-current-sources",action="store_true",
                        help="also require all listed source hashes (exit 3 for drift or no inventory; no runtime checks)")
    args=parser.parse_args()
    try:
        code,out=inspect_checkpoint(ROOT,args.stage,check_sources=args.check_sources,
                                    require_current_sources=args.require_current_sources)
    except (OSError, ValueError, TypeError, RuntimeError) as e:
        code,out=2,dict(state="invalid",reason=str(e),process_state="not_checked")
    print(json.dumps(out,ensure_ascii=False,sort_keys=True))
    return code


if __name__=="__main__":
    raise SystemExit(main())
