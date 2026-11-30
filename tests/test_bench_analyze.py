import json
import os
import struct
import sys
import tempfile
import unittest
from pathlib import Path

# Ensure tests/ is importable
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import bench_analyze  # noqa: E402


class TestComputeStats(unittest.TestCase):
    def test_percentiles_and_moments(self):
        # 1..100 inclusive
        vals = list(range(1, 101))
        stats = bench_analyze.compute_stats(vals)
        self.assertEqual(stats["count"], 100)
        self.assertEqual(stats["min"], 1.0)
        self.assertEqual(stats["max"], 100.0)
        self.assertAlmostEqual(stats["mean"], 50.5, places=6)
        self.assertAlmostEqual(stats["p50"], 50.5, places=1)
        self.assertAlmostEqual(stats["p90"], 90.1, places=1)
        self.assertAlmostEqual(stats["p95"], 95.05, places=1)
        self.assertAlmostEqual(stats["p99"], 99.01, places=1)
        self.assertGreater(stats["stddev"], 28.0)
        self.assertLess(stats["stddev"], 30.0)

    def test_empty_values(self):
        stats = bench_analyze.compute_stats([])
        self.assertEqual(stats["count"], 0)
        self.assertEqual(stats["min"], 0.0)
        self.assertEqual(stats["max"], 0.0)
        self.assertEqual(stats["p50"], 0.0)
        self.assertEqual(stats["p99"], 0.0)
        self.assertEqual(stats["mean"], 0.0)
        self.assertEqual(stats["stddev"], 0.0)


class TestCpuProfileParser(unittest.TestCase):
    def test_parse_64bit_cpu_profile(self):
        # Header: 0, 3, 0, period_us=10000, 0
        buf = bytearray(struct.pack("<QQQQQ", 0, 3, 0, 10000, 0))
        # Sample 1: count=5, depth=3, leaf=0x555555558100, mid=0x555555558200, root=0x555555558300
        buf.extend(struct.pack("<QQQQQ", 5, 3, 0x555555558100, 0x555555558200, 0x555555558300))
        # Sample 2: count=3, depth=2, leaf=0x555555558400, root=0x555555558300
        buf.extend(struct.pack("<QQQQ", 3, 2, 0x555555558400, 0x555555558300))
        # End-of-samples marker: [0, 1, 0]
        buf.extend(struct.pack("<QQQ", 0, 1, 0))
        # /proc/self/maps text section
        maps_text = (
            "555555554000-555555558000 r--p 00000000 08:01 12345 /tmp/pdf-cli-bench\n"
            "555555558000-55555559a000 r-xp 00004000 08:01 12345 /tmp/pdf-cli-bench\n"
        )
        buf.extend(maps_text.encode("utf-8"))

        parsed = bench_analyze.parse_cpu_profile(bytes(buf))
        self.assertEqual(parsed["period_us"], 10000)
        self.assertEqual(parsed["total_samples"], 8)
        # Self counts (leaf pc_0)
        self.assertEqual(parsed["self_counts"][0x555555558100], 5)
        self.assertEqual(parsed["self_counts"][0x555555558400], 3)
        self.assertEqual(parsed["self_counts"].get(0x555555558300, 0), 0)
        # Cumulative counts (all pcs in stack, deduplicated per sample)
        self.assertEqual(parsed["cum_counts"][0x555555558100], 5)
        self.assertEqual(parsed["cum_counts"][0x555555558200], 5)
        self.assertEqual(parsed["cum_counts"][0x555555558400], 3)
        self.assertEqual(parsed["cum_counts"][0x555555558300], 8)
        self.assertEqual(len(parsed["maps"]), 2)
        self.assertEqual(parsed["maps"][1]["offset"], 0x4000)


