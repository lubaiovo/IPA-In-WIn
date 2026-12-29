"""Run the existing CPU WIC probe against internally generated BMP fixtures only."""
import argparse
import os
from pathlib import Path
import subprocess

from verify_owned_counter_journey import ROOT, REPORTS, digest, no_reparse, require, write_json

CASES = (
    ("rgba-column", 1, 31),
    ("bgra-tight-single-row", 256, 1),
    ("rgba-portrait-srgb", 390, 844),
    ("bgra-landscape-srgb", 844, 390),
    ("rgb10-odd-tail", 127, 65),
    ("rgb10-wide-odd", 641, 360),
    ("half-odd", 257, 129),
)
PIXELS = sum(w * h for _, w, h in CASES)
MATRIX_LOG = (f"owned-wic-bmp-matrix: cases={len(CASES)} files={2 * len(CASES)} "
              f"wic_reads={2 * len(CASES)} pixels_per_path={PIXELS} "
              f"checked_bgr_bytes={12 * PIXELS} external_input=0")


def test_program(path, filename):
    path = path.absolute()
    require(path.name == filename and path.is_relative_to(REPORTS), "select a known isolated offline probe")
    for parent in path.parents:
        if parent == REPORTS:
            break
        no_reparse(parent)
    no_reparse(path)
    require(path.is_file(), "CPU probe missing")
    return path


def run(command, directory, filename):
    env = dict(os.environ, TMP=str(directory / "tmp"), TEMP=str(directory / "tmp"))
    log = directory / filename
    with log.open("xb") as stream:
        proc = subprocess.run([str(x) for x in command], cwd=directory, env=env, stdout=stream,
                              stderr=subprocess.STDOUT, timeout=75,
                              creationflags=subprocess.CREATE_NO_WINDOW | subprocess.IDLE_PRIORITY_CLASS)
    require(proc.returncode == 0, f"{filename}: owned CPU probe failed with {proc.returncode}")
    return log.read_text(encoding="ascii").splitlines()


def inspect_matrix(prog, output, subdir, target):
    created = output / subdir
    created.mkdir()
    log = run([prog, target, created, "--dimension-matrix"], output, subdir + ".log")
    require(log[-1] == MATRIX_LOG and len(log) == 2 * len(CASES) + 1, "incomplete WIC matrix")
    expected = {f"{name}-{mode}.bmp" for name, _, _ in CASES for mode in ("early", "direct")}
    require({p.name for p in created.iterdir()} == expected, "unexpected output paths")
    inventory = {}
    for index, (name, width, height) in enumerate(CASES):
        a, b = (created / f"{name}-{stem}.bmp" for stem in ("early", "direct"))
        ah, bh = digest(a), digest(b)
        wanted = f"fixture={name} frames=1 width={width} height={height} bgr_bytes={width * height * 3}"
        require(ah == bh and a.stat().st_size == b.stat().st_size == 54 + 4 * width * height
                and all(wanted in line for line in log[index * 2:index * 2 + 2]),
                "BMP identity, dimensions or WIC result differ")
        inventory[name] = ah
    return inventory


def s343_control(prog, output, subdir, target, mode):
    created = output / subdir
    created.mkdir()
    log = run([prog, target, created], output, subdir + ".log")
    require(log[-2:] == [
        f"owned-rgb10-wic: RGB10={mode} pitched=532 packed=60 exact_files=2 bmp_bytes=114 preserved_collision=1",
        "owned-rgb10-wic: reread=2 wic_decoded=2 bgr_bytes_each=45 tight_stride=15 padded_stride=16 external_input=0",
    ], "unchanged s343 control did not match")
    expected = "5f43164aa6db14e1bde3d30426210edc063b258ee1065e4c5e3c03b848835ff1"
    require(all(digest(created / p) == expected for p in ("early.bmp", "direct.bmp")),
            "s343 generated output changed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sse2", type=Path, required=True)
    parser.add_argument("--scalar", type=Path, required=True)
    parser.add_argument("--archived", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    require(os.name == "nt", "Windows WIC fixture")
    for parent in (ROOT, ROOT / ".build", REPORTS):
        no_reparse(parent)
    output = args.out.absolute()
    require(output.parent == REPORTS and output.name.startswith("owned-bmp-matrix-"),
            "choose a newly named .build/reports/owned-bmp-matrix-*")
    sse2, scalar = (test_program(p, "capture-rgb10-wic-cpu-probe.exe") for p in (args.sse2, args.scalar))
    archive = test_program(args.archived, "frame-bmp-wic-interop-probe.exe")
    require(sse2 != scalar and digest(sse2) != digest(scalar), "expected distinct backend builds")
    output.mkdir(exist_ok=False)
    (output / "tmp").mkdir()
    a = inspect_matrix(sse2, output, "owned-bmp-matrix-sse2", "--expect-sse2")
    b = inspect_matrix(scalar, output, "owned-bmp-matrix-scalar", "--expect-scalar")
    require(a == b, "SSE2 and scalar output differs")
    s343_control(sse2, output, "s343-owned-sse2", "--expect-sse2", "sse2")
    s343_control(scalar, output, "s343-owned-scalar-lut", "--expect-scalar", "scalar-lut")
    log = run([archive], output, "archived-wic.log")
    require(len(log) == 5 and log[-1] ==
            "owned-wic-bmp: archived=2 orientation_controls=1 padded_copies=4 pixel_copies=7 external_input=0",
            "archived WIC controls changed")
    write_json(output / "result.json", dict(scope="owned_generated_cpu_bmp_windows_wic", passed=True,
                generated_files=4*len(CASES), decoded_generated_images=4*len(CASES),
                compare_bgr_bytes_total=24*PIXELS, samples=[[name, w, h] for name, w, h in CASES],
                matching_variant_sha256=a, s343_controls=2, archived_controls=3,
                probe_sha256={"sse2":digest(sse2), "scalar":digest(scalar), "archived":digest(archive)}))
    print(f"PASS {len(CASES)} layouts, {4 * len(CASES)} generated BMPs, byte-identical paths and WIC reads, s343 and archived controls")


if __name__ == "__main__":
    main()
