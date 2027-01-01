#!/usr/bin/env bash
# scripts/ftlc-check.sh -- Opt-in FTLC fast diagnostic & test-suite helper for OTTO
#
# Non-default development/CI-advisory tool. Does NOT alter OTTO's default
# production compilers (Clang / GCC) or introduce any permanent FTLC build
# dependency.
#
# Scope (reconciled with docs/audits/ftlc-qualification/):
#   Core TUs    : 214 C translation units across all 9 core libraries
#                 (shared + miniz + tre, arbor, ralph, fuelwise, velo,
#                 carta, locus, surge, nexus).
#   Test suites : 60 core suites with --test / --all (all 59 qualification
#                 suites plus ralph/tests/test_edge_cases.c; 59 if
#                 shared/tests/test_render.c is not yet present).
#                 Pass --fast with --test/--all to skip the slow
#                 surge/tests/test_surge.c (~46s Linux / ~92s macOS) with
#                 an explicit notice.
#   Excluded    : Non-core / external-dep / sanitizer-only / data-dependent
#                 targets (Keel HTTP API servers, sh_httpasync/sh_httpserver,
#                 libFuzzer harnesses, GLPK oracle, OSRM comparison,
#                 locus/tests/test_pbf_parse requiring external PBF fixture,
#                 test_surge_tsan, and Ralph deep-regression harnesses).
#
# Usage:
#   scripts/ftlc-check.sh [options]
#
# Options:
#   --diagnostics     Compile all 214 core C translation units with -Wno-padding
#                     and report warnings/errors (default if no mode given)
#   --test            Build and run all applicable core C test suites with FTLC
#   --all             Run both --diagnostics and --test
#   --fast            With --test/--all, skip surge/tests/test_surge.c (explicitly reported)
#   --ftlc PATH       Path to ftlc binary (default: $FTLC or `command -v ftlc`)
#   --cache           Enable FTLC incremental cache (default: disabled)
#   --no-cache        Disable FTLC cache (--cache=off, default)
#   --opt LEVEL       Optimization level: -O0, -O2, -O3 (default: -O3)
#   -j N              Parallel worker jobs (default: nproc / hw.ncpu)
#   --keep-tmp        Preserve temporary build directory for inspection
#   -h, --help        Show this help message
#
# Exit codes:
#   0  All requested checks passed
#   1  Compile, link, or test failure
#   2  Usage error or ftlc binary not found

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

MODE_DIAG=0
MODE_TEST=0
FAST_MODE=0
FTLC_BIN="${FTLC:-}"
USE_CACHE=0
OPT_LEVEL="-O3"
JOBS=""
KEEP_TMP=0

usage() {
    sed -n '2,43p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --diagnostics) MODE_DIAG=1; shift ;;
        --test)        MODE_TEST=1; shift ;;
        --all)         MODE_DIAG=1; MODE_TEST=1; shift ;;
        --fast)        FAST_MODE=1; shift ;;
        --ftlc)
            [[ $# -ge 2 ]] || { echo "error: --ftlc requires a path" >&2; exit 2; }
            FTLC_BIN="$2"; shift 2 ;;
        --cache)       USE_CACHE=1; shift ;;
        --no-cache)    USE_CACHE=0; shift ;;
        --opt)
            [[ $# -ge 2 ]] || { echo "error: --opt requires -O0|-O2|-O3" >&2; exit 2; }
            case "$2" in
                -O0|-O2|-O3) OPT_LEVEL="$2" ;;
                *) echo "error: invalid --opt '$2' (expected -O0, -O2, or -O3)" >&2; exit 2 ;;
            esac
            shift 2 ;;
        -j)
            [[ $# -ge 2 ]] || { echo "error: -j requires a positive integer" >&2; exit 2; }
            [[ "$2" =~ ^[1-9][0-9]*$ ]] || { echo "error: invalid -j '$2' (expected positive integer)" >&2; exit 2; }
            JOBS="$2"; shift 2 ;;
        --keep-tmp)    KEEP_TMP=1; shift ;;
        -h|--help)     usage; exit 0 ;;
        *)
            echo "error: unknown option '$1'" >&2
            usage >&2
            exit 2 ;;
    esac
