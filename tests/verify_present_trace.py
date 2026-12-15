"""Pure Python tests for analyze_present85. Run this script directly."""

import unittest
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts/dev"))

from analyze_present_trace import AnalysisError, analyze_text, distribution


def event(stage, tick, present_id=1, outcome=0, pid=7, version=1, pthread=0x100):
    return dict(stage=stage, tick=tick, packet=present_id, phase=outcome,
                pid=pid, version=version, pthread=pthread, depth=0)


def log(rows, summary_changes=None, seqs=None, summary=True):
    count = len(rows)
    fields = dict(written=count, capacity=8192, retained=count, overwritten=0,
                  window=count, omitted_retained=0, ticks_per_second=1000)
    fields.update(summary_changes or {})
    lines = ["unrelated application output"]
    if summary:
        lines.append("[pointer-stages] " + " ".join(f"{key}={value}" for key, value in fields.items()))
    for index, row in enumerate(rows):
        values = {"seq": seqs[index] if seqs is not None else index, **row}
        lines.append("[pointer-stage] " + " ".join(
            f"{key}={hex(value) if key == 'pthread' else value}" for key, value in values.items()))
    return "\n".join(lines) + "\n"


def normal():
    return [event(16, 0), event(18, 10), event(19, 30, outcome=1),
            event(26, 40), event(27, 70, outcome=1),
            event(28, 80), event(29, 90, outcome=4), event(17, 100, outcome=13)]


