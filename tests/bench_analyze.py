#!/usr/bin/env python3
"""Analyzer, gperftools symbolizer, Chrome trace merger, and baseline diff for pdf-cli benchmarks."""

from __future__ import annotations

import argparse
import bisect
from collections import defaultdict
import json
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
from typing import Any


PROC_MAP_RE = re.compile(
    r"^([0-9a-fA-F]+)-([0-9a-fA-F]+)\s+(\S+)\s+([0-9a-fA-F]+)\s+\S+\s+\S+(?:\s+(.*))?$"
)
HEAP_HEADER_RE = re.compile(
    r"^heap profile:\s*(\d+):\s*(\d+)\s*\[\s*(\d+):\s*(\d+)\s*\]"
)
HEAP_SAMPLE_RE = re.compile(
    r"^\s*(\d+):\s*(\d+)\s*\[\s*(\d+):\s*(\d+)\s*\]\s*@\s*(.*)$"
)
HEAP_FILE_NUM_RE = re.compile(r"^(.*)\.(\d+)\.heap$")


def compute_stats(values: list[float | int]) -> dict[str, Any]:
    """Compute count, min, percentiles (p50, p90, p95, p99), max, mean, and stddev."""
    n = len(values)
    if n == 0:
        return {
            "count": 0,
            "min": 0.0,
            "p50": 0.0,
            "p90": 0.0,
            "p95": 0.0,
            "p99": 0.0,
            "max": 0.0,
            "mean": 0.0,
            "stddev": 0.0,
        }

    s = sorted(float(v) for v in values)

    def percentile(p: float) -> float:
        if n == 1:
            return s[0]
        pos = (p / 100.0) * (n - 1)
        lo = math.floor(pos)
        hi = math.ceil(pos)
        if lo == hi:
            return s[lo]
        return s[lo] + (s[hi] - s[lo]) * (pos - lo)

    mean = sum(s) / n
    variance = sum((x - mean) ** 2 for x in s) / n
    return {
        "count": n,
        "min": s[0],
        "p50": percentile(50.0),
        "p90": percentile(90.0),
        "p95": percentile(95.0),
        "p99": percentile(99.0),
        "max": s[-1],
        "mean": mean,
        "stddev": math.sqrt(variance),
    }


def parse_proc_maps(text: str) -> list[dict[str, Any]]:
    """Parse /proc/self/maps text into a list of mapping dicts."""
    maps: list[dict[str, Any]] = []
    for line in text.splitlines():
        line = line.strip()
        if not line:
            continue
        m = PROC_MAP_RE.match(line)
        if not m:
            continue
        maps.append(
            {
                "start": int(m.group(1), 16),
                "end": int(m.group(2), 16),
                "perms": m.group(3),
                "offset": int(m.group(4), 16),
                "path": (m.group(5) or "").strip(),
            }
        )
    return maps


def _is_allocator_lib(path: str) -> bool:
    """Return True if path belongs to libtcmalloc or libprofiler."""
    if not path:
        return False
    base = os.path.basename(path).lower()
    return "tcmalloc" in base or "libprofiler" in base


def _build_map_index(maps: list[dict[str, Any]]) -> tuple[list[dict[str, Any]], list[int]]:
    """Pre-index memory mappings sorted by start address for binary search."""
    sorted_maps = sorted(maps, key=lambda m: (m["start"], m["end"]))
    starts = [m["start"] for m in sorted_maps]
    return sorted_maps, starts


def _lookup_map(
    pc: int, sorted_maps: list[dict[str, Any]], starts: list[int]
) -> dict[str, Any] | None:
    """Find the memory mapping containing pc using bisect."""
    if not sorted_maps:
        return None
    idx = bisect.bisect_right(starts, pc) - 1
    if idx >= 0:
        m = sorted_maps[idx]
        if m["start"] <= pc < m["end"]:
            return m
    return None


def parse_cpu_profile(data: bytes) -> dict[str, Any]:
    """Parse a 64-bit gperftools CPUPROFILE binary buffer."""
    if len(data) < 40:
        return {
            "period_us": 0,
            "total_samples": 0,
            "samples": [],
            "self_counts": {},
            "cum_counts": {},
            "maps": [],
        }

    _h0, _h1, _h2, period_us, _h4 = struct.unpack_from("<QQQQQ", data, 0)
    offset = 40
    total_samples = 0
    samples: list[tuple[int, tuple[int, ...]]] = []
    self_counts: dict[int, int] = defaultdict(int)
    cum_counts: dict[int, int] = defaultdict(int)

    while offset + 16 <= len(data):
        count, depth = struct.unpack_from("<QQ", data, offset)
        offset += 16
        if count == 0 and depth == 1:
            if offset + 8 <= len(data):
                (pc0,) = struct.unpack_from("<Q", data, offset)
                offset += 8
                if pc0 == 0:
                    break
            else:
                break
        if depth == 0 or offset + depth * 8 > len(data):
            break
        pcs = struct.unpack_from(f"<{depth}Q", data, offset)
        offset += depth * 8
        total_samples += count
        samples.append((count, pcs))
        self_counts[pcs[0]] += count
        for pc in set(pcs):
            cum_counts[pc] += count

    maps_text = data[offset:].decode("utf-8", errors="replace")
    maps = parse_proc_maps(maps_text)
    return {
        "period_us": period_us,
        "total_samples": total_samples,
        "samples": samples,
        "self_counts": dict(self_counts),
        "cum_counts": dict(cum_counts),
        "maps": maps,
    }


def select_latest_heap_files(bench_dir: Path) -> list[Path]:
    """Select the highest-numbered .heap file per target/prefix in bench_dir."""
    grouped: dict[str, tuple[int, Path]] = {}
    unnumbered: list[Path] = []
    for p in sorted(bench_dir.glob("*.heap")):
        m = HEAP_FILE_NUM_RE.match(p.name)
        if m:
            prefix = m.group(1)
            seq = int(m.group(2))
            prev = grouped.get(prefix)
            if prev is None or seq > prev[0]:
                grouped[prefix] = (seq, p)
        else:
            unnumbered.append(p)
    result = [pair[1] for pair in grouped.values()] + unnumbered
    return sorted(result)


