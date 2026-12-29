"""Check the guest names and Windows bindings of an online, ungranted device."""
import argparse
from contextlib import ExitStack
import ctypes
import ipaddress
import json
from pathlib import Path
import socket
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample


def endpoints(pid, *, ports=False):
    # iphlpapi.h, tcpmib.h and udpmib.h. A count followed by rows of DWORDs.
    # TCP_TABLE_OWNER_PID_LISTENER = 3, UDP_TABLE_OWNER_PID = 1.
    for proto, family, row, ip in [("TCP", socket.AF_INET, 24, 4), ("TCP", socket.AF_INET6, 56, 0),
                                    ("UDP", socket.AF_INET, 12, 0), ("UDP", socket.AF_INET6, 28, 0)]:
        fetch = ctypes.windll.iphlpapi.GetExtendedTcpTable if proto == "TCP" else ctypes.windll.iphlpapi.GetExtendedUdpTable
        size = ctypes.c_ulong(4096)
        while True:
            table = ctypes.create_string_buffer(size.value)
            error = fetch(table, ctypes.byref(size), 0, family, 3 if proto == "TCP" else 1, 0)
            if error != 122:  # ERROR_INSUFFICIENT_BUFFER
                break
        if error:
            raise ctypes.WinError(error)
        for at in range(4, 4 + ctypes.c_ulong.from_buffer(table).value * row, row):
            if ctypes.c_ulong.from_buffer(table, at + row - 4).value == pid:
                length = 4 if family == socket.AF_INET else 16
                address = ipaddress.ip_address(table[at + ip:at + ip + length])
                # IPv6 has a scope ID before the local port.
                offset = at + ip + (4 if length == 4 else 20)
                if ports:
                    yield proto, address, int.from_bytes(table[offset:offset+2], "big")
                else:
                    yield proto, address


def watch(command, log):
    """Run it, and return its exit code, its output and every address it bound."""
    seen = set()
    with log.open("wb") as file:
        with subprocess.Popen(command, cwd=ROOT, stdout=file, stderr=subprocess.STDOUT,
                              creationflags=subprocess.CREATE_NO_WINDOW) as proc:
            while proc.poll() is None:
                seen.update(endpoints(proc.pid))
                time.sleep(0.025)
    output = log.read_text(encoding="utf8", errors="replace")
    print(output[-1800:])
    print("Windows endpoints", sorted((proto, str(ip)) for proto, ip in seen))
    return proc.returncode, output, seen


def take_ports(stack):
    """Take four consecutive ports that are free on lo0, TCP and UDP. The second one is let
    go again: the guest has it on its adapter alone, so 127.0.0.1 leads to the host."""
    for base in range(47100, 60000, 7):
        with ExitStack() as trial:
            held = []
            try:
                for port in range(base, base + 4):
                    for kind in (socket.SOCK_STREAM, socket.SOCK_DGRAM):
                        s = trial.enter_context(socket.socket(socket.AF_INET, kind))
                        s.bind(("127.0.0.1", port))
                        held.append(s)
            except OSError:
                continue
            for s in [s for s in held if s.getsockname()[1] == base + 1]:
                s.close()
                held.remove(s)
            for s in held:
                if s.type == socket.SOCK_STREAM:
                    s.listen(4)
                s.setblocking(False)
            stack.push(trial.pop_all())
            return base, held
    raise RuntimeError("no free ports")


def pair(command, reports, occupied):
    """Two guest processes. With `occupied` another Windows program has their ports on lo0."""
    app = build_system_sample("NativeLocalNetworkPair", "local_network_pair.c")
    tag = "local-network-pair" + ("-occupied" if occupied else "")
    with ExitStack() as stack:
        base, held = take_ports(stack)
        if not occupied:
            stack.close()
        command = [command[0], app, "--client-app", app, *command[2:command.index("--report")],
                   "--report", reports / (tag + ".json"), "--exec-env", f"PAIR_PORT={base}",
                   "--diag-env", f"PAIR_PORT={base}", "--", "serve"]
        code, output, seen = watch(command, reports / (tag + ".log"))
        report = json.loads((reports / (tag + ".json")).read_text(encoding="utf8"))
        printed = report["client"]["stdout"]
        print(tag, "exit", code, printed)
        reached = 0
        for s in held if occupied else []:
            try:
                s.accept() if s.type == socket.SOCK_STREAM else s.recv(1)
                reached += 1
            except BlockingIOError:
                pass
    if reached:
        print("FAIL the guest reached a program of the host", reached)
    outside = {(proto, str(ip)) for proto, ip in seen if not ip.is_loopback}
    if outside:
        print("FAIL bound outside lo0", outside)
    return not code and not reached and not outside and ("SKIP no non-loopback" in printed or "released by close" in printed)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, default=ROOT / ".build/native/Release/ipa-runner.exe")
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    args = parser.parse_args()
    if b"--local-network" not in args.runner.read_bytes():
        raise SystemExit("Refusing to run wildcard tests on a runner without local network protection")
    app = build_system_sample("NativeLocalNetwork", "local_network.c")
    reports = ROOT / ".build/reports"
    reports.mkdir(parents=True, exist_ok=True)
    command = [args.runner, app, "--dyld-start", "--dyld-cache", args.cache, "--network", "--mute-audio",
               "--fast-faults", "--host-cache", reports / "local-network-cache", "--exec-timeout-ms", "15000",
               "--report", reports / "local-network.json"]
    # Isolate a host that permits ::1 binds but drops its own UDP
    # datagrams. Still require dual-stack IPv4 and adapter delivery.
    with socket.socket(socket.AF_INET6, socket.SOCK_DGRAM) as a, socket.socket(socket.AF_INET6, socket.SOCK_DGRAM) as b:
        a.bind(("::1", 0))
        b.bind(("::1", 0))
        b.settimeout(1)
        try:
            a.sendto(b"probe", b.getsockname())
            if b.recv(8) != b"probe":
                raise RuntimeError("unexpected ::1 probe payload")
        except OSError as e:
            if not isinstance(e, TimeoutError) and getattr(e, "winerror", None) != 10013:
                raise
            print("SKIP native IPv6 UDP payload, host ::1 probe failed:", e)
            command += ["--", "v4-only"]
    code, output, seen = watch(command, reports / "local-network.log")
    expected = {(proto, ipaddress.ip_address(ip)) for proto in ("TCP", "UDP") for ip in ("127.0.0.1", "::1")}
    if seen != expected or code:
        return 1
    if not all([pair(command, reports, False), pair(command, reports, True)]):
        return 1
    if "SKIP no non-loopback" in output:
        print("SKIP adapter-dependent checks")
        return 0
    return int("membership and reuse verified" not in output)


if __name__ == "__main__":
    raise SystemExit(main())
