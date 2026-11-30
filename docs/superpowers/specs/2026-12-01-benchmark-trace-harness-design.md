# Design Spec: Automated Input Benchmark & Full-Metric Trace Harness (`pdf-cli`)

**Date:** 2026-12-01
**Status:** Ready for Approval
**Target Repo:** `/home/aditya/pdf-cli`

---

## 1. Intent & Why

The user wants to systematically optimize `pdf-cli` across all subsystems (PDF loading/layout, MuPDF rendering, dark-mode pixel inversion, Sixel quantization/encoding, terminal I/O, search, TOC, and memory usage) using real-world heavy PDFs (including `~/Downloads/Book-1.pdf` at 78 MB and `~/Downloads/Unit-All.pdf` at 65 MB).

Before optimizing code blindly, we need an automated, deterministic harness that:
1. Simulates **every** supported user input and terminal interaction in a realistic PTY session.
2. Captures **every observable metric** across the PTY boundary, internal C23 application spans, memory/allocator counters, Linux `/proc` kernel I/O & RSS stats, and `gperftools` CPU/heap profiles.
3. Emits machine-readable logs, Chrome/Perfetto timelines, and regression-diffable baseline summaries without installing any new Arch packages.

---

## 2. Goals, Non-Goals, and Anti-Goals

### Goals
- **100% Input Coverage:** Simulate every keyboard shortcut, modifier sequence (CSI-u, `modifyOtherKeys`, SS3, Alt+N), mouse sequence (SGR `\033[<...M` and legacy X10 `\033[M...`), modal (`g`, `/`, `T`), multi-tab switch/close, zoom/pan, fit/dark toggles, `SIGWINCH` terminal resize (including mid-prompt), and clean shutdown (`q`, `Ctrl+C`).
- **Comprehensive Multi-Layer Telemetry:**
  - **External PTY Timing:** Exact input-to-sync-begin (`\033[?2026h`) and input-to-frame-complete (`\033[?2026l`) latencies, output byte counts (Sixel payload vs ANSI/OSC control traffic), effective PTY throughput, cold startup time, and shutdown time.
  - **Internal Trace Spans (`-DPDFCLI_TRACE`):** Nanosecond/microsecond spans around `pdf_open`, `update_tab_layout`, `ensure_page_bounds`, `render_frame`, `pdf_render_page_slice`, `draw_search_highlights`, `dark_invert`, `sixel_draw` (RGB conversion, `sixel_dither_initialize`, 15-bit LUT quantization, `sixel_encode`, `fflush`), `render_top_hud`, `pdf_get_toc`, `pdf_search_text`, and `malloc_trim`.
  - **Cache & Quantizer Counters:** Sixel 15-bit LUT background shortcut hits, LUT cache hits, LUT misses, palette color count, buffer high-water marks (`s_cbuf_cap`, `s_indexed_cap`), and visible pages rendered per frame.
  - **OS & Heap Telemetry:** `getrusage(RUSAGE_CHILDREN)` (`ru_utime`, `ru_stime`, `ru_maxrss`, `ru_minflt`, `ru_majflt`, `ru_nvcsw`, `ru_nivcsw`, `ru_inblock`, `ru_oublock`), `/proc/<pid>/status` & `/proc/<pid>/smaps_rollup` (`VmHWM`, `VmRSS`, `Pss`, `RssAnon`, `RssFile`), `/proc/<pid>/io` (`rchar`, `wchar`, `read_bytes`), and `mallinfo2()` snapshots (`uordblks`, `fordblks`, `hblkhd`, `arena`).
  - **Function-Level Hotspots (via `gperftools`):** Capture CPU (`CPUPROFILE`) and heap (`HEAPPROFILE`) profiles using already-installed `/usr/lib/libprofiler.so` and `/usr/lib/libtcmalloc_and_profiler.so`, parsed and symbolized in Python using `/usr/bin/nm` and `/usr/bin/addr2line`.
