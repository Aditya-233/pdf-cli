import json
import os
import struct
import sys
import tempfile
import unittest
from pathlib import Path

# Ensure bench/ is importable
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
        self.assertEqual(
            parsed["samples"],
            [
                (5, (0x555555558100, 0x555555558200, 0x555555558300)),
                (3, (0x555555558400, 0x555555558300)),
            ],
        )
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

    def test_cpu_cum_ge_self_and_top25_tables(self):
        # 3 different PCs inside same function `foo` + recursion inside `foo`, called by `bar`
        buf = bytearray(struct.pack("<QQQQQ", 0, 3, 0, 1000, 0))
        # Sample 1 (count=10): foo_a -> foo_b -> bar (same function appears twice!)
        buf.extend(struct.pack("<QQQQQ", 10, 3, 0x1001, 0x1002, 0x2001))
        # Sample 2 (count=5): foo_b -> bar
        buf.extend(struct.pack("<QQQQ", 5, 2, 0x1002, 0x2001))
        # Sample 3 (count=7): foo_c -> bar
        buf.extend(struct.pack("<QQQQ", 7, 2, 0x1003, 0x2001))
        # Sample 4 (count=1): leaf_no_line -> ??
        buf.extend(struct.pack("<QQQ", 1, 1, 0x3001))
        buf.extend(struct.pack("<QQQ", 0, 1, 0))

        class FakeSym(bench_analyze.Symbolizer):
            def __init__(self):
                super().__init__(None)

            def symbolize_batch(self, pcs, maps):
                table = {
                    0x1001: {"function": "foo", "file": "src/foo.c", "line": 10},
                    0x1002: {"function": "foo", "file": "src/foo.c", "line": 20},
                    0x1003: {"function": "foo", "file": "draw-affine.c", "line": 0},
                    0x2001: {"function": "bar", "file": "", "line": 0},
                    0x3001: {"function": "mystery", "file": "??", "line": 0},
                }
                return {pc: table[pc] for pc in pcs}

        with tempfile.TemporaryDirectory() as tmp:
            prof = Path(tmp) / "cpu_doc.prof"
            prof.write_bytes(bytes(buf))
            total, hotspots = bench_analyze._aggregate_cpu_hotspots([prof], FakeSym())
            self.assertEqual(total, 23)
            by_fn = {h["function"]: h for h in hotspots}
            self.assertEqual(by_fn["foo"]["self_samples"], 22)
            self.assertEqual(by_fn["foo"]["cum_samples"], 22)
            self.assertEqual(by_fn["bar"]["self_samples"], 0)
            self.assertEqual(by_fn["bar"]["cum_samples"], 22)
            for h in hotspots:
                self.assertGreaterEqual(h["cum_samples"], h["self_samples"])

            txt = bench_analyze.format_cpu_hotspots(hotspots, total, limit=25)
            self.assertIn("Top 25 Self-Time", txt)
            self.assertIn("Top 25 Cumulative-Time", txt)
            self.assertNotIn("??:0", txt)
            self.assertNotIn(":0)", txt)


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

    def test_heap_skips_tcmalloc_and_ranks_alloc_space(self):
        # 29 functions + tcmalloc/libprofiler frames
        lines = ["heap profile:      1:     2048 [   102:    52048] @ heapprofile"]
        lines.append("     0:        0 [   100:    50000] @ 0x7f0000001010 0x7f0000002010 0x555555558100 0x555555558300 0x555555558310")
        lines.append("     1:     2048 [     1:     2048] @ 0x7f0000001020 0x555555558200 0x555555558300")
        for idx in range(28):
            pc = 0x555555559000 + idx * 0x10
            lines.append(f"     0:        0 [     1:       {10 + idx}] @ 0x7f0000001010 0x{pc:x}")
        lines.extend(
            [
                "",
                "MAPPED_LIBRARIES:",
                "555555558000-555555560000 r-xp 00004000 08:01 12345 /tmp/pdf-cli-bench",
                "7f0000001000-7f0000002000 r-xp 00000000 08:01 22222 /usr/lib/libtcmalloc_and_profiler.so.4.7.10",
                "7f0000002000-7f0000003000 r-xp 00000000 08:01 33333 /usr/lib/libprofiler.so.0",
            ]
        )

        class FakeHeapSym(bench_analyze.Symbolizer):
            def __init__(self):
                super().__init__(None)

            def symbolize_batch(self, pcs, maps):
                out = {}
                for pc in pcs:
                    if pc == 0x555555558100:
                        out[pc] = {"function": "big_transient_alloc", "file": "src/sixel.c", "line": 42}
                    elif pc == 0x555555558200:
                        out[pc] = {"function": "live_holder", "file": "src/pdf.c", "line": 0}
                    elif pc in (0x555555558300, 0x555555558310):
                        # Same function appearing twice in one stack to verify deduplication
                        out[pc] = {"function": "root_render", "file": "src/main.c", "line": 100}
                    else:
                        out[pc] = {"function": f"small_fn_{pc & 0xff:x}", "file": "??", "line": 0}
                return out

        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d / "heap_doc.0001.heap").write_text("\n".join(lines) + "\n")
            totals, hotspots = bench_analyze._aggregate_heap_hotspots([d / "heap_doc.0001.heap"], FakeHeapSym())
            self.assertEqual(totals["alloc_bytes"], 52048)
            by_fn = {h["function"]: h for h in hotspots}
            # tcmalloc and libprofiler must NOT get attributed
            self.assertFalse(any("tcmalloc" in f or "libprofiler" in f for f in by_fn))
            self.assertEqual(by_fn["big_transient_alloc"]["alloc_bytes"], 50000)
            self.assertEqual(by_fn["live_holder"]["inuse_bytes"], 2048)
            # root_render appears twice in stack of 50000, must count once (50000 + 2048 = 52048)
            self.assertEqual(by_fn["root_render"]["cum_alloc_bytes"], 52048)
            self.assertEqual(by_fn["root_render"]["cum_inuse_bytes"], 2048)

            by_alloc = sorted(hotspots, key=lambda h: (-h["alloc_bytes"], h["function"]))
            self.assertEqual(by_alloc[0]["function"], "big_transient_alloc")
            self.assertEqual(hotspots[0]["function"], "live_holder")

            txt = bench_analyze.format_heap_hotspots(hotspots, totals, limit=25)
            self.assertIn("Top 25 Live (inuse_bytes)", txt)
            self.assertIn("Top 25 Total-Allocated (alloc_bytes)", txt)
            self.assertIn("big_transient_alloc (src/sixel.c:42)", txt)
            self.assertIn("live_holder (src/pdf.c)", txt)
            self.assertNotIn(":0)", txt)
            self.assertNotIn("??:0", txt)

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
        # 1 process_name metadata event + 1 pty + 2 app events
        self.assertEqual(len(events), 4)
        meta_ev = [e for e in events if e["ph"] == "M"][0]
        self.assertEqual(meta_ev["name"], "process_name")
        self.assertEqual(meta_ev["args"]["name"], "sample.pdf (run 1)")
        pty_ev = [e for e in events if e.get("cat") == "pty"][0]
        self.assertEqual(pty_ev["ph"], "X")
        self.assertEqual(pty_ev["ts"], 0)
        self.assertEqual(pty_ev["dur"], 500)
        self.assertEqual(pty_ev["name"], "S02:j")
        app_x = [e for e in events if e.get("name") == "page_render"][0]
        self.assertEqual(app_x["ph"], "X")
        self.assertEqual(app_x["ts"], 50)
        self.assertEqual(app_x["dur"], 300)
        self.assertEqual(app_x["pid"], pty_ev["pid"])
        app_i = [e for e in events if e.get("name") == "key_j"][0]
        self.assertEqual(app_i["ph"], "i")
        self.assertEqual(app_i["ts"], 10)
        self.assertNotIn("dur", app_i)

    def test_trace_alignment_multi_run_zero_based_and_pids(self):
        pty_events = [
            {
                "run_id": 1, "doc": "docA.pdf", "scenario": "S01", "action": "startup",
                "ts_start_us": 5_000_000, "latency_us": 1000, "timed_out": False,
            },
            {
                "run_id": 2, "doc": "docA.pdf", "scenario": "S01", "action": "startup",
                "ts_start_us": 6_500_000, "latency_us": 900, "timed_out": False,
            },
            {
                "run_id": 1, "doc": "docB.pdf", "scenario": "S01", "action": "startup",
                "ts_start_us": 8_000_000, "latency_us": 1200, "timed_out": False,
            },
        ]
        app_traces = {
            "docA.pdf_run1": [{"ph": "X", "cat": "pdf", "name": "pdf.open", "ts_us": 10, "dur_us": 200}],
            "docA.pdf_run2": [{"ph": "X", "cat": "pdf", "name": "pdf.open", "ts_us": 15, "dur_us": 180}],
            "docB.pdf_run1": [{"ph": "X", "cat": "pdf", "name": "pdf.open", "ts_us": 25, "dur_us": 300}],
        }
        trace = bench_analyze.build_trace_events(pty_events, app_traces)
        events = trace["traceEvents"]
        metas = [e for e in events if e["ph"] == "M"]
        self.assertEqual(len(metas), 3)
        pids = {e["args"]["name"]: e["pid"] for e in metas}
        self.assertEqual(len(set(pids.values())), 3)

        app_evs = [e for e in events if e.get("cat") == "pdf"]
        by_pid = {e["pid"]: e for e in app_evs}
        self.assertEqual(by_pid[pids["docA.pdf (run 1)"]]["ts"], 10)
        self.assertEqual(by_pid[pids["docA.pdf (run 2)"]]["ts"], 1_500_015)
        self.assertEqual(by_pid[pids["docB.pdf (run 1)"]]["ts"], 3_000_025)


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
                    "ts_start_us": 1_000_000, "ts_sync_begin_us": 1_000_100, "ts_sync_end_us": 1_000_300,
                    "latency_us": 300, "ttfb_us": 100, "bytes_total": 100,
                    "sixel_bytes": 50, "ansi_bytes": 50, "timed_out": False,
                }),
                json.dumps({
                    "run_id": 1, "doc": "multitab", "scenario": "S11", "action": "multitab_startup",
                    "ts_start_us": 2_000_000, "ts_sync_begin_us": 2_000_050, "ts_sync_end_us": 2_000_150,
                    "latency_us": 150, "ttfb_us": 50, "bytes_total": 80,
                    "sixel_bytes": 40, "ansi_bytes": 40, "timed_out": False,
                }),
                json.dumps({
                    "run_id": 1, "doc": "ctrl_c_verify", "scenario": "S14", "action": "ctrl_c_startup",
                    "ts_start_us": 3_000_000, "ts_sync_begin_us": 3_000_050, "ts_sync_end_us": 3_000_150,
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
                        "rusage": {
                            "ru_utime_us": 1000, "ru_stime_us": 500, "ru_maxrss_kb": 12345,
                            "ru_minflt": 120, "ru_majflt": 2, "ru_nvcsw": 30, "ru_nivcsw": 4,
                        },
                        "proc_peak": {
                            "vm_hwm_kb": 12345, "vm_rss_kb": 12000, "pss_kb": 11000,
                            "rchar": 9000, "wchar": 4500, "read_bytes": 1024,
                        },
                        "proc_samples": [],
                    },
                    {
                        "run_id": 1,
                        "doc": "ctrl_c_verify",
                        "exit_code": 0,
                        "restore_verified": True,
                        "rusage": {"ru_utime_us": 100, "ru_stime_us": 50, "ru_maxrss_kb": 8000},
                        "proc_peak": {"vm_hwm_kb": 8000, "vm_rss_kb": 7800, "pss_kb": 7000},
                        "proc_samples": [],
                    },
                ]
            }))
            app_lines = [
                json.dumps({
                    "ph": "i", "cat": "mem", "name": "mem.snapshot", "ts_us": 10,
                    "args": {"label": "startup", "arena": 1000, "ordblks": 1, "hblks": 1, "hblkhd": 4096, "uordblks": 800, "fordblks": 200, "keepcost": 200},
                }),
                json.dumps({"ph": "X", "cat": "render", "name": "render.frame", "ts_us": 20, "dur_us": 120}),
                json.dumps({"ph": "X", "cat": "pdf", "name": "pdf.render_page_slice", "ts_us": 25, "dur_us": 50}),
                json.dumps({
                    "ph": "X", "cat": "sixel", "name": "sixel.quantize_lut", "ts_us": 80, "dur_us": 20,
                    "args": {"total_px": 1000, "bg_hits": 700, "lut_hits": 250, "lut_misses": 50},
                }),
                json.dumps({"ph": "X", "cat": "sixel", "name": "sixel.encode", "ts_us": 100, "dur_us": 30, "args": {"bytes": 400}}),
                json.dumps({"ph": "X", "cat": "sixel", "name": "sixel.fflush", "ts_us": 130, "dur_us": 2}),
                json.dumps({"ph": "X", "cat": "pdf", "name": "pdf.search_text", "ts_us": 140, "dur_us": 90, "args": {"hits": 3}}),
                json.dumps({"ph": "X", "cat": "pdf", "name": "pdf.get_toc", "ts_us": 240, "dur_us": 15, "args": {"items": 4}}),
                json.dumps({
                    "ph": "i", "cat": "mem", "name": "mem.snapshot", "ts_us": 260,
                    "args": {"label": "shutdown", "arena": 5000, "ordblks": 3, "hblks": 0, "hblkhd": 0, "uordblks": 1200, "fordblks": 3800, "keepcost": 100},
                }),
            ]
            (d / "app_trace_test.pdf_run1.jsonl").write_text("\n".join(app_lines) + "\n")

            summary = bench_analyze.analyze_bench_dir(d, bin_path=None)
            self.assertIn("documents", summary)
            self.assertIn("test.pdf", summary["documents"])
            self.assertNotIn("ctrl_c_verify", summary["documents"])
            self.assertNotIn("ctrlc", summary)
            self.assertIn("ctrl_c_verify", summary)
            self.assertIn("multitab", summary)
            self.assertIn("cpu_top25_self", summary)
            self.assertIn("cpu_top25_cum", summary)
            self.assertIn("heap_top25_inuse", summary)
            self.assertIn("heap_top25_alloc", summary)

            doc_sum = summary["documents"]["test.pdf"]
            for sp in ("render.frame", "pdf.render_page_slice", "sixel.quantize_lut", "sixel.encode", "sixel.fflush", "pdf.search_text", "pdf.get_toc"):
                self.assertIn(sp, doc_sum["internal_spans"])
            self.assertEqual(doc_sum["internal_spans"]["render.frame"]["p50"], 120.0)
            self.assertEqual(doc_sum["sixel_lut"]["total_px"], 1000)
            self.assertAlmostEqual(doc_sum["sixel_lut"]["hit_rate_pct"], 95.0, places=2)
            self.assertEqual(doc_sum["mallinfo2"]["delta"]["uordblks"], 400.0)
            self.assertEqual(doc_sum["mallinfo2"]["delta"]["arena"], 4000.0)
            self.assertEqual(doc_sum["os_metrics"]["ru_minflt"]["max"], 120.0)
            self.assertEqual(doc_sum["os_metrics"]["rchar"]["max"], 9000.0)
            self.assertEqual(doc_sum["os_metrics"]["read_bytes"]["max"], 1024.0)

            console = bench_analyze.format_console_summary(summary)
            self.assertIn("render.frame", console)
            self.assertIn("Sixel LUT", console)
            self.assertIn("mallinfo2 delta", console)
            self.assertIn("Ctrl+C Verify", console)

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
