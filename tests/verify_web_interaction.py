"""Check real hidden Win32 touch -> WebKit -> script message -> new window pixels."""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import plistlib
import struct
import subprocess
import sys
import threading

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample

PAGE = b"""<!doctype html><meta name="viewport" content="width=device-width,initial-scale=1">
<style>body{margin:0}button{width:100vw;height:100vh;color:white;background:#0040c0}</style>
<button>Open</button>
<script>
const button=document.querySelector('button');
const message=s=>window.webkit.messageHandlers.interaction.postMessage(s);
const status=()=>localStorage.getItem("checkpoint")==="saved" && document.cookie.includes("fixture=ok");
const show=s=>{button.style.background="#008040";button.textContent=s;message(s)};
try {
  if(status()) show('restored');
  else {
    message('fresh');
    button.onclick=()=>{
      localStorage.setItem("checkpoint","saved");
      document.cookie="fixture=ok; Path=/; Max-Age=3600; SameSite=Lax";
      if(status()) show('saved'); else message('save failed');
    };
  }
} catch(e) {message(e.name)}
</script>"""


def verify(runner, shim, out, *, session=False):
    extra = ["-DWEB_SESSION_PROBE"] if session else []
    app = build_system_sample("NativeWebSession" if session else "NativeWebTap", "web_view.m", *extra,
                              *"-framework UIKit -framework QuartzCore -framework Metal -framework CoreGraphics "
                               "-framework Foundation -framework WebKit -framework IOSurface -fobjc-arc".split())
    info = plistlib.loads((app / "Info.plist").read_bytes())
    calls = []

    class Page(BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path != "/":
                self.send_error(404)
                return
            calls.append("fixture=ok" in self.headers.get("Cookie", ""))
            (out / "requests.json").write_text(json.dumps(calls), encoding="utf8")
            self.send_response(200)
            self.send_header("Content-Type", "text/html")
            self.send_header("Content-Length", str(len(PAGE)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(PAGE)

        def log_message(self, *_):
            pass

    def check(tag, device, message, click):
        folder = out / tag
        args = [sys.executable, ROOT / "scripts/dev/tap_drive.py", app, info["CFBundleIdentifier"],
                out / device, folder, "45"]
        if click:
            args.append("95,410,0,64,192;267,548,0,64,192")
        if not session:
            args.append("--offline")
        args += ["--runner", runner, "--shim", shim, "--interval-ms", "0", "--frames", "12"]
        run = subprocess.run(args, capture_output=True, timeout=90, cwd=ROOT, creationflags=subprocess.CREATE_NO_WINDOW)
        (out / f"{tag}.log").write_bytes(run.stdout + run.stderr)
        if run.returncode:
            raise RuntimeError(f"{tag}: driver failed, see {folder}")
        client = json.loads((folder / "run.json").read_text(encoding="utf8"))["client"]
        events = json.loads((folder / "events.json").read_text(encoding="utf8"))["events"]
        if (client["exit_code"] or client["fault"] or message not in client["stdout"]
                or len(events) != int(click) or (session and click and "page state: fresh" not in client["stdout"])):
            raise RuntimeError(f"{tag}: web feedback missing, see {folder}")
        def pixels(name, expected):
            bitmap = (folder / name).read_bytes()
            if struct.unpack_from("<ii", bitmap, 18) != (1170, -2532):
                raise RuntimeError(f"{tag}: unexpected resolution")
            for x, y in [(95,410), (267,548)]:
                at = 54 + (y*3*1170+x*3)*4
                if bitmap[at:at+4] != bytes(expected):
                    raise RuntimeError(f"{tag}: wrong pixel in {name} at {x},{y}")
        if click:
            pixels(events[0]["before"], [192,64,0,255])
        n = client["presented_frames"]
        pixels(f"frame-{n}.bmp" if n > 1 else "frame.bmp", [64,128,0,255])
        print("PASS", tag, message, n, "presents", flush=True)

    if not session:
        check("local", "device", "web button activated", True)
        return
    with ThreadingHTTPServer(("127.0.0.1", 0), Page) as server:
        info["TestPort"] = server.server_port
        (app / "Info.plist").write_bytes(plistlib.dumps(info))
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            check("write", "device", "page state: saved", True)
            check("reopen", "device", "page state: restored", False)
            check("isolated", "other-device", "page state: saved", True)
            if calls != [False, True, False]:
                raise RuntimeError(f"unexpected cookie presence on GET: {calls}")
        finally:
            server.shutdown()
            thread.join()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--shim", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--session", action="store_true", help="test a loopback HTTP origin across restarts")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=False)
    verify(args.runner.resolve(), args.shim.resolve(), args.out.resolve(), session=args.session)
