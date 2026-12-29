"""Test the 21D61 partial upgrade on loopback, without a full IPSW or external network."""
import argparse
import http.client
import http.server
import io
import re
import sys
import tempfile
import threading
import zipfile
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import firmware_sysctls as table
import setup_ios as setup
from long_task import Cancelled, Failure, Task


class Tail(io.BytesIO):
    # The first 6 GiB are virtual. zipfile still writes real ZIP64 offsets.
    base = 6 << 30

    def tell(self):
        return self.base + super().tell()

    def seek(self, offset, whence=0):
        return self.base + super().seek(offset - self.base if not whence else offset, whence)


def fixture(kernel):
    tail = Tail()
    with zipfile.ZipFile(tail, "w") as archive:
        archive.writestr("unrelated", bytes(100_000))
        start = tail.tell()
        archive.writestr(table.KERNEL, kernel, zipfile.ZIP_DEFLATED)
        end = tail.tell()
        archive.writestr("other", bytes(100_000))
        directory = tail.tell()
    return tail.getvalue(), start, end, directory


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        server = self.server
        assert self.path == setup.urllib.parse.urlsplit(setup.URL).path
        assert self.headers["Accept-Encoding"] == "identity"
        match = re.fullmatch(r"bytes=(\d+)-(\d+)", self.headers["Range"])
        first, last = map(int, match.groups())
        server.seen.append((first, last + 1))
        mode = server.mode
        body = server.data[first - Tail.base:last + 1 - Tail.base]
        self.send_response({"whole": 200, "redirect": 302}.get(mode, 206))
        if mode == "redirect":
            self.send_header("Location", "/other")
        length = len(body)
        self.send_header("Content-Length", str(length + (mode == "length")))
        self.send_header("Content-Range", f"bytes {first + (mode == 'range')}-{last}/{setup.SIZE}")
        self.end_headers()
        if mode not in ("whole", "redirect", "range", "length"):
            self.wfile.write(body[:-1] if mode == "short" else body)


def exercise(space, server, kernel):
    def loopback(host, timeout):
        assert host == "updates.cdn-apple.com"
        return http.client.HTTPConnection("127.0.0.1", server.server_port, timeout=timeout)

    def attempt(mode, expected, *, local=False):
        server.mode, server.seen = mode, []
        task = Task(2, as_json=True)
        task.emit = lambda *_args, **_kw: None
        if mode == "cancel":
            task.advance = lambda _: task.cancel()
        try:
            setup.setup(space, None, None, None, False, task, repair=not local, local_only=local)
        except Failure as error:
            assert error.code == expected, (mode, error.code, error.detail)
            print(mode, error.code, error.text)
        except Cancelled:
            assert expected == "cancelled"
        else:
            assert expected == "done", mode

    target = space.runner / table.FILENAME
    backup = space.system / "runner" / table.FILENAME
    with (patch.object(http.client, "HTTPSConnection", loopback),
          patch.object(setup, "download", side_effect=AssertionError("full download")),
          patch.object(setup.prepare_system_files, "prepare", side_effect=AssertionError("full rebuild"))):
        attempt("absent", "EXISTING_INCOMPLETE")
        assert not server.seen
        space.system.mkdir(parents=True)
        space.runner.mkdir(parents=True)
        for name in ("dyld", "rootfs.tar", "dyld_shared_cache_arm64e", "cryptex-modes.tsv", "cryptex-symlinks.tsv"):
            (space.system / name).write_bytes(b"keep")
        for name in setup.BESIDE[:-1]:
            (space.runner / name).write_bytes(b"keep")
        attempt("offline", "EXISTING_INCOMPLETE", local=True)
        assert not server.seen
        server.data, start, end, directory = fixture(kernel)
        with patch.object(setup, "SIZE", Tail.base + len(server.data)):
            for mode, code in (("whole", "KERNEL_RANGE"), ("redirect", "KERNEL_RANGE"), ("range", "KERNEL_RANGE"),
                               ("length", "KERNEL_RANGE"), ("short", "NETWORK"), ("cancel", "cancelled")):
                attempt(mode, code)
                assert len(server.seen) == 1 and not target.exists() and not backup.exists()
            attempt("repair", "done")
            assert all((start <= a < b <= end or directory <= a < b <= setup.SIZE) for a, b in server.seen)
            transferred = sum(b - a for a, b in server.seen)
            print("ZIP64", setup.SIZE, "ranges", server.seen, "bytes", transferred)
            assert transferred < 19 << 20 and setup.valid_catalogue(backup) and setup.valid_catalogue(target)
        payload = target.read_bytes()
        target.write_bytes(payload[:-1])
        attempt("from backup", "done", local=True)
        assert not server.seen and target.read_bytes() == payload
        setup.prepare_system_files.record(space.system)
        backup.unlink()
        attempt("from target", "done", local=True)
        assert not server.seen and backup.read_bytes() == payload
        attempt("cached", "done")
        assert not server.seen
        bad = bytes([payload[0] ^ 1]) + payload[1:]
        target.write_bytes(bad)
        backup.write_bytes(bad)
        # Valid ZIP CRC, different kernel digest. No decode or partial publish.
        server.data, *_ = fixture(kernel[:-1] + bytes([kernel[-1] ^ 1]))
        with (patch.object(setup, "SIZE", Tail.base + len(server.data)),
              patch.object(table, "im4p_payload", side_effect=AssertionError("unverified kernel"))):
            attempt("digest", "KERNEL_CORRUPT")
        assert backup.read_bytes() == target.read_bytes() == bad
        assert (space.system / "rootfs.tar").read_bytes() == b"keep"
        assert not space.pending.exists() and not space.firmware.parent.exists()
        assert not list(space.root.rglob("*.partial"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel", type=Path)
    args = parser.parse_args()
    with (tempfile.TemporaryDirectory(dir=ROOT / ".build") as temp,
          http.server.HTTPServer(("127.0.0.1", 0), Handler) as server):
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            exercise(setup.Workspace(Path(temp)), server, args.kernel.read_bytes())
        finally:
            server.shutdown()
            thread.join()
    print("PASS: old system, ZIP64 ranges, cancellation, digest, offline recovery, bounded failures")


if __name__ == "__main__":
    main()