done

if [[ $MODE_DIAG -eq 0 && $MODE_TEST -eq 0 ]]; then
    MODE_DIAG=1
fi

if [[ -z "$FTLC_BIN" ]]; then
    if command -v ftlc >/dev/null 2>&1; then
        FTLC_BIN="$(command -v ftlc)"
    else
        echo "error: ftlc binary not found in PATH (pass --ftlc /path/to/ftlc or set FTLC=...)" >&2
        exit 2
    fi
fi

if [[ ! -x "$FTLC_BIN" ]]; then
    echo "error: ftlc binary is not executable: $FTLC_BIN" >&2
    exit 2
fi

if [[ -z "$JOBS" ]]; then
    if command -v nproc >/dev/null 2>&1; then
        JOBS="$(nproc)"
    elif command -v sysctl >/dev/null 2>&1; then
        JOBS="$(sysctl -n hw.ncpu 2>/dev/null || echo 4)"
    else
        JOBS=4
    fi
fi

CACHE_FLAG="--cache=off"
if [[ $USE_CACHE -eq 1 ]]; then
    CACHE_FLAG="--cache"
fi

COMMON_FLAGS=(
    "$CACHE_FLAG" "$OPT_LEVEL" -std=c11 -Wall -Wextra -Wno-padding
    -ffp-contract=off -fno-finite-math-only -D_GNU_SOURCE
)

WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/otto-ftlc-check.XXXXXX")"
cleanup() {
    if [[ $KEEP_TMP -eq 0 ]]; then
        rm -rf "$WORK_DIR"
    else
        echo "Preserved temporary directory: $WORK_DIR"
    fi
}
trap cleanup EXIT

echo "FTLC binary : $FTLC_BIN ($("$FTLC_BIN" --version 2>&1 | head -n 1 || true))"
echo "OTTO root   : $ROOT_DIR"
echo "Flags       : $OPT_LEVEL $CACHE_FLAG -j$JOBS$([[ $FAST_MODE -eq 1 ]] && echo ' --fast')"

python3 - "$ROOT_DIR" "$FTLC_BIN" "$WORK_DIR" "$MODE_DIAG" "$MODE_TEST" "$FAST_MODE" "$JOBS" "${COMMON_FLAGS[@]}" <<'PYEOF'
import concurrent.futures
import re
import subprocess
import sys
import time
from pathlib import Path

root = Path(sys.argv[1])
ftlc = sys.argv[2]
work = Path(sys.argv[3])
mode_diag = int(sys.argv[4])
mode_test = int(sys.argv[5])
fast_mode = int(sys.argv[6])
jobs = int(sys.argv[7])
common_flags = sys.argv[8:]

def detect_miniz_defs():
    """Read authoritative GNU-style MINIZ_DEFS from mk/toolchain.mk if present;
    else fall back to shared/Makefile & nexus/Makefile (-DMINIZ_NO_STDIO -DMINIZ_NO_TIME)."""
    tc = root / "mk/toolchain.mk"
    if tc.is_file():
        for line in re.findall(r"^\s*MINIZ_DEFS\s*:?=\s*(.+)$", tc.read_text(), re.M):
            defs = [tok for tok in line.split() if tok.startswith("-D")]
            if defs:
                return defs, True
    return ["-DMINIZ_NO_STDIO", "-DMINIZ_NO_TIME"], False

MINIZ_DEFS, HAS_UNIFIED_MINIZ = detect_miniz_defs()

def glob_c(rel_dir, exclude=()):
    d = root / rel_dir
    if not d.is_dir():
        return []
    out = []
    for p in sorted(d.rglob("*.c")):
        rel = p.relative_to(root).as_posix()
        if any(ex in rel for ex in exclude):
            continue
        out.append(rel)
    return out

