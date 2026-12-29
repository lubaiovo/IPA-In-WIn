#!/usr/bin/env python3
"""Read a pinned offline Studio matrix and summarize startup records, not product compatibility."""

import argparse
from collections import Counter
from hashlib import sha256
import json
from pathlib import Path
import re
import sys


class InputError(ValueError):
    pass


def require(condition, message):
    if not condition:
        raise InputError(message)


def object_from_pairs(pairs):
    result = {}
    for name, value in pairs:
        require(name not in result, "duplicate JSON key")
        result[name] = value
    return result


def invalid_constant(_):
    raise InputError("non-finite JSON number")


def decode(data):
    return json.loads(data, object_pairs_hook=object_from_pairs, parse_constant=invalid_constant)


def present_text(value):
    return isinstance(value, str) and bool(value.strip())


def digest_text(value):
    return isinstance(value, str) and re.fullmatch(r"[0-9a-fA-F]{64}", value) is not None


def number(value, minimum=0):
    return type(value) is int and value >= minimum


def identity(source):
    require(isinstance(source, dict), "invalid matrix row")
    name, bundle, version = (source.get(k) for k in ("name", "bundle_id", "version"))
    fingerprint = source.get("fingerprint")
    require(all(present_text(v) for v in (name, bundle, version))
            and isinstance(fingerprint, dict)
            and digest_text(fingerprint.get("input_sha256")), "incomplete matrix identity")
    return dict(name=name, bundle=bundle, version=version, sha256=fingerprint["input_sha256"].lower())


def check_startup(row, index):
    required = {"fault", "server_fault", "exit", "probe_exit", "failed_jobs",
                "frames", "timings", "first_us", "shutdown_us", "network",
                "muted", "close_sent", "captures", "hashes"}
    require(required <= row.keys(), f"row {index}: missing startup fields")
    require(row["fault"] is None and row["server_fault"] is None
            and all(type(row[k]) is int and row[k] == 0 for k in ("exit", "probe_exit", "failed_jobs"))
            and row["network"] is False and row["muted"] is True and row["close_sent"] is True
            and number(row["frames"], 1) and number(row["timings"], 1)
            and row["timings"] == row["frames"] and number(row["first_us"], 1)
            and number(row["shutdown_us"]), f"row {index}: contradictory startup claim")
    captures, hashes = row["captures"], row["hashes"]
    require(isinstance(captures, dict) and captures and all(digest_text(v) for v in captures.values()),
            f"row {index}: missing capture references")
    require(isinstance(hashes, dict) and {"runner", "shim", "scene", "probe", "warp"} <= hashes.keys()
            and all(digest_text(v) for v in hashes.values()), f"row {index}: missing artifact identities")
    return {k: v.lower() for k, v in hashes.items()}


def summarize(matrix_bytes, report_bytes=None):
    matrix = decode(matrix_bytes)
    require(isinstance(matrix, list) and matrix, "matrix must be a nonempty list")
    apps = [identity(x) for x in matrix]
    require(len({x["bundle"] for x in apps}) == len(apps), "duplicate bundle in matrix")
    matrix_hash = sha256(matrix_bytes).hexdigest()
    rows, archive_passed, artifact_pins = [], None, None
    if report_bytes is not None:
        report = decode(report_bytes)
        require(isinstance(report, dict) and report.get("matrix") == matrix_hash
                and report.get("profile") == "iphone13" and report.get("renderer") == "WARP"
                and report.get("network") is False, "report not for this pinned offline Studio matrix")
        rows, archive_passed = report.get("applications"), report.get("passed")
        count = report.get("count")
        require(number(count, 1) and count == len(apps) and isinstance(rows, list)
                and len(rows) <= count and type(archive_passed) is bool, "invalid report counts or pass flag")

    counts = Counter({"startup_recorded": 0, "startup_failed": 0, "incomplete": 0, "not_recorded": 0})
    findings = []
    for index, app in enumerate(apps, 1):
        status = "not_recorded"
        if index <= len(rows):
            row = rows[index - 1]
            require(isinstance(row, dict) and type(row.get("index")) is int
                    and row["index"] == index and row.get("name") == app["name"]
                    and type(row.get("passed")) is bool, f"row {index}: invalid position, name, or pass flag")
            for field in ("bundle", "version", "sha256"):
                if row["passed"] or field in row:
                    value = row.get(field)
                    if field == "sha256" and digest_text(value):
                        value = value.lower()
                    require(value == app[field], f"row {index}: {field} does not match matrix")
            status = "startup_failed" if present_text(row.get("error")) else "incomplete"
            if row["passed"]:
                require(not present_text(row.get("error")), f"row {index}: both passed and error")
                pins = check_startup(row, index)
                require(artifact_pins is None or artifact_pins == pins,
                        f"row {index}: startup records mix different runtime builds")
                artifact_pins = pins
                status = "startup_recorded"
        counts[status] += 1
        findings.append({**app, "index": index, "startup_status": status, "product_usability": "not_assessed"})
    require(not archive_passed or counts["startup_recorded"] == len(apps), "archive pass contradicts its rows")
    return dict(scope="archived_offline_studio_startup_only", matrix_sha256=matrix_hash,
                matrix_total=len(apps), counts=dict(counts), archive_passed_flag=archive_passed,
                product_usability_not_assessed=len(apps), applications=findings)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--matrix", required=True, type=Path, help="pinned input JSON for verify_studio_matrix.py")
    parser.add_argument("--result", help="existing result.json or '-' for stdin; omitted = plan only")
    parser.add_argument("--require-complete-startup", action="store_true",
                        help="exit 1 unless the archive records a full startup pass (not product acceptance)")
    args = parser.parse_args(argv)
    try:
        raw = (sys.stdin.buffer.read() if args.result == "-"
               else Path(args.result).read_bytes() if args.result is not None else None)
        summary = summarize(args.matrix.read_bytes(), raw)
    except (OSError, ValueError) as exc:
        print(f"studio coverage: {exc}", file=sys.stderr)
        return 2
    print(json.dumps(summary, indent=2))
    return int(args.require_complete_startup and summary["archive_passed_flag"] is not True)


if __name__ == "__main__":
    raise SystemExit(main())
