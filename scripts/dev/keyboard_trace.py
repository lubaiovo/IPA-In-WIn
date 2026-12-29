"""Correlate this project's owned text_input.m probe's key selections and callbacks."""
import argparse
from collections import Counter
import json
from pathlib import Path
import re


def analyze(log):
    events = []
    dropped = 0
    for line in log.splitlines():
        marker = re.search(r"\[text-input-(?:keys|trace)\] (.*)", line)
        if not marker:
            continue
        row = dict(re.findall(r"(\w+)=([^\s]*)", marker[1]))
        if "seq" in row and "kind" in row:
            events.append(row)
        if "dropped" in row:
            dropped += int(row["dropped"])
    counts = Counter(r["kind"] for r in events)
    sequence = [int(r["seq"]) for r in events]
    actions, hits, selected, made = [], {}, {}, {}
    branches, paths, releases = {}, [], []
    trace_paths = "[text-input-keys] hit_path=1" in log
    hit_positions = {}
    errors = []
    if dropped or not sequence or sequence != list(range(len(sequence))):
        errors.append("missing, reordered or dropped records")
    for event in events:
        kind = event["kind"]
        # The test waits for each callback before sending the next key. With
        # the remote keyboard service the assignment may happen at touch-up,
        # or later on the main queue, outside any sendEvent: call (active=0).
        # Consume each hit and creation once, in the same round and thread.
        # Check identities and coordinates independently of the join.
        active = (event["cycle"], event["thread"])
        if kind == "hid_child" and event.get("touching") == "0":
            # The host event stamp and the sample's mach_absolute_time
            # share the 24 MHz guest timebase on this device.
            delay = int(event["tick"]) - int(event["hid_time"])
            releases.append({"seq": int(event["seq"]), "xy": event["xy"], "delay_us": delay / 24})
            if delay < 0:
                errors.append(f"seq {event['seq']} release before its timestamp")
        if kind in ("key_variant", "key_containing", "key_closest"):
            branches.setdefault((*active, event["parent_call"]), []).append(event)
        elif kind == "key_hit_return":
            if trace_paths:
                path = branches.pop((*active, event.get("call")), [])
                winners = [row for row in path if row["key"] != "0"]
                if not winners or any(row["xy"] != event["xy"] or row["object"] != event["object"] for row in path) or any(
                        row["key"] != event["key"] for row in winners):
                    errors.append(f"seq {event['seq']} missing or inconsistent hit path")
                paths.append({"cycle": int(event["cycle"]), "hit_seq": int(event["seq"]), "xy": event["xy"],
                              "key": event["key"], "branches": [row["kind"] for row in path],
                              "winner": winners[0]["kind"] if winners else None})
            if active in hits or active in selected or active in made:
                errors.append(f"seq {event['seq']} overlapping key operations")
            hits[active] = event
            hit_positions.setdefault(event["cycle"], []).append(event["xy"])
        elif kind == "key_set_enter":
            hit = hits.pop(active, None)
            selected[active] = (hit, event)
            if not hit or hit["key"] != event["key"] or event["key"] == "0":
                errors.append(f"seq {event['seq']} hit and assignment differ or missing hit")
        elif kind == "key_create_enter":
            hit, assignment = selected.pop(active, (None, None))
            if not assignment or not hit:
                errors.append(f"seq {event['seq']} missing assignment or hit")
                continue
            if assignment["info"] != event["info"] or event["info"] == "0":
                errors.append(f"seq {event['seq']} selection identity changed")
            action = {"cycle": int(event["cycle"]), "hit_xy": hit["xy"], "hit_key": hit["key"],
                      "hit_seq": int(hit["seq"]), "set_seq": int(assignment["seq"]),
                      "active_calls": [int(row["active"]) for row in (hit, assignment, event)],
                      "set_key": assignment["key"], "current_key": event["key"], "nominal": event["nominal_key"],
                      "utf16": event["string_utf16"], "seq": int(event["seq"])}
            made[active] = action
            actions.append(action)
            if not (assignment["key"] == event["key"] == event["nominal_key"]):
                errors.append(f"seq {event['seq']} selected key changed before creation")
            expected = {"232,81": "0068", "290,27": "0069", "338,191": "000a"}.get(hit["xy"])
            if expected != action["utf16"]:
                errors.append(f"seq {event['seq']} position {hit['xy']} produced {action['utf16']}")
        elif kind == "change" and event.get("replacement_range") == "2,1":
            hit, assignment = selected.pop(active, (None, None))
            if not hit or not assignment or hit["xy"] != "361,137" or event["text_hex"]:
                errors.append(f"seq {event['seq']} invalid delete operation")
        elif kind in ("change", "return"):
            action = made.pop(active, None)
            text = event["text_hex"] if kind == "change" else "0a"
            if not action:
                errors.append(f"seq {event['seq']} missing event creation")
                continue
            action["callback_utf8"] = text
            action["callback_seq"] = int(event["seq"])
            if action["utf16"] != "00" + text:
                errors.append(f"seq {event['seq']} callback differs from creation")
    rounds = counts["done"]
    if branches:
        errors.append("unmatched key hit branches")
    if (hits or selected or made or rounds != 12 or counts["key_hit_return"] != 60 or counts["key_set_enter"] != 60
            or len(actions) != 48 or counts["change"] != 48 or any("callback_utf8" not in a for a in actions)):
        errors.append("incomplete 12-cycle test")
    for cycle in range(1, rounds + 1):
        if hit_positions.get(str(cycle)) != ["232,81", "290,27", "232,81", "361,137", "338,191"]:
            errors.append(f"cycle {cycle}: unexpected hit sequence")
        changes = [e["text_hex"] for e in events if int(e["cycle"]) == cycle and e["kind"] in ("change","done")]
        if changes != ["68","69","68","","6869"]:
            errors.append(f"cycle {cycle}: unexpected callback sequence")
    return {"records": len(events), "counts": counts, "rounds": rounds, "errors": errors, "actions": actions,
            "paths": paths, "releases": releases}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    result = analyze(args.log.read_text(encoding="utf8", errors="replace"))
    with args.out.open("x", encoding="utf8") as stream:
        json.dump(result, stream, indent=2)
    print(result["records"], "records", result["rounds"], "completed cycles", result["errors"][:6])
    raise SystemExit(bool(result["errors"]))
