#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$REPO_ROOT"

CC="${CC:-gcc}"
CLANGD="${CLANGD:-/home/aditya/.local/share/zed/languages/clangd/clangd_23.1.0/bin/clangd}"
if [[ ! -x "$CLANGD" ]]; then
    CLANGD="$(command -v clangd || true)"
fi

# Detect C23 / C2x standard support
if $CC -std=c23 -E -x c /dev/null -o /dev/null 2>/dev/null; then
    STD_FLAG="-std=c23"
else
    STD_FLAG="-std=c2x"
fi

# Host architecture tuning override
ARCH_FLAGS="${ARCH_FLAGS- -march=native}"
if ! $CC $ARCH_FLAGS -E -x c /dev/null -o /dev/null 2>/dev/null; then
    ARCH_FLAGS=""
fi

WARN_FLAGS=(-Wall -Wextra -Wpedantic -Werror -Wconversion -Wsign-conversion -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wundef -Wformat=2 -Wvla -Wnull-dereference -Wdouble-promotion)
BASE_CFLAGS=("$STD_FLAG" -O3 $ARCH_FLAGS "${WARN_FLAGS[@]}" -D_POSIX_C_SOURCE=200809L -D_GNU_SOURCE)
EXTRA_CPPFLAGS=(-ffunction-sections -fdata-sections)
EXTRA_LDFLAGS=(-no-pie -Wl,--gc-sections -Wl,--as-needed -Wl,-O1)

INCLUDES=(-Iinclude -isystem depends/go-fitz/include -isystem depends/libsixel/include)
BINARY="${BINARY:-pdf-cli}"
PREFIX="${PREFIX:-$HOME/.local/bin}"
BUILD_DIR="${BUILD_DIR:-build}"
SRCS=(src/util.c src/pdf.c src/term.c src/sixel.c src/ui.c src/main.c src/mupdf_opt.c src/trace.c)
LIBS=(depends/libsixel/libsixel.a "$BUILD_DIR/libs/libmupdf_opt.a" "$BUILD_DIR/libs/libthird_opt.a" -lz -ljpeg -lm -lpthread)