def parse_heap_profile(text: str) -> dict[str, Any]:
    """Parse a gperftools text-format .heap profile dump."""
    parts = text.split("MAPPED_LIBRARIES:", 1)
    body = parts[0]
    maps = parse_proc_maps(parts[1]) if len(parts) > 1 else []
    sorted_maps, map_starts = _build_map_index(maps)

    total_inuse_obj = 0
    total_inuse_bytes = 0
    total_alloc_obj = 0
    total_alloc_bytes = 0
    has_header = False

    self_inuse_bytes: dict[int, int] = defaultdict(int)
    self_inuse_obj: dict[int, int] = defaultdict(int)
    self_alloc_bytes: dict[int, int] = defaultdict(int)
    self_alloc_obj: dict[int, int] = defaultdict(int)

    cum_inuse_bytes: dict[int, int] = defaultdict(int)
    cum_inuse_obj: dict[int, int] = defaultdict(int)
    cum_alloc_bytes: dict[int, int] = defaultdict(int)
    cum_alloc_obj: dict[int, int] = defaultdict(int)

    samples: list[dict[str, Any]] = []

    sum_inuse_obj = 0
    sum_inuse_bytes = 0
    sum_alloc_obj = 0
    sum_alloc_bytes = 0

    for line in body.splitlines():
        hm = HEAP_HEADER_RE.match(line.strip())
        if hm:
            total_inuse_obj = int(hm.group(1))
            total_inuse_bytes = int(hm.group(2))
            total_alloc_obj = int(hm.group(3))
            total_alloc_bytes = int(hm.group(4))
            has_header = True
            continue

        sm = HEAP_SAMPLE_RE.match(line)
        if not sm:
            continue
        inuse_obj = int(sm.group(1))
        inuse_bytes = int(sm.group(2))
        alloc_obj = int(sm.group(3))
        alloc_bytes = int(sm.group(4))
        addrs_str = sm.group(5)

        pcs: list[int] = []
        for tok in addrs_str.split():
            if tok.startswith("0x") or tok.startswith("0X"):
                try:
                    pcs.append(int(tok, 16))
                except ValueError:
                    pass
        if not pcs:
            continue

        sum_inuse_obj += inuse_obj
        sum_inuse_bytes += inuse_bytes
        sum_alloc_obj += alloc_obj
        sum_alloc_bytes += alloc_bytes

        # Skip leading allocator/profiler frames (libtcmalloc*, libprofiler*)
        start_idx = 0
        while start_idx < len(pcs):
            m = _lookup_map(pcs[start_idx], sorted_maps, map_starts)
            if m is not None and _is_allocator_lib(m["path"]):
                start_idx += 1
            else:
                break
        effective_pcs = pcs[start_idx:] if start_idx < len(pcs) else pcs
        leaf = effective_pcs[0]

        samples.append(
            {
                "inuse_objects": inuse_obj,
                "inuse_bytes": inuse_bytes,
                "alloc_objects": alloc_obj,
                "alloc_bytes": alloc_bytes,
                "pcs": effective_pcs,
                "leaf": leaf,
            }
        )

        self_inuse_obj[leaf] += inuse_obj
        self_inuse_bytes[leaf] += inuse_bytes
        self_alloc_obj[leaf] += alloc_obj
        self_alloc_bytes[leaf] += alloc_bytes

        for pc in set(effective_pcs):
            cum_inuse_obj[pc] += inuse_obj
            cum_inuse_bytes[pc] += inuse_bytes
            cum_alloc_obj[pc] += alloc_obj
            cum_alloc_bytes[pc] += alloc_bytes

    if not has_header:
        total_inuse_obj = sum_inuse_obj
        total_inuse_bytes = sum_inuse_bytes
        total_alloc_obj = sum_alloc_obj
        total_alloc_bytes = sum_alloc_bytes

    return {
        "total_inuse_objects": total_inuse_obj,
        "total_inuse_bytes": total_inuse_bytes,
        "total_alloc_objects": total_alloc_obj,
        "total_alloc_bytes": total_alloc_bytes,
        "samples": samples,
        "self_inuse_objects": dict(self_inuse_obj),
        "self_inuse_bytes": dict(self_inuse_bytes),
        "self_alloc_objects": dict(self_alloc_obj),
        "self_alloc_bytes": dict(self_alloc_bytes),
        "cum_inuse_objects": dict(cum_inuse_obj),
        "cum_inuse_bytes": dict(cum_inuse_bytes),
        "cum_alloc_objects": dict(cum_alloc_obj),
        "cum_alloc_bytes": dict(cum_alloc_bytes),
        "maps": maps,
    }


