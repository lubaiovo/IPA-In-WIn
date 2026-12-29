"""Exercise Bonjour denial, LocalOnly and the optional loopback test transport."""
import argparse
from contextlib import ExitStack
import re
from pathlib import Path
import os
import plistlib
import socket
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / ".build"
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample
from verify_local_network import endpoints

CORE = {"packets": ("NativeMDNSPackets", "browsers=2 adds=4 removes=3"),
        "services": ("NativeMDNSPackets", "TXT=4500/0/123 private_packets=0"),
        "expiry": ("NativeMDNSPackets", "cache expiry verified"),
        "ipc": ("NativeMDNSIPC", "IPC verified: denied=4 shared=2")}
CASES = ("offline", "denied", "local", "discovery", "frameworks", "policy", "foundation-policy", "wire", "peers", "abrupt", *CORE)
SAMPLES = {
    "NativeNetworkBonjour": ("network_bonjour.c", "_http._tcp."),
    "NativeBonjourBindings": ("network_bonjour.c", "_http._tcp."),
    "NativeFoundationPeer": ("network_mdns.m", "_ipa-test._tcp"),
    "NativeNetworkMDNS": ("network_mdns.m", "_ipa-test._tcp"),
}

# A PTR, SRV, binary TXT and A with compressed names. All addresses are loopback.
RESPONSE = (bytes.fromhex("00008400 0000 0001 0000 0003") +
            b"\x09_ipa-test\x04_tcp\x05local\0" +
            bytes.fromhex("000c0001 0000003c 0010") + b"\x0dTest.box wire\xc0\x0c" +
            bytes.fromhex("c02c 00218001 0000003c 0010 000000001267") + b"\x07fixture\xc0\x1b" +
            bytes.fromhex("c02c 00108001 0000003c 000a") + b"\x05k=\x00\xffz\x03v=1" +
            bytes.fromhex("c04e 00018001 0000003c 0004 7f000001"))
GOODBYE = bytearray(RESPONSE[:60])
GOODBYE[11] = GOODBYE[41] = 0


def start(cmd, env, file):
    return subprocess.Popen(cmd, cwd=ROOT, env=env, stdout=file, stderr=subprocess.STDOUT,
                            creationflags=subprocess.CREATE_NO_WINDOW)


def describe(seen):
    return sorted((proto, str(ip), port) for proto, ip, port in seen)


def peers(args, out, peer, env):
    # Forward only between test sockets. Never invent, echo or edit an answer.
    procs, seen, sources, traffic = {}, {}, set(), []
    with ExitStack() as stack:
        for role, app in [("foundation", "NativeFoundationPeer"), ("network", "NativeNetworkMDNS")]:
            cmd = [args.runner, out / (app + ".app"), "--dyld-start", "--dyld-cache", args.dyld_cache,
                   "--mute-audio", "--fast-faults", "--host-cache", out / ("cache-" + role),
                   "--trace-network", "--device-state", out / ("device-" + role), "--exec-timeout-ms", "60000",
                   "--network", "--local-network", "--shim", args.shim, "--hidden-window",
                   "--report", out / (role + ".json"), "--", role]
            file = stack.enter_context((out / (role + ".log")).open("wb"))
            procs[role] = stack.enter_context(start(cmd, env, file))
            seen[role] = set()
        while True:
            live = False
            for role, proc in procs.items():
                if proc.poll() is None:
                    live = True
                    seen[role].update(endpoints(proc.pid, ports=True))
            while True:
                try:
                    data, src = peer.recvfrom(10000)
                except BlockingIOError:
                    break
                if src[0] != "127.0.0.1":
                    raise RuntimeError("non-loopback sender")
                sources.add(src)
                traffic.append((src[1], data))
                for dst in sources - {src}:
                    if any(proc.poll() is None and ("UDP", dst[0], dst[1]) in describe(seen[role])
                           for role, proc in procs.items()):
                        peer.sendto(data, dst)
            if not live:
                break
            time.sleep(0.01)
    ok = len(sources) == 2
    for role, proc in procs.items():
        output = (out / (role + ".log")).read_text(encoding="utf8", errors="replace")
        markers = (["NSNetService published Foundation peer", "NSNetServiceBrowser found DNS peer"]
                   if role == "foundation" else ["NWBrowser found Foundation peer", "NWBrowser removed Foundation peer"])
        remaining = list(endpoints(proc.pid, ports=True))
        ports = {p for proto, ip, p in seen[role] if proto == "UDP"}
        sent = [data for port, data in traffic if port in ports]
        # Uncompressed IN PTR at TTL 0 in the runner's own announcements.
        label = b"\x0fFoundation peer" if role == "foundation" else b"\x08DNS peer"
        goodbyes = sum(bool(data[2] & 128 and re.search(b"\x00\x0c\x00\x01\x00\x00\x00\x00.." + label, data, re.S))
                       for data in sent)
        valid = (proc.returncode == 0 and not remaining and all(m in output for m in markers)
                 and all(ip.is_loopback for _, ip, _ in seen[role]) and goodbyes > 0
                 and any(data[5] and data[9] == 0 for data in sent))
        print("PASS" if valid else "FAIL", role, proc.pid, proc.returncode, describe(seen[role]), "after",
              describe(remaining), "packets", len(sent), "goodbyes", goodbyes, flush=True)
        print(output[-600:] if valid else output[-2000:])
        ok &= valid
    return ok


