"""Check previously recorded CPU acceptance evidence without starting any probe."""
from __future__ import annotations

import argparse
import hashlib
import ntpath
import stat
import json
from pathlib import Path, PureWindowsPath
import re

from verify_host_graphics import ROOT, file_sha256
import verify_offline_audio as audio
import verify_offline_audio_composition as composition
import verify_offline_pointer as pointer
import verify_offline_preview_cpu as preview


def reserved_component(part):
    check=getattr(ntpath,"isreserved",None)
    return check(part) if check is not None else PureWindowsPath(part).is_reserved()


def bounded(path, base):
    # base has already been chosen inside the project. First check lexical
    # containment, then walk metadata without following junctions or links.
    if path==base or not path.is_relative_to(base):
        raise ValueError("evidence path is outside its allowed project directory")
    parts=path.relative_to(base).parts
    if not parts or any(part==".." or ":" in part or part.rstrip(" .")!=part or
                        reserved_component(part) for part in parts):
        raise ValueError("invalid project evidence path component")
    current=base
    for pos,part in enumerate(parts):
        current=current/part
        try:
            meta=current.lstat()
        except FileNotFoundError:
            return path
        if (stat.S_ISLNK(meta.st_mode) or
            getattr(meta,"st_file_attributes",0)&getattr(stat,"FILE_ATTRIBUTE_REPARSE_POINT",0)):
            raise ValueError("evidence may not traverse symlinks or junctions")
        if pos<len(parts)-1 and not stat.S_ISDIR(meta.st_mode):
            raise ValueError("evidence parent is not a directory")
        if not (stat.S_ISDIR(meta.st_mode) or stat.S_ISREG(meta.st_mode)):
            raise ValueError("evidence must be a regular file or directory")
    return path


def text(path):
    if path.stat().st_size>512*1024:
        raise ValueError("unexpectedly large CPU evidence file")
    return path.read_text("utf-8-sig")


def plan(report):
    suite=report.get("suite")
    if suite=="offline-audio":
        return [dict(mode=mode,name=name,argument=list(args),log=f"{mode}-{name}.log")
                for mode in ("default","scalar") for name,args,_ in audio.CHECKS]
    if suite==composition.SUITE:
        return composition.planned()
    repeats=report.get("repeats")
    if type(repeats) is not int or not 1<=repeats<=5:
        raise ValueError("unsupported CPU report suite or repeat count")
    if suite=="offline-pointer":
        return [dict(trial=i,name=name,argument=list(args),log=f"{i}-{name}.log")
                for i in range(1,repeats+1) for name,args in pointer.CHECKS]
    if suite=="offline-CPU-preview":
        return [dict(variant=v,trial=i,check=name,argument=list(args),log=f"{v}-{i}-{name}.log")
                for v in preview.VARIANTS for i in range(1,repeats+1) for name,args in preview.MODES]
    raise ValueError("only the supported offline CPU evidence reports are accepted")


def artifacts(report, build, root):
    suite=report["suite"]
    if suite=="offline-CPU-preview":
        s=report.get("probes")
        if not isinstance(s,dict) or set(s)!=set(preview.VARIANTS):
            raise ValueError("missing distinct preview artifacts")
        raw=[(s.get(v), "frame-preview-cpu-probe",v) for v in preview.VARIANTS]
    else:
        prefix={"offline-audio":"audio-pcm-probe",composition.SUITE:composition.PREFIX,
                "offline-pointer":"pointer-motion-probe"}[suite]
        raw=[(dict(path=report.get("probe_path"),sha256=report.get("sha256")),prefix,suite)]
    checked=[]
    for item,prefix,role in raw:
        if not isinstance(item,dict):
            raise ValueError("artifact entry must be an object")
        source,digest=item.get("path"),item.get("sha256")
        if not isinstance(source,str) or not isinstance(digest,str) or not re.fullmatch(r"[a-f0-9]{64}",digest):
            raise ValueError("invalid CPU probe identity")
        p=bounded(root/Path(source),build)
        if not p.name.casefold().startswith(prefix) or p.suffix.casefold()!=".exe":
            raise ValueError("not an archived CPU probe")
        checked.append((p,digest,role))
    if len({p for p,d,r in checked})!=len(checked) or len({d for p,d,r in checked})!=len(checked):
        raise ValueError("CPU preview variants are not distinct")
    return checked


