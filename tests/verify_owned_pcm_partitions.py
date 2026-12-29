"""Compare real CPU PCM probe modes with owned inputs and pinned offline controls."""
import argparse
import os
from pathlib import Path
import re
import subprocess

from verify_owned_counter_journey import ROOT, REPORTS, digest, no_reparse, require, write_json
from verify_owned_bmp_matrix import test_program

BASELINE = REPORTS / "s309-pcm-cursor-source" / "build" / "audio-pcm-probe-s309.exe"
BASE_SHA = "f4a8c5dd0c22fa8b3da0df53ee32fc0ea6ba310f3ed5af04630546f243c039d0"
BASE_PIPELINE = REPORTS / "s390-owned-audio-pipeline" / "build-owned-audio-pipeline" / "owned-audio-pipeline-cpu-probe-s390.exe"
PIPE_SHA = "3a5e40fa53d7799597a56ffb751daba9146fd75ce3d074494791fe385f932671"
CONTROLS = (
    ("conversion", (), "Offline PCM16: golden boundaries, muted stereo and 608 layouts verified"),
    ("packets", ("--verify-audio-queue",),
     "Offline audio packets: 5 scenarios including preroll failure, drops, retry and ordering verified"),
    ("resume", ("--verify-audio-resume",),
     "Offline audio resumes: 3 scenarios with successful restart and unchanged packet order verified"),
    ("ring", ("--verify-audio-ring",),
     "Offline audio ring: 7 cycles, 50190 PCM source samples, reuse and reset verified"),
    ("recollect", ("--verify-audio-recollect",),
     "Offline audio recollect: 6 scenarios; one bounded sweep and unchanged retry order verified"),
)
MATRIX = re.compile(
    r"owned-pcm-partitions: backend=(SSE2|scalar) cases=(\d+) frames=(\d+) words=(\d+) audio_packets=(\d+) "
    r"packets_including_preroll=(\d+) chunks=(\d+) empty_chunks=(\d+) checksum=([0-9a-f]{16}) device=0"
)
CAPACITIES = (4, 7, 16, 63, 128, 480, 1024)
CASE_COUNT = len(CAPACITIES) * 4 * 4 * 2 * 2
PCM_FRAMES = sum(CAPACITIES) * 5 * 4 * 4 * 2 * 2
PCM_WORDS = sum(CAPACITIES) * 5 * 4 * 4 * 2 * (1 + 2)


def run(path, args, mode, output, step):
    env = {key: value for key, value in os.environ.items() if not key.upper().startswith("IPA_")}
    env.update(TEMP=str(output / "tmp"), TMP=str(output / "tmp"))
    if mode == "scalar":
        env["IPA_AUDIO_PCM_FORCE_SCALAR"] = "1"
    log = output / (step + ".log")
    proc = subprocess.run([str(path), *args], cwd=output, env=env, capture_output=True, timeout=45,
                          creationflags=subprocess.CREATE_NO_WINDOW | subprocess.IDLE_PRIORITY_CLASS)
    log.write_bytes(proc.stdout)
    if proc.stderr:
        (output / (step + ".stderr")).write_bytes(proc.stderr)
    require(proc.returncode == 0 and not proc.stderr, f"{step}: test failed ({proc.returncode})")
    return proc.stdout.decode("ascii").splitlines()


def compare_probe(pcm, pipeline, output):
    baseline = test_program(BASELINE, "audio-pcm-probe-s309.exe")
    old_pipeline = test_program(BASE_PIPELINE, "owned-audio-pipeline-cpu-probe-s390.exe")
    require(digest(baseline) == BASE_SHA and digest(old_pipeline) == PIPE_SHA, "archived probe identity changed")
    observations = {}
    for mode in ("SSE2", "scalar"):
        for name, args, expected in CONTROLS:
            old = run(baseline, args, mode, output, f"{mode}-{name}-baseline")
            new = run(pcm, args, mode, output, f"{mode}-{name}-current")
            require(expected in old and old == new, f"{mode}/{name}: established control output changed")
        old = run(old_pipeline, (), mode, output, f"{mode}-pipeline-baseline")
        new = run(pipeline, (), mode, output, f"{mode}-pipeline-current")
        require(old == new and len(old) == 2 and "retry_pcm_words=960" in old[1],
                f"{mode}: existing physical ring control changed")
        lines = run(pcm, ("--verify-pcm-partitions",), mode, output, f"{mode}-matrix")
        match = MATRIX.fullmatch(lines[0]) if len(lines) == 1 else None
        require(match and match[1] == mode, "matrix did not complete on the requested PCM path")
        cases, frames, words, audio, queued, calls, empty = map(int, match.group(2, 3, 4, 5, 6, 7, 8))
        require((cases, frames, words, audio, queued) == (CASE_COUNT, PCM_FRAMES, PCM_WORDS,
            5 * CASE_COUNT, 7 * CASE_COUNT) and calls == empty > cases, "matrix counts do not match ownership plans")
        observations[mode] = dict(cases=cases, frames=frames, words=words, accepted_audio_packets=audio,
                                  packets_with_preroll=queued, chunks=calls, empty_chunks=empty,
                                  checksum=match[9])
    require(observations["SSE2"] == observations["scalar"], "owned PCM results differ by conversion backend")
    return observations


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pcm", type=Path, required=True)
    parser.add_argument("--pipeline", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    require(os.name == "nt", "Windows CPU PCM fixture")
    for p in (ROOT, ROOT / ".build", REPORTS):
        no_reparse(p)
    pcm = test_program(args.pcm, "audio-pcm-probe.exe")
    pipeline = test_program(args.pipeline, "owned-audio-pipeline-cpu-probe.exe")
    output = args.out.absolute()
    require(output.parent == REPORTS and output.name.startswith("owned-pcm-partitions-"),
            "choose a new .build/reports/owned-pcm-partitions-* directory")
    output.mkdir(exist_ok=False)
    (output / "tmp").mkdir()
    observations = compare_probe(pcm, pipeline, output)
    write_json(output / "result.json", dict(scope="owned_offline_pcm_channel_partition_matrix", passed=True,
                modes=observations, matched_baseline_pairs=2*(len(CONTROLS)+1), no_device=True,
                artifact_sha256={"pcm":digest(pcm), "pipeline":digest(pipeline),
                                 "baseline_pcm":BASE_SHA, "baseline_pipeline":PIPE_SHA}))
    print(f"PASS {CASE_COUNT} layouts per backend, {2 * PCM_WORDS} exact PCM words, 12 baseline pairs unchanged")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
