"""Fixed cadence trace controls; no graphics, process launches, or writes."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts" / "dev"))
from analyze_host_cadence import COLUMNS, FRAMES, SIZES, TRIALS, analyze_trace, at_frame, trial_result


def fixture(wake=300, paint=100, render=2000):
    lines = ["adapter=Test Adapter", ",".join(COLUMNS)]
    evidence = []
    for w, h in SIZES:
        for t in range(1, TRIALS+1):
            evidence.append(f"cadence captured {w}x{h} trial {t} verified")
            previous = 0
            for i in range(FRAMES):
                at = at_frame(i)
                start = max(at + wake, previous)
                previous = start + paint + render
                lines.append(",".join(map(str, (w, h, t, i, at, start, start+paint, previous))))
    return "\n".join(lines)+"\n", "\n".join(evidence)+"\n"


def phase_evidence(pixels, durations):
    phases = ["cadence timer waitable-high-resolution"]
    steps = ",".join(map(str,durations))
    for w, h in SIZES:
        for trial in range(1, TRIALS+1):
            for i in range(FRAMES):
                phases.append(f"cadence stage {w},{h},{trial},{i},{steps}")
    return pixels + "\n".join(phases)


class HostCadenceTests(unittest.TestCase):
    def test_drain_only_and_late_dxgi_return_are_separate(self):
        csv, captures = fixture(wake=700,paint=100,render=7800)
        drain = analyze_trace(csv,phase_evidence(captures,(100,100,100,200,7300)))["trials"][0]
        self.assertEqual(drain["returned_after_next_planned_slot"],120)
        self.assertEqual(drain["dxgi_returned_after_next_planned_slot"],0)
        self.assertEqual(drain["missed_only_during_final_drain"],120)
        self.assertEqual(drain["first_deadline_crossing"]["drain"],120)
        self.assertEqual(drain["work_through_dxgi_return_ms"]["p95_ms"],.6)
        dxgi = analyze_trace(csv,phase_evidence(captures,(100,100,100,7300,200)))["trials"][0]
        self.assertEqual(dxgi["dxgi_returned_after_next_planned_slot"],120)
        self.assertEqual(dxgi["missed_only_during_final_drain"],0)
        self.assertEqual(dxgi["first_deadline_crossing"]["dxgi_and_ready_wait"],120)

    def test_first_crossing_can_be_before_rendering(self):
        csv, captures = fixture(wake=9000,paint=100,render=1000)
        wake = analyze_trace(csv,phase_evidence(captures,(50,50,50,500,350)))["trials"][0]
        self.assertEqual(wake["first_deadline_crossing"]["wake"],120)
        csv, captures = fixture(wake=700,paint=8100,render=100)
        bitmap = analyze_trace(csv,phase_evidence(captures,(10,20,20,25,25)))["trials"][0]
        self.assertEqual(bitmap["first_deadline_crossing"]["prepare_bitmap"],120)

    def test_return_exactly_at_deadline_is_on_time(self):
        trial = trial_result([(0,0,100,8334)],[(100,100,100,7933,1)])
        self.assertEqual(trial["dxgi_returned_after_next_planned_slot"],0)
        self.assertEqual(trial["missed_only_during_final_drain"],1)
    def test_phases_track_render_time_and_reject_malformed_rows(self):
        csv, pixels = fixture()
        trace = ["cadence timer waitable-high-resolution"]
        for w, h in SIZES:
            for trial in range(1, TRIALS+1):
                for i in range(FRAMES):
                    trace.append(f"cadence stage {w},{h},{trial},{i},50,350,100,1250,250")
        log = pixels + "\n".join(trace)
        result = analyze_trace(csv,log)
        self.assertEqual(result["timer"],"waitable-high-resolution")
        self.assertEqual(result["trials"][0]["render_phases_ms"]["dxgi_and_ready_wait"]["p95_ms"],1.25)
        with self.assertRaisesRegex(ValueError,"inconsistent cadence phases"):
            analyze_trace(csv,log.replace(",50,350,100,1250,250",",50,350,100,1251,250",1))
        with self.assertRaisesRegex(ValueError,"duplicate or negative cadence phases"):
            analyze_trace(csv,log+"\n"+trace[-1])
        with self.assertRaisesRegex(ValueError,"missing or inconsistent cadence phases"):
            analyze_trace(csv,"\n".join(log.splitlines()[:-1]))

    def test_budget_and_measurement_separation(self):
        data = analyze_trace(*fixture())
        self.assertEqual((data["planned_hz"], data["verified_final_pixels"], len(data["trials"])), (120,6,6))
        trial = data["trials"][0]
        self.assertEqual(trial["late_start_ms"]["p50_ms"], .3)
        self.assertEqual(trial["prepare_bitmap_ms"]["p50_ms"], .1)
        self.assertEqual(trial["render_and_wait_ms"]["p95_ms"], 2)
        self.assertEqual(trial["return_intervals_ms"]["count"], 119)
        self.assertEqual(trial["returned_after_next_planned_slot"], 0)
        self.assertNotIn("first_deadline_crossing",trial)

    def test_late_wake_and_slow_work_are_not_the_same(self):
        late = analyze_trace(*fixture(wake=7900, render=1000))["trials"][0]
        slow = analyze_trace(*fixture(wake=0, render=9000))["trials"][0]
        self.assertEqual((late["work_over_slot_budget"],late["missed_next_slot_despite_work_in_budget"]),(0,120))
        self.assertEqual((slow["work_over_slot_budget"],slow["missed_next_slot_despite_work_in_budget"]),(120,0))
        self.assertGreater(slow["tail_after_trial_ms"], 0)

    def test_rejects_wrong_slots_missing_pixels_and_truncated_rows(self):
        csv, pixels = fixture()
        with self.assertRaisesRegex(ValueError,"pixel evidence"):
            analyze_trace(csv, pixels.replace("trial 2 verified", "trial 9 verified", 1))
        with self.assertRaisesRegex(ValueError,"cadence row"):
            analyze_trace("\n".join(csv.splitlines()[:-1]), pixels)
        with self.assertRaisesRegex(ValueError,"frame order"):
            analyze_trace(csv.replace("640,360,1,2,16666,", "640,360,1,2,16667,",1), pixels)

    def test_rejects_overlapping_frame_work(self):
        csv, pixels = fixture()
        wrong = csv.replace("640,360,1,0,0,300,400,2400", "640,360,1,0,0,300,400,10000",1)
        with self.assertRaisesRegex(ValueError,"nonmonotonic"):
            analyze_trace(wrong,pixels)


if __name__ == "__main__":
    unittest.main()