prepare_opt_libs() {
    local lib_dir="$BUILD_DIR/libs"
    local opt_mupdf="$lib_dir/libmupdf_opt.a"
    local opt_third="$lib_dir/libthird_opt.a"
    local hash_file="$lib_dir/.lib_prune_hash"
    mkdir -p "$lib_dir"

    local mupdf_del=(
        hyph-all.zip.o html-parse.o html-layout.o css-apply.o \
        svg-run.o svg-device.o pdf-js.o pdf-write.o \
        xps-common.o xps-doc.o xps-glyphs.o xps-gradient.o xps-image.o xps-link.o xps-outline.o xps-path.o xps-resource.o xps-tile.o xps-util.o xps-zip.o \
        svg-color.o svg-doc.o svg-parse.o css-parse.o epub-doc.o html-doc.o html-font.o html-outline.o md.o mobi.o office.o txt.o xml-dom.o reflow-doc.o mucbz.o muimg.o \
        NimbusBoxes-Regular.cff.o CharisSIL-Bold.cff.o CharisSIL-BoldItalic.cff.o CharisSIL-Italic.cff.o CharisSIL.cff.o \
        barcode.o zxingbarcode.o tessocr.o ocr-device.o output-cbz.o output-csv.o output-docx.o output-jpeg.o output-pcl.o output-pclm.o \
        output-pdfocr.o output-png.o output-pnm.o output-ps.o output-psd.o output-pwg.o output-svg.o gz-doc.o unlibarchive.o untar.o uncfb.o \
        load-bmp.o load-gif.o load-pnm.o load-psd.o load-tiff.o load-jxr.o stext-table.o stext-raft.o stext-boxer.o stext-classify.o \
        pdf-clean.o pdf-clean-file.o pdf-recolor.o pdf-shade-recolor.o pdf-zugferd.o \
        document-all.o story-writer.o writer.o xml-write.o pdf-af.o pdf-graft.o pdf-subset.o subset-cff.o subset-ttf.o pdf-op-vectorize.o \
        test-device.o trace-device.o xmltext-device.o track-usage.o memento.o leptonica-wrap.o skew.o deskew.o warp.o getopt.o
    )

    local third_del=(
        hb-subset-table-layout.o hb-subset-table-color.o hb-subset-table-var.o hb-subset-table-other.o hb-subset.o hb-subset-table-cff.o \
        hb-subset-plan.o hb-subset-cff2.o hb-subset-cff1.o hb-subset-plan-var.o hb-subset-plan-layout.o one.o char_ref.o tokenizer.o parser.o houdini_html_u.o \
        arena.o blocks.o buffer.o cmark.o cmark_ctype.o footnotes.o houdini_href_e.o houdini_html_e.o html.o inlines.o iterator.o linked_list.o map.o \
        node.o plugin.o references.o registry.o scanners.o syntax_extension.o utf8.o autolink.o core-extensions.o ext_scanners.o strikethrough.o \
        table.o tagfilter.o tasklist.o autoheaderid.o docx.o docx_template.o odt.o odt_template.o boxer.o extract.o join.o outf.o rect.o sys.o \
        hb-subset-cff-common.o hb-subset-input.o hb-subset-instancer-iup.o hb-subset-instancer-solver.o \
        adler32.o compress.o crc32.o deflate.o inffast.o inflate.o inftrees.o trees.o uncompr.o zutil.o \
        jaricom.o jcapimin.o jcapistd.o jcarith.o jccoefct.o jccolor.o jcdctmgr.o jchuff.o jcinit.o jcmainct.o jcmarker.o jcmaster.o jcomapi.o \
        jcparam.o jcprepct.o jcsample.o jdapimin.o jdapistd.o jdarith.o jdatadst.o jdatasrc.o jdcoefct.o jdcolor.o jddctmgr.o jdhuff.o jdinput.o \
        jdmainct.o jdmarker.o jdmaster.o jdmerge.o jdpostct.o jdsample.o jdtrans.o jerror.o jfdctflt.o jfdctfst.o jfdctint.o jidctflt.o jidctfst.o \
        jidctint.o jmemmgr.o jquant1.o jquant2.o jutils.o \
        alloc.o astring.o buffer.o document.o json.o mem.o html.o text.o xml.o zip.o
    )

    local current_prune_hash="${mupdf_del[*]} ||| ${third_del[*]}"
    local need_rebuild=0
    if [[ ! -f "$opt_mupdf" || ! -f "$opt_third" ]]; then
        need_rebuild=1
    elif [[ depends/go-fitz/libs/libmupdf_linux_amd64.a -nt "$opt_mupdf" || depends/go-fitz/libs/libmupdfthird_linux_amd64.a -nt "$opt_third" ]]; then
        need_rebuild=1
    elif [[ ! -f "$hash_file" || "$(cat "$hash_file")" != "$current_prune_hash" ]]; then
        need_rebuild=1
    fi

    if [[ "$need_rebuild" -eq 1 ]]; then
        echo "  [OPT] Preparing streamlined MuPDF and third-party static libraries in $lib_dir..."
        cp depends/go-fitz/libs/libmupdf_linux_amd64.a "$opt_mupdf"
        ar d "$opt_mupdf" "${mupdf_del[@]}" 2>/dev/null || true

        cp depends/go-fitz/libs/libmupdfthird_linux_amd64.a "$opt_third"
        ar d "$opt_third" "${third_del[@]}" 2>/dev/null || true

        echo "$current_prune_hash" > "$hash_file"
    fi
}

