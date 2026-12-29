"""Sample Windows private commit and handles at guest batch boundaries.

Build NativeSoak (resource_soak.c) and NativeSoakUI (resource_soak_ui.m with
the UIKit flags from verify_native_dyld) with build_system_sample first.
"""
import argparse
import ctypes as c
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


class Counters(c.Structure):
    _fields_ = [("cb", c.c_uint32), ("faults", c.c_uint32),
                ("sizes", c.c_size_t * 8), ("private", c.c_size_t)]


def observe(args, state):
    ui = args.mode == "ui"
    app = "NativeSoakUI.app" if ui else "NativeSoak.app"
    cmd = [args.runner, ROOT / ".build/native-tests/signed" / app, "--mute-audio",
           "--host-cache", args.host_cache, "--dyld-cache", args.cache,
           "--dyld-start", "--device-state", state, "--exec-timeout-ms", "120000"]
    if args.report:
        cmd.extend(["--report", args.report])
    if ui:
        cmd.extend(["--shim", args.shim])
    else:
        cmd.extend(["--", args.mode, str(args.rounds)])
    kernel = c.WinDLL("kernel32", use_last_error=True)
    kernel.OpenProcess.restype = c.c_void_p
    with subprocess.Popen(cmd, stdout=subprocess.PIPE, env=dict(os.environ, IPA_METAL_MEMORY="1")) as proc:
        handle = c.c_void_p(kernel.OpenProcess(0x410, 0, proc.pid))
        if not handle:
            raise c.WinError(c.get_last_error())
        try:
            count = c.c_uint32()
            mem = Counters()
            mem.cb = c.sizeof(mem)
            done = 0
            for line in proc.stdout:
                if not line.startswith(b"soak "):
                    continue
                if not kernel.K32GetProcessMemoryInfo(handle, c.byref(mem), mem.cb):
                    raise c.WinError(c.get_last_error())
                if not kernel.GetProcessHandleCount(handle, c.byref(count)):
                    raise c.WinError(c.get_last_error())
                done = int(line.split()[2])
                print(line.decode().strip(), f"commit={mem.private} handles={count.value}", flush=True)
            return proc.wait() or int(done != (20000 if ui else args.rounds))
        finally:
            kernel.CloseHandle(handle)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("thread", "ipc", "tcp", "map", "jit", "log", "ui"))
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--cache", type=Path, required=True)
    parser.add_argument("--shim", type=Path)
    parser.add_argument("--host-cache", type=Path, default=ROOT / ".build/soak-cache")
    parser.add_argument("--rounds", type=int, default=20000)
    parser.add_argument("--report", type=Path)
    options = parser.parse_args()
    if options.mode == "ui" and (not options.shim or options.rounds != 20000):
        parser.error("ui needs --shim and uses exactly 20000 rounds")
    with tempfile.TemporaryDirectory(dir=ROOT / ".build") as directory:
        raise SystemExit(observe(options, directory))
