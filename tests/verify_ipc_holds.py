"""Synthetic clipping/ordering checks plus a real ARM64 IPC trace."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts/dev"))
from analyze_ipc_holds import analyze, parse, window


def verify(path):
    rows = [
        "[ipc-holds] version=1 count=8 threshold_ns=20 kept=3 lost=0 main_wait_ns=92",
        "[ipc-lock] begin=5 acquired=10 end=44 thread=1 pid=21 main=0 kind=svc number=-47 message=45",
        "[ipc-lock] begin=10 acquired=51 end=55 thread=2 pid=22 main=0 kind=timer number=0 message=0",
        "[ipc-lock] begin=22 acquired=112 end=114 thread=3 pid=23 main=1 kind=svc number=375 message=0",
    ]
    header, data = parse(rows)
    whole = window(data, header["threshold_ns"], 0, 120)
    assert (whole["slow_wait_ns"], whole["covered_ns"], whole["uncovered_ns"]) == (90, 26, 64)
    assert whole["owners_ns"] == {"21/svc/-47/msg/45": 22, "22/timer/0": 4}
    clipped = window(data, 20, 40, 53)
    assert clipped["owners_ns"] == {"21/svc/-47/msg/45": 4, "22/timer/0": 2}
    assert window(data, 20, 44, 51)["uncovered_ns"] == 7
    assert window(data, 20, 112, 115)["waits"] == 0
    v2 = [rows[0].replace("version=1", "version=2"),
          rows[1]+" queries=2 file_wait=25 file_query=6",
          rows[2].replace("timer","network")+" queries=1 file_wait=1 file_query=3",
          rows[3]+" queries=0 file_wait=0 file_query=0"]
    bounds = window(parse(v2)[1], 20, 0, 120)["descriptor_bounds"]
    assert bounds["21/svc/-47/msg/45"]["wait_min_ns"] == 13
    assert bounds["21/svc/-47/msg/45"]["wait_max_ns"] == 22
    assert bounds["22/network/0"]["query_min_ns"] == bounds["22/network/0"]["query_max_ns"] == 3
    for bad in [rows[:-1], rows[1:], rows+rows, v2[:2]+rows[2:],
                [s.replace("file_wait=25","file_wait=29") for s in v2],
                [s.replace("queries=2","queries=0") for s in v2], *[
            [line.replace(a, b) for line in rows] for a, b in (
                ("lost=0", "lost=1"), ("kept=3", "kept=4"), ("end=44", "end=52"),
                ("thread=3", "thread=1"), ("main_wait_ns=92", "main_wait_ns=89"),
                ("acquired=112", "acquired=115"), ("message=45", "message=?"))]]:
        try:
            parse(bad)
        except ValueError:
            continue
        raise AssertionError(bad)
    result = analyze(path)
    summary = result["summary"]
    assert summary["count"] >= 20000 and summary["threshold_ns"] == 20000, summary
    assert summary["main_wait_ns"] >= result.get("recorded_span", {}).get("slow_wait_ns", 0)
    print("PASS IPC overlap, clipping, missing and invalid records, real VMIPC", summary)


if __name__ == "__main__":
    verify(Path(sys.argv[1]))
