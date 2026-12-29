"""Exercise interrupt cases using owned fixture trees inside the supplied report."""
import json
from pathlib import Path
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]/"scripts"/"dev"))
import inspect_windows_checkpoint as c

S="s385-owned-presentation-pipeline"
NEWER="s386-fixture-in-progress"


def sha(p): return c.hex_digest(p)


def put(root,rel,text):
    out=root/rel
    out.parent.mkdir(parents=True,exist_ok=True)
    out.write_bytes(text.encode("utf-8"))
    return out


def tree(root):
    return {p.relative_to(root).as_posix(): sha(p) for p in root.rglob("*") if p.is_file()}


def create(root, case):
    d=root/case
    d.mkdir()
    put(d,"docs/HANDOFF_GPT.md",f"**最新开发检查点：** [s385 test](analysis/{S}.md)（fixture）\n")
    src=put(d,"native/test-source.h","test source\n")
    payload=put(d,f".build/reports/{S}/owned-log.txt","synthetic result\n")
    if case=="outside-path":
        items={"../unread.txt":sha(payload)}
    else:
        items={"owned-log.txt":sha(payload)}
    exact=f".build/reports/{S}/stage-verification.json"
    obj={"sources":{"native/test-source.h":sha(src)},"artifacts":items}
    text=json.dumps(obj)
    if case=="duplicate-field":
        text=text[:-1]+', "artifacts": '+json.dumps(items)+"}"
    if case=="bad-sha":
        obj["artifacts"]["owned-log.txt"]="not-a-digest"
        text=json.dumps(obj)
    if case=="source-mapping-unknown":
        obj.pop("sources")
        text=json.dumps(obj)
    if case=="source-missing":
        obj["sources"]={"native/absent-source.h":sha(src)}
        text=json.dumps(obj)
    if case=="source-empty":
        obj["sources"]={}
        text=json.dumps(obj)
    proof=put(d,exact,text)
    sha_to_use=sha(proof) if case!="incomplete-digest" else "f"*64
    stage_line=f"证据 \u0060{exact}\u0060 SHA-256 \u0060{sha_to_use}\u0060。\n"
    if case=="ambiguous-note":
        stage_line+=stage_line
    if case=="wrong-stage-proof":
        stage_line=stage_line.replace(S,"s384-older")
    put(d,f"docs/analysis/{S}.md",stage_line)
    put(d,f"docs/analysis/{NEWER}.md","pending, no accepted result\n")
    if case=="pending-with-file":
        put(d,f".build/reports/{NEWER}/stage-verification.json","{}")
    if case=="artifact-changed":
        put(d,f".build/reports/{S}/owned-log.txt","different synthetic result\n")
    if case=="artifact-missing":
        obj["artifacts"]={"absent-file.txt":sha(payload)}
        proof=put(d,exact,json.dumps(obj))
        put(d,f"docs/analysis/{S}.md",stage_line.replace(sha_to_use,sha(proof)))
    if case=="source-drift":
        put(d,"native/test-source.h","checked after new edits\n")
    if case=="wrong-title":
        put(d,"docs/HANDOFF_GPT.md",f"**最新开发检查点：** [s384 different number](analysis/{S}.md)\n")
    if case=="double-latest":
        put(d,"docs/HANDOFF_GPT.md",f"**最新开发检查点：** [s385 a](analysis/{S}.md)\n**最新开发检查点：** [s386 b](analysis/{NEWER}.md)\n")
    return d


def test(root):
    cases={"complete":0,"pending-with-file":0,"source-drift":0,"source-mapping-unknown":0,
        "wrong-stage-proof":1,"incomplete-digest":1,"artifact-missing":1,"artifact-changed":1,
        "outside-path":2,"duplicate-field":2,"bad-sha":2,"ambiguous-note":2,"double-latest":2,"wrong-title":2}
    counts=[0,0,0]
    for case,want in cases.items():
        d=create(root,case)
        before=tree(d)
        try:
            code,response=c.inspect_checkpoint(d,check_sources=True)
        except (ValueError,OSError,TypeError):
            code,response=2,{}
        if code!=want or tree(d)!=before:
            raise AssertionError(f"{case}: result {response!r}, code {code}, expected {want}, or wrote to fixture")
        if not code:
            assert response["state"]=="verified-historical" and response["stage"]==S and response["process_state"]=="not_checked"
            assert response["unlinked_newer"]==[{"stage":NEWER,"proof_present":case=="pending-with-file","counted":False}]
            if case=="source-drift": assert response["current_sources"]["changed"]==["native/test-source.h"]
            if case=="source-mapping-unknown": assert response["current_sources"] is None
        elif code==1:
            assert response["state"]=="incomplete"
        counts[code]+=1
    print(f"checkpoint-recovery: verified={counts[0]} incomplete={counts[1]} invalid={counts[2]} unchanged_fixture_trees={len(cases)}")



def test_strict_sources(root):
    cases = {
        "complete": (0,"matched"),
        "source-drift": (3,"mismatch"),
        "source-missing": (3,"mismatch"),
        "source-mapping-unknown": (3,"unavailable"),
        "artifact-changed": (1,"not_checked"),
        "wrong-stage-proof": (1,"not_checked"),
        "source-empty": (2,None),
        "outside-path": (2,None),
    }

    def read(d,**mode):
        try:
            return c.inspect_checkpoint(d,**mode)
        except (ValueError,OSError,TypeError):
            return 2,{}

    for case,(want,status) in cases.items():
        d=create(root,case)
        before=tree(d)
        loose,advice=read(d,check_sources=True)
        verdict,status_doc=read(d,require_current_sources=True)
        assert verdict==want and tree(d)==before,(case,verdict,status_doc)
        if want==2:
            assert loose==2
            continue
        assert status_doc["current_source_requirement"]==status and status_doc["process_state"]=="not_checked"
        assert "current_source_requirement" not in advice
        if want==1:
            assert loose==1 and status_doc["state"]=="incomplete"
            continue
        assert loose==0 and status_doc["state"]==advice["state"]=="verified-historical"
        assert status_doc["artifacts"]==advice["artifacts"] and not status_doc["measured_runtime"]
        assert status_doc["current_sources"]==advice["current_sources"]
        if case=="source-missing":
            assert status_doc["current_sources"]["missing"]==["native/absent-source.h"]
        elif case=="source-drift":
            assert status_doc["current_sources"]["changed"]==["native/test-source.h"]
        elif case=="source-mapping-unknown":
            assert not status_doc["current_source_checked"] and status_doc["current_sources"] is None
    print("checkpoint-source-requirement: matched=1 refused_pins=3 evidence_incomplete=2 invalid=2 fixture_trees_unchanged=8")

if __name__=="__main__":
    assert len(sys.argv)==2 or (len(sys.argv)==3 and sys.argv[2]=="--verify-current-source-requirement")
    target=Path(sys.argv[1]).resolve()
    assert target.is_relative_to(c.ROOT/".build"/"reports") and target.name=="owned-recovery-cases" and not target.exists()
    target.mkdir()
    if len(sys.argv)==3:
        test_strict_sources(target)
    else:
        test(target)
