#!/usr/bin/env python3
"""Explicit native x64 default/forced audio telemetry CPU probes only."""
from verify_owned_overlay_cpu import FixtureSuite, main

# Deterministic expected output from owned s369/s370 fixtures. No timing
# candidates, WinMM-linked programs or guest applications.
AUDIO = FixtureSuite("audio-telemetry", "Owned Windows x64 CPU audio telemetry; not playback or a device", (
    ('levels', 'audio-cycle-levels-cpu-probe', (
        'audio-levels-cpu: finite_cases=1024 peak_cap=1 odd_payload_rejected=1',
        'audio-levels-cpu: legacy_raw=8 finite_raw=6 pcm_nonzero=5 legacy_rises=3 finite_rises=1 wrap=1 splits=9 pcm_bytes=32 device=0',
        'audio-levels-cpu: per_frame_and_empty=1 invalid_right_does_not_bridge_left=1 fake_start_failed=2 fake_reset=1',
    )),
    ('levels-scalar', 'audio-cycle-levels-scalar-cpu-probe', (
        'audio-levels-cpu: finite_cases=1024 peak_cap=1 odd_payload_rejected=1',
        'audio-levels-cpu: legacy_raw=8 finite_raw=6 pcm_nonzero=5 legacy_rises=3 finite_rises=1 wrap=1 splits=9 pcm_bytes=32 device=0',
        'audio-levels-cpu: per_frame_and_empty=1 invalid_right_does_not_bridge_left=1 fake_start_failed=2 fake_reset=1',
    )),
    ('dispatch', 'audio-levels-dispatch-cpu-probe', (
        'audio-levels-dispatch-cpu: mode=default-sse2 exact=4096 splits=4096 eligible_calls=3976 vector_blocks=137783 scalar_frames=17978 boundary_cases=13 resume_tail=1 odd_rejected=1 device=0',
    )),
    ('dispatch-scalar', 'audio-levels-dispatch-scalar-cpu-probe', (
        'audio-levels-dispatch-cpu: mode=scalar exact=4096 splits=4096 eligible_calls=0 vector_blocks=0 scalar_frames=569110 boundary_cases=13 resume_tail=1 odd_rejected=1 device=0',
    )),
    ('boundaries', 'audio-cycle-boundaries-cpu-probe', (
        'audio-boundary-cpu: ring_adjacent=1 bytes_identical=1 raw_nonzero=3 contiguous_rises=2 forward_rises=1 backward_rises=1 pcm_bytes=16',
        'audio-boundary-cpu: modular_zero_is_adjacent=1 restart_is_first=1 first_and_gap_clear_history=1 invalid_left_breaks_contiguous=1',
        'audio-boundary-cpu: delivered=17 raw=12 rises=4 old_rises=6 gaps=2 peak=750000 fake_first_sample=200 fake_delay=37 first_count=1',
        'audio-boundary-cpu: exact_triplets=1024 lane_dispatch=sse2 device=0',
    )),
    ('boundaries-scalar', 'audio-cycle-boundaries-scalar-cpu-probe', (
        'audio-boundary-cpu: ring_adjacent=1 bytes_identical=1 raw_nonzero=3 contiguous_rises=2 forward_rises=1 backward_rises=1 pcm_bytes=16',
        'audio-boundary-cpu: modular_zero_is_adjacent=1 restart_is_first=1 first_and_gap_clear_history=1 invalid_left_breaks_contiguous=1',
        'audio-boundary-cpu: delivered=17 raw=12 rises=4 old_rises=6 gaps=2 peak=750000 fake_first_sample=200 fake_delay=37 first_count=1',
        'audio-boundary-cpu: exact_triplets=1024 lane_dispatch=scalar device=0',
    )),
),
    force_macro="IPA_AUDIO_LEVELS_FORCE_SCALAR",
    forced=("audio-cycle-levels-scalar-cpu-probe","audio-levels-dispatch-scalar-cpu-probe",
            "audio-cycle-boundaries-scalar-cpu-probe"),
    sources=(
        ("audio-cycle-levels-cpu-probe", "audio_cycle_levels_cpu.cpp"),
        ("audio-cycle-levels-scalar-cpu-probe", "audio_cycle_levels_cpu.cpp"),
        ("audio-levels-dispatch-cpu-probe", "audio_levels_dispatch_cpu.cpp"),
        ("audio-levels-dispatch-scalar-cpu-probe", "audio_levels_dispatch_cpu.cpp"),
        ("audio-cycle-boundaries-cpu-probe", "audio_cycle_boundaries_cpu.cpp"),
        ("audio-cycle-boundaries-scalar-cpu-probe", "audio_cycle_boundaries_cpu.cpp"),
    ),
    route_macro="IPA_AUDIO_LEVELS_ROUTE_TEST_COUNTS",
    counted=("audio-levels-dispatch-cpu-probe","audio-levels-dispatch-scalar-cpu-probe"),
    distinct_programs=True,
)

if __name__=="__main__":
    raise SystemExit(main(suite=AUDIO))
