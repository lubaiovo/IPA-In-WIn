"""Time a guest preferences request and record host memory while both jobs are idle."""
import argparse
import ctypes
from ctypes import wintypes
import json
from pathlib import Path
import statistics
import subprocess
import time


class Counters(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD), ("faults", wintypes.DWORD)] + [
        (key, ctypes.c_size_t) for key in ("peak", "working", "a", "b", "c", "d", "page", "maxpage", "private")]


def measure(runner, opts, environment, name, device):
    log = opts.out / (name + ".log")
    cmd = [runner, opts.app, "--dyld-start", "--dyld-cache", opts.cache, "--shim", opts.shim,
           "--exec-timeout-ms", "35000", "--fast-faults", "--mute-audio", "--host-cache", opts.host_cache,
           "--device-state", opts.out / device, "--exec-env", environment if "=" in environment else environment + "=1"]
    with log.open("wb") as errors:
        start = time.perf_counter()
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=errors)
        try:
            if environment == "COST":
                while True:
                    line = proc.stdout.readline()
                    if not line or line.startswith(b"ready "):
                        break
                elapsed = (time.perf_counter() - start) * 1000
                assert line, log
                time.sleep(.4)
                data = Counters()
                data.cb = ctypes.sizeof(data)
                if not ctypes.windll.psapi.GetProcessMemoryInfo(wintypes.HANDLE(proc._handle), ctypes.byref(data), data.cb):
                    raise ctypes.WinError()
                first = float(line.split(b"first=")[1].split(b"ms")[0])
                values = [round(elapsed, 2), first, round(data.working / 1048576, 2), round(data.private / 1048576, 2)]
                print(name, line.decode().strip(), values, flush=True)
            else:
                values = None
            stdout = proc.communicate(timeout=45)[0].decode().replace("\r\n", "\n")
            if stdout:
                (opts.out / (name + ".out")).write_text(stdout)
                print(stdout, flush=True)
            assert not proc.returncode, (name, proc.returncode)
            if environment.startswith("RESTART="):
                assert "signal 0\n" in stdout and "suite sync=1\n" in stdout and "user after restart=1\n" in stdout, stdout
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
    return values


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for key in ("runner", "app", "cache", "shim", "out", "host-cache"):
        p.add_argument("--" + key, type=Path, required=True)
    p.add_argument("--before", type=Path)
    opts = p.parse_args()
    opts.out.mkdir(parents=True, exist_ok=True)
    if opts.before:
        samples = {"before": [], "after": []}
        for i in range(4):
            for label, runner in (("before", opts.before), ("after", opts.runner)):
                samples[label].append(measure(runner, opts, "COST", label+str(i), label))
        for label, rows in samples.items():
            print(label, "median start ms, first use ms, working MiB, private MiB", list(map(statistics.median, zip(*rows))))
        (opts.out/"samples.json").write_text(json.dumps(samples))
    else:
        for name in ("com.apple.cfprefsd.daemon.system", "com.apple.cfprefsd.daemon"):
            measure(opts.runner, opts, "RESTART=" + name, name.rsplit(".")[-1], "shared")
        measure(opts.runner, opts, "READ_BACK", "read", "shared")


if __name__ == "__main__":
    main()