# Exact 214 core library TUs matching docs/audits/ftlc-qualification/
# Excluded: sh_httpasync.c & sh_httpserver.c (require Keel HTTP headers for API servers).
# Included: sh_pal_windows.c (guarded by #ifdef _WIN32, matching shared/Makefile),
#           sh_pdf2struc.c & sh_pdf2struc_text.c (built into libsh_pdf2struc.a).
SHARED_CORE_SRCS = glob_c("shared/src", exclude=("sh_pdf2struc", "sh_httpasync.c", "sh_httpserver.c"))
PDF2STRUC_SRCS   = ["shared/src/sh_pdf2struc.c", "shared/src/sh_pdf2struc_text.c"]
MINIZ_BASE       = ["vendor/miniz/miniz.c", "vendor/miniz/miniz_tdef.c", "vendor/miniz/miniz_tinfl.c"]
MINIZ_ZIP        = ["vendor/miniz/miniz_zip.c"]
TRE_SRCS         = glob_c("vendor/tre")
ARBOR_SRCS       = glob_c("arbor/src")
RALPH_SRCS       = glob_c("ralph/src")
FUELWISE_SRCS    = glob_c("fuelwise/src")
VELO_SRCS        = glob_c("velo/src")
CARTA_SRCS       = glob_c("carta/src")
LOCUS_SRCS       = glob_c("locus/src")
SURGE_SRCS       = glob_c("surge/src")
NEXUS_SRCS       = glob_c("nexus/src")

ALL_LIBS = [
    ("shared",    SHARED_CORE_SRCS + MINIZ_BASE, ["-Ishared/include", "-Ivendor/miniz"]),
    ("pdf2struc", PDF2STRUC_SRCS, ["-Ishared/include", "-Ishared/src", "-Ivendor/miniz"]),
    ("arbor",     ARBOR_SRCS,    ["-Iarbor/include", "-Ishared/include"]),
    ("ralph",     RALPH_SRCS,    ["-Iralph/include", "-Iralph/src", "-Ishared/include"]),
    ("fuelwise",  FUELWISE_SRCS, ["-Ifuelwise/include", "-Iralph/include", "-Ishared/include"]),
    ("velo",      VELO_SRCS,     ["-Ivelo/include", "-Ishared/include"]),
    ("carta",     CARTA_SRCS,    ["-Icarta/include", "-Ishared/include", "-Ivendor/miniz"]),
    ("locus",     LOCUS_SRCS,    ["-Ilocus/include", "-Ishared/include"]),
    ("surge",     SURGE_SRCS,    ["-Isurge/include", "-Isurge/src", "-Iarbor/include", "-Ishared/include", "-DSG_HAS_THREADS"]),
    ("nexus",     NEXUS_SRCS + MINIZ_ZIP + TRE_SRCS, ["-Inexus/include", "-Ishared/include", "-Ivendor/miniz", "-Ivendor/tre"]),
]

def extra_flags_for(lib, src):
    if HAS_UNIFIED_MINIZ:
        if lib in ("shared", "pdf2struc", "nexus") or src.startswith("vendor/miniz/"):
            return MINIZ_DEFS
        return []
    if src.startswith("vendor/miniz/") or lib == "nexus":
        return MINIZ_DEFS
    return []

obj_dir = work / "obj"
obj_dir.mkdir(parents=True, exist_ok=True)

compile_tasks = []
for lib, srcs, incs in ALL_LIBS:
    for s in srcs:
        o = obj_dir / (s.replace("/", "_") + ".o")
        compile_tasks.append((lib, s, o, incs + extra_flags_for(lib, s)))

def compile_one(task):
    lib, src, obj, flags = task
    cmd = [ftlc, *common_flags, *flags, "-c", src, "-o", str(obj)]
    p = subprocess.run(cmd, cwd=root, capture_output=True, text=True)
    return (lib, src, obj, p.returncode, p.stderr)

t0 = time.monotonic()
fails = []
warn_count = 0
with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as ex:
    for lib, src, obj, rc, err in ex.map(compile_one, compile_tasks):
        if err.strip():
            for line in err.strip().splitlines():
                if "warning:" in line:
                    warn_count += 1
            if mode_diag or rc != 0:
                print(err.strip(), file=sys.stderr)
        if rc != 0:
            fails.append(src)