- **Zero Release Overhead:** All internal trace instrumentation compiles out completely (`((void)0)`) when `-DPDFCLI_TRACE` is not defined. `./pdf-cli` remains clean, stripped, and zero-overhead.
- **Strictness & Sanitizer Compatibility:** All new C23 code must pass `-std=c23 -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror`, GCC `-fanalyzer`, and Clangd/Clang-Tidy with 0 diagnostics.

### Non-Goals
- Benchmarking third-party terminal emulator GPU/CPU rendering speed (e.g., `foot` itself drawing pixels on Wayland); the PTY master drains output at full pipe speed to isolate `pdf-cli` + kernel PTY performance, while optionally supporting a realistic paced drain mode in the future.
- Replacing `./build.sh test` (unit/ASan/simulation correctness checks stay separate and fast).

### Anti-Goals
- **Installing new Arch packages** (explicitly disallowed; no `perf`, `pprof`, `hyperfine`, `strace`, or `valgrind` dependencies).
- **Heavy runtime overhead skewing measurements:** Detailed frame traces must use buffered I/O / in-memory batching and flush outside hot render loops (or on exit) so tracing itself does not distort frame timings.
- **Hardcoding user-home-only paths as mandatory:** Default benchmarks should gracefully accept CLI PDF arguments (`./build.sh bench ~/Downloads/Book-1.pdf ~/Downloads/Unit-All.pdf`) and fall back to a rich generated multi-page stress PDF if run without args or in CI.

---

## 3. Constraints

- **Allowed Toolchain (from `pacman -Q`):** `gcc` 16.2.1 (C23), `gperftools` 2.19.3 (`/usr/lib/libprofiler.so`, `/usr/lib/libtcmalloc_and_profiler.so`), `python` 3.14.10 (stdlib only — no third-party `pip` packages), `binutils` (`/usr/bin/nm`, `/usr/bin/addr2line`, `/usr/bin/readelf`), glibc 2.44 (`mallinfo2`, `clock_gettime`, `openpty`, `getrusage`).
- **C23 Strictness:** Every C file built via `./build.sh` compiles with `-std=c23 -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror`.
- **Existing Code Integrity:** Normal `./build.sh build` and `./build.sh test` behavior must remain unchanged.

---

## 4. Approaches Considered

### Approach A: Pure C23 PTY Simulator + `-DPDFCLI_TRACE` Instrumentation
- **Summary:** Build `tests/bench_sim.c` + compile-time `-DPDFCLI_TRACE` spans outputting JSONL + Chrome/Perfetto `trace.json` + Python summary/baseline comparison.
- **Tradeoff:** Zero external friction and exact per-input/per-stage breakdowns, but lacks function-level CPU/heap hotspots *inside* MuPDF (`fz_*`, `pdf_*`) and `libsixel`.

### Approach B: Uninstrumented PTY Driver + External System Profilers (`perf` + `gperftools` + `strace`)
- **Summary:** Leave `src/*.c` untouched and wrap the PTY child in `perf record`, `gperftools`, and `strace`.
- **Tradeoff:** Sees inside MuPDF/libsixel without touching C code, but requires installing `perf` and `strace` (violating the no-new-packages constraint), distorts timings via `strace`, and misses exact per-input/per-phase correlation.

### Approach C: Approach A + Integrated `gperftools` CPU/Heap Profiling & Symbolizer *(Selected)*
- **Summary:** Combine Approach A's deterministic C23 PTY simulator + zero-overhead-when-disabled `-DPDFCLI_TRACE` spans + `/proc`/`getrusage`/`mallinfo2` telemetry with `gperftools` (`libprofiler.so` / `libtcmalloc_and_profiler.so`) profiling parsed directly in Python via `/usr/bin/nm` and `/usr/bin/addr2line`.
- **Why Selected:** Meets every constraint with zero new packages, provides both macro/micro stage breakdowns *and* deep function-level MuPDF/libsixel hotspots, and keeps release `./pdf-cli` binaries untouched.

---

## 5. Architecture & Detailed Design

