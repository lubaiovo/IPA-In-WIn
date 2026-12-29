"""Build an isolated SceneHost for the camera interruption test under the native build lock."""
from pathlib import Path
import argparse
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_scene_host import build


def build_probe(interruption: bool = False) -> Path:
    folder = ROOT / ".build" / "camera-discovery"
    return build(folder / "SceneHost.app", scene_source=ROOT / "tests/camera_scene.m" if interruption else None)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--interruption", action="store_true", help="add the test-only scene visibility controls")
    args = parser.parse_args()
    print(build_probe(args.interruption))
