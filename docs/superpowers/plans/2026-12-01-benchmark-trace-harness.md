# Benchmark & Trace Harness Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Build an automated PTY input benchmark and multi-layer trace/profiling harness (`./build.sh bench`) that simulates every `pdf-cli` user input on heavy PDFs and reports end-to-end latencies, internal phase breakdowns, Sixel LUT counters, OS/heap metrics, Perfetto timelines, and symbolized `gperftools` CPU/heap hotspots.

**Architecture:** A compile-time gated C23 trace subsystem (`include/trace.h`, `src/trace.c`) writes buffered JSONL spans and `mallinfo2()` snapshots when built with `-DPDFCLI_TRACE`. A C23 PTY driver (`tests/bench_sim.c`) replays all keyboard, mouse, modal, multi-tab, and `SIGWINCH` scenarios while measuring `\033[?2026h`..`\033[?2026l` frame boundaries and `/proc`/`rusage` stats, and a stdlib-only Python 3.14 analyzer (`tests/bench_analyze.py`) aggregates percentiles, merges Perfetto `trace.json`, and symbolizes `gperftools` `CPUPROFILE`/`.heap` dumps via `/usr/bin/nm` and `/usr/bin/addr2line`.

**Tech Stack:** C23 (`gcc` 16.2.1), `gperftools` 2.19.3 (`libprofiler.so`, `libtcmalloc_and_profiler.so`), `binutils` (`/usr/bin/nm`, `/usr/bin/addr2line`), Python 3.14 (stdlib only), Linux `openpty`/`/proc`/`getrusage`/`mallinfo2`.

