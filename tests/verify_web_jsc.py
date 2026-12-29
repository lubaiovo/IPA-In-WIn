"""Exercise JSC in the original WebContent process with the local NativeWebSession fixture."""
import argparse
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
import plistlib
import shutil
import subprocess
import threading

ROOT = Path(__file__).resolve().parents[1]


def verify(args):
    args.out.mkdir(parents=True, exist_ok=True)
    # Only the copy gets this run's ephemeral TestPort (see verify_web_interaction.py).
    app = args.out / "NativeWebSession.app"
    if args.app.resolve() == app.resolve() or args.app.resolve() in app.resolve().parents:
        raise ValueError("use a separate output directory")
    app.mkdir(exist_ok=True)
    shutil.copy2(args.app / app.stem, app / app.stem)
    info = app / "Info.plist"
    data = plistlib.loads((args.app / info.name).read_bytes())
    script = (ROOT / "samples/native/jsc_bench.js").read_text(encoding="utf8")
    page = (f'<!doctype html><script>const only = "{args.case}";\n' + script + '</script>').encode()

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path != "/":
                return self.send_error(404)
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(page)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(page)

    with HTTPServer(("127.0.0.1", 0), Handler) as server:
        data["TestPort"] = server.server_port
        info.write_bytes(plistlib.dumps(data))
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            command = [args.runner, args.scene, "--client-app", app, "--dyld-cache", args.cache, "--dyld-start",
                       "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", args.shim,
                       "--device-state", args.out / "device", "--host-cache", args.out / "host-cache",
                       "--hidden-window", "--mute-audio", "--network", "--exec-timeout-ms", "120000",
                       *args.extra, "--", data["CFBundleIdentifier"]]
            result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=150,
                                    creationflags=subprocess.CREATE_NO_WINDOW)
        finally:
            server.shutdown()
            thread.join()
    log = args.out / (args.case + ".log")
    log.write_bytes(result.stdout)
    messages = [s for s in result.stdout.decode("utf8", "replace").splitlines() if s.startswith("page state: ")]
    print(*messages, sep="\n")
    if result.returncode or not any(s.startswith("page state: passed ") for s in messages):
        raise RuntimeError(f"JSC benchmark failed ({result.returncode}), see {log}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("runner", "scene", "app", "cache", "shim", "out"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--case", choices="all property array regexp json closure wasm".split(), default="all")
    parser.add_argument("--extra", nargs=argparse.REMAINDER, default=[])
    verify(parser.parse_args())