def run(args, case, out):
    denied = case in ("offline", "denied")
    name = "NativeNetworkBonjour" if denied else "NativeNetworkMDNS"
    if case == "denied":
        name = "NativeBonjourBindings"
    argv = [] if denied or case == "local" else [case]
    if case in CORE:
        name, marker = CORE[case]
        argv = [case] if case in ("services", "expiry") else []
    if case not in CORE and not denied and case not in ("policy", "foundation-policy") and b"IPA_TEST_MDNS_LOOPBACK_PORT" not in args.runner.read_bytes():
        raise RuntimeError("granted tests require a runner compiled with IPA_TEST_MDNS_LOOPBACK")
    cmd = [args.runner, out / (name + ".app"), "--dyld-start", "--dyld-cache", args.dyld_cache,
           "--mute-audio", "--fast-faults", "--host-cache", out / ("cache-" + case), "--trace-network",
           "--device-state", out / ("device-" + case), "--exec-timeout-ms", "60000", "--report", out / (case + ".json")]
    if case not in CORE and case != "offline":
        cmd.append("--network")
    if case not in CORE and not denied and case not in ("policy", "foundation-policy"):
        cmd.append("--local-network")
    if case in ("frameworks", "policy", "foundation-policy"):
        cmd += ["--shim", args.shim, "--hidden-window"]
    log = out / (case + ".log")
    seen, packets, goodbye = set(), [], None
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as peer, log.open("wb") as file:
        peer.bind(("127.0.0.1", 0))
        peer.setblocking(False)
        env = dict(os.environ, IPA_TEST_MDNS_LOOPBACK_PORT=str(peer.getsockname()[1]))
        if case == "peers":
            return peers(args, out, peer, env)
        killed = False
        audit = None
        with start(cmd + ["--", *argv], env, file) as proc:
            while True:
                done = proc.poll() is not None
                if not done:
                    seen.update(endpoints(proc.pid, ports=True))
                    if case == "denied" and args.net_cmdlets and len(seen) >= 4 and audit is None:
                        # Optional independent check. Some sandboxes deny CIM queries.
                        command = (f"Get-NetUDPEndpoint -OwningProcess {proc.pid} | "
                                   "Format-Table OwningProcess,LocalAddress,LocalPort; "
                                   f"Get-NetTCPConnection -OwningProcess {proc.pid} | "
                                   "Format-Table OwningProcess,LocalAddress,LocalPort,State")
                        with (out / "cmdlets.log").open("wb") as report:
                            audit = subprocess.Popen(["powershell", "-NoProfile", "-Command", command],
                                                     stdout=report, stderr=subprocess.STDOUT,
                                                     creationflags=subprocess.CREATE_NO_WINDOW)
                while True:
                    try:
                        packet, src = peer.recvfrom(10000)
                    except BlockingIOError:
                        break
                    if src[0] != "127.0.0.1":
                        raise RuntimeError("unexpected source")
                    packets.append(packet)
                    if case == "abrupt" and not killed and packet[5] and not packet[9] and not done:
                        proc.terminate()
                        killed = True
                    if case == "wire" and len(packets) == 1:
                        for data in (RESPONSE[:-1], RESPONSE, RESPONSE):
                            peer.sendto(data, src)
                    if case == "wire" and b"\x07fixture" in packet and not goodbye:
                        goodbye = src
                        peer.sendto(GOODBYE, goodbye)
                if done:
                    break
                time.sleep(0.025)
    if audit:
        print("NetTCPIP cmdlets", audit.wait(), out / "cmdlets.log")
    output = log.read_text(encoding="utf8", errors="replace")
    marker = marker if case in CORE else {"frameworks": "NWBrowser=1 NSNetServiceBrowser=1",
              "foundation-policy": "Foundation denied starts=1",
              "policy": "NWBrowser PolicyDenied=1 NSNetServiceBrowser error=",
              "wire": "compressed multicast reply and goodbye verified"}.get(
                  case, "Bonjour without the local network verified" if denied else "multicast DNS verified")
    remaining = list(endpoints(proc.pid, ports=True))
    ok = not remaining and all(ip.is_loopback for _, ip, _ in seen)
    if case == "abrupt":
        ok &= (killed and proc.returncode != 0 and bool(seen) and any(p[2] & 128 for p in packets))
    else:
        ok &= (proc.returncode == 0 and marker in output
               and bool(packets) == (case in ("wire", "frameworks", "discovery")))
    if case in ("policy", "foundation-policy"):
        ok &= ("Foundation denied starts=1 stops=0 results=0 error=0" in output and not seen
               and "[dns] local network request 6 for _ipa-test._tcp.: not allowed" in output)
    if case == "policy":
        ok &= ("[dns] mDNS transport never created" in output and "[mdns]" not in output
               and "multicast=1" not in output and not seen)
    if denied:
        trace = re.findall(r"\[winsock\] (bind|listen) socket=(\d+) (UDP|TCP) local=\[(.+?)\]:(\d+)", output)
        actual = {(proto, ip, int(port)) for action, fd, proto, ip, port in trace
                  if (action, proto) in (("bind", "UDP"), ("listen", "TCP"))}
        print("Winsock", trace)
        ok &= ("[mdns]" not in output and "[dns] mDNS transport never created" in output
               and "declared browse callback -65570" in output and "undeclared browse immediate -65555" in output
               and "multicast=1" not in output and actual == set(describe(seen))
               and len(actual) == (4 if case == "denied" else 0))
    if case in ("discovery", "frameworks"):
        ok &= sum(p[9] == 2 for p in packets) >= 3 and any(p[2] & 128 for p in packets)
        # Any may send a question for the _private subtype. The literal
        # LocalOnly instance must never appear in probes, replies or goodbyes.
        ok &= all(b"Test.box private" not in p for p in packets)
        if case == "discovery":
            ok &= any(b"\x08_private\x04_sub" in p and p[5] for p in packets)
            ok &= all(b"\x08_private\x04_sub" not in p for p in packets if p[2] & 128 or p[9])
            print("probes", sum(p[9] == 2 for p in packets), "private instance packets",
                  sum(b"Test.box private" in p for p in packets))
    print("PASS" if ok else "FAIL", case, proc.pid, proc.returncode, "endpoints", describe(seen), "after", describe(remaining),
          "packets", len(packets), flush=True)
    print(output[-900:] if ok else output[-2400:])
    return ok


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, default=BUILD / "native/Release/ipa-runner.exe")
    parser.add_argument("--shim", type=Path, default=BUILD / "native-guest/IPAShim.dylib")
    parser.add_argument("--dyld-cache", type=Path, default=BUILD / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    parser.add_argument("--case", choices=CASES, action="append")
    parser.add_argument("--build-only", action="store_true")
    parser.add_argument("--net-cmdlets", action="store_true")
    parser.add_argument("--no-build", action="store_true")
    args = parser.parse_args()
    out = BUILD / "mdns-tests"
    out.mkdir(parents=True, exist_ok=True)
    cases = args.case or (*CASES[:2], *CORE)
    if not args.no_build:
        for name, src in [("NativeMDNSPackets", "mdns_packets.cpp"), ("NativeMDNSIPC", "mdns_ipc.cpp")]:
            if any(c in CORE and CORE[c][0] == name for c in cases):
                build_system_sample(name, src, "-std=c++20", "-lc++", output_dir=out)
        for name, (src, kind) in SAMPLES.items():
            if name == "NativeFoundationPeer" and "peers" not in cases:
                continue
            if name == "NativeBonjourBindings" and "denied" not in cases:
                continue
            flags = ["-framework", "Foundation", "-framework", "Network", "-fobjc-arc"] if src.endswith(".m") else []
            if name == "NativeBonjourBindings":
                flags.append("-DTEST_BONJOUR_BINDINGS")
            app = build_system_sample(name, src, *flags, output_dir=out)
            path = app / "Info.plist"
            info = plistlib.loads(path.read_bytes())
            info.update(NSBonjourServices=[kind], NSLocalNetworkUsageDescription="Bonjour test")
            path.write_bytes(plistlib.dumps(info))
    if args.build_only:
        return 0
    results = []
    for case in cases:
        results.append(run(args, case, out))
    return int(not all(results))


if __name__ == "__main__":
    raise SystemExit(main())