**Spec:** [2026-12-01-benchmark-trace-harness-design.md](file:///home/aditya/pdf-cli/docs/superpowers/specs/2026-12-01-benchmark-trace-harness-design.md)

## Global Constraints

- **No new Arch packages:** Use only `gcc` 16.2.1, `gperftools` 2.19.3 (`/usr/lib/libprofiler.so`, `/usr/lib/libtcmalloc_and_profiler.so`), `python` 3.14.10 (stdlib only), `binutils` (`/usr/bin/nm`, `/usr/bin/addr2line`, `/usr/bin/readelf`), and glibc 2.44.
- **C23 strictness:** All C files compile with `-std=c23 -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror`, pass GCC `-fanalyzer`, and pass Clangd/Clang-Tidy with 0 diagnostics.
- **Zero release overhead:** When `-DPDFCLI_TRACE` is not defined, all trace hooks compile to `((void)0)` and `./pdf-cli` release builds + `./build.sh test` remain untouched.
- **Three-phase execution:** Clean unpreloaded measurement runs, separate `libprofiler.so` (`CPUPROFILE`) pass, and separate `libtcmalloc_and_profiler.so` (`HEAPPROFILE`, stderr redirected) pass so profilers never skew timing or glibc `mallinfo2()`.

## Review Focus

- Missing or non-existent `~/Downloads/*.pdf` -> `./build.sh bench` falls back to generating a valid multi-page synthetic PDF with outline and searchable text.
- PDF with empty Table of Contents (`T`) or zero search hits (`/`) -> `bench_sim` logs 0-item TOC / 0-hit search cleanly without hanging waiting for modal navigation.
- `PDFCLI_TRACE_FILE` unset or unwritable path -> `trace_init()` disables tracing silently and normal execution continues.
- Multiple `.heap` files emitted by `tcmalloc` (`heap.0001.heap`, `heap.0002.heap`) -> `bench_analyze.py` selects the highest-numbered exit `.heap` dump.
- Quotes or control bytes in PDF filenames/queries -> `trace.c` JSON-escapes all string fields before emitting JSONL.

---

### Task 1: Compile-Time Trace & Counter Subsystem

**Files:**
- Create: `include/trace.h`
- Create: `src/trace.c`
- Test: `tests/test_trace.c`

**Interfaces:**
- Produces (when `PDFCLI_TRACE` is defined):
  - `void trace_init(void);`
  - `void trace_shutdown(void);`
  - `uint64_t trace_now_us(void);`
  - `void trace_write_span(const char *cat, const char *name, uint64_t ts_us, uint64_t dur_us, const char *args_json_fmt, ...);`
  - `void trace_write_event(const char *cat, const char *name, const char *args_json_fmt, ...);`
  - `void trace_mem_snapshot(const char *label);`
  - `size_t trace_json_escape(const char *src, char *dst, size_t dst_size);`
  - Macros in `include/trace.h`: `TRACE_INIT()`, `TRACE_SHUTDOWN()`, `TRACE_SPAN_BEGIN(var)`, `TRACE_SPAN_END(var, cat, name, ...)`, `TRACE_EVENT(cat, name, ...)`, `TRACE_MEM_SNAPSHOT(label)` (all expand to `((void)0)` when `PDFCLI_TRACE` is undefined).

- [ ] **Step 1: Write the failing unit test `tests/test_trace.c`**

Write `tests/test_trace.c` testing:
1. `trace_json_escape` escapes `"`, `\`, `\n`, `\r`, `\t`, and control chars `< 0x20`.
2. When `PDFCLI_TRACE_FILE` is unset, `trace_init()`, `TRACE_SPAN_BEGIN/END`, `TRACE_MEM_SNAPSHOT`, and `trace_shutdown()` complete without error.
3. When `PDFCLI_TRACE_FILE` points to a temp path, emitting 1 span (`cat="pdf"`, `name="pdf.open"`), 1 `trace_mem_snapshot("startup")`, and >300 KB of events (forcing >256 KB buffer flush) produces valid JSON lines containing `"ts_us"`, `"dur_us"`, `"uordblks"`, and `"hblkhd"`.
4. Compiling a second translation unit without `-DPDFCLI_TRACE` using the same `TRACE_*` macros compiles with 0 warnings.

- [ ] **Step 2: Run test to verify it fails**

Run: `gcc -std=c23 -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror -DPDFCLI_TRACE -Iinclude tests/test_trace.c src/trace.c -o build/test_trace`
Expected: FAIL (`include/trace.h` and `src/trace.c` do not exist).

- [ ] **Step 3: Implement `include/trace.h` and `src/trace.c`**

- In `include/trace.h`, guard declarations with `#ifdef PDFCLI_TRACE` and provide `((void)0)` no-op macros in the `#else` branch.
- In `src/trace.c`, guard implementation with `#ifdef PDFCLI_TRACE` (with a `typedef int trace_unused_dummy_t;` in `#else` so ISO C23 never sees an empty translation unit). Use a static 256 KB `char` buffer, `clock_gettime(CLOCK_MONOTONIC, ...)` relative to init time, `vsnprintf` for `args` JSON, `mallinfo2()` for `trace_mem_snapshot`, and `atexit(trace_shutdown)` registered in `trace_init()`.

- [ ] **Step 4: Run tests (both traced and untraced) to verify they pass**

Run:
```bash
mkdir -p build
gcc -std=c23 -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror -DPDFCLI_TRACE -Iinclude tests/test_trace.c src/trace.c -o build/test_trace && ./build/test_trace
gcc -std=c23 -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror -Iinclude tests/test_trace.c src/trace.c -o build/test_trace_noop && ./build/test_trace_noop
```
Expected: Both PASS with 0 warnings and exit 0.

- [ ] **Step 5: Commit**

```bash
git add include/trace.h src/trace.c tests/test_trace.c
git commit -m "feat(trace): add compile-time gated C23 trace and mallinfo2 subsystem"
```

---

### Task 2: Instrument Core Subsystems (`pdf.c`, `sixel.c`, `term.c`, `main.c`)

**Files:**
- Modify: `src/pdf.c`
- Modify: `src/sixel.c`
- Modify: `src/term.c`
- Modify: `src/main.c`
- Modify: `build.sh` (add `src/trace.c` to `SRCS` list)

**Interfaces:**
- Consumes: `include/trace.h` macros (`TRACE_INIT`, `TRACE_SHUTDOWN`, `TRACE_SPAN_BEGIN`, `TRACE_SPAN_END`, `TRACE_EVENT`, `TRACE_MEM_SNAPSHOT`, `trace_json_escape`).

- [ ] **Step 1: Add trace spans & counters to `src/pdf.c`, `src/sixel.c`, `src/term.c`, and `src/main.c`**

- `src/pdf.c`:
  - `pdf_open`: span `pdf.open` (`"page_count":%d`).
  - `pdf_page_bounds`: span `pdf.page_bounds` (`"page":%d`).
  - `pdf_render_page_slice`: span `pdf.render_page_slice` (`"page":%d,"vw":%d,"vh":%d,"scale":%.3f`).
  - `pdf_get_toc`: span `pdf.get_toc` (`"items":%zu`).
  - `pdf_search_text`: span `pdf.search_text` (`"pages_scanned":%d,"hits":%zu,"status":%d`) + inner span `pdf.search_trim` around `malloc_trim(0)`.
- `src/sixel.c`:
  - Track `sixel_bytes` via a struct passed in `sixel_write_cb`'s `priv` (`FILE *fp; size_t bytes;`).
  - Spans inside `sixel_draw`: `sixel.convert_rgb` (`"comp":%zu`), `sixel.dither_init` (`"colors":%d`), `sixel.quantize_lut` (`"total_px":%zu,"bg_hits":%zu,"lut_hits":%zu,"lut_misses":%zu`), `sixel.encode` (`"bytes":%zu`), and `sixel.fflush`.
- `src/term.c`:
  - `term_get_size`: span `term.get_size` (`"cols":%d,"rows":%d,"px_w":%d,"px_h":%d`).
  - `term_read_key`: span `term.read_key` (`"key":%d`).
- `src/main.c`:
  - Call `TRACE_INIT()` at start of `main()`, `TRACE_MEM_SNAPSHOT("startup")` after opening tabs, `TRACE_MEM_SNAPSHOT("shutdown")` + `TRACE_SHUTDOWN()` at exit.
  - Instrument `render_frame` (`render.frame`, `layout.update_tab`, `render.vpix_alloc`, `render.vpix_clear`, `render.pages` with `pages_drawn`, `render.search_highlights`, `render.dark_invert`, `render.top_hud`), `show_toc_modal`, `show_search_prompt`, `show_page_jump_prompt`, `input.read_key`, and `app.shutdown`.
- `build.sh`: Add `src/trace.c` to `SRCS` and `compile_commands.json`.

- [ ] **Step 2: Write verification check and run traced + untraced builds**

Run:
1. `./build.sh test` (verifies release build, unit tests, ASan/UBSan, PTY simulation, GCC `-fanalyzer`, and Clangd all pass cleanly with 0 warnings).
2. Compile `build/pdf-cli-bench` with `-O2 -g -fno-omit-frame-pointer -DPDFCLI_TRACE` and run a quick PTY smoke check with `PDFCLI_TRACE_FILE=/tmp/smoke_trace.jsonl`, verifying valid JSONL lines for `pdf.open`, `render.frame`, `sixel.quantize_lut`, `sixel.encode`, and `mem.snapshot`.

- [ ] **Step 3: Commit**

```bash
git add src/pdf.c src/sixel.c src/term.c src/main.c build.sh
git commit -m "feat(trace): instrument pdf, sixel, term, and main viewer loops"
```

---

### Task 3: Comprehensive PTY Benchmark Driver (`tests/bench_sim.c`)

**Files:**
- Create: `tests/bench_sim.c`
- Test: Run `build/bench_sim` against a generated multi-page PDF with `--mode quick --runs 1`.

**Interfaces:**
- CLI: `bench_sim [--bin <path>] [--out-dir <dir>] [--runs <N>] [--mode full|quick] [--multitab-only] [--no-trace] <pdf1> [pdf2 ...]`
- Produces in `<out-dir>`:
  - `pty_events.jsonl`: one JSON object per input/scenario event (`run_id`, `doc`, `scenario`, `action`, `ts_start_us`, `ts_sync_begin_us`, `ts_sync_end_us`, `latency_us`, `ttfb_us`, `bytes_total`, `sixel_bytes`, `ansi_bytes`, `timed_out`).
  - `os_metrics.json`: per-run `rusage` (`ru_utime_us`, `ru_stime_us`, `ru_maxrss_kb`, `ru_minflt`, `ru_majflt`, `ru_nvcsw`, `ru_nivcsw`, `ru_inblock`, `ru_oublock`) and `/proc/<pid>` samples (`vm_hwm_kb`, `vm_rss_kb`, `pss_kb`, `rss_anon_kb`, `rss_file_kb`, `rchar`, `wchar`, `read_bytes`).

- [ ] **Step 1: Write `tests/bench_sim.c` PTY sync parser and scenario runner**

Implement:
1. Streaming PTY reader tracking `\033[?2026h` (sync begin), `\033[?2026l` (sync end), and `\033Pq`..`\033\\` (Sixel DCS byte counting) with monotonic microsecond timestamps.
2. `/proc/<pid>/{status,smaps_rollup,io}` sampler helper + `wait4(..., &ru)` collector.
3. Per-PDF scenario runner executing **S01–S10** and **S12–S14** (handling 0-item TOC and 0-hit search gracefully without hanging).
4. Dedicated `multitab` runner opening up to `MAX_TABS = 10` tabs (cycling args if `< 10` PDFs) to exercise **S11** (`1..9`, `0`, `Ctrl+1..9` CSI-u & `modifyOtherKeys`, `]`, `[`, `Ctrl+Tab`, `Ctrl+Shift+Tab`, Row 1 HUD mouse wheel/click, `Ctrl+W`) plus a separate `Ctrl+C` shutdown verification.
5. `PDFCLI_TRACE_FILE` per-run forwarding (unless `--no-trace`).

- [ ] **Step 2: Compile and run `bench_sim` smoke test**

Run:
```bash
gcc -std=c23 -O2 -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror tests/bench_sim.c -o build/bench_sim -lutil
```
Generate a 4-page test PDF (with TOC and text) using a short inline script or test helper, run `./build/bench_sim --bin build/pdf-cli-bench --out-dir /tmp/bench_smoke --runs 1 --mode quick /tmp/bench_smoke.pdf`, and verify `pty_events.jsonl`, `os_metrics.json`, and `app_trace_*.jsonl` exist and parse cleanly as JSON.

- [ ] **Step 3: Commit**

```bash
git add tests/bench_sim.c
git commit -m "feat(bench): add exhaustive C23 PTY benchmark and OS telemetry driver"
```

---

### Task 4: Python Analyzer, `gperftools` Symbolizer & Baseline Diff (`tests/bench_analyze.py`)

**Files:**
- Create: `tests/bench_analyze.py`
- Test: `tests/test_bench_analyze.py`

**Interfaces:**
- CLI: `python3 tests/bench_analyze.py --bench-dir <dir> --bin <path> [--save-baseline <path>] [--compare <path>]`
- Consumes: `pty_events.jsonl`, `os_metrics.json`, `app_trace_*.jsonl`, `cpu_*.prof`, `heap_*.heap` produced by `bench_sim` / `build.sh bench`.
- Produces in `<bench-dir>`:
  - `summary.json` (`documents.<name>`, `multitab`, `cpu_hotspots`, `heap_hotspots`)
  - `trace.json` (merged Chrome/Perfetto trace events)
  - `cpu_hotspots.txt`, `heap_hotspots.txt`
  - Formatted console report + baseline delta table.

- [ ] **Step 1: Write failing unit tests `tests/test_bench_analyze.py`**

Test using `unittest`:
1. Percentile calculation (`min`, `p50`, `p90`, `p95`, `p99`, `max`, `mean`, `stddev`).
2. `gperftools` 64-bit `CPUPROFILE` binary parser on a synthetic byte buffer (`0, 3, 0, period_us, 0`, two stack samples, `[0, 1, 0]`, and `/proc/self/maps` text) verifying self and cumulative sample counts.
3. `gperftools` `.heap` text parser on a real sample dump (`heap profile: ... @ 0x...` + `MAPPED_LIBRARIES`) verifying `inuse_space` and `alloc_space` aggregation.
4. `trace.json` generation merging PTY and app spans into valid Chrome Trace Event format (`{"traceEvents": [...]}`).
5. Baseline diffing showing positive/negative percentage deltas.

- [ ] **Step 2: Run tests to verify they fail**

Run: `python3 -m unittest tests/test_bench_analyze.py -v`
Expected: FAIL (`ModuleNotFoundError: No module named 'bench_analyze'`).

- [ ] **Step 3: Implement `tests/bench_analyze.py`**

Implement stdlib-only parser/aggregator:
- PTY & app trace joiner + percentile stats.
- `CPUPROFILE` binary parser + `HEAPPROFILE` (selecting highest-numbered `*.heap` file per target) text parser + batch symbolization via `/usr/bin/nm` and `/usr/bin/addr2line -e <bin> -f -C -i`.
- Unified `trace.json` writer, `summary.json` writer, baseline comparison printer, and ASCII summary tables.

- [ ] **Step 4: Run tests to verify they pass**

Run: `python3 -m unittest tests/test_bench_analyze.py -v`
Expected: All unit tests PASS.

- [ ] **Step 5: Commit**

```bash
git add tests/bench_analyze.py tests/test_bench_analyze.py
git commit -m "feat(bench): add Python analyzer, gperftools symbolizer, and baseline diff"
```

---

### Task 5: `./build.sh bench` Orchestration & Full Verification

**Files:**
- Modify: `build.sh`

**Interfaces:**
- CLI: `./build.sh bench [--quick] [--runs N] [--profile|--no-profile] [--save-baseline] [--compare <file>] [--] [pdf1 pdf2 ...]`

- [ ] **Step 1: Add `do_bench()` and lint updates to `build.sh`**

1. Build unstripped `build/pdf-cli-bench` (`-O2 -g -fno-omit-frame-pointer -DPDFCLI_TRACE`) and `build/bench_sim`.
2. Resolve input PDFs: use CLI args if given, else `~/Downloads/Book-1.pdf` and `~/Downloads/Unit-All.pdf` if present, else generate a multi-page synthetic stress PDF in `build/bench/synthetic_stress.pdf` via Python.
3. Run Pass 1 (`bench_sim` unpreloaded for `N` runs), Pass 2 (`LD_PRELOAD=/usr/lib/libprofiler.so CPUPROFILE=...`), Pass 3 (`LD_PRELOAD=/usr/lib/libtcmalloc_and_profiler.so HEAPPROFILE=...` with `stderr` redirected to `heap_stderr.log`), then run `python3 tests/bench_analyze.py`.
4. Add `tests/bench_sim.c` and `tests/test_trace.c` to `do_lint()` (GCC `-fanalyzer` + Clangd).

- [ ] **Step 2: Run full end-to-end verification**

Run:
1. `./build.sh test` (all unit tests, ASan/UBSan, PTY simulation, GCC `-fanalyzer`, Clangd pass with 0 errors/warnings).
2. `python3 -m unittest tests/test_bench_analyze.py -v` (passes).
3. `./build.sh bench --quick --runs 1` on `~/Downloads/Book-1.pdf` and `~/Downloads/Unit-All.pdf` (verifies `summary.json`, `trace.json`, `cpu_hotspots.txt`, `heap_hotspots.txt`, `pty_events.jsonl`, and `os_metrics.json` are generated cleanly).

- [ ] **Step 3: Commit**

```bash
git add build.sh
git commit -m "feat(build): wire ./build.sh bench orchestration and lint coverage"
```
