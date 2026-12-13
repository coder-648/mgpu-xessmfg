#!/usr/bin/env python3
# ============================================================================
#  mgpu_xessmfg / tools / perf / test_summarize_matrix.py
#
#  纯 Python 单测（Linux 可跑）：用合成 CSV/日志锁定 summarize_matrix.py 的口径，
#  免得"换档窗口 / out=0 菜单帧 / acq 累计值 / lane 对齐"这些坑在改脚本时回归。
#
#  运行：python3 tools/perf/test_summarize_matrix.py
# ============================================================================
import contextlib
import csv
import io
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import summarize_matrix as sm  # noqa: E402


def write(path, text):
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


PROD_HDR = ("t_s,pub_per_s,frames_per_s,work_p50_us,work_p95_us,"
            "wait_p50_us,acc_p50_us,skip_total,samples\n")
CONS_HDR = ("t_s,batch_per_s,out_per_s,k,in_hz,present_ms,prep_ms,"
            "submit_ms,idle_ms,acq,starve,drainfail,pairmiss\n")


class WindowTest(unittest.TestCase):
    def test_missing_file_is_none(self):
        self.assertIsNone(sm.read_windows("/no/such/file.csv", sm.PROD_COLS))

    def test_steady_drops_warmup_and_zero_out(self):
        rows = [
            {"t_s": 10.0, "out_per_s": 60.0},
            {"t_s": 20.0, "out_per_s": 51.0},
            {"t_s": 30.0, "out_per_s": 0.0},     # 菜单帧
            {"t_s": 40.0, "out_per_s": 53.0},
            {"t_s": 50.0, "out_per_s": 54.0},
        ]
        got = sm.steady(rows, "out_per_s", 10.0, 3)
        self.assertEqual([r["t_s"] for r in got], [20.0, 40.0, 50.0])

    def test_acq_rate_is_per_window_count(self):
        rows = [
            {"t_s": 10.0, "acq": 400.0},
            {"t_s": 20.0, "acq": 450.0},
            {"t_s": 30.0, "acq": 500.0},
            {"t_s": 40.0, "acq": 300.0},
        ]
        # acq 是窗口计数：40/s、45/s、50/s、30/s；后三窗中位数 45
        self.assertAlmostEqual(sm.med_rate(rows[1:], rows), 45.0)


class LaneTest(unittest.TestCase):
    def test_plan_line(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "harness_consumer.log")
            write(p, "[host] plan: mv(p1 i0 w0 h0 pc100 sl16 f0 L1) "
                     "dp(p1 i1 w0 h0 pc100 sl16 f0 L2) ui(p2 i0 w0 h0 pc100 sl16 f0 L4)\n")
            lanes, src, note = sm.read_lanes([p])
            self.assertEqual(lanes, {"mv": 1, "dp": 2, "ui": 4})
            self.assertEqual(src, "plan")
            self.assertEqual(note, "")

    def test_rx_mismatch_is_reported(self):
        with tempfile.TemporaryDirectory() as d:
            plan = os.path.join(d, "harness_consumer.log")
            rx = os.path.join(d, "xess_mfg_producer.log")
            write(plan, "[host] plan: mv(p1 i0 w0 h0 pc100 sl16 f0 L1) "
                        "dp(p1 i1 w0 h0 pc100 sl16 f0 L2) ui(p2 i0 w0 h0 pc100 sl16 f0 L4)\n")
            write(rx, "[rx] streams: mv(p1 i0 1280x720 sl16 L1) "
                      "dp(p1 i1 1280x720 sl16 L1) ui(p2 i0 1280x720 sl16 L4)\n")
            lanes, _, note = sm.read_lanes([plan, rx])
            self.assertEqual(lanes["dp"], 2)          # plan 为准
            self.assertIn("LANE MISMATCH", note)