check_config_fingerprint() {
    local target_dir="$1"
    local config_str="$CC ${BASE_CFLAGS[*]} ${EXTRA_CPPFLAGS[*]}"
    local hash_file="$target_dir/.config_hash"
    mkdir -p "$target_dir"
    if [[ -f "$hash_file" ]]; then
        local prev_hash
        prev_hash="$(cat "$hash_file")"
        if [[ "$prev_hash" != "$config_str" ]]; then
            echo "  [CONFIG] Build configuration changed, cleaning $target_dir..."
            rm -f "$target_dir"/*.o "$target_dir"/*.d
        fi
    fi
    echo "$config_str" > "$hash_file"
}

do_build() {
    echo "===> Compiling pdf-cli ($STD_FLAG ISO/IEC 9899:2024, max strictness)..."
    local obj_dir="$BUILD_DIR/release"
    check_config_fingerprint "$obj_dir"

    local OBJS=()
    for src in "${SRCS[@]}"; do
        local base
        base="$(basename "$src" .c)"
        local obj="$obj_dir/${base}.o"
        local dep="$obj_dir/${base}.d"
        OBJS+=("$obj")

        local rebuild=0
        if [[ ! -f "$obj" || "$src" -nt "$obj" ]]; then
            rebuild=1
        elif [[ -f "$dep" ]]; then
            while IFS= read -r header; do
                if [[ -n "$header" && -f "$header" && "$header" -nt "$obj" ]]; then
                    rebuild=1
                    break
                fi
            done < <(tr ' ' '\n' < "$dep" | grep -v ':$' | grep -v '^$' | sed 's/\\$//' || true)
        fi

        if [[ "$rebuild" -eq 1 ]]; then
            echo "  [CC] $src"
            $CC "${BASE_CFLAGS[@]}" "${EXTRA_CPPFLAGS[@]}" "${INCLUDES[@]}" -MMD -MP -c "$src" -o "$obj"
        fi
    done

    prepare_opt_libs
    echo "  [LINK] $BINARY"
    $CC "${BASE_CFLAGS[@]}" "${OBJS[@]}" "${LIBS[@]}" "${EXTRA_LDFLAGS[@]}" -o "$BINARY"
    strip -s "$BINARY" 2>/dev/null || true
    echo "===> Build complete: ./$BINARY"
}

do_lint() {
    echo "===================================================="
    echo "===> Running GCC at Maximum Strictness & -fanalyzer"
    echo "===================================================="
    local lint_dir="$BUILD_DIR/lint"
    mkdir -p "$lint_dir"
    $CC "${BASE_CFLAGS[@]}" -fanalyzer "${INCLUDES[@]}" -c "${SRCS[@]}" tests/test_pdfcli.c tests/test_simulation.c bench/bench_sim.c
    rm -f *.o
    $CC "${BASE_CFLAGS[@]}" -DPDFCLI_TRACE -fanalyzer "${INCLUDES[@]}" -c "${SRCS[@]}" tests/test_trace.c
    mv *.o "$lint_dir/" 2>/dev/null || true
    echo "===> GCC check passed with 0 errors and 0 warnings!"

    if [[ -n "$CLANGD" && -x "$CLANGD" ]]; then
        echo -e "\n===================================================="
        echo "===> Running Clangd & Clang-Tidy at Max Strictness"
        echo "===================================================="
        echo "Using Clangd: $CLANGD"
        mkdir -p "$BUILD_DIR"
        cat << EOF > "$BUILD_DIR/compile_commands.json"
[
  { "directory": "$REPO_ROOT", "command": "$CC $STD_FLAG -Wall -Wextra -Wpedantic ${INCLUDES[*]} -c src/util.c", "file": "src/util.c" },
  { "directory": "$REPO_ROOT", "command": "$CC $STD_FLAG -Wall -Wextra -Wpedantic ${INCLUDES[*]} -c src/pdf.c", "file": "src/pdf.c" },
  { "directory": "$REPO_ROOT", "command": "$CC $STD_FLAG -Wall -Wextra -Wpedantic ${INCLUDES[*]} -c src/term.c", "file": "src/term.c" },
  { "directory": "$REPO_ROOT", "command": "$CC $STD_FLAG -Wall -Wextra -Wpedantic ${INCLUDES[*]} -c src/sixel.c", "file": "src/sixel.c" },
  { "directory": "$REPO_ROOT", "command": "$CC $STD_FLAG -Wall -Wextra -Wpedantic ${INCLUDES[*]} -c src/ui.c", "file": "src/ui.c" },
  { "directory": "$REPO_ROOT", "command": "$CC $STD_FLAG -Wall -Wextra -Wpedantic ${INCLUDES[*]} -c src/main.c", "file": "src/main.c" },
  { "directory": "$REPO_ROOT", "command": "$CC $STD_FLAG -Wall -Wextra -Wpedantic ${INCLUDES[*]} -c src/mupdf_opt.c", "file": "src/mupdf_opt.c" },
  { "directory": "$REPO_ROOT", "command": "$CC $STD_FLAG -Wall -Wextra -Wpedantic ${INCLUDES[*]} -c src/trace.c", "file": "src/trace.c" },
  { "directory": "$REPO_ROOT", "command": "$CC $STD_FLAG -Wall -Wextra -Wpedantic ${INCLUDES[*]} -c tests/test_pdfcli.c", "file": "tests/test_pdfcli.c" },
  { "directory": "$REPO_ROOT", "command": "$CC $STD_FLAG -Wall -Wextra -Wpedantic ${INCLUDES[*]} -c tests/test_simulation.c", "file": "tests/test_simulation.c" },
  { "directory": "$REPO_ROOT", "command": "$CC $STD_FLAG -Wall -Wextra -Wpedantic ${INCLUDES[*]} -c bench/bench_sim.c", "file": "bench/bench_sim.c" },
  { "directory": "$REPO_ROOT", "command": "$CC $STD_FLAG -Wall -Wextra -Wpedantic -DPDFCLI_TRACE ${INCLUDES[*]} -c tests/test_trace.c", "file": "tests/test_trace.c" }
]
EOF
        for f in "${SRCS[@]}" tests/test_pdfcli.c tests/test_simulation.c bench/bench_sim.c tests/test_trace.c; do
            echo "  [CLANGD] Checking $f..."
            local out
            if ! out="$("$CLANGD" --compile-commands-dir="$BUILD_DIR" --check="$f" --clang-tidy --tweaks="" 2>&1)"; then
                echo "$out"
                echo "Error: Clangd failed on $f"
                exit 1
            fi
            echo "$out" | grep -v "Found definition heuristically" | grep -E "All checks completed|FAIL|ERROR|error:" || true
            if echo "$out" | grep -v "Found definition heuristically" | grep -qE "FAIL|ERROR|error:"; then
                echo "Error: Clangd detected error in $f"
                exit 1
            fi
        done
        echo "===> Clangd checks passed cleanly on the entire codebase!"
    else
        echo "Notice: clangd not found, skipping clangd language server checks."
    fi
}

do_test() {
    do_build

    local bin_cmd
    [[ "$BINARY" = /* ]] && bin_cmd="$BINARY" || bin_cmd="./$BINARY"

    echo -e "\n===> Running smoke test..."
    "$bin_cmd" --help > /dev/null
    "$bin_cmd" --version
    echo -e "===> Smoke test passed!\n"

    echo "===> Building and running strictness unit test suite..."
    local test_bin="$BUILD_DIR/test_pdfcli"
    $CC "${BASE_CFLAGS[@]}" "${EXTRA_CPPFLAGS[@]}" "${INCLUDES[@]}" \
        tests/test_pdfcli.c "$BUILD_DIR/release/util.o" "$BUILD_DIR/release/pdf.o" "$BUILD_DIR/release/sixel.o" "$BUILD_DIR/release/term.o" "$BUILD_DIR/release/mupdf_opt.o" \
        "${LIBS[@]}" "${EXTRA_LDFLAGS[@]}" -o "$test_bin"
    "$test_bin"

    echo -e "\n===> Building Full Application under AddressSanitizer & UndefinedBehaviorSanitizer..."
    local asan_dir="$BUILD_DIR/asan"
    mkdir -p "$asan_dir"
    local ASAN_FLAGS=("$STD_FLAG" -fsanitize=address,undefined -fno-sanitize-recover=all -g -Wall -Wextra -Wpedantic -Werror -D_POSIX_C_SOURCE=200809L -D_GNU_SOURCE -ffunction-sections -fdata-sections)
    local ASAN_OBJS=()
    for src in "${SRCS[@]}"; do
        local base
        base="$(basename "$src" .c)"
        local obj="$asan_dir/${base}.o"
        ASAN_OBJS+=("$obj")
        $CC "${ASAN_FLAGS[@]}" "${INCLUDES[@]}" -c "$src" -o "$obj"
    done

    local asan_unit="$BUILD_DIR/test_asan"
    $CC "${ASAN_FLAGS[@]}" "${INCLUDES[@]}" tests/test_pdfcli.c \
        "$asan_dir/util.o" "$asan_dir/pdf.o" "$asan_dir/sixel.o" "$asan_dir/term.o" "$asan_dir/mupdf_opt.o" \
        "${LIBS[@]}" -Wl,--gc-sections -o "$asan_unit"
    "$asan_unit"

    local asan_app="$BUILD_DIR/pdf-cli-asan"
    $CC "${ASAN_FLAGS[@]}" "${ASAN_OBJS[@]}" "${LIBS[@]}" -Wl,--gc-sections -o "$asan_app"
    echo -e "===> ASan & UBSan unit checks passed cleanly (0 leaks, 0 errors)!\n"

    echo "===> Building & Running Interactive PTY Terminal Simulation on ASan binary..."
    local sim_bin="$BUILD_DIR/test_simulation"
    $CC "${BASE_CFLAGS[@]}" tests/test_simulation.c -o "$sim_bin"
    "$sim_bin" "$asan_app"
    echo "===> Simulation suite passed cleanly under ASan!"

    echo -e "\n===> Running Linter Checks (GCC -fanalyzer & Clangd)..."
    do_lint
}

generate_synthetic_pdf() {
    local out_pdf="$1"
    echo "===> Generating synthetic stress PDF at $out_pdf..."
    python3 - "$out_pdf" << 'PYEOF'
import sys

out_path = sys.argv[1]
num_pages = 20
objects = []

def add_obj(body: str) -> int:
    objects.append(body)
    return len(objects)

catalog_id = add_obj("")
pages_id = add_obj("")
font_id = add_obj("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>")

page_ids = []
for p in range(1, num_pages + 1):
    lines = ["BT /F1 18 Tf 72 740 Td", f"(Synthetic Stress Page {p}) Tj", "0 -24 Td /F1 11 Tf"]
    for line_idx in range(1, 35):
        lines.append(f"(Line {line_idx:02d}: the pdf-cli benchmark stress text payload for the rendering and search) Tj 0 -16 Td")
    lines.append("ET")
    lines.append("q 0.2 0.4 0.8 RG 2 w 72 100 468 40 re S Q")
    stream_data = "\n".join(lines).encode("ascii")
    content_id = add_obj(f"<< /Length {len(stream_data)} >>\nstream\n{stream_data.decode('ascii')}\nendstream")
    page_id = add_obj(
        f"<< /Type /Page /Parent {pages_id} 0 R /MediaBox [0 0 612 792] "
        f"/Resources << /Font << /F1 {font_id} 0 R >> >> /Contents {content_id} 0 R >>"
    )
    page_ids.append(page_id)

outlines_id = add_obj("")
o1_id = add_obj("")
o2_id = add_obj("")
o3_id = add_obj("")
o4_id = add_obj("")
objects[outlines_id - 1] = f"<< /Type /Outlines /First {o1_id} 0 R /Last {o4_id} 0 R /Count 4 >>"
objects[o1_id - 1] = f"<< /Title (Chapter 1: Overview) /Parent {outlines_id} 0 R /Next {o2_id} 0 R /Dest [{page_ids[0]} 0 R /Fit] >>"
objects[o2_id - 1] = f"<< /Title (Chapter 2: Stress Payload) /Parent {outlines_id} 0 R /Prev {o1_id} 0 R /Next {o3_id} 0 R /Dest [{page_ids[4]} 0 R /Fit] >>"
objects[o3_id - 1] = f"<< /Title (Chapter 3: Mid Section) /Parent {outlines_id} 0 R /Prev {o2_id} 0 R /Next {o4_id} 0 R /Dest [{page_ids[9]} 0 R /Fit] >>"
objects[o4_id - 1] = f"<< /Title (Chapter 4: Conclusion) /Parent {outlines_id} 0 R /Prev {o3_id} 0 R /Dest [{page_ids[14]} 0 R /Fit] >>"

kids = " ".join(f"{pid} 0 R" for pid in page_ids)
objects[catalog_id - 1] = f"<< /Type /Catalog /Pages {pages_id} 0 R /Outlines {outlines_id} 0 R >>"
objects[pages_id - 1] = f"<< /Type /Pages /Kids [{kids}] /Count {len(page_ids)} >>"

buf = bytearray(b"%PDF-1.4\n")
offsets = []
for idx, body in enumerate(objects, start=1):
    offsets.append(len(buf))
    buf.extend(f"{idx} 0 obj\n{body}\nendobj\n".encode("ascii"))

xref_offset = len(buf)
buf.extend(f"xref\n0 {len(objects) + 1}\n0000000000 65535 f \n".encode("ascii"))
for off in offsets:
    buf.extend(f"{off:010d} 00000 n \n".encode("ascii"))
buf.extend(f"trailer\n<< /Size {len(objects) + 1} /Root {catalog_id} 0 R >>\nstartxref\n{xref_offset}\n%%EOF\n".encode("ascii"))

with open(out_path, "wb") as f:
    f.write(buf)
PYEOF
}

do_bench() {
    local mode="full"
    local runs=""
    local profile=1
    local save_baseline=0
    local compare_file=""
    local pdfs=()

    while [[ $# -gt 0 ]]; do
        case "$1" in
            --quick) mode="quick"; shift ;;
            --mode)
                if [[ $# -lt 2 ]]; then echo "Error: --mode requires full or quick" >&2; exit 1; fi
                if [[ "$2" != "full" && "$2" != "quick" ]]; then
                    echo "Error: --mode must be 'full' or 'quick' (got '$2')" >&2
                    exit 1
                fi
                mode="$2"; shift 2 ;;
            --runs)
                if [[ $# -lt 2 ]]; then echo "Error: --runs requires a number" >&2; exit 1; fi
                runs="$2"; shift 2 ;;
            --profile) profile=1; shift ;;
            --no-profile) profile=0; shift ;;
            --save-baseline) save_baseline=1; shift ;;
            --compare)
                if [[ $# -lt 2 || -z "$2" ]]; then echo "Error: --compare requires a file" >&2; exit 1; fi
                compare_file="$2"; shift 2 ;;
            --) shift; pdfs+=("$@"); break ;;
            -h|--help)
                echo "Usage: $0 bench [--quick] [--mode full|quick] [--runs N] [--profile|--no-profile] [--save-baseline] [--compare <file>] [--] [pdf1 pdf2 ...]"
                return 0 ;;
            -*)
                echo "Unknown bench option: $1" >&2
                exit 1 ;;
            *)
                pdfs+=("$1"); shift ;;
        esac
    done

    if [[ -z "$runs" ]]; then
        if [[ "$mode" == "quick" ]]; then
            runs=1
        else
            runs=3
        fi
    fi

    if [[ ! "$runs" =~ ^[1-9][0-9]*$ ]]; then
        echo "Error: --runs must be a positive integer (got '$runs')" >&2
        exit 1
    fi

    if [[ -n "$compare_file" && ! -f "$compare_file" ]]; then
        echo "Error: --compare file not found: $compare_file" >&2
        exit 1
    fi

    echo "===> Building unstripped benchmark binary (pdf-cli-bench)..."
    local bench_obj_dir="$BUILD_DIR/bench_obj"
    local BENCH_CFLAGS=("$STD_FLAG" -O2 -g -fno-omit-frame-pointer $ARCH_FLAGS "${WARN_FLAGS[@]}" -D_POSIX_C_SOURCE=200809L -D_GNU_SOURCE -DPDFCLI_TRACE -ffunction-sections -fdata-sections)
    mkdir -p "$bench_obj_dir"
    local config_str="$CC ${BENCH_CFLAGS[*]}"
    if [[ ! -f "$bench_obj_dir/.config_hash" || "$(cat "$bench_obj_dir/.config_hash")" != "$config_str" ]]; then
        rm -f "$bench_obj_dir"/*.o "$bench_obj_dir"/*.d
        echo "$config_str" > "$bench_obj_dir/.config_hash"
    fi

    local BENCH_OBJS=()
    for src in "${SRCS[@]}"; do
        local base
        base="$(basename "$src" .c)"
        local obj="$bench_obj_dir/${base}.o"
        local dep="$bench_obj_dir/${base}.d"
        BENCH_OBJS+=("$obj")

        local rebuild=0
        if [[ ! -f "$obj" || "$src" -nt "$obj" ]]; then
            rebuild=1
        elif [[ -f "$dep" ]]; then
            while IFS= read -r header; do
                if [[ -n "$header" && -f "$header" && "$header" -nt "$obj" ]]; then
                    rebuild=1
                    break
                fi
            done < <(tr ' ' '\n' < "$dep" | grep -v ':$' | grep -v '^$' | sed 's/\\$//' || true)
        fi

        if [[ "$rebuild" -eq 1 ]]; then
            echo "  [CC-BENCH] $src"
            $CC "${BENCH_CFLAGS[@]}" "${INCLUDES[@]}" -MMD -MP -c "$src" -o "$obj"
        fi
    done

    prepare_opt_libs
    local bench_bin="$BUILD_DIR/pdf-cli-bench"
    echo "  [LINK-BENCH] $bench_bin"
    $CC "${BENCH_CFLAGS[@]}" "${BENCH_OBJS[@]}" "${LIBS[@]}" -no-pie -Wl,--gc-sections -o "$bench_bin"

    local bench_sim_bin="$BUILD_DIR/bench_sim"
    if [[ ! -f "$bench_sim_bin" || bench/bench_sim.c -nt "$bench_sim_bin" ]]; then
        echo "  [CC-BENCH] bench/bench_sim.c"
        $CC "${BASE_CFLAGS[@]}" bench/bench_sim.c -o "$bench_sim_bin"
    fi

    if [[ ${#pdfs[@]} -eq 0 ]]; then
        if [[ -f "$HOME/Downloads/Book-1.pdf" || -f "$HOME/Downloads/Unit-All.pdf" ]]; then
            [[ -f "$HOME/Downloads/Book-1.pdf" ]] && pdfs+=("$HOME/Downloads/Book-1.pdf")
            [[ -f "$HOME/Downloads/Unit-All.pdf" ]] && pdfs+=("$HOME/Downloads/Unit-All.pdf")
        else
            local synth_pdf="$BUILD_DIR/bench/synthetic_stress.pdf"
            mkdir -p "$BUILD_DIR/bench"
            generate_synthetic_pdf "$synth_pdf"
            pdfs+=("$synth_pdf")
        fi
    fi

    local out_dir="$BUILD_DIR/bench/latest"
    rm -rf "$out_dir"
    mkdir -p "$out_dir" "$out_dir/prof_tmp"

    local bench_bin_abs
    bench_bin_abs="$(cd "$(dirname "$bench_bin")" && pwd)/$(basename "$bench_bin")"
    local out_dir_abs
    out_dir_abs="$(cd "$out_dir" && pwd)"

    echo "===> [Pass 1/3] Running clean PTY benchmark (mode=$mode, runs=$runs)..."
    "$bench_sim_bin" --bin "$bench_bin_abs" --out-dir "$out_dir_abs" --runs "$runs" --mode "$mode" "${pdfs[@]}"

    local doc_names=()
    for idx in "${!pdfs[@]}"; do
        local base
        base="$(basename "${pdfs[$idx]}")"
        local dup_count=0
        for other in "${pdfs[@]}"; do
            if [[ "$(basename "$other")" == "$base" ]]; then
                dup_count=$((dup_count + 1))
            fi
        done
        if [[ "$dup_count" -gt 1 || "$base" == "multitab" || "$base" == "ctrl_c_verify" ]]; then
            doc_names+=("${idx}_${base}")
        else
            doc_names+=("$base")
        fi
    done

    if [[ "$profile" -eq 1 ]]; then
        if [[ -f /usr/lib/libprofiler.so ]]; then
            echo "===> [Pass 2/3] Running CPU profiling (gperftools libprofiler)..."
            for idx in "${!pdfs[@]}"; do
                local pdf="${pdfs[$idx]}"
                local doc="${doc_names[$idx]}"
                local cpu_marker="$out_dir_abs/prof_tmp/cpu_${doc}.done"
                local cpu_wrap="$out_dir_abs/prof_tmp/cpu_wrap.sh"
                local q_marker q_pdf q_prof q_bin
                printf -v q_marker '%q' "$cpu_marker"
                printf -v q_pdf '%q' "$pdf"
                printf -v q_prof '%q' "$out_dir_abs/cpu_${doc}.prof"
                printf -v q_bin '%q' "$bench_bin_abs"
                rm -f "$cpu_marker"
                {
                    printf '#!/usr/bin/env bash\n'
                    printf 'MARKER=%s\n' "$q_marker"
                    printf 'TARGET_PDF=%s\n' "$q_pdf"
                    printf 'PROF_PATH=%s\n' "$q_prof"
                    printf 'TARGET_BIN=%s\n' "$q_bin"
                    cat << 'EOF'
if [[ ! -f "$MARKER" && $# -eq 1 && "$1" == "$TARGET_PDF" ]]; then
    : > "$MARKER"
    exec env LD_PRELOAD=/usr/lib/libprofiler.so CPUPROFILE="$PROF_PATH" CPUPROFILE_FREQUENCY=1000 "$TARGET_BIN" "$@"
fi
exec "$TARGET_BIN" "$@"
EOF
                } > "$cpu_wrap"
                chmod +x "$cpu_wrap"
                "$bench_sim_bin" --bin "$cpu_wrap" --out-dir "$out_dir_abs/prof_tmp" --runs 1 --mode quick --single-only --no-trace "$pdf"
            done
        else
            echo "Notice: /usr/lib/libprofiler.so not found, skipping CPU profiling."
        fi

        if [[ -f /usr/lib/libtcmalloc_and_profiler.so ]]; then
            echo "===> [Pass 3/3] Running Heap profiling (gperftools libtcmalloc_and_profiler)..."
            : > "$out_dir_abs/heap_stderr.log"
            for idx in "${!pdfs[@]}"; do
                local pdf="${pdfs[$idx]}"
                local doc="${doc_names[$idx]}"
                local heap_marker="$out_dir_abs/prof_tmp/heap_${doc}.done"
                local heap_wrap="$out_dir_abs/prof_tmp/heap_wrap.sh"
                local q_marker q_pdf q_heap q_bin q_log
                printf -v q_marker '%q' "$heap_marker"
                printf -v q_pdf '%q' "$pdf"
                printf -v q_heap '%q' "$out_dir_abs/heap_${doc}"
                printf -v q_bin '%q' "$bench_bin_abs"
                printf -v q_log '%q' "$out_dir_abs/heap_stderr.log"
                rm -f "$heap_marker"
                {
                    printf '#!/usr/bin/env bash\n'
                    printf 'MARKER=%s\n' "$q_marker"
                    printf 'TARGET_PDF=%s\n' "$q_pdf"
                    printf 'HEAP_PATH=%s\n' "$q_heap"
                    printf 'TARGET_BIN=%s\n' "$q_bin"
                    printf 'LOG_PATH=%s\n' "$q_log"
                    cat << 'EOF'
if [[ ! -f "$MARKER" && $# -eq 1 && "$1" == "$TARGET_PDF" ]]; then
    : > "$MARKER"
    exec env LD_PRELOAD=/usr/lib/libtcmalloc_and_profiler.so HEAPPROFILE="$HEAP_PATH" "$TARGET_BIN" "$@" 2>> "$LOG_PATH"
fi
exec "$TARGET_BIN" "$@"
EOF
                } > "$heap_wrap"
                chmod +x "$heap_wrap"
                "$bench_sim_bin" --bin "$heap_wrap" --out-dir "$out_dir_abs/prof_tmp" --runs 1 --mode quick --single-only --no-trace "$pdf"
            done
        else
            echo "Notice: /usr/lib/libtcmalloc_and_profiler.so not found, skipping Heap profiling."
        fi
    fi

    rm -rf "$out_dir_abs/prof_tmp"

    local analyze_args=(--bench-dir "$out_dir_abs" --bin "$bench_bin_abs")
    if [[ "$save_baseline" -eq 1 ]]; then
        analyze_args+=(--save-baseline "$BUILD_DIR/bench/baseline.json")
    fi
    if [[ -n "$compare_file" ]]; then
        analyze_args+=(--compare "$compare_file")
    fi

    echo "===> Analyzing benchmark artifacts..."
    python3 bench/bench_analyze.py "${analyze_args[@]}"
    echo "===> Benchmark complete! Artifacts in: $out_dir"
}

do_clean() {
    rm -rf "$BUILD_DIR" "$BINARY"
    echo "===> Clean complete."
}

do_install() {
    do_build
    mkdir -p "$PREFIX"
    install -Dm755 "$BINARY" "$PREFIX/$(basename "$BINARY")"
    echo "===> Clean install complete: $PREFIX/$(basename "$BINARY")"
}

case "${1:-build}" in
    build) do_build ;;
    test) do_test ;;
    lint) do_lint ;;
    bench) shift; do_bench "$@" ;;
    clean) do_clean ;;
    install) do_install ;;
    *) echo "Usage: $0 {build|test|lint|bench|clean|install}"; exit 1 ;;
esac
