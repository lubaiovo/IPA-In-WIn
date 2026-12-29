"""Check that a full display sleeps until a drawable returns, even when the main thread is busy."""
import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def build(output_dir, source="replay_drawable.m"):
    sys.path.insert(0, str(ROOT / "scripts"))
    from build_native_dyld_sample import build_system_sample
    return build_system_sample("NativeReplayDrawable", source, "-fobjc-arc", "-Wl,-dead_strip",
                               *"-framework Foundation -framework CoreFoundation -framework QuartzCore -framework Metal "
                               "-framework CoreGraphics -lobjc".split(), output_dir=output_dir)


def verify(runner, app, cache, host_cache):
    result = subprocess.run([str(v) for v in (runner, app, "--dyld-start", "--dyld-cache", cache,
                            "--host-cache", host_cache, "--mute-audio", "--fast-faults", "--exec-timeout-ms", 30000)],
                            capture_output=True, creationflags=0x08000000, timeout=45)
    text = (result.stdout + result.stderr).decode("utf8", errors="replace")
    print("\n".join(line for line in text.splitlines() if "replay " in line))
    assert result.returncode == 0 and "replay checks=3" in text, text[-1200:]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("runner", "app", "cache", "host-cache"):
        parser.add_argument("--" + name, type=Path, required=True)
    verify(**vars(parser.parse_args()))