dt_c = time.monotonic() - t0

print(f"\n[diagnostics] Compiled {len(compile_tasks) - len(fails)}/{len(compile_tasks)} core TUs in {dt_c:.2f}s (warnings: {warn_count}, failures: {len(fails)})")
print("              Excluded non-core API TUs: shared/src/sh_httpasync.c, shared/src/sh_httpserver.c (Keel HTTP)")
if fails:
    print("Failed TUs:", ", ".join(fails), file=sys.stderr)
    sys.exit(1)

if not mode_test:
    sys.exit(0)

lib_objs = {
    lib: [str(obj_dir / (s.replace("/", "_") + ".o")) for s in srcs]
    for lib, srcs, _ in ALL_LIBS
}

# Reconciled core test suite set: all 59 qualification suites + ralph/tests/test_edge_cases.c
# (= 60 suites when shared/tests/test_render.c is present, 59 pre-PR #261).
# Note: surge/tests/test_loading_v2_oom.c directly #includes ../src/sg_loading_v2.c to
# interpose malloc/calloc failpoints, so sg_loading_v2.c.o is omitted from its direct
# object-list link to avoid duplicate symbol definitions.
SHARED_TESTS = [
    "shared/tests/test_shared.c",
    "shared/tests/test_csv.c",
    "shared/tests/test_eov.c",
    "shared/tests/test_font.c",
    "shared/tests/test_fs.c",
    "shared/tests/test_geojson.c",
    "shared/tests/test_inflate.c",
    "shared/tests/test_pal.c",
    "shared/tests/test_protobuf.c",
    "shared/tests/test_sh_json.c",
    "shared/tests/test_sha256.c",
    "shared/tests/test_xml.c",
]
if (root / "shared/tests/test_render.c").is_file():
    SHARED_TESTS.append("shared/tests/test_render.c")

SURGE_TESTS = [
    "surge/tests/test_axle.c",
    "surge/tests/test_loading.c",
    "surge/tests/test_loading_v2.c",
    "surge/tests/test_loading_v2_cancel.c",
    "surge/tests/test_loading_v2_oom.c",
    "surge/tests/test_neighbor.c",
    "surge/tests/test_profile_matrix.c",
    "surge/tests/test_time_budget.c",
    "surge/tests/test_transport_direct.c",
]
skipped_suites = []
if fast_mode:
    skipped_suites.append("surge/tests/test_surge.c (--fast)")
else:
    SURGE_TESTS.append("surge/tests/test_surge.c")