class PresentAnalyzerTests(unittest.TestCase):
    def fails(self, rows, code, **kwargs):
        with self.assertRaises(AnalysisError) as raised:
            analyze_text(log(rows, **kwargs))
        self.assertEqual(raised.exception.code, code)

    def test_normal_wall_coverage_and_outcomes(self):
        result = analyze_text(log(normal()))
        self.assertTrue(result["measured"])
        self.assertEqual(result["integrity"], "complete")
        self.assertEqual(result["frame_count"], 1)
        frame = result["frames"][0]
        self.assertEqual(frame["wall_ms"], 100)
        self.assertEqual(frame["covered_wall_ms"], 60)
        self.assertEqual(frame["uncovered_wall_ms"], 40)
        self.assertEqual(result["groups"]["frame"]["outcomes"]["13"]["count"], 1)
        self.assertEqual(result["groups"]["plane_bitmap"]["wall"]["count"], 0)

    def test_nested_frames_share_thread_without_cross_pairing(self):
        rows = [event(16, 0), event(18, 1), event(16, 20, 2), event(26, 25, 2),
                event(27, 55, 2, 1), event(17, 60, 2, 13),
                event(19, 90, outcome=1), event(17, 100, outcome=11)]
        result = analyze_text(log(rows))
        outer, inner = result["frames"]
        self.assertEqual((outer["present_id"], inner["present_id"]), (1, 2))
        self.assertEqual(outer["nested_frame_union_wall_ms"], 40)
        self.assertEqual(outer["covered_wall_ms"], 89)
        self.assertEqual(inner["covered_wall_ms"], 30)

    def test_nested_segments_use_union_for_coverage(self):
        rows = [event(16, 0), event(18, 10), event(26, 20),
                event(27, 80, outcome=1), event(19, 90, outcome=1), event(17, 100, outcome=13)]
        frame = analyze_text(log(rows))["frames"][0]
        self.assertEqual(frame["covered_wall_ms"], 80)
        self.assertEqual(frame["uncovered_wall_ms"], 20)
        self.assertEqual(sum(frame["segment_inclusive_sum_ms"].values()), 140)

    def test_repeated_fallback_and_direct_scopes(self):
        rows = [event(16, 0), event(26, 10), event(27, 30, outcome=1),
                event(30, 30), event(31, 40, outcome=3),
                event(26, 40), event(27, 60, outcome=1),
                event(30, 60), event(31, 70, outcome=2), event(17, 80, outcome=11)]
        result = analyze_text(log(rows))
        self.assertEqual(result["groups"]["fallback_draw"]["wall"]["count"], 2)
        self.assertEqual(result["groups"]["fallback_draw"]["per_frame_inclusive_sum_wall"]["sum_ms"], 40)
        self.assertEqual(result["groups"]["direct_publish"]["outcomes"]["3"]["count"], 1)
        self.assertEqual(result["frames"][0]["uncovered_wall_ms"], 20)

    def test_interleaved_threads_allow_global_tick_reordering(self):
        rows = [event(16, 100), event(16, 80, pthread=0x200),
                event(17, 120, outcome=5), event(17, 130, outcome=5, pthread=0x200)]
        result = analyze_text(log(rows))
        self.assertEqual(result["frame_count"], 2)
        self.assertEqual([f["wall_ms"] for f in result["frames"]], [20, 50])

    def test_pid_and_version_keep_reused_ids_separate(self):
        rows = [event(16, 0), event(16, 0, pid=8), event(16, 0, version=2),
                event(17, 10, outcome=5, pid=8), event(17, 20, outcome=5, version=2),
                event(17, 30, outcome=5)]
        self.assertEqual(analyze_text(log(rows))["frame_count"], 3)

    def test_missing_frame_exit(self):
        self.fails(normal()[:-1], "unmatched_entry")

    def test_missing_frame_entry(self):
        self.fails(normal()[1:], "outside_frame")

    def test_missing_segment_exit(self):
        self.fails([event(16, 0), event(18, 1), event(17, 3)], "scope_order")

    def test_wrong_exit_order(self):
        self.fails([event(16, 0), event(18, 1), event(26, 2),
                    event(19, 3), event(27, 4), event(17, 5)], "scope_order")

    def test_wrong_exit_present_id(self):
        self.fails([event(16, 0), event(17, 1, 2)], "identity")

    def test_wrong_entry_present_id(self):
        self.fails([event(16, 0), event(18, 1, 2)], "identity")

    def test_wrong_exit_pid(self):
        self.fails([event(16, 0), event(17, 1, pid=8)], "unmatched_exit")

    def test_wrong_exit_version(self):
        self.fails([event(16, 0), event(17, 1, version=2)], "unmatched_exit")

    def test_wrong_exit_thread(self):
        self.fails([event(16, 0), event(17, 1, pthread=0x200)], "unmatched_exit")

    def test_parent_scope_cannot_close_while_child_frame_open(self):
        self.fails([event(16, 0), event(16, 1, 2), event(17, 2)], "identity")

    def test_duplicate_frame_identity(self):
        self.fails([event(16, 0), event(17, 1), event(16, 2), event(17, 3)], "duplicate_frame")

    def test_zero_present_id(self):
        self.fails([event(16, 0, 0), event(17, 1, 0)], "zero_present_id")

    def test_nonzero_entry_outcome(self):
        self.fails([event(16, 0, outcome=1), event(17, 1)], "entry_outcome")

    def test_interrupted_exit_is_preserved(self):
        result = analyze_text(log([event(16, 0), event(26, 1), event(27, 2), event(17, 3)]))
        self.assertEqual(result["groups"]["fallback_draw"]["outcomes"]["0"]["count"], 1)
        self.assertEqual(result["frames"][0]["outcome_name"], "Interrupted")

    def test_unknown_exit_outcome_is_preserved(self):
        result = analyze_text(log([event(16, 0), event(17, 1, outcome=999)]))
        self.assertEqual(result["frames"][0]["outcome"], 999)
        self.assertEqual(result["frames"][0]["outcome_name"], "Unknown")

    def test_overwritten_records_rejected(self):
        self.fails(normal(), "lost_records", summary_changes={"overwritten": 1})

    def test_omitted_records_rejected(self):
        self.fails(normal(), "lost_records", summary_changes={"omitted_retained": 1})

    def test_missing_printed_record_rejected(self):
        self.fails(normal(), "record_count", summary_changes={"written": 9, "retained": 9, "window": 9})

    def test_summary_inconsistency_rejected(self):
        self.fails(normal(), "invalid_summary", summary_changes={"retained": 7})

    def test_sequence_gap(self):
        self.fails(normal(), "sequence", seqs=[0, 1, 2, 4, 5, 6, 7, 8])

    def test_sequence_duplicate(self):
        self.fails(normal(), "sequence", seqs=[0, 1, 2, 2, 4, 5, 6, 7])

    def test_sequence_must_start_at_zero(self):
        self.fails(normal(), "sequence", seqs=list(range(1, 9)))

    def test_no_summary_with_records_rejected(self):
        self.fails(normal(), "missing_summary", summary=False)

    def test_multiple_summaries_rejected(self):
        with self.assertRaises(AnalysisError) as raised:
            analyze_text(log(normal()) + log([]))
        self.assertEqual(raised.exception.code, "multiple_summaries")

    def test_malformed_record_not_silently_skipped(self):
        with self.assertRaises(AnalysisError) as raised:
            analyze_text(log(normal()).replace("stage=26", "stage=oops"))
        self.assertEqual(raised.exception.code, "malformed_trace")

    def test_two_markers_on_one_line_rejected(self):
        with self.assertRaises(AnalysisError) as raised:
            analyze_text(log([]) + "[pointer-stage] [pointer-stage]\n")
        self.assertEqual(raised.exception.code, "malformed_trace")

    def test_negative_scope_wall_rejected(self):
        self.fails([event(16, 10), event(17, 9)], "negative_wall")

    def test_segment_tick_outside_parent_rejected(self):
        self.fails([event(16, 10), event(18, 5), event(19, 15), event(17, 20)], "containment")

    def test_nested_frame_tick_outside_parent_rejected(self):
        self.fails([event(16, 10), event(16, 5, 2), event(17, 15, 2), event(17, 20)], "containment")

    def test_old_stage_only_log_is_not_measured(self):
        result = analyze_text(log([event(14, 0, 0), event(15, 5, 0), event(100, 6, 0)]))
        self.assertFalse(result["measured"])
        self.assertEqual(result["status"], "no_present_stages")
        self.assertEqual(result["groups"], {})

    def test_disabled_log_without_summary_is_unverified(self):
        result = analyze_text("application succeeded\n")
        self.assertFalse(result["measured"])
        self.assertEqual(result["integrity"], "unverified_no_summary")
        self.assertEqual(result["status"], "no_trace")

    def test_empty_complete_summary_is_not_measured(self):
        result = analyze_text(log([]))
        self.assertFalse(result["measured"])
        self.assertEqual(result["integrity"], "complete")

    def test_empty_items_planes_result_is_not_reinterpreted(self):
        rows = [event(16, 0), event(20, 1), event(21, 2, outcome=1),
                event(24, 3), event(25, 4, outcome=4), event(17, 5, outcome=12)]
        result = analyze_text(log(rows))
        self.assertEqual(result["frames"][0]["outcome"], 12)
        self.assertEqual(result["frames"][0]["segments"][-1]["outcome"], 4)
        self.assertTrue(any("empty-items" in text for text in result["notes"]))

    def test_real_log_format_and_uint64_depth(self):
        text = """[pointer-stages] written=10 capacity=8192 retained=10 overwritten=0 window=10 omitted_retained=0 ticks_per_second=24000000
[pointer-stage] seq=0 tick=131372731231 pid=4243 version=3 pthread=0x2a0001000 stage=14 packet=0 phase=0 depth=18446744073709551615
[pointer-stage] seq=1 tick=131372733151 pid=4243 version=3 pthread=0x2a0001000 stage=16 packet=1 phase=0 depth=18446744073709551615
[pointer-stage] seq=2 tick=131372733288 pid=4243 version=3 pthread=0x2a0001000 stage=18 packet=1 phase=0 depth=18446744073709551615
[pointer-stage] seq=3 tick=131372786575 pid=4243 version=3 pthread=0x2a0001000 stage=19 packet=1 phase=1 depth=18446744073709551615
[pointer-stage] seq=4 tick=131372787268 pid=4243 version=3 pthread=0x2a0001000 stage=26 packet=1 phase=0 depth=18446744073709551615
[pointer-stage] seq=5 tick=131380680304 pid=4243 version=3 pthread=0x2a0001000 stage=27 packet=1 phase=1 depth=18446744073709551615
[pointer-stage] seq=6 tick=131380680981 pid=4243 version=3 pthread=0x2a0001000 stage=28 packet=1 phase=0 depth=18446744073709551615
[pointer-stage] seq=7 tick=131385389289 pid=4243 version=3 pthread=0x2a0001000 stage=29 packet=1 phase=4 depth=18446744073709551615
[pointer-stage] seq=8 tick=131385398313 pid=4243 version=3 pthread=0x2a0001000 stage=17 packet=1 phase=13 depth=18446744073709551615
[pointer-stage] seq=9 tick=131385398560 pid=4243 version=3 pthread=0x2a0001000 stage=15 packet=0 phase=0 depth=18446744073709551615
"""
        result = analyze_text(text)
        self.assertEqual(result["record_count"], 10)
        self.assertEqual(result["new_stage_record_count"], 8)
        self.assertAlmostEqual(result["frames"][0]["wall_ms"], 527.7150833333333)
        self.assertAlmostEqual(result["frames"][0]["uncovered_wall_ms"], 0.43879166666666664)

    def test_distribution_uses_linear_interpolation(self):
        stats = distribution([0, 10])
        self.assertEqual(stats["p50_ms"], 5)
        self.assertEqual(stats["p95_ms"], 9.5)
        self.assertIsNone(distribution([])["p50_ms"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