class Symbolizer:
    """Batch symbolizer using /usr/bin/nm and /usr/bin/addr2line with PIE/ASLR offset handling."""

    def __init__(self, bin_path: Path | None) -> None:
        self.bin_path = bin_path if (bin_path and bin_path.is_file()) else None
        self.nm_addrs: list[int] = []
        self.nm_names: list[str] = []
        self.is_pie = True
        if self.bin_path is not None:
            self._load_nm()

    def _load_nm(self) -> None:
        assert self.bin_path is not None
        nm_bin = "/usr/bin/nm" if Path("/usr/bin/nm").exists() else "nm"
        try:
            proc = subprocess.run(
                [nm_bin, "-n", "-C", str(self.bin_path)],
                capture_output=True,
                text=True,
                timeout=30,
                check=False,
            )
        except OSError:
            return
        if proc.returncode != 0:
            return
        for line in proc.stdout.splitlines():
            parts = line.split(None, 2)
            if len(parts) < 3:
                continue
            addr_str, _sym_type, sym_name = parts
            try:
                addr = int(addr_str, 16)
            except ValueError:
                continue
            self.nm_addrs.append(addr)
            self.nm_names.append(sym_name)
        if self.nm_addrs:
            # Non-PIE x86_64 binaries typically start at 0x400000
            self.is_pie = self.nm_addrs[0] < 0x400000

    def _nm_lookup(self, rel_addr: int) -> str | None:
        if not self.nm_addrs:
            return None
        idx = bisect.bisect_right(self.nm_addrs, rel_addr) - 1
        if idx >= 0:
            return self.nm_names[idx]
        return None

    def _find_mapping(self, pc: int, maps: list[dict[str, Any]]) -> dict[str, Any] | None:
        sorted_maps, starts = _build_map_index(maps)
        return _lookup_map(pc, sorted_maps, starts)

    def _is_target_binary(self, map_path: str) -> bool:
        if not map_path or self.bin_path is None:
            return False
        if map_path == str(self.bin_path):
            return True
        if os.path.basename(map_path) == self.bin_path.name:
            return True
        try:
            return os.path.realpath(map_path) == os.path.realpath(self.bin_path)
        except OSError:
            return False

    def symbolize_batch(
        self, pcs: list[int], maps: list[dict[str, Any]]
    ) -> dict[int, dict[str, Any]]:
        """Symbolize a batch of runtime PCs given /proc/self/maps."""
        result: dict[int, dict[str, Any]] = {}
        bin_queries: list[tuple[int, int]] = []  # (pc, elf_addr)
        sorted_maps, map_starts = _build_map_index(maps)

        for pc in pcs:
            m = _lookup_map(pc, sorted_maps, map_starts)
            if m is None:
                result[pc] = {"function": f"0x{pc:x}", "file": "", "line": 0}
                continue
            m_path = m["path"]
            if self.bin_path is not None and self._is_target_binary(m_path):
                elf_addr = (pc - m["start"] + m["offset"]) if self.is_pie else pc
                bin_queries.append((pc, elf_addr))
            else:
                label = os.path.basename(m_path) if m_path else "[anon]"
                rel = pc - m["start"] + m["offset"]
                result[pc] = {"function": f"{label}+0x{rel:x}", "file": m_path, "line": 0}

        if bin_queries and self.bin_path is not None:
            a2l_map = self._run_addr2line([ea for _, ea in bin_queries])
            for pc, elf_addr in bin_queries:
                frames = a2l_map.get(elf_addr)
                if frames and frames[0]["function"] != "??":
                    result[pc] = frames[0]
                else:
                    nm_name = self._nm_lookup(elf_addr)
                    result[pc] = {
                        "function": nm_name if nm_name else f"{self.bin_path.name}+0x{elf_addr:x}",
                        "file": "",
                        "line": 0,
                    }

        return result

    def _run_addr2line(self, elf_addrs: list[int]) -> dict[int, list[dict[str, Any]]]:
        assert self.bin_path is not None
        a2l_bin = "/usr/bin/addr2line" if Path("/usr/bin/addr2line").exists() else "addr2line"
        unique_addrs = sorted(set(elf_addrs))
        stdin_data = "\n".join(f"0x{a:x}" for a in unique_addrs) + "\n"
        try:
            proc = subprocess.run(
                [a2l_bin, "-a", "-e", str(self.bin_path), "-f", "-C", "-i"],
                input=stdin_data,
                capture_output=True,
                text=True,
                timeout=30,
                check=False,
            )
        except OSError:
            return {}
        if proc.returncode != 0:
            return {}

        out: dict[int, list[dict[str, Any]]] = {}
        cur_addr: int | None = None
        pending_func: str | None = None

        for raw_line in proc.stdout.splitlines():
            line = raw_line.strip()
            if line.startswith("0x"):
                try:
                    cur_addr = int(line, 16)
                    out[cur_addr] = []
                    pending_func = None
                    continue
                except ValueError:
                    pass
            if cur_addr is None:
                continue
            if pending_func is None:
                pending_func = line
            else:
                file_path, line_no = _split_file_line(line)
                out[cur_addr].append(
                    {"function": pending_func, "file": file_path, "line": line_no}
                )
                pending_func = None
        return out


def _split_file_line(loc: str) -> tuple[str, int]:
    if ":" not in loc:
        return ("" if loc == "??" else loc), 0
    file_part, line_part = loc.rsplit(":", 1)
    if file_part == "??":
        file_part = ""
    # Strip optional discriminator like "123 (discriminator 1)"
    line_num_str = line_part.split()[0] if line_part else "0"
    try:
        return file_part, int(line_num_str)
    except ValueError:
        return file_part, 0


def _format_location(file_path: str, line_no: int) -> str:
    if not file_path or file_path == "??":
        return ""
    if line_no > 0:
        return f" ({file_path}:{line_no})"
    return f" ({file_path})"


def parse_app_trace_label(label: str) -> tuple[str, int]:
    """Extract (doc, run_id) from an app_trace_<doc>_run<id> filename stem."""
    m = re.match(r"^(.*)_run(\d+)$", label)
    if m:
        doc = m.group(1)
        run_id = int(m.group(2))
    else:
        doc = label
        run_id = 1
    if doc == "ctrlc":
        doc = "ctrl_c_verify"
    return doc, run_id