TEST_SPECS = [
    ("shared",   SHARED_TESTS,
     ["shared"], ["-Ishared/include", "-Ivendor/miniz"] + MINIZ_DEFS),
    ("shared",   ["shared/tests/test_pdf2struc.c"],
     ["pdf2struc", "shared"], ["-Ishared/include", "-Ishared/src", "-Ivendor/miniz"] + MINIZ_DEFS),
    ("arbor",    ["arbor/tests/test_arbor.c", "arbor/tests/test_ar_operators.c"],
     ["arbor", "shared"], ["-Iarbor/include", "-Ishared/include"]),
    ("ralph",    ["ralph/tests/test_main.c", "ralph/tests/test_lap.c", "ralph/tests/test_netflow.c",
                  "ralph/tests/test_detect.c", "ralph/tests/test_presolve.c", "ralph/tests/test_edge_cases.c",
                  "ralph/tests/test_lp.c", "ralph/tests/test_optim.c", "ralph/tests/test_api.c",
                  "ralph/tests/test_benders.c", "ralph/tests/test_refueling.c",
                  "ralph/tests/test_presolve_bandm.c", "ralph/tests/test_presolve_blend.c",
                  "ralph/tests/test_presolve_lotfi.c"],
     ["ralph", "shared"], ["-Iralph/include", "-Iralph/src", "-Ishared/include"]),
    ("fuelwise", ["fuelwise/tests/test_fuelwise.c", "fuelwise/tests/test_transport_direct.c"],
     ["fuelwise", "ralph", "shared"], ["-Ifuelwise/include", "-Iralph/include", "-Ishared/include"]),
    ("velo",     ["velo/tests/test_velo.c", "velo/tests/test_transport_direct.c"],
     ["velo", "shared"], ["-Ivelo/include", "-Ishared/include"]),
    ("carta",    ["carta/tests/test_carta.c", "carta/tests/test_metatile.c", "carta/tests/test_transport_direct.c"],
     ["carta", "shared"], ["-Icarta/include", "-Ishared/include", "-Ivendor/miniz"]),
    ("locus",    ["locus/tests/test_locus.c", "locus/tests/test_transport_direct.c"],
     ["locus", "shared"], ["-Ilocus/include", "-Ishared/include"]),
    ("surge",    SURGE_TESTS,
     ["surge", "arbor", "shared"], ["-Isurge/include", "-Isurge/src", "-Iarbor/include", "-Ishared/include", "-DSG_HAS_THREADS"]),
    ("nexus",    ["nexus/tests/test_diff.c", "nexus/tests/test_discover.c", "nexus/tests/test_emit.c",
                  "nexus/tests/test_ingest.c", "nexus/tests/test_issue.c", "nexus/tests/test_merge.c",
                  "nexus/tests/test_pipeline.c", "nexus/tests/test_regex_differential.c",
                  "nexus/tests/test_validate.c", "nexus/tests/test_verify.c", "nexus/tests/test_xform.c"],
     ["nexus", "shared"], ["-Inexus/include", "-Ishared/include", "-Ivendor/miniz", "-Ivendor/tre"] + MINIZ_DEFS),
]

bin_dir = work / "bin"
bin_dir.mkdir(parents=True, exist_ok=True)
test_jobs = []
missing = []
for mod, tests, deps, incs in TEST_SPECS:
    for t in tests:
        if not (root / t).is_file():
            missing.append(t)
            continue
        objs = []
        for dep in deps:
            for o in lib_objs[dep]:
                if t.endswith("test_loading_v2_oom.c") and o.endswith("sg_loading_v2.c.o"):
                    continue
                objs.append(o)
        out_bin = bin_dir / (mod + "_" + Path(t).stem)
        test_jobs.append((mod, t, objs, incs, out_bin))

if missing:
    print("error: missing test source(s) in TEST_SPECS: " + ", ".join(missing), file=sys.stderr)
    sys.exit(1)

def link_one(job):
    mod, t, objs, incs, out_bin = job
    cmd = [ftlc, *common_flags, *incs, t, *objs, "-lm", "-lpthread", "-o", str(out_bin)]
    p = subprocess.run(cmd, cwd=root, capture_output=True, text=True)
    return (mod, t, out_bin, p.returncode, p.stderr)

t_link = time.monotonic()
built = []
link_fails = []
with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as ex:
    for mod, t, out_bin, rc, err in ex.map(link_one, test_jobs):
        if rc == 0:
            built.append((mod, t, out_bin))
        else:
            link_fails.append((t, err))
dt_link = time.monotonic() - t_link
print(f"[test-build] Linked {len(built)}/{len(test_jobs)} core suites in {dt_link:.2f}s")
if skipped_suites:
    print("             Explicitly skipped: " + ", ".join(skipped_suites))
if link_fails:
    for t, err in link_fails:
        print(f"LINK FAIL {t}:\n{err}", file=sys.stderr)
    sys.exit(1)

t_run = time.monotonic()
run_fails = []
for mod, t, out_bin in built:
    p = subprocess.run([str(out_bin)], cwd=root / mod, capture_output=True, text=True)
    if p.returncode != 0:
        run_fails.append((t, p.returncode, p.stdout[-400:], p.stderr[-400:]))
dt_run = time.monotonic() - t_run
print(f"[test-run]   Passed {len(built) - len(run_fails)}/{len(built)} suites in {dt_run:.2f}s")
if run_fails:
    for t, rc, out, err in run_fails:
        print(f"TEST FAIL {t} (rc={rc}):\n{out}\n{err}", file=sys.stderr)
    sys.exit(1)
PYEOF