class MetricTest(unittest.TestCase):
    def test_pct_label(self):
        self.assertEqual(sm.pct_label("auto"), "auto")
        self.assertEqual(sm.pct_label(50), "50%")

    def test_skip_warmup_and_sum_fails(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "xess_mfg_producer.log")
            write(p,
                  "[5000] metrics: fail(unsup=0 enc=1 rsp_init=0 dma=0 fmt=0) "
                  "bytes(b_mv=1 b_dp=2 b_h=3) wait(slot_sum=0 slot_max=999 dma_sum=0 dma_max=9)\n"
                  "[20000] metrics: fail(unsup=0 enc=0 rsp_init=0 dma=2 fmt=0) "
                  "bytes(b_mv=1000 b_dp=2000 b_h=3000) wait(slot_sum=0 slot_max=100 dma_sum=1 dma_max=400)\n")
            rows, fails, stats = sm.read_metrics(p, 10.0)
            self.assertEqual(len(rows), 1)                  # 5s 那条被丢
            self.assertEqual(fails["enc"], 0)
            self.assertEqual(fails["dma"], 2)
            self.assertEqual(stats["fail_rows"], 1)
            self.assertEqual(sm.med(rows, "slot_max"), 100)

    def test_nocon_frames_do_not_count_as_fail(self):
        """关消费者后生产者主动停手，那一帧的 enc 不是编码失败。"""
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "xess_mfg_producer.log")
            write(p,
                  "[20000] metrics: fail(unsup=0 enc=1 rsp_init=0 dma=0 fmt=0) nocon=1\n"
                  "[21000] metrics: fail(unsup=0 enc=0 rsp_init=0 dma=0 fmt=0) nocon=0\n")
            _, fails, stats = sm.read_metrics(p, 10.0)
            self.assertEqual(fails["enc"], 0)
            self.assertEqual(stats["fail_rows"], 0)


class StageTest(unittest.TestCase):
    def test_read_stage_skips_warmup_and_medians(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "perf_stage.csv")
            write(p, "t_s,side,stage,us_per_frame\n"
                     "5,P,enc_mv,300\n"
                     "12,P,enc_mv,500\n"
                     "12,P,enc_mv,700\n"
                     "12,C,dec_up2,2000\n")
            st = sm.read_stage(p, 10.0)
            self.assertEqual(st[("P", "enc_mv")], 600.0)
            self.assertEqual(st[("C", "dec_up2")], 2000.0)


