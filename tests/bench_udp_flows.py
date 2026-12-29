"""Time lo0 UDP against fixed-order host echo peers. Use a test build with
IPA_TEST_LOOPBACK_FLOWS for --runner, and an unmodified runner for --baseline.
Every guest and host endpoint, including each auxiliary flow, binds to lo0.
"""
import argparse
from contextlib import ExitStack
from pathlib import Path
import re
import socket
import statistics
import subprocess
import sys
import threading

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample

CASES = [(1, 1), (16, 1), (16, 16), (256, 1), (256, 256)]
REQUESTS = 4096


def echo(peers, flows, stopped):
    # Receive in the guest's known transmission order. No per-packet
    # polling of N host endpoints. Validate a stable source for every peer.
    for n, batch in CASES:
        sources = []
        for i in range(n + REQUESTS):
            index = i % n
            peer = peers[index]
            while not stopped.is_set():
                try:
                    data, source = peer.recvfrom(128)
                    break
                except socket.timeout:
                    continue
            else:
                raise RuntimeError("incomplete echo run")
            if source[0] != "127.0.0.1" or len(data) != 64 or int.from_bytes(data[:4], "little") != index:
                raise RuntimeError(f"unexpected UDP request at {index}")
            if (source[1] != int.from_bytes(data[8:10], "big")) != bool(flows):
                raise RuntimeError(f"wrong source port at {index}, expected flows={flows}")
            if i < n:
                sources.append(source)
                if i == n - 1 and len(set(sources)) != (n if flows else 1):
                    raise RuntimeError(f"wrong path for {n} peers, saw {len(set(sources))} sources")
            elif sources[index] != source:
                raise RuntimeError(f"unstable source at {index}")
            peer.sendto(data, source)
        print(f"peers={n} batch={batch} observed_sources={len(set(sources))}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", required=True, type=Path)
    parser.add_argument("--baseline", required=True, type=Path)
    parser.add_argument("--previous", type=Path, help="optional previous flow implementation with the same lo0 test routing")
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    args = parser.parse_args()
    app = build_system_sample("NativeUDPFlows", "udp_flows.c", "-O2")
    reports = ROOT / ".build/reports"
    reports.mkdir(parents=True, exist_ok=True)

    def run(runner, tag, *guest):
        command = [runner.resolve(), app, "--dyld-start", "--dyld-cache", args.cache, "--network",
                   "--mute-audio", "--fast-faults", "--host-cache", ROOT / ".build/host-cache",
                   "--exec-timeout-ms", "60000", "--report", reports / f"{tag}.json", "--", *guest]
        result = subprocess.run(command, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                timeout=90, creationflags=subprocess.CREATE_NO_WINDOW)
        (reports / f"{tag}.log").write_bytes(result.stdout)
        output = result.stdout.decode("utf8", errors="replace")
        if result.returncode:
            raise RuntimeError(f"{tag} exit {result.returncode}\n{output[-1600:]}")
        return output

    if "fairness and capacity verified" not in run(args.runner, "udp-check", "check"):
        raise RuntimeError("missing flow verification")
    print("PASS flow selection and capacity")
    runners = [args.baseline, args.runner]
    if args.previous:
        runners.append(args.previous)
    times = {key: [[] for _ in runners] for key in CASES}
    with ExitStack() as stack:
        peers = []
        for _ in range(256):
            peer = stack.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
            peer.bind(("127.0.0.1", 0))
            peer.settimeout(0.5)
            peers.append(peer)
        ports = ",".join(str(peer.getsockname()[1]) for peer in peers)
        for trial in range(4):
            for flows, runner in enumerate(runners):
                stopped = threading.Event()
                errors = []

                def serve():
                    try:
                        echo(peers, bool(flows), stopped)
                    except Exception as exc:
                        errors.append(exc)

                thread = threading.Thread(target=serve)
                thread.start()
                tag = f"udp-{flows}-{trial}"
                try:
                    output = run(runner, tag, str(REQUESTS), ports)
                finally:
                    stopped.set()
                    thread.join()
                    if errors:
                        print(errors[0], file=sys.stderr)
                if errors:
                    raise errors[0]
                rows = re.findall(r"udp peers=(\d+) batch=(\d+) us/packet=([0-9.]+)", output)
                if [(int(n), int(batch)) for n, batch, _ in rows] != CASES:
                    raise RuntimeError(f"{tag} incomplete\n{output[-1200:]}")
                print(tag, rows)
                for n, batch, value in rows:
                    times[int(n), int(batch)][flows].append(float(value))
    for (n, batch), pair in times.items():
        old, new, *prev = map(statistics.median, pair)
        extra = f" previous={prev[0]:.4f} {100*(new/prev[0]-1):+.1f}%" if prev else ""
        print(f"median peers={n} batch={batch} direct={old:.4f} flows={new:.4f} us/packet {100*(new/old-1):+.1f}%{extra}")


if __name__ == "__main__":
    main()
