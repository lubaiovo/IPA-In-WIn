"""Compare two probe_apps summaries without matching by app name or row order."""
import argparse
import json
import re
import statistics
from collections import defaultdict
from pathlib import Path


COMPONENTS = ("runner_sha256", "shim_sha256", "scene_sha256")
SETTINGS = ("cache", "renderer", "network", "seconds", "precise_faults", "taps",
            "frames", "frame_step", "frame_interval", "runner_args", "display")


def index(rows):
    result = defaultdict(list)
    for i, row in enumerate(rows):
        fp = row.get("fingerprint") or {}
        digest = fp.get("input_sha256", "")
        if fp.get("input_kind") != "ipa" or not re.fullmatch(r"[0-9a-fA-F]{64}", digest):
            raise ValueError(f"第 {i+1} 项缺少原包 SHA-256，不能比较整个 IPA")
        result[digest.lower()].append(row)
    return result


def first(row):
    us = row.get("first_present_after_start_us")
    if row.get("status") == "complete" and (row.get("presented_frames") or 0) > 0 and us:
        return us / 1e6


def describe(rows):
    if len(rows) != 1:
        return f"{len(rows)} 份记录"
    row = rows[0]
    return f"{row['category']} ({row.get('host_exit_code')}/{row.get('client_exit_code')})"


def number(x):
    return "—" if x is None else f"{x:.3f}"


def compare(old, new):
    a, b = index(old), index(new)
    lines = ["# 原始 IPA 启动对照", "", "按整包 SHA-256 配对。退出码依次为宿主和客户。"
             "首帧从运行器启动算起，可能为黑屏。观察到期、呈现次数和首帧差值均不能证明可交互或流畅。"
             "CPU 秒为整个运行器各线程累计值，峰值工作集取采样中的系统计数器。", ""]
    for label, rows in (("基线", old), ("候选", new)):
        lines.append(f"- {label} {len(rows)} 个包")
        for key in (*COMPONENTS, "resource_interval_seconds"):
            values = sorted({str(row["fingerprint"].get(key, "—")) for row in rows})
            lines.append(f"  - {key} {' / '.join(values)}")
    lines.extend(["", "| 应用 | 版本 | SHA-256 前缀 | 基线 | 候选 | 基线首帧 s | 候选首帧 s | 差值 s | 候选 CPU s | 候选峰值 MiB | 条件核对 |",
                  "| --- | --- | --- | --- | --- | ---: | ---: | ---: | ---: | ---: | --- |"])
    deltas = []
    keys = list(dict.fromkeys([*a, *b]))
    for digest in keys:
        left, right = a[digest], b[digest]
        x = left[0] if len(left) == 1 else {}
        y = right[0] if len(right) == 1 else {}
        issues = []
        if not x or not y:
            issues.append("缺项或重复")
        else:
            f, g = x["fingerprint"], y["fingerprint"]
            keys_to_check = (set(SETTINGS) | set(f) | set(g)) - set(COMPONENTS) - {"resource_interval_seconds"}
            issues.extend(k for k in sorted(keys_to_check) if k not in f or k not in g or f[k] != g[k])
            if any(not fp.get(k) for fp in (f, g) for k in COMPONENTS):
                issues.append("组件哈希缺失")
            if any(x.get(k) != y.get(k) for k in ("version", "bundle_id")):
                issues.append("包信息冲突")
            if f.get("trace_adapter") or g.get("trace_adapter"):
                devices = [{(a["name"], a["luid"]) for a in row.get("adapters") or []} for row in (x, y)]
                if len(devices[0]) != 1 or devices[0] != devices[1]:
                    issues.append("适配器不明或不一致")
        u, v = first(x), first(y)
        delta = None
        if not issues and u is not None and v is not None:
            delta = v - u
            deltas.append(delta)
        data = y.get("resources") or {}
        peak = max((s["peak_working_set"] for s in data.get("samples", [])
                    if isinstance(s.get("peak_working_set"), int)), default=None)
        info = (right or left)[0]
        fields = [info["name"], info["version"], digest[:12], describe(left), describe(right),
                  number(u), number(v), number(delta), number(data.get("final_cpu_s")),
                  "—" if peak is None else f"{peak / 2**20:.1f}", "、".join(issues) or "一致"]
        lines.append("| " + " | ".join(str(k).replace("|", "&#124;").replace("\n", " ") for k in fields) + " |")
    median = statistics.median(deltas) if deltas else None
    lines.extend(["", f"具备可比首帧的原包 {len(deltas)}/{len(keys)}。候选减基线的配对中位差为 {number(median)} 秒。"
                  "资源采样开关单列，不参与条件核对。联网内容、缓存冷热和机器负载可能变化。"])
    return "\n".join(lines) + "\n"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()
    result = compare(*(json.loads(path.read_text(encoding="utf-8-sig"))
                       for path in (args.baseline, args.candidate)))
    args.out.write_text(result, encoding="utf-8")