### 5.1 Directory & File Layout
- `include/trace.h` — Compile-time gated (`#ifdef PDFCLI_TRACE`) tracing macros, span IDs, event structs, and counter APIs. Compiles to no-ops when `PDFCLI_TRACE` is undefined.
- `src/trace.c` — Buffered JSONL + Perfetto `trace.json` writer, `mallinfo2()` sampler, and `atexit`/explicit flush logic (compiled in all builds or `#ifdef PDFCLI_TRACE` guarded so `main.c` links cleanly in both modes).
- `tests/bench_sim.c` — C23 PTY benchmark driver that launches the traced `pdf-cli-bench` binary, replays the exhaustive input suite, monitors PTY sync frames (`\033[?2026h` / `\033[?2026l`), samples `/proc/<pid>/*` & `getrusage`, and writes `pty_events.jsonl` + `os_metrics.json`.
- `tests/bench_analyze.py` — Python 3.14 (stdlib-only) orchestrator/analyzer:
  - Aggregates PTY latencies (`min`, `p50`, `p90`, `p95`, `p99`, `max`, `mean`, `stddev`) per input scenario and overall.
  - Joins internal `-DPDFCLI_TRACE` stage durations & Sixel LUT hit rates with PTY frames.
  - Parses `gperftools` binary `CPUPROFILE` (and optional `HEAPPROFILE`) files and resolves addresses via `nm`/`addr2line` on the unstripped `build/pdf-cli-bench` ELF binary to print Top Self-Time and Cumulative-Time hotspots across `pdf-cli`, `MuPDF`, and `libsixel`.
  - Merges internal spans into a single unified `trace.json` viewable in Perfetto (`ui.perfetto.dev`).
  - Saves snapshots and diffs against `build/bench/baseline.json` (or `--compare <run_dir>`).
- `build.sh` — Adds `./build.sh bench` subcommand.

---

### 5.2 Internal Instrumentation (`include/trace.h` & `src/trace.c`)

When compiled with `-DPDFCLI_TRACE` and invoked with env `PDFCLI_TRACE_FILE=<path>` (or optional `--trace <path>` in bench build):
- **Buffered Output:** Uses an in-memory buffer (e.g., 256 KB buffer flushed via `write()`/`fwrite()` when full or between frames after `term_sync_end()`) so trace I/O never sits inside `render_frame` or `sixel_draw` timings.
- **Span & Event Format (JSONL):** Each line is a compact JSON object with `ts_us` (monotonic offset from process start in microseconds), `dur_us` (for complete spans `X`), `cat`, `name`, and optional `args` (`page`, `zoom`, `fit`, `dark`, `w`, `h`, `bytes`, `lut_hits`, `lut_misses`, `bg_hits`, `colors`, `hits`, `uordblks`, `hblkhd`, etc.).
- **Exact Instrumented Points:**
  1. `src/main.c`:
     - `app.startup` (total init before event loop), `app.shutdown` (`term_restore` + `free_tab` + `sixel_free_buffers` + `malloc_trim`).
     - `input.read_key` (records `key` id and wait/parse duration).
     - `render.frame` (outer span) containing:
       - `layout.update_tab` (records `dirty`, `bounds_loaded` count, `page_count`, `total_h`).
       - `render.vpix_alloc` (only when `s_vpix` reallocates).
       - `render.vpix_clear`.
       - `render.pages` (records `pages_drawn` count; wraps `pdf_render_page_slice` calls).
       - `render.search_highlights` (records visible highlight count).
       - `render.dark_invert` (records pixel count inverted).
       - `render.sixel_draw` (inner spans inside `sixel.c`).
       - `render.top_hud`.
     - `modal.toc`, `modal.search`, `modal.page_jump` (outer modal interaction & action spans).
     - `mem.snapshot` (emitted on startup, after each scenario/tab-switch, after search, and before exit using `mallinfo2()`).
  2. `src/pdf.c`:
     - `pdf.open` (`fz_new_context`, `fz_open_document`, password check, page count).
     - `pdf.page_bounds` (`fz_load_page` + `fz_bound_page`).
     - `pdf.render_page_slice` (`fz_load_page`, `fz_new_draw_device`, `fz_run_page`, `fz_close_device` — plus slice dimensions `vw`, `vh`, `scale`).
     - `pdf.get_toc` (item count, duration).
     - `pdf.search_text` (query length, pages scanned, total hits, status, `malloc_trim` duration).
  3. `src/sixel.c`:
     - `sixel.convert_rgb` (only when stride/alpha conversion runs; records `comp`, `needs_conversion`).
     - `sixel.dither_init` (`sixel_dither_initialize` duration + `num_colors`).
     - `sixel.quantize_lut` (duration + `total_px`, `bg_hits`, `lut_hits`, `lut_misses`).
     - `sixel.encode` (`sixel_encode` duration + total encoded `sixel_bytes` counted inside `sixel_write_cb`).
     - `sixel.fflush` (`fflush(stdout)` duration — exposes PTY backpressure!).
  4. `src/term.c`:
     - `term.get_size` (duration + whether `ioctl` succeeded or OSC/fallback ran).
     - `term.read_key` (time spent in `poll` vs escape parsing).