def committed_output(raw, code, failure):
    header = f"exit_code={code}\nfailed={failure}\n[stdout]\n"
    if not raw.startswith(header):
        raise ValueError("log header differs from its checkpoint")
    stdout, delim, stderr = raw[len(header):].partition("\n[stderr]\n")
    if (not delim or not stderr.endswith("\n") or
        any(line in ("[stdout]", "[stderr]") for part in (stdout, stderr) for line in part.splitlines())):
        raise ValueError("log separators incomplete or ambiguous")
    return stdout, stderr[:-1]    # exactly the newline appended by the writer


def audio_expectation(report):
    if "expected_sha256" in report:
        pin = report["expected_sha256"]
        if audio.normalize_sha256(pin) != pin or pin != report.get("sha256"):
            raise ValueError("expected audio probe identity differs from its checkpoint")
    if "expected_default_path" in report:
        path = report["expected_default_path"]
        if path not in audio.DEFAULT_PCM_PATHS:
            raise ValueError("invalid recorded default PCM path expectation")
    else:
        path = None
    profile = (audio.validate_clock_profile(report["expected_clock_profile"])
               if "expected_clock_profile" in report else None)
    return path, profile


def matches(row, expected, partial=False):
    return isinstance(row,dict) and all(row.get(k)==v for k,v in expected.items()
        if not (partial and k=="argument" and k not in row))