def load_jsonl(path: Path) -> list[dict[str, Any]]:
    """Load newline-delimited JSON records from path."""
    records: list[dict[str, Any]] = []
    if not path.is_file():
        return records
    with path.open("r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                records.append(json.loads(line))
            except json.JSONDecodeError:
                continue
    return records


def build_trace_events(
    pty_events: list[dict[str, Any]],
    app_traces: dict[str, list[dict[str, Any]]],
) -> dict[str, Any]:
    """Merge PTY events and app_trace_*.jsonl events into aligned Chrome Trace Event format."""
    events: list[dict[str, Any]] = []

    t0 = min((int(ev.get("ts_start_us", 0)) for ev in pty_events if "ts_start_us" in ev), default=0)

    run_start_us: dict[tuple[str, int], int] = {}
    pid_map: dict[tuple[str, int], int] = {}

    def ensure_pid(key: tuple[str, int]) -> int:
        if key not in pid_map:
            pid_map[key] = len(pid_map) + 1
        return pid_map[key]

    for ev in pty_events:
        doc = str(ev.get("doc", "unknown"))
        run_id = int(ev.get("run_id", 1))
        key = (doc, run_id)
        ensure_pid(key)
        ts_start = int(ev.get("ts_start_us", 0))
        if key not in run_start_us:
            run_start_us[key] = ts_start
        elif ev.get("scenario") == "S01" or ev.get("action") in (
            "startup",
            "multitab_startup",
            "ctrl_c_startup",
        ):
            run_start_us[key] = ts_start
        elif ts_start < run_start_us[key]:
            run_start_us[key] = ts_start

    parsed_app_traces: list[tuple[tuple[str, int], list[dict[str, Any]]]] = []
    for label, records in sorted(app_traces.items()):
        key = parse_app_trace_label(label)
        ensure_pid(key)
        parsed_app_traces.append((key, records))

    # Chrome Trace metadata events ("ph": "M") per (doc, run_id)
    for (doc, run_id), pid in pid_map.items():
        events.append(
            {
                "ph": "M",
                "pid": pid,
                "tid": 0,
                "name": "process_name",
                "args": {"name": f"{doc} (run {run_id})"},
            }
        )

    for ev in pty_events:
        doc = str(ev.get("doc", "unknown"))
        run_id = int(ev.get("run_id", 1))
        key = (doc, run_id)
        events.append(
            {
                "ph": "X",
                "cat": "pty",
                "name": f"{ev.get('scenario', '')}:{ev.get('action', '')}",
                "ts": int(ev.get("ts_start_us", 0)) - t0,
                "dur": int(ev.get("latency_us", 0)),
                "pid": pid_map[key],
                "tid": 0,
                "args": {
                    "doc": doc,
                    "run_id": run_id,
                    "ttfb_us": ev.get("ttfb_us", 0),
                    "bytes_total": ev.get("bytes_total", 0),
                    "sixel_bytes": ev.get("sixel_bytes", 0),
                    "ansi_bytes": ev.get("ansi_bytes", 0),
                    "timed_out": ev.get("timed_out", False),
                },
            }
        )

    for key, records in parsed_app_traces:
        pid = pid_map[key]
        shift_us = 0
        if key in run_start_us and records:
            s01_start = run_start_us[key]
            min_app_ts = min(int(rec.get("ts_us", 0)) for rec in records)
            if min_app_ts < s01_start:
                shift_us = s01_start - t0
            else:
                shift_us = -t0
        elif key in run_start_us:
            shift_us = run_start_us[key] - t0

        for rec in records:
            item: dict[str, Any] = {
                "ph": rec.get("ph", "i"),
                "cat": rec.get("cat", "app"),
                "name": rec.get("name", "unknown"),
                "ts": int(rec.get("ts_us", 0)) + shift_us,
                "pid": pid,
                "tid": 1,
            }
            if "dur_us" in rec:
                item["dur"] = rec["dur_us"]
            if "args" in rec:
                item["args"] = rec["args"]
            events.append(item)

    events.sort(key=lambda e: (0 if e.get("ph") == "M" else 1, e.get("ts", 0)))
    return {"traceEvents": events}


def _aggregate_scenarios(events: list[dict[str, Any]]) -> dict[str, Any]:
    by_scen: dict[str, list[dict[str, Any]]] = defaultdict(list)
    for ev in events:
        by_scen[ev.get("scenario", "unknown")].append(ev)

    out: dict[str, Any] = {}
    for scen, sc_events in sorted(by_scen.items()):
        out[scen] = {
            "count": len(sc_events),
            "timed_out_count": sum(1 for e in sc_events if e.get("timed_out")),
            "latency_us": compute_stats([e.get("latency_us", 0) for e in sc_events]),
            "ttfb_us": compute_stats([e.get("ttfb_us", 0) for e in sc_events]),
            "bytes_total": compute_stats([e.get("bytes_total", 0) for e in sc_events]),
            "sixel_bytes": compute_stats([e.get("sixel_bytes", 0) for e in sc_events]),
            "ansi_bytes": compute_stats([e.get("ansi_bytes", 0) for e in sc_events]),
        }
    return out


MALLINFO2_FIELDS = (
    "arena",
    "ordblks",
    "hblks",
    "hblkhd",
    "uordblks",
    "fordblks",
    "keepcost",
)


def _aggregate_app_traces(doc_traces: dict[int, list[dict[str, Any]]]) -> dict[str, Any]:
    """Aggregate internal span percentiles, Sixel LUT totals, and mallinfo2 deltas."""
    span_durs: dict[str, list[int]] = defaultdict(list)
    sixel_lut = {
        "events": 0,
        "total_px": 0,
        "bg_hits": 0,
        "lut_hits": 0,
        "lut_misses": 0,
        "hit_rate_pct": 0.0,
    }
    mallinfo2_per_run: list[dict[str, Any]] = []

    for run_id, records in sorted(doc_traces.items()):
        snaps: dict[str, dict[str, int]] = {}
        for rec in records:
            ph = rec.get("ph")
            name = rec.get("name", "")
            if ph == "X" and "dur_us" in rec:
                span_durs[name].append(int(rec["dur_us"]))
            if name == "sixel.quantize_lut":
                args = rec.get("args", {})
                sixel_lut["events"] += 1
                sixel_lut["total_px"] += int(args.get("total_px", 0))
                sixel_lut["bg_hits"] += int(args.get("bg_hits", 0))
                sixel_lut["lut_hits"] += int(args.get("lut_hits", 0))
                sixel_lut["lut_misses"] += int(args.get("lut_misses", 0))
            elif name == "mem.snapshot":
                args = rec.get("args", {})
                slabel = args.get("label")
                if slabel:
                    snaps[str(slabel)] = {k: int(args.get(k, 0)) for k in MALLINFO2_FIELDS}

        if "startup" in snaps or "shutdown" in snaps:
            st = snaps.get("startup", {})
            sh = snaps.get("shutdown", {})
            delta = (
                {k: sh.get(k, 0) - st.get(k, 0) for k in MALLINFO2_FIELDS}
                if (st and sh)
                else {}
            )
            mallinfo2_per_run.append(
                {"run_id": run_id, "startup": st, "shutdown": sh, "delta": delta}
            )

    if sixel_lut["total_px"] > 0:
        sixel_lut["hit_rate_pct"] = (
            (sixel_lut["bg_hits"] + sixel_lut["lut_hits"]) / sixel_lut["total_px"] * 100.0
        )

    internal_spans = {
        name: compute_stats(durs) for name, durs in sorted(span_durs.items())
    }

    mallinfo2: dict[str, Any] = {}
    if mallinfo2_per_run:
        with_both = [r for r in mallinfo2_per_run if r["delta"]]
        if with_both:
            n = len(with_both)
            mallinfo2["startup"] = {
                k: sum(r["startup"][k] for r in with_both) / n for k in MALLINFO2_FIELDS
            }
            mallinfo2["shutdown"] = {
                k: sum(r["shutdown"][k] for r in with_both) / n for k in MALLINFO2_FIELDS
            }
            mallinfo2["delta"] = {
                k: sum(r["delta"][k] for r in with_both) / n for k in MALLINFO2_FIELDS
            }
        mallinfo2["per_run"] = mallinfo2_per_run

    return {
        "internal_spans": internal_spans,
        "sixel_lut": sixel_lut,
        "mallinfo2": mallinfo2,
    }


def _aggregate_os_metrics(runs: list[dict[str, Any]]) -> dict[str, Any]:
    """Aggregate rusage and /proc peak metrics across runs."""
    rusage_keys = (
        "ru_utime_us",
        "ru_stime_us",
        "ru_maxrss_kb",
        "ru_minflt",
        "ru_majflt",
        "ru_nvcsw",
        "ru_nivcsw",
        "ru_inblock",
        "ru_oublock",
    )
    proc_keys = (
        "vm_hwm_kb",
        "vm_rss_kb",
        "pss_kb",
        "rss_anon_kb",
        "rss_file_kb",
        "rchar",
        "wchar",
        "read_bytes",
    )
    out: dict[str, Any] = {}
    for k in rusage_keys:
        out[k] = compute_stats([r.get("rusage", {}).get(k, 0) for r in runs])
    for k in proc_keys:
        out[k] = compute_stats([r.get("proc_peak", {}).get(k, 0) for r in runs])
    return out


def _build_group_summary(
    evs: list[dict[str, Any]],
    runs: list[dict[str, Any]],
    doc_traces: dict[int, list[dict[str, Any]]],
) -> dict[str, Any]:
    os_agg = _aggregate_os_metrics(runs)
    trace_agg = _aggregate_app_traces(doc_traces)
    peak_rss = max((r.get("proc_peak", {}).get("vm_rss_kb", 0) for r in runs), default=0)
    peak_hwm = max((r.get("proc_peak", {}).get("vm_hwm_kb", 0) for r in runs), default=0)
    peak_pss = max((r.get("proc_peak", {}).get("pss_kb", 0) for r in runs), default=0)
    return {
        "runs": len(runs) if runs else len({e.get("run_id") for e in evs}),
        "restore_verified_all": (
            all(r.get("restore_verified", False) for r in runs) if runs else True
        ),
        "timed_out_count": sum(1 for e in evs if e.get("timed_out")),
        "peak_rss_kb": float(peak_rss),
        "peak_hwm_kb": float(peak_hwm),
        "peak_pss_kb": float(peak_pss),
        "utime_us": os_agg["ru_utime_us"],
        "stime_us": os_agg["ru_stime_us"],
        "os_metrics": os_agg,
        "scenarios": _aggregate_scenarios(evs),
        "internal_spans": trace_agg["internal_spans"],
        "sixel_lut": trace_agg["sixel_lut"],
        "mallinfo2": trace_agg["mallinfo2"],
    }


def _aggregate_cpu_hotspots(
    prof_files: list[Path], symbolizer: Symbolizer
) -> tuple[int, list[dict[str, Any]]]:
    total_samples = 0
    by_func_self: dict[str, int] = defaultdict(int)
    by_func_cum: dict[str, int] = defaultdict(int)
    func_loc: dict[str, tuple[str, int]] = {}

    for prof_path in prof_files:
        parsed = parse_cpu_profile(prof_path.read_bytes())
        total_samples += parsed["total_samples"]
        samples: list[tuple[int, tuple[int, ...]]] = parsed.get("samples", [])
        all_pcs = sorted({pc for _cnt, pcs in samples for pc in pcs})
        sym_map = symbolizer.symbolize_batch(all_pcs, parsed["maps"])

        for count, pcs in samples:
            if not pcs:
                continue
            leaf_info = sym_map[pcs[0]]
            leaf_fname = leaf_info["function"]
            by_func_self[leaf_fname] += count
            if leaf_fname not in func_loc and leaf_info["file"]:
                func_loc[leaf_fname] = (leaf_info["file"], leaf_info["line"])

            seen_funcs: set[str] = set()
            for pc in pcs:
                info = sym_map[pc]
                fname = info["function"]
                if fname not in func_loc and info["file"]:
                    func_loc[fname] = (info["file"], info["line"])
                if fname not in seen_funcs:
                    seen_funcs.add(fname)
                    by_func_cum[fname] += count

    hotspots: list[dict[str, Any]] = []
    all_funcs = set(by_func_self) | set(by_func_cum)
    for fname in all_funcs:
        sc = by_func_self.get(fname, 0)
        cc = by_func_cum.get(fname, 0)
        file_path, line_no = func_loc.get(fname, ("", 0))
        hotspots.append(
            {
                "function": fname,
                "self_samples": sc,
                "cum_samples": cc,
                "self_pct": (sc / total_samples * 100.0) if total_samples else 0.0,
                "cum_pct": (cc / total_samples * 100.0) if total_samples else 0.0,
                "file": file_path,
                "line": line_no,
            }
        )

    hotspots.sort(key=lambda h: (-h["self_samples"], -h["cum_samples"], h["function"]))
    return total_samples, hotspots


def _aggregate_heap_hotspots(
    heap_files: list[Path], symbolizer: Symbolizer
) -> tuple[dict[str, int], list[dict[str, Any]]]:
    totals = {
        "inuse_objects": 0,
        "inuse_bytes": 0,
        "alloc_objects": 0,
        "alloc_bytes": 0,
    }
    by_func: dict[str, dict[str, int]] = defaultdict(
        lambda: {
            "inuse_bytes": 0,
            "inuse_objects": 0,
            "cum_inuse_bytes": 0,
            "cum_inuse_objects": 0,
            "alloc_bytes": 0,
            "alloc_objects": 0,
            "cum_alloc_bytes": 0,
            "cum_alloc_objects": 0,
        }
    )
    func_loc: dict[str, tuple[str, int]] = {}

    for hp in heap_files:
        parsed = parse_heap_profile(hp.read_text(encoding="utf-8", errors="replace"))
        totals["inuse_objects"] += parsed["total_inuse_objects"]
        totals["inuse_bytes"] += parsed["total_inuse_bytes"]
        totals["alloc_objects"] += parsed["total_alloc_objects"]
        totals["alloc_bytes"] += parsed["total_alloc_bytes"]

        samples = parsed.get("samples", [])
        all_pcs = sorted({pc for s in samples for pc in s["pcs"]})
        sym_map = symbolizer.symbolize_batch(all_pcs, parsed["maps"])

        for s in samples:
            leaf_info = sym_map[s["leaf"]]
            leaf_fname = leaf_info["function"]
            leaf_entry = by_func[leaf_fname]
            leaf_entry["inuse_bytes"] += s["inuse_bytes"]
            leaf_entry["inuse_objects"] += s["inuse_objects"]
            leaf_entry["alloc_bytes"] += s["alloc_bytes"]
            leaf_entry["alloc_objects"] += s["alloc_objects"]
            if leaf_fname not in func_loc and leaf_info["file"]:
                func_loc[leaf_fname] = (leaf_info["file"], leaf_info["line"])

            seen_funcs: set[str] = set()
            for pc in s["pcs"]:
                info = sym_map[pc]
                fname = info["function"]
                if fname not in func_loc and info["file"]:
                    func_loc[fname] = (info["file"], info["line"])
                if fname not in seen_funcs:
                    seen_funcs.add(fname)
                    entry = by_func[fname]
                    entry["cum_inuse_bytes"] += s["inuse_bytes"]
                    entry["cum_inuse_objects"] += s["inuse_objects"]
                    entry["cum_alloc_bytes"] += s["alloc_bytes"]
                    entry["cum_alloc_objects"] += s["alloc_objects"]

    hotspots: list[dict[str, Any]] = []
    tot_inuse = totals["inuse_bytes"]
    tot_alloc = totals["alloc_bytes"]
    for fname, stats in by_func.items():
        file_path, line_no = func_loc.get(fname, ("", 0))
        hotspots.append(
            {
                "function": fname,
                "inuse_bytes": stats["inuse_bytes"],
                "inuse_objects": stats["inuse_objects"],
                "cum_inuse_bytes": stats["cum_inuse_bytes"],
                "cum_inuse_objects": stats["cum_inuse_objects"],
                "alloc_bytes": stats["alloc_bytes"],
                "alloc_objects": stats["alloc_objects"],
                "cum_alloc_bytes": stats["cum_alloc_bytes"],
                "cum_alloc_objects": stats["cum_alloc_objects"],
                "inuse_pct": (stats["inuse_bytes"] / tot_inuse * 100.0) if tot_inuse else 0.0,
                "cum_inuse_pct": (
                    (stats["cum_inuse_bytes"] / tot_inuse * 100.0) if tot_inuse else 0.0
                ),
                "alloc_pct": (stats["alloc_bytes"] / tot_alloc * 100.0) if tot_alloc else 0.0,
                "cum_alloc_pct": (
                    (stats["cum_alloc_bytes"] / tot_alloc * 100.0) if tot_alloc else 0.0
                ),
                "file": file_path,
                "line": line_no,
            }
        )

    hotspots.sort(
        key=lambda h: (
            -h["inuse_bytes"],
            -h["cum_inuse_bytes"],
            -h["alloc_bytes"],
            -h["cum_alloc_bytes"],
            h["function"],
        )
    )
    return totals, hotspots


def format_cpu_hotspots(
    hotspots: list[dict[str, Any]], total_samples: int, limit: int = 25
) -> str:
    by_self = sorted(
        hotspots, key=lambda h: (-h["self_samples"], -h["cum_samples"], h["function"])
    )
    by_cum = sorted(
        hotspots, key=lambda h: (-h["cum_samples"], -h["self_samples"], h["function"])
    )

    def render_table(title: str, rows: list[dict[str, Any]]) -> list[str]:
        out = [title, "-" * 80]
        out.append(f"{'Self%':>7} {'Cum%':>7} {'Self':>8} {'Cum':>8}  Function")
        for h in rows[:limit]:
            loc = _format_location(h.get("file", ""), h.get("line", 0))
            out.append(
                f"{h['self_pct']:6.2f}% {h['cum_pct']:6.2f}% "
                f"{h['self_samples']:8d} {h['cum_samples']:8d}  {h['function']}{loc}"
            )
        return out

    lines = [f"CPU Hotspots (total samples: {total_samples})", ""]
    lines.extend(render_table(f"=== Top {limit} Self-Time ===", by_self))
    lines.append("")
    lines.extend(render_table(f"=== Top {limit} Cumulative-Time ===", by_cum))
    return "\n".join(lines) + "\n"


def format_heap_hotspots(
    hotspots: list[dict[str, Any]], totals: dict[str, int], limit: int = 25
) -> str:
    by_inuse = sorted(
        hotspots,
        key=lambda h: (
            -h["inuse_bytes"],
            -h.get("cum_inuse_bytes", 0),
            -h["alloc_bytes"],
            h["function"],
        ),
    )
    by_alloc = sorted(
        hotspots,
        key=lambda h: (
            -h["alloc_bytes"],
            -h.get("cum_alloc_bytes", 0),
            -h["inuse_bytes"],
            h["function"],
        ),
    )
    by_cum_alloc = sorted(
        hotspots,
        key=lambda h: (
            -h.get("cum_alloc_bytes", 0),
            -h["alloc_bytes"],
            -h.get("cum_inuse_bytes", 0),
            h["function"],
        ),
    )

    lines = [
        f"Heap Hotspots (inuse: {totals['inuse_bytes']} B / {totals['inuse_objects']} objs, "
        f"alloc: {totals['alloc_bytes']} B / {totals['alloc_objects']} objs)",
        "",
        f"=== Top {limit} Live (inuse_bytes) ===",
        "-" * 108,
        f"{'Inuse%':>7} {'InuseB':>12} {'CumIn%':>7} {'CumInuseB':>12} {'AllocB':>12} {'CumAllocB':>12}  Function",
    ]
    for h in by_inuse[:limit]:
        loc = _format_location(h.get("file", ""), h.get("line", 0))
        lines.append(
            f"{h['inuse_pct']:6.2f}% {h['inuse_bytes']:12d} "
            f"{h.get('cum_inuse_pct', 0.0):6.2f}% {h.get('cum_inuse_bytes', 0):12d} "
            f"{h['alloc_bytes']:12d} {h.get('cum_alloc_bytes', 0):12d}  {h['function']}{loc}"
        )

    lines.extend(
        [
            "",
            f"=== Top {limit} Total-Allocated (alloc_bytes) ===",
            "-" * 108,
            f"{'Alloc%':>7} {'AllocB':>12} {'CumAl%':>7} {'CumAllocB':>12} {'InuseB':>12} {'CumInuseB':>12}  Function",
        ]
    )
    for h in by_alloc[:limit]:
        loc = _format_location(h.get("file", ""), h.get("line", 0))
        lines.append(
            f"{h['alloc_pct']:6.2f}% {h['alloc_bytes']:12d} "
            f"{h.get('cum_alloc_pct', 0.0):6.2f}% {h.get('cum_alloc_bytes', 0):12d} "
            f"{h['inuse_bytes']:12d} {h.get('cum_inuse_bytes', 0):12d}  {h['function']}{loc}"
        )

    lines.extend(
        [
            "",
            f"=== Top {limit} Cumulative Total-Allocated (cum_alloc_bytes) ===",
            "-" * 108,
            f"{'CumAl%':>7} {'CumAllocB':>12} {'Alloc%':>7} {'AllocB':>12} {'CumInuseB':>12}  Function",
        ]
    )
    for h in by_cum_alloc[:limit]:
        loc = _format_location(h.get("file", ""), h.get("line", 0))
        lines.append(
            f"{h.get('cum_alloc_pct', 0.0):6.2f}% {h.get('cum_alloc_bytes', 0):12d} "
            f"{h['alloc_pct']:6.2f}% {h['alloc_bytes']:12d} "
            f"{h.get('cum_inuse_bytes', 0):12d}  {h['function']}{loc}"
        )

    return "\n".join(lines) + "\n"


def diff_baselines(current: dict[str, Any], baseline: dict[str, Any]) -> list[dict[str, Any]]:
    """Compute metric deltas between current and baseline summaries."""
    deltas: list[dict[str, Any]] = []

    def add_metric(scope: str, metric: str, cur_val: float | None, base_val: float | None) -> None:
        if cur_val is None or base_val is None:
            return
        delta = cur_val - base_val
        delta_pct = (delta / base_val * 100.0) if base_val != 0 else 0.0
        deltas.append(
            {
                "scope": scope,
                "metric": metric,
                "baseline": base_val,
                "current": cur_val,
                "delta": delta,
                "delta_pct": delta_pct,
            }
        )

    cur_docs = current.get("documents", {})
    base_docs = baseline.get("documents", {})
    for doc_name in sorted(set(cur_docs) & set(base_docs)):
        cd = cur_docs[doc_name]
        bd = base_docs[doc_name]
        add_metric(doc_name, "peak_rss_kb", cd.get("peak_rss_kb"), bd.get("peak_rss_kb"))
        cs = cd.get("scenarios", {})
        bs = bd.get("scenarios", {})
        for scen in sorted(set(cs) & set(bs)):
            cl = cs[scen].get("latency_us", {})
            bl = bs[scen].get("latency_us", {})
            for pct in ("p50", "p95", "p99"):
                add_metric(f"{doc_name}/{scen}", f"latency_{pct}_us", cl.get(pct), bl.get(pct))

    cur_mt = current.get("multitab", {}).get("scenarios", {})
    base_mt = baseline.get("multitab", {}).get("scenarios", {})
    for scen in sorted(set(cur_mt) & set(base_mt)):
        cl = cur_mt[scen].get("latency_us", {})
        bl = base_mt[scen].get("latency_us", {})
        for pct in ("p50", "p95", "p99"):
            add_metric(f"multitab/{scen}", f"latency_{pct}_us", cl.get(pct), bl.get(pct))

    return deltas


def format_baseline_diff(deltas: list[dict[str, Any]]) -> str:
    if not deltas:
        return "Baseline Diff: no overlapping metrics found.\n"
    lines = [
        "Baseline Delta Table",
        "-" * 78,
        f"{'Scope':<24} {'Metric':<16} {'Baseline':>10} {'Current':>10} {'Delta%':>10}",
    ]
    for d in deltas:
        lines.append(
            f"{d['scope']:<24} {d['metric']:<16} "
            f"{d['baseline']:10.1f} {d['current']:10.1f} {d['delta_pct']:+9.1f}%"
        )
    return "\n".join(lines) + "\n"


def _format_group_console(title: str, gdata: dict[str, Any]) -> list[str]:
    lines: list[str] = []
    if "runs" in gdata:
        lines.append(
            f"\n{title} (runs={gdata['runs']}, "
            f"peak_rss={gdata.get('peak_rss_kb', 0.0):.0f} KB, "
            f"restore_ok={gdata.get('restore_verified_all', True)}, "
            f"timeouts={gdata.get('timed_out_count', 0)})"
        )
    else:
        lines.append(f"\n{title}:")

    os_m = gdata.get("os_metrics", {})
    if os_m and os_m.get("ru_maxrss_kb", {}).get("count", 0) > 0:
        lines.append(
            "  OS/IO: "
            f"maxrss={os_m['ru_maxrss_kb']['max']:.0f} KB, "
            f"minflt={os_m['ru_minflt']['mean']:.0f}, "
            f"majflt={os_m['ru_majflt']['mean']:.0f}, "
            f"nvcsw={os_m['ru_nvcsw']['mean']:.0f}, "
            f"nivcsw={os_m['ru_nivcsw']['mean']:.0f}, "
            f"rchar={os_m['rchar']['max']:.0f}, "
            f"wchar={os_m['wchar']['max']:.0f}, "
            f"read_bytes={os_m['read_bytes']['max']:.0f}"
        )

    lut = gdata.get("sixel_lut", {})
    if lut and lut.get("total_px", 0) > 0:
        lines.append(
            "  Sixel LUT: "
            f"total_px={lut['total_px']}, bg_hits={lut['bg_hits']}, "
            f"lut_hits={lut['lut_hits']}, lut_misses={lut['lut_misses']}, "
            f"hit_rate={lut['hit_rate_pct']:.2f}%"
        )

    mi_delta = gdata.get("mallinfo2", {}).get("delta", {})
    if mi_delta:
        lines.append(
            "  mallinfo2 delta: "
            f"arena={mi_delta.get('arena', 0):+.0f}, "
            f"uordblks={mi_delta.get('uordblks', 0):+.0f}, "
            f"fordblks={mi_delta.get('fordblks', 0):+.0f}, "
            f"hblkhd={mi_delta.get('hblkhd', 0):+.0f}"
        )

    scens = gdata.get("scenarios", {})
    if scens:
        lines.append(
            f"  {'Scenario':<10} {'N':>5} {'p50(us)':>10} {'p95(us)':>10} {'p99(us)':>10} {'ttfb_p50':>10}"
        )
        for scen, sdata in scens.items():
            lat = sdata["latency_us"]
            ttfb = sdata["ttfb_us"]
            lines.append(
                f"  {scen:<10} {sdata['count']:>5} "
                f"{lat['p50']:10.1f} {lat['p95']:10.1f} {lat['p99']:10.1f} {ttfb['p50']:10.1f}"
            )

    spans = gdata.get("internal_spans", {})
    if spans:
        key_order = [
            "render.frame",
            "pdf.render_page_slice",
            "sixel.quantize_lut",
            "sixel.encode",
            "sixel.fflush",
            "pdf.search_text",
            "pdf.get_toc",
        ]
        shown = [k for k in key_order if k in spans]
        if not shown:
            shown = sorted(spans.keys())[:7]
        lines.append(
            f"  {'Span':<24} {'N':>5} {'p50(us)':>10} {'p95(us)':>10} {'p99(us)':>10} {'max(us)':>10}"
        )
        for sp in shown:
            st = spans[sp]
            lines.append(
                f"  {sp:<24} {st['count']:>5} "
                f"{st['p50']:10.1f} {st['p95']:10.1f} {st['p99']:10.1f} {st['max']:10.1f}"
            )

    return lines


def format_console_summary(summary: dict[str, Any]) -> str:
    lines = ["=== pdf-cli Benchmark Summary ==="]
    for doc_name, doc_data in summary.get("documents", {}).items():
        lines.extend(_format_group_console(f"Document: {doc_name}", doc_data))

    if summary.get("multitab"):
        lines.extend(_format_group_console("Multitab", summary["multitab"]))

    if summary.get("ctrl_c_verify"):
        lines.extend(_format_group_console("Ctrl+C Verify", summary["ctrl_c_verify"]))

    return "\n".join(lines) + "\n"


def analyze_bench_dir(bench_dir: Path, bin_path: Path | None = None) -> dict[str, Any]:
    """Analyze benchmark outputs in bench_dir and write summary/trace/hotspot files."""
    pty_events = load_jsonl(bench_dir / "pty_events.jsonl")

    os_metrics: dict[str, Any] = {}
    os_path = bench_dir / "os_metrics.json"
    if os_path.is_file():
        os_metrics = json.loads(os_path.read_text(encoding="utf-8"))

    app_traces: dict[str, list[dict[str, Any]]] = {}
    app_traces_by_doc: dict[str, dict[int, list[dict[str, Any]]]] = defaultdict(dict)
    for p in sorted(bench_dir.glob("app_trace_*.jsonl")):
        label = p.stem[len("app_trace_"):]
        recs = load_jsonl(p)
        app_traces[label] = recs
        tdoc, trun = parse_app_trace_label(label)
        app_traces_by_doc[tdoc][trun] = recs

    special_docs = {"multitab", "ctrl_c_verify"}

    # Group PTY events by doc
    doc_events: dict[str, list[dict[str, Any]]] = defaultdict(list)
    multitab_events: list[dict[str, Any]] = []
    ctrl_c_events: list[dict[str, Any]] = []
    for ev in pty_events:
        doc = ev.get("doc", "unknown")
        if doc == "multitab":
            multitab_events.append(ev)
        elif doc == "ctrl_c_verify":
            ctrl_c_events.append(ev)
        else:
            doc_events[doc].append(ev)

    # Group OS metrics by doc
    os_by_doc: dict[str, list[dict[str, Any]]] = defaultdict(list)
    for r in os_metrics.get("runs", []):
        os_by_doc[r.get("doc", "unknown")].append(r)

    documents: dict[str, Any] = {}
    all_doc_names = sorted(
        (set(doc_events) | set(os_by_doc) | set(app_traces_by_doc)) - special_docs
    )
    for doc_name in all_doc_names:
        documents[doc_name] = _build_group_summary(
            doc_events.get(doc_name, []),
            os_by_doc.get(doc_name, []),
            app_traces_by_doc.get(doc_name, {}),
        )

    multitab_summary = (
        _build_group_summary(
            multitab_events,
            os_by_doc.get("multitab", []),
            app_traces_by_doc.get("multitab", {}),
        )
        if (multitab_events or os_by_doc.get("multitab") or app_traces_by_doc.get("multitab"))
        else {}
    )
    ctrl_c_summary = (
        _build_group_summary(
            ctrl_c_events,
            os_by_doc.get("ctrl_c_verify", []),
            app_traces_by_doc.get("ctrl_c_verify", {}),
        )
        if (
            ctrl_c_events
            or os_by_doc.get("ctrl_c_verify")
            or app_traces_by_doc.get("ctrl_c_verify")
        )
        else {}
    )

    symbolizer = Symbolizer(bin_path)
    cpu_files = sorted(bench_dir.glob("cpu_*.prof"))
    total_cpu_samples, cpu_hotspots = _aggregate_cpu_hotspots(cpu_files, symbolizer)
    cpu_by_cum = sorted(
        cpu_hotspots, key=lambda h: (-h["cum_samples"], -h["self_samples"], h["function"])
    )

    heap_files = select_latest_heap_files(bench_dir)
    heap_totals, heap_hotspots = _aggregate_heap_hotspots(heap_files, symbolizer)
    heap_by_alloc = sorted(
        heap_hotspots,
        key=lambda h: (
            -h["alloc_bytes"],
            -h["cum_alloc_bytes"],
            -h["inuse_bytes"],
            h["function"],
        ),
    )
    heap_by_cum_inuse = sorted(
        heap_hotspots,
        key=lambda h: (
            -h["cum_inuse_bytes"],
            -h["inuse_bytes"],
            -h["cum_alloc_bytes"],
            h["function"],
        ),
    )
    heap_by_cum_alloc = sorted(
        heap_hotspots,
        key=lambda h: (
            -h["cum_alloc_bytes"],
            -h["alloc_bytes"],
            -h["cum_inuse_bytes"],
            h["function"],
        ),
    )

    summary: dict[str, Any] = {
        "documents": documents,
        "multitab": multitab_summary,
        "ctrl_c_verify": ctrl_c_summary,
        "cpu_total_samples": total_cpu_samples,
        "cpu_hotspots": cpu_hotspots[:25],
        "cpu_top25_self": cpu_hotspots[:25],
        "cpu_top25_cum": cpu_by_cum[:25],
        "heap_totals": heap_totals,
        "heap_hotspots": heap_hotspots[:25],
        "heap_top25_inuse": heap_hotspots[:25],
        "heap_top25_alloc": heap_by_alloc[:25],
        "heap_top25_cum_inuse": heap_by_cum_inuse[:25],
        "heap_top25_cum_alloc": heap_by_cum_alloc[:25],
    }

    (bench_dir / "summary.json").write_text(
        json.dumps(summary, indent=2) + "\n", encoding="utf-8"
    )
    trace_obj = build_trace_events(pty_events, app_traces)
    (bench_dir / "trace.json").write_text(
        json.dumps(trace_obj) + "\n", encoding="utf-8"
    )
    (bench_dir / "cpu_hotspots.txt").write_text(
        format_cpu_hotspots(cpu_hotspots, total_cpu_samples, limit=25), encoding="utf-8"
    )
    (bench_dir / "heap_hotspots.txt").write_text(
        format_heap_hotspots(heap_hotspots, heap_totals, limit=25), encoding="utf-8"
    )

    return summary


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Analyze pdf-cli benchmark artifacts.")
    parser.add_argument("--bench-dir", required=True, help="Directory with benchmark outputs")
    parser.add_argument("--bin", default=None, help="Path to unstripped pdf-cli-bench binary")
    parser.add_argument("--save-baseline", default=None, help="Save summary.json to baseline path")
    parser.add_argument("--compare", default=None, help="Compare against baseline JSON path")
    args = parser.parse_args(argv)

    bench_dir = Path(args.bench_dir)
    bin_path = Path(args.bin) if args.bin else None
    summary = analyze_bench_dir(bench_dir, bin_path=bin_path)

    sys.stdout.write(format_console_summary(summary))

    if args.save_baseline:
        baseline_path = Path(args.save_baseline)
        baseline_path.parent.mkdir(parents=True, exist_ok=True)
        baseline_path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")

    if args.compare:
        base_data = json.loads(Path(args.compare).read_text(encoding="utf-8"))
        deltas = diff_baselines(summary, base_data)
        sys.stdout.write("\n" + format_baseline_diff(deltas))

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