---

### 5.3 Exhaustive PTY Input Simulation (`tests/bench_sim.c`)

`bench_sim` accepts `[--bin <path>] [--out-dir <dir>] [--runs <N>] [--mode full|quick] <pdf1> [pdf2 ...]`:

- **Execution Model (Per-PDF + Dedicated Multi-Tab Sub-Run):**
  - **Per-PDF Measurement Runs:** Runs `S01–S10` and `S12–S14` independently for **each** input PDF (e.g., `Book-1.pdf` and `Unit-All.pdf` each get full isolated latency, render, search, TOC, `VmHWM`/`rusage`, and `mallinfo2()` metrics without cross-document memory contamination).
  - **Dedicated Multi-Tab & Signal Sub-Run (`multitab`):** Launches `pdf-cli` with up to 10 tabs (using the provided PDFs, repeating/cycling paths up to `MAX_TABS = 10` if fewer than 10 are supplied) to execute `S11` (all tab-switch bindings + `Ctrl+W` closing) and a separate `Ctrl+C` shutdown verification, capturing multi-tab RSS scaling and tab-switch latency cleanly.

- **Scenario Pipeline** (all executed in a real `openpty` with configurable initial `winsize`, e.g., `160x48` / `1440x900` px):
  1. **S01 — Cold Startup & Initial Render:** Launch binary with PDF, measure `fork` -> first `\033[?2026l` frame complete.
  2. **S02 — Continuous Line Scroll (`j`/`k`/Arrows/SS3):** Burst of 30 `j`, 10 `k`, `KEY_DOWN` (`\033[B`), `KEY_UP` (`\033[A`), SS3 `\033OB`/`\033OA` — measures steady-state scroll frame latency across page boundaries.
  3. **S03 — Page-Step & Jump Scroll (`Space`/`d`/`PgDn`/`u`/`PgUp`/`n`/`p`/`Home`/`End`/`G`):** Step across pages, jump to end (`G`), jump to start (`Home`), page-forward (`n`/`J`), page-back (`p`/`N`/`K`).
  4. **S04 — Zoom & Horizontal Panning (`+`, `-`, `0`, `h`, `l`, Left/Right):** Zoom 100% -> 200% -> 300% (`+`), pan horizontally (`l`/`KEY_RIGHT`/`h`/`KEY_LEFT`), zoom out (`-`), reset (`0`).
  5. **S05 — Fit Mode & Dark Mode Toggles (`f`, `D`):** Toggle `f` (Fit Width -> Fit Page -> Fit Width), toggle `D` (Dark -> Light -> Dark), plus combined zoomed dark mode scroll.
  6. **S06 — Mouse Interaction (SGR & X10):** SGR wheel down/up (`\033[<65;40;20M`, `\033[<64;40;20M`), SGR left click on HUD Row 1 (`\033[<0;5;1M`) & viewport (`\033[<0;40;20M`), wheel on HUD Row 1, legacy X10 mouse sequence (`\033[M...`).
  7. **S07 — HUD & Refresh (`i`, `Esc`, `r`):** Toggle HUD off (`i`), toggle HUD on (`i`), dismiss with `Esc`, force refresh (`r`).
  8. **S08 — Page Jump Modal (`g`):** Open `g`, type target page (e.g., middle of document), backspace & retype, submit `\r`, plus `g` + `Esc` cancel.
  9. **S09 — Full-Document Text Search (`/` + `n`/`p`):** Open `/`, enter query (chosen to yield hits in real PDFs, e.g., `"the"` or `"a"`, or dynamic fallback), submit `\r` (measures full search scan + highlight render), cycle 5 hits (`n`) and 2 back (`p`), clear search (`/`, `\r`), cancel (`/`, `Esc`).
  10. **S10 — Table of Contents Modal (`T`):** Open `T` (if document has outline; safely skips navigation if empty while logging 0-item TOC check), navigate (`j`/`k`/`PgDn`/`G`/`g`), toggle `D` inside modal, jump via `\r` (and reopen + cancel with `Esc`).
  11. **S11 — Multi-Tab Switching & Closing (Dedicated Sub-Run):** With 10 tabs open, test `1`..`9`, `0`, `Ctrl+1`..`Ctrl+9` (CSI-u `\033[49;5u` and `modifyOtherKeys` `\033[27;5;49~`), `]`, `[`, `KEY_CTRL_TAB`, `KEY_CTRL_SHIFT_TAB` (`\033[Z`), mouse wheel on Row 1 HUD, mouse left click on Row 1 tab bar, and `Ctrl+W` tab close down to exit.
  12. **S12 — Terminal Resize (`SIGWINCH`):** `ioctl(master, TIOCSWINSZ, ...)` across `160x48` -> `80x24` -> `200x60` -> `120x36` during viewing, plus resize mid-prompt (`g` + `SIGWINCH` + `Esc`).
  13. **S13 — Rapid Held-Key Burst:** 50 back-to-back `j` inputs sent rapidly (testing coalescing / PTY write backpressure).
  14. **S14 — Clean Shutdown:** Send `q` (and `Ctrl+C` in the dedicated sub-run), verify `\033[?1049l` & `\033]111\007` restoration and exit status 0.