def inspect(root, file):
    root=root.resolve(strict=True)
    build=bounded(root/".build",root)
    reports=bounded(build/"reports",build)
    evidence=bounded(root/Path(file),reports)
    if evidence.name!="result.json":
        raise ValueError("inspect an explicit CPU result.json")
    report=json.loads(text(evidence))
    if not isinstance(report,dict) or type(report.get("schema")) is not int or report["schema"]!=1:
        raise ValueError("unsupported CPU evidence schema")
    expected=plan(report)
    if type(report.get("planned_checks")) is not int or report["planned_checks"]!=len(expected):
        raise ValueError("recorded count doesn't match the supported CPU plan")
    rows=report.get("checks")
    complete,passed=report.get("complete"),report.get("passed")
    pending=report.get("pending")
    if (not isinstance(rows,list) or len(rows)>len(expected)
        or type(complete) is not bool or type(passed) is not bool):
        raise ValueError("missing or invalid checkpoint state")
    if complete and (pending is not None or len(rows)!=len(expected)):
        raise ValueError("complete CPU report has pending or missing checks")
    if pending is not None and (len(rows)==len(expected) or not matches(pending,expected[len(rows)],partial=True)):
        raise ValueError("pending checkpoint is not the next planned CPU check")

    suite = report["suite"]
    if suite == composition.SUITE and (report.get("device_verified") is not False or
                                        report.get("product_verified") is not False):
        raise ValueError("composition archive is not limited to synthetic CPU checks")
    expected_audio_path, clock_profile = audio_expectation(report) if suite == "offline-audio" else (None,None)
    files=artifacts(report,build,root)
    problems=[]
    for path,digest,role in files:
        if not path.is_file():
            problems.append(f"{role}: archived CPU probe is missing")
        elif file_sha256(path)!=digest:
            problems.append(f"{role}: archived CPU probe SHA-256 differs")
    for row, wanted in zip(rows,expected):
        if not matches(row,wanted) or type(row.get("passed")) is not bool:
            raise ValueError("unexpected order or identity in CPU check record")
        if suite==composition.SUITE and (type(row.get("internal_cases_passed")) is not int or
            row["internal_cases_passed"] != (4 if row["passed"] else 0)):
            raise ValueError("invalid case count in committed composition invocation")
        code,failure=row.get("exit_code"),row.get("failure")
        if (code is not None and type(code) is not int) or (failure is not None and not isinstance(failure,str)):
            raise ValueError("invalid CPU check exit record")
        if row["passed"]!=(code==0 and failure is None):
            raise ValueError("CPU check outcome does not match recorded exit state")
        plog=bounded(evidence.parent/row["log"],evidence.parent)
        if not plog.is_file():
            problems.append(f"{row['log']}: log missing")
            continue
        try:
            stdout, stderr = committed_output(text(plog), code, failure)
        except ValueError as ex:
            problems.append(f"{row['log']}: {ex}")
            continue
        if not row["passed"]:
            continue
        if suite == "offline-pointer":
            if not stdout or stderr:
                problems.append(f"{row['log']}: passed pointer log has empty stdout or nonempty stderr")
                continue
            digest=hashlib.sha256(("\n".join(stdout.splitlines())+"\n").encode("utf-8")).hexdigest()
            if digest!=row.get("stdout_sha256"):
                problems.append(f"{row['log']}: saved pointer stdout digest differs")
        elif suite == "offline-audio":
            issue, pcm_path = audio.evidence_result(row["name"], row["mode"], stdout, stderr, expected_audio_path,
                                                    expected_clock_profile=clock_profile)
            if issue:
                problems.append(f"{row['log']}: {issue}")
            elif row["name"] == "pcm" and pcm_path != row.get("observed_path"):
                problems.append(f"{row['log']}: saved PCM path differs from its log")
        elif suite == composition.SUITE:
            issue = composition.evidence_issue(row["mode"], stdout, stderr)
            if issue:
                problems.append(f"{row['log']}: {issue}")
        else:
            issue = preview.evidence_issue(row["variant"], row["check"], stdout, stderr)
            if issue:
                problems.append(f"{row['log']}: {issue}")

    if complete and suite==composition.SUITE and (type(report.get("completed_internal_cases")) is not int or
        report["completed_internal_cases"]!=sum(q["internal_cases_passed"] for q in rows)):
        raise ValueError("composition case count contradicts committed invocations")
    succeeded=sum(q["passed"] for q in rows)
    integrity=report.get("probes_unchanged" if report["suite"]=="offline-CPU-preview" else "probe_unchanged")
    if passed!=(complete and succeeded==len(expected) and integrity is True):
        raise ValueError("overall CPU pass flag is inconsistent with checks or identity")
    state=("evidence missing or changed" if problems else "incomplete; process state unknown" if not complete
           else "verified CPU archive" if passed else "recorded CPU failure")
    result = dict(report=str(evidence.relative_to(root)),suite=report["suite"],state=state,passed_checks=succeeded,
                recorded_checks=len(rows), planned_checks=len(expected),
                pending_log=pending["log"] if pending else None,artifact_count=len(files),issues=problems,
                expected_clock_profile=clock_profile,
                checkpoint="complete pass" if passed else "complete failure" if complete else "incomplete",
                integrity="missing or changed" if problems else "checked",
                process_started=False,scope="archived synthetic CPU evidence only; no device or product acceptance",
                evidence_level="artifact and pointer stdout hashes; committed audio, composition and preview output semantics")
    if suite == composition.SUITE:
        # Mode checks count committed results or launch failures, not observed
        # processes. Cases only count when the corresponding transcript passed.
        cases = sum(row["internal_cases_passed"] for row in rows)
        result["composition_counts"] = dict(planned_mode_checks=len(expected), recorded_mode_checks=len(rows),
                                             planned_internal_cases=4*len(expected), recorded_internal_cases=cases,
                                             verified_internal_cases=cases if not problems else None)
    return result


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("reports",nargs="+")
    args=p.parse_args()
    if len(args.reports)>8:
        p.error("supply at most eight explicit CPU reports")
    results=[]
    for item in args.reports:
        try:
            results.append(inspect(ROOT,item))
        except (ValueError,OSError) as ex:
            results.append(dict(report=item,state="unreadable or invalid CPU evidence",issue=str(ex),process_started=False))
    print(json.dumps(results,ensure_ascii=False,indent=2))
    return 0 if all(r["state"]=="verified CPU archive" for r in results) else 1


if __name__=="__main__":
    raise SystemExit(main())