class TestHeapProfileParser(unittest.TestCase):
    def test_parse_heap_profile_and_select_latest(self):
        sample_heap = """heap profile:      3:     4096 [    10:    16384] @ heapprofile
     2:     3072 [     6:    10240] @ 0x555555558100 0x555555558300
     1:     1024 [     4:     6144] @ 0x555555558200 0x555555558300

MAPPED_LIBRARIES:
555555554000-555555558000 r--p 00000000 08:01 12345 /tmp/pdf-cli-bench
555555558000-55555559a000 r-xp 00004000 08:01 12345 /tmp/pdf-cli-bench
"""
        parsed = bench_analyze.parse_heap_profile(sample_heap)
        self.assertEqual(parsed["total_inuse_objects"], 3)
        self.assertEqual(parsed["total_inuse_bytes"], 4096)
        self.assertEqual(parsed["total_alloc_objects"], 10)
        self.assertEqual(parsed["total_alloc_bytes"], 16384)
        # Self (leaf) aggregation
        self.assertEqual(parsed["self_inuse_bytes"][0x555555558100], 3072)
        self.assertEqual(parsed["self_inuse_bytes"][0x555555558200], 1024)
        self.assertEqual(parsed["self_alloc_bytes"][0x555555558100], 10240)
        self.assertEqual(parsed["self_alloc_bytes"][0x555555558200], 6144)
        # Cumulative aggregation
        self.assertEqual(parsed["cum_inuse_bytes"][0x555555558300], 4096)
        self.assertEqual(parsed["cum_alloc_bytes"][0x555555558300], 16384)
        self.assertEqual(len(parsed["maps"]), 2)

    def test_select_latest_heap_files(self):
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d / "heap_docA_run1.0001.heap").write_text("")
            (d / "heap_docA_run1.0002.heap").write_text("")
            (d / "heap_docA_run1.0010.heap").write_text("")
            (d / "heap_docB_run1.0001.heap").write_text("")
            selected = bench_analyze.select_latest_heap_files(d)
            names = sorted(p.name for p in selected)
            self.assertEqual(names, ["heap_docA_run1.0010.heap", "heap_docB_run1.0001.heap"])


class TestTraceGeneration(unittest.TestCase):
    def test_merge_pty_and_app_traces(self):
        pty_events = [
            {
                "run_id": 1,
                "doc": "sample.pdf",
                "scenario": "S02",
                "action": "j",
                "ts_start_us": 1000,
                "ts_sync_begin_us": 1100,
                "ts_sync_end_us": 1500,
                "latency_us": 500,
                "ttfb_us": 100,
                "bytes_total": 256,
                "sixel_bytes": 128,
                "ansi_bytes": 128,
                "timed_out": False,
            }
        ]
        app_traces = {
            "sample.pdf_run1": [
                {
                    "ph": "X",
                    "cat": "render",
                    "name": "page_render",
                    "ts_us": 1050,
                    "dur_us": 300,
                    "args": {"page": 1},
                },
                {
                    "ph": "i",
                    "cat": "input",
                    "name": "key_j",
                    "ts_us": 1010,
                },
            ]
        }
        trace = bench_analyze.build_trace_events(pty_events, app_traces)
        self.assertIn("traceEvents", trace)
        events = trace["traceEvents"]
        self.assertEqual(len(events), 3)
        pty_ev = [e for e in events if e["cat"] == "pty"][0]
        self.assertEqual(pty_ev["ph"], "X")
        self.assertEqual(pty_ev["ts"], 1000)
        self.assertEqual(pty_ev["dur"], 500)
        self.assertEqual(pty_ev["name"], "S02:j")
        app_x = [e for e in events if e["name"] == "page_render"][0]
        self.assertEqual(app_x["ph"], "X")
        self.assertEqual(app_x["ts"], 1050)
        self.assertEqual(app_x["dur"], 300)
        app_i = [e for e in events if e["name"] == "key_j"][0]
        self.assertEqual(app_i["ph"], "i")
        self.assertEqual(app_i["ts"], 1010)
        self.assertNotIn("dur", app_i)


