"""Pure timing checks. No GPU, window or guest execution."""
import unittest
from overlay_timing import summarize_drag, summarize_metal_intervals

def line(a,b,c,d,e,op=59):
    return f"[metal-lock] op={op} pid=1 tid=2 host_tid=3 composes=1 entry_us={a} order_us={b} lock_us={c} ready_us={d} end_us={e}"

class TimingTests(unittest.TestCase):
    def test_phase_clipping_and_overlapping_union(self):
        logs="\n".join([line(0,10,20,30,60),line(20,30,40,50,100)])
        result=summarize_metal_intervals(logs,[{"frames":[1,2],"qpc_us":[15,80]}])
        gap=result["gaps"][0]
        self.assertEqual(gap["sampled_call_union_us"],65)
        self.assertEqual(gap["outside_sampled_calls_us"],0)
        self.assertEqual(gap["phase_union_us"],{"present_mutex_wait":10,"metal_mutex_wait":15,
            "previous_frame_completion":20,"operation":50})
        self.assertGreater(sum(gap["phase_union_us"].values()),gap["gap_us"])

    def test_disjoint_and_legacy(self):
        logs="\n".join([line(5,5,5,5,10),line(20,20,20,20,25),
                       "[metal-lock] op=59 wait_us=1000 elapsed_us=2000"])
        result=summarize_metal_intervals(logs,[{"frames":[3,4],"qpc_us":[0,30]}])
        self.assertEqual(result["legacy_calls_without_clock"],1)
        self.assertEqual(result["gaps"][0]["outside_sampled_calls_us"],20)

    def test_phase_order_rejected(self):
        with self.assertRaises(ValueError):
            summarize_metal_intervals(line(2,1,3,4,5),[])
        with self.assertRaises(ValueError):
            summarize_metal_intervals("[metal-lock] op=59 entry_us=2",[])

    def test_gap_order_rejected(self):
        with self.assertRaises(ValueError):
            summarize_metal_intervals("",[{"frames":[1,2],"qpc_us":[2,1]}])

    def test_drag_nearest_rank_and_edges(self):
        rows=[dict(frame=i+1,source="UIWindow",dxgi_present_us=t,host_work_us=2,
                   compile_us=0,captured=0) for i,t in enumerate([10,20,40,100])]
        out=summarize_drag(rows,[1,30,60,90,109],0,110,
                           "drag moves=3 max_ms=2.0 delay_ms=1.0",busy=False,hardware=True,live=True)
        self.assertEqual(out["nearest_rank_us"],{"p50":20,"p95":60,"p99":60})
        self.assertEqual(out["edge_gaps_us"],[10,10])
        self.assertEqual(out["max_interval"]["outside_adjacent_present_spans_min_us"],53)

if __name__=="__main__":
    unittest.main()
