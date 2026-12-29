"""Background URL sessions: files arrive over redirections, passwords and broken connections, and the next start goes on."""
import hashlib
import json
import random
import re
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

NAME = "dev.ipaworkbench.native.nativebackgroundsession"
DATA = random.Random(1).randbytes(3000000)
SHA = hashlib.sha256(DATA).hexdigest()[:12]
FILE = f"file {len(DATA)} {SHA}"


class Server(BaseHTTPRequestHandler):
    """One file under several names. /drops breaks the first connection in the middle, /slow takes three seconds."""
    protocol_version = "HTTP/1.1"
    seen = []

    def log_message(self, *args):
        pass

    def end(self, status, body=b"", **headers):
        self.send_response(status)
        for name, value in ({"Content-Length": len(body)} | headers).items():
            self.send_header(name.replace("_", "-"), str(value))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        left, got = int(self.headers["Content-Length"]), 0
        while got < left:
            got += len(self.rfile.read(min(65536, left - got)))
        self.end(200, f"{got} bytes".encode())

    def do_GET(self):
        start = int((re.match(r"bytes=(\d+)-", self.headers.get("Range", "")) or [0, 0])[1])
        path = self.path.split("?")[0]
        first = self.path not in [name for name, _ in self.seen]
        self.seen.append((self.path, start))
        if path == "/moved":
            return self.end(302, Location="/file?moved")
        if path == "/missing":
            return self.end(404, b"nothing here")
        if path == "/private" and self.headers.get("Authorization") != "Basic c2FtcGxlOnNhbXBsZQ==":
            return self.end(401, WWW_Authenticate='Basic realm="sample"')
        self.send_response(206 if start else 200)
        if start:
            self.send_header("Content-Range", f"bytes {start}-{len(DATA) - 1}/{len(DATA)}")
        self.send_header("Content-Length", str(len(DATA) - start))
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("ETag", '"sample"')
        self.end_headers()
        end = len(DATA) // 2 if path == "/drops" and first else len(DATA)
        try:
            for at in range(start, end, 50000):
                self.wfile.write(DATA[at:min(at + 50000, end)])
                if path == "/slow":
                    time.sleep(.05)
        except OSError:  # the App stopped it
            self.close_connection = True
        if end != len(DATA):
            self.close_connection = True


def verify(runner, scene, app, cache, shim, log, more=()):
    Server.seen = []
    server = ThreadingHTTPServer(("127.0.0.1", 0), Server)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    texts = []
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp, Path(log).open("wb") as every:
        settings = Path(tmp) / "display.json"
        settings.write_text(json.dumps({"profile": "iphone13", "languages": ["en"], "region": "US"}), encoding="utf8")
        for phase in (1, 2):
            run = subprocess.run([str(v) for v in (
                runner, scene, "--client-app", app, "--dyld-cache", cache, "--dyld-start", "--launchd-service",
                "com.apple.frontboard.systemappservices", "--shim", shim, "--hidden-window", "--mute-audio", "--network",
                "--device-state", Path(tmp) / "device", "--display-settings", settings, "--exec-timeout-ms", 120000, *more,
                "--diag-env", f"SERVER=http://127.0.0.1:{server.server_port}", "--diag-env", f"PHASE={phase}", "--", NAME)],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, creationflags=0x08004000)
            every.write(run.stdout)
            texts.append(run.stdout.decode("utf8", "replace").replace("\r\n", "\n"))
            assert run.returncode == 0, (phase, run.returncode, texts[-1][-2000:])
    server.shutdown()
    said = [dict(re.findall(r"^(/\S+): (.*)$", text, re.M)) for text in texts]
    result = {"first": said[0], "second": said[1], "requests": Server.seen}
    done = f"{FILE}, metrics 1"
    assert said[0] == {
        "/file": f"status 200, no error; data, {done}",
        "/moved": f"status 200, no error; data, {done}",
        "/missing": f"status 404, no error; data, file 12 {hashlib.sha256(b'nothing here').hexdigest()[:12]}, metrics 1",
        "/private": f"status 200, no error; password, data, {done}",
        "/drops": f"status 206, no error; data, {done}",
        "/upload": said[0].get("/upload"),  # the progress of a body that is sent at once is not always told
        "/file?data": "status 200, no error; response, data, metrics 1",
        "/slow?stop": "status 200, NSURLErrorDomain -999; data, metrics 1",
        "/slow?continued": f"status 206, no error; resumed, data, {done}",
        "/slow?cancel": said[0].get("/slow?cancel"),
    } and said[0]["/slow?cancel"].startswith("status 0, NSURLErrorDomain -999"), result
    assert said[0]["/upload"].replace("sent 2500000, ", "") == "status 200, no error; response, data, metrics 1", result
    first = texts[0]
    assert "the server said: 2500000 bytes\n" in first and f"the data: {len(DATA)} {SHA}\n" in first and "resume data: 1\n" in first, first[-2000:]
    assert "the same identifier again: the same session 1\n" in first and "left with 1 of the file\n" in first, first[-2000:]
    assert re.findall(r"^came back: (.*)$", texts[1], re.M) == ["/file?later, state 1", "/slow?big, state 0"], texts[1][-2000:]
    assert said[1] == {"/slow?big": f"status 206, no error; data, {done}", "/file?later": f"status 200, no error; data, {done}"}, result
    assert "invalid: 1\nbackground session finished\n" in texts[1], texts[1][-2000:]
    # What was there already is not loaded again.
    assert [start > 0 for name, start in Server.seen if name in ("/drops", "/slow?stop", "/slow?big")] == [False, True] * 3, result
    return result


def build(output_dir=None, source="background_session.m"):
    root = Path(__file__).resolve().parents[1]
    sys.path[:0] = [str(root / "scripts")]
    from build_native_dyld_sample import build_system_sample
    app = build_system_sample("NativeBackgroundSession", source, "-framework", "UIKit", "-framework", "Foundation", "-framework", "CoreGraphics",
                              "-lobjc", "-fobjc-arc", **({"output_dir": output_dir} if output_dir else {}))
    import plistlib
    info = app / "Info.plist"
    info.write_bytes(plistlib.dumps(plistlib.loads(info.read_bytes()) | {"NSAppTransportSecurity": {"NSAllowsArbitraryLoads": True}}))
    return app


if __name__ == "__main__":
    import argparse
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--shim", type=Path, required=True)
    parser.add_argument("--scene", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, help="a new folder")
    args = parser.parse_args()
    args.out.mkdir(parents=True)
    print(json.dumps(verify(args.runner, args.scene, build(args.out), root / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                            args.shim, args.out / "run.log"), indent=1))