- **Exact Frame Sync Detection:**
  - `bench_sim` maintains a streaming state machine on PTY master reads scanning for `\033[?2026h` (sync begin) and `\033[?2026l` (sync end), recording timestamps (`clock_gettime(CLOCK_MONOTONIC)`), Sixel DCS sequence bytes (`\033Pq` ... `\033\\`), and total bytes per frame.
  - For inputs that intentionally do not redraw (e.g., `Esc` when HUD hidden, or `g` -> `Esc` on prompt), `bench_sim` verifies prompt/modal markers or bounded quiet timeout without hanging.
- **OS Sampling:**
  - Polls `/proc/<child_pid>/io`, `/proc/<child_pid>/status`, and `/proc/<child_pid>/smaps_rollup` at key scenario boundaries + reads `wait4(..., &rusage)` on exit.

---

### 5.4 `gperftools` Integration & Python Analyzer (`tests/bench_analyze.py`)

- **Build Modes in `./build.sh bench`:**
  - `pdf-cli-bench`: Built unstripped (`-O2 -g -fno-omit-frame-pointer -DPDFCLI_TRACE`) so `addr2line`/`nm` get full line numbers and inlined/static function names for `pdf-cli`, `MuPDF`, and `libsixel`.
  - **Three-Phase Execution (Zero Cross-Contamination):**
    1. **Clean Measurement Pass(es) (`N` runs, default 3):** Unpreloaded `pdf-cli-bench` so frame timings, `rusage`, `/proc`, and glibc `mallinfo2()` snapshots are completely unperturbed.
    2. **CPU Profiling Pass (`--profile`, default on):** Dedicated pass per PDF with `LD_PRELOAD=/usr/lib/libprofiler.so CPUPROFILE=<out>/cpu.prof CPUPROFILE_FREQUENCY=1000`.
    3. **Heap Profiling Pass (`--profile`, default on):** Dedicated pass per PDF with `LD_PRELOAD=/usr/lib/libtcmalloc_and_profiler.so HEAPPROFILE=<out>/heap` (with `stderr` redirected to `heap_stderr.log` so tcmalloc dump messages don't mix with PTY output). Keeping this separate from Pass 1 & 2 prevents `tcmalloc` from altering glibc `mallinfo2()` or CPU hotspots.
- **Python Profile Readers (stdlib only, no `pprof` needed):**
  - **CPU Profile Parser:** Parses `gperftools` 64-bit CPU profile binary format (5-word header `0, 3, 0, period_us, 0`, sample records `[count, depth, pc_0, ..., pc_{depth-1}]`, and `/proc/self/maps` text block), maps PCs to ELF offsets, and resolves function names + source lines via `/usr/bin/nm` and `/usr/bin/addr2line -e build/pdf-cli-bench -f -C -i`. Outputs ranked **Top 25 Self-Time** and **Top 25 Cumulative-Time** hotspots.
  - **Heap Profile Parser:** Parses `gperftools` text-format `.heap` dumps (`heap profile: inuse_objects: inuse_space: alloc_objects: alloc_space: ... @ 0x... 0x...` + `/proc/self/maps`), resolving callstack PCs via `nm`/`addr2line` to report **Top 25 Live (`inuse_space`)** and **Top 25 Total-Allocated (`alloc_space`)** callsite hotspots.
- **Unified Report & Baseline Diff (`build/bench/<timestamp>/`):**
  - Files generated per run:
    - `summary.json` — Complete structured metrics structured by `documents.<name>` (per-PDF scenario percentiles, bytes, OS `rusage`, `/proc` memory/IO, Sixel LUT stats, `mallinfo2` deltas, CPU hotspots, and heap hotspots) plus `multitab` (10-tab switching & `Ctrl+W`/`Ctrl+C` metrics).
    - `trace.json` — Chrome/Perfetto trace combining internal spans + PTY sync spans (`ui.perfetto.dev` compatible).
    - `pty_events.jsonl` & `app_trace.jsonl` — Raw timestamped event logs.
    - `cpu.prof`, `heap.*.heap`, `cpu_hotspots.txt`, and `heap_hotspots.txt` — Raw & symbolized CPU and heap profiles.
  - Console output prints a clean summary table + optional delta comparison (`--compare <path>` or auto-comparing against `build/bench/baseline.json`) highlighting regressions/improvements.

---

### 5.5 `./build.sh` CLI Interface

```text
./build.sh bench [options] [--] [pdf1 pdf2 ...]
  Options:
    --quick              Run 1 iteration with reduced scroll burst counts
    --runs N             Number of measurement iterations (default: 3)
    --profile            Also run gperftools CPU/heap profiling pass (default: on)
    --no-profile         Skip gperftools pass
    --save-baseline      Update build/bench/baseline.json with this run's summary
    --compare <file>     Compare against a specific summary.json (defaults to baseline.json if present)
```
If no PDFs are passed on the command line:
- Automatically uses `~/Downloads/Book-1.pdf` and `~/Downloads/Unit-All.pdf` if present, or falls back to generating a rich multi-page synthetic stress PDF in `/tmp`.

---

## 6. Left to the Builder
- Exact internal ring/write-buffer size for `src/trace.c` (e.g., 256 KB).
- Dynamic selection of a valid search query string for unknown PDFs (e.g., picking a common token or testing `"the"` / `"1"` / `"a"` so search benchmarks exercise real multi-hit pages).
- Formatting details of the terminal ASCII summary tables in `tests/bench_analyze.py`.