class TestBaselineDiff(unittest.TestCase):
    def test_positive_and_negative_deltas(self):
        baseline = {
            "documents": {
                "doc1.pdf": {
                    "scenarios": {
                        "S02": {
                            "latency_us": {"p50": 1000.0, "p95": 2000.0, "p99": 4000.0},
                        }
                    },
                    "peak_rss_kb": 50000.0,
                }
            }
        }
        current = {
            "documents": {
                "doc1.pdf": {
                    "scenarios": {
                        "S02": {
                            "latency_us": {"p50": 800.0, "p95": 2500.0, "p99": 4000.0},
                        }
                    },
                    "peak_rss_kb": 55000.0,
                }
            }
        }
        deltas = bench_analyze.diff_baselines(current, baseline)
        by_key = {(d["scope"], d["metric"]): d for d in deltas}
        # 800 vs 1000 => -20.0%
        self.assertAlmostEqual(by_key[("doc1.pdf/S02", "latency_p50_us")]["delta_pct"], -20.0, places=2)
        # 2500 vs 2000 => +25.0%
        self.assertAlmostEqual(by_key[("doc1.pdf/S02", "latency_p95_us")]["delta_pct"], 25.0, places=2)
        # 4000 vs 4000 => 0.0%
        self.assertAlmostEqual(by_key[("doc1.pdf/S02", "latency_p99_us")]["delta_pct"], 0.0, places=2)
        # 55000 vs 50000 => +10.0%
        self.assertAlmostEqual(by_key[("doc1.pdf", "peak_rss_kb")]["delta_pct"], 10.0, places=2)

        table = bench_analyze.format_baseline_diff(deltas)
        self.assertIn("-20.0%", table)
        self.assertIn("+25.0%", table)
        self.assertIn("+10.0%", table)


class TestEndToEndAnalyze(unittest.TestCase):
    def test_analyze_bench_dir_outputs(self):
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            # Write pty_events.jsonl
            pty_lines = [
                json.dumps({
                    "run_id": 1, "doc": "test.pdf", "scenario": "S01", "action": "startup",
                    "ts_start_us": 100, "ts_sync_begin_us": 200, "ts_sync_end_us": 300,
                    "latency_us": 200, "ttfb_us": 100, "bytes_total": 100,
                    "sixel_bytes": 50, "ansi_bytes": 50, "timed_out": False,
                }),
                json.dumps({
                    "run_id": 1, "doc": "multitab", "scenario": "S08", "action": "tab_next",
                    "ts_start_us": 500, "ts_sync_begin_us": 550, "ts_sync_end_us": 650,
                    "latency_us": 150, "ttfb_us": 50, "bytes_total": 80,
                    "sixel_bytes": 40, "ansi_bytes": 40, "timed_out": False,
                }),
            ]
            (d / "pty_events.jsonl").write_text("\n".join(pty_lines) + "\n")
            (d / "os_metrics.json").write_text(json.dumps({
                "runs": [
                    {
                        "run_id": 1,
                        "doc": "test.pdf",
                        "exit_code": 0,
                        "restore_verified": True,
                        "rusage": {"ru_utime_us": 1000, "ru_stime_us": 500, "ru_maxrss_kb": 12345},
                        "proc_peak": {"vm_hwm_kb": 12345, "vm_rss_kb": 12000, "pss_kb": 11000},
                        "proc_samples": [],
                    }
                ]
            }))
            (d / "app_trace_test.pdf_run1.jsonl").write_text(
                json.dumps({"ph": "X", "cat": "render", "name": "draw", "ts_us": 120, "dur_us": 50}) + "\n"
            )

            summary = bench_analyze.analyze_bench_dir(d, bin_path=None)
            self.assertIn("documents", summary)
            self.assertIn("test.pdf", summary["documents"])
            self.assertIn("multitab", summary)
            self.assertIn("cpu_hotspots", summary)
            self.assertIn("heap_hotspots", summary)

            self.assertTrue((d / "summary.json").is_file())
            self.assertTrue((d / "trace.json").is_file())
            self.assertTrue((d / "cpu_hotspots.txt").is_file())
            self.assertTrue((d / "heap_hotspots.txt").is_file())

    def test_cli_save_and_compare_baseline(self):
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d / "pty_events.jsonl").write_text(
                json.dumps({
                    "run_id": 1, "doc": "doc.pdf", "scenario": "S01", "action": "startup",
                    "ts_start_us": 10, "ts_sync_begin_us": 20, "ts_sync_end_us": 120,
                    "latency_us": 110, "ttfb_us": 10, "bytes_total": 50,
                    "sixel_bytes": 20, "ansi_bytes": 30, "timed_out": False,
                }) + "\n"
            )
            baseline_path = d / "baseline.json"
            rc = bench_analyze.main([
                "--bench-dir", str(d),
                "--save-baseline", str(baseline_path),
                "--compare", str(baseline_path),
            ])
            self.assertEqual(rc, 0)
            self.assertTrue(baseline_path.is_file())


if __name__ == "__main__":
    unittest.main()