class EndToEndTest(unittest.TestCase):
    def _make_run(self, root, name, meta, prod, cons, plan, metrics):
        d = os.path.join(root, name)
        os.makedirs(d)
        if meta:
            write(os.path.join(d, "run_meta.txt"), meta)
        write(os.path.join(d, "perf_producer.csv"), PROD_HDR + prod)
        write(os.path.join(d, "perf_consumer.csv"), CONS_HDR + cons)
        write(os.path.join(d, "harness_consumer.log"), plan)
        write(os.path.join(d, "xess_mfg_producer.log"), metrics)

    def test_summarize_run_values(self):
        with tempfile.TemporaryDirectory() as root:
            prod = "".join("%d,%.1f,%.1f,1000,2000,50,16667,0,10\n" % (t, p, p)
                           for t, p in [(10, 90), (20, 100), (30, 101), (40, 102), (50, 103)])
            cons = "".join("%d,%.1f,%.1f,2,50,10.0,0.5,0.3,1.0,%d,0,0,0\n"
                           % (t, o / 2.0, o, acq)
                           for t, o, acq in [(10, 90, 500), (20, 100, 520),
                                             (30, 0, 530), (40, 102, 540), (50, 103, 550)])
            metrics = ("[20000] metrics: fail(unsup=0 enc=0 rsp_init=0 dma=0 fmt=0) "
                       "bytes(b_mv=4000000 b_dp=4000000 b_h=2000000) "
                       "wait(slot_sum=0 slot_max=80 dma_sum=1 dma_max=300)\n")
            plan = ("[host] plan: mv(p1 i0 w0 h0 pc100 sl16 f0 L1) "
                    "dp(p1 i1 w0 h0 pc100 sl16 f0 L2) ui(p2 i0 w0 h0 pc100 sl16 f0 L4)\n")
            self._make_run(root, "01_legacy_100", "proto=legacy\npct=100\n",
                           prod, cons, plan, metrics)

            rec, warn = sm.summarize_run(os.path.join(root, "01_legacy_100"), 10.0, 3)
            self.assertEqual(rec["proto"], "legacy")
            self.assertEqual(rec["lanes"], "L1/L2/L4")
            self.assertAlmostEqual(rec["pub_per_s"], 102.0)      # 101/102/103
            self.assertAlmostEqual(rec["out_per_s"], 102.0)      # 100/102/103
            self.assertAlmostEqual(rec["acq_per_s"], 54.0)       # 52/54/55
            self.assertAlmostEqual(rec["bw_layout_gbs"], 10e6 * 102.0 / 1e9)
            self.assertEqual(rec["fail_sum"], 0)
            self.assertEqual(rec["stage"], {})
            self.assertTrue(any("perf_stage" in w for w in warn))

            outs = io.StringIO()
            with contextlib.redirect_stdout(outs):
                sm.print_table([rec])
            text = outs.getvalue()
            self.assertIn("| 1 | legacy | 100% | L1/L2/L4 |", text)

    def test_expect_lanes_mismatch(self):
        """bat 内部 set FR_CODEC=d 会让 legacy 行实际走 dp=fr：必须报出来。"""
        with tempfile.TemporaryDirectory() as root:
            plan = ("[host] plan: mv(p1 i0 w0 h0 pc100 sl16 f0 L1) "
                    "dp(p1 i1 w0 h0 pc100 sl16 f0 L2) ui(p2 i0 w0 h0 pc100 sl16 f0 L4)\n")
            self._make_run(root, "01_legacy_100",
                           "proto=legacy\npct=100\nexpect_lanes=1/1/4\n",
                           "20,100,100,1000,2000,50,16667,0,10\n", "", plan, "")
            rec, warn = sm.summarize_run(os.path.join(root, "01_legacy_100"), 10.0, 3)
            self.assertEqual(rec["lanes"], "L1/L2/L4")
            self.assertTrue(any("expect=1/1/4 got=1/2/4" in w for w in warn))

    def test_main_writes_csv_and_md(self):
        with tempfile.TemporaryDirectory() as root:
            run = os.path.join(root, "05_raw_100")
            os.makedirs(run)
            write(os.path.join(run, "perf_producer.csv"), PROD_HDR +
                  "20,100,100,900,1500,40,16667,0,5\n"
                  "30,100,100,900,1500,40,16667,0,5\n"
                  "40,100,100,900,1500,40,16667,0,5\n")
            write(os.path.join(run, "perf_consumer.csv"), CONS_HDR +
                  "20,50,100,2,50,9.0,0.4,0.2,0.9,100,0,0,0\n"
                  "30,50,100,2,50,9.0,0.4,0.2,0.9,200,0,0,0\n"
                  "40,50,100,2,50,9.0,0.4,0.2,0.9,300,0,0,0\n")
            write(os.path.join(run, "xess_mfg_producer.log"),
                  "[20000] metrics: bytes(b_mv=1000 b_dp=2000 b_h=3000) "
                  "fail(unsup=0 enc=0 rsp_init=0 dma=0 fmt=0) "
                  "wait(slot_sum=0 slot_max=10 dma_sum=0 dma_max=20)\n")
            csv_path = os.path.join(root, "matrix.csv")
            md_path = os.path.join(root, "matrix.md")

            old = sys.argv
            sys.argv = ["summarize_matrix.py", root,
                        "--csv", csv_path, "--md", md_path, "--quiet"]
            try:
                with contextlib.redirect_stdout(io.StringIO()), \
                        contextlib.redirect_stderr(io.StringIO()):
                    rc = sm.main()
            finally:
                sys.argv = old
            self.assertEqual(rc, 0)
            with open(csv_path, encoding="utf-8") as f:
                rows = list(csv.DictReader(f))
            self.assertEqual(len(rows), 1)
            self.assertEqual(rows[0]["proto"], "raw")
            self.assertEqual(rows[0]["pct"], "100")
            self.assertTrue(os.path.isfile(md_path))


if __name__ == "__main__":
    unittest.main(verbosity=2)
