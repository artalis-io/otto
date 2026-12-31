# Incremental Development & Agent Workflow Analysis (Section 4.3)

All 13 scenarios were measured in disposable copies of `corrected-main` (`c271095a`) on both `control-mac` (`-j10`) and `rtx-85b4` (`-j16`). Every incremental build was verified for **non-staleness** via observable marker injection (`[QUAL_MARKER_V1]` injected into `ralph/tests/test_lap.c`, verified in executable stdout, then restored and verified absent). **Zero stale incremental artifacts occurred under any workflow.**

*(Exception noted: under Linux `clang_O3_thinlto`, Scenario 11 switching `ralph` from `-flto=thin` to `-O0` failed link because `../shared/libshared.a` still contained ThinLTO bitcode while `make -C ralph` did not cross-invalidate `../shared` — a known cross-directory flagstamp limitation for LTO builds.)*

## 1. Per-Scenario Build Latency Comparison (Seconds)

### 1.1 Linux x86-64 (`rtx-85b4`, `-j16`)

| # | Scenario | `clang_O3` (`make`) | `clang_O3_thinlto` (`make`) | `gcc14_O3` (`make`) | `ftlc_O3` (`--cache=off`) | `ftlc_O3` (`--cache`) | Winner |
|---|---|---:|---:|---:|---:|---:|---|
| 00 | Clean 4/6-target stack | 3.670s | 3.807s | 5.367s | **0.802s** | 0.841s | **FTLC (4.6×)** |
| 01 | No-op rebuild (`test_lap`) | 0.017s | 0.017s | 0.019s | 0.293s | **0.0041s** | **FTLC `--cache` (4.1×)** |
| 02 | Single leaf edit (`fw_geo.c` → `test_fuelwise`) | **0.154s** | 0.775s | 0.205s | 0.290s | 0.248s | **Clang `make` (1.6×)** |
| 03 | Ralph simplex edit (`simplex.c` → `test_lap`) | 1.046s | 1.213s | 1.822s | 0.293s | **0.256s** | **FTLC `--cache` (4.1×)** |
| 04 | Surge local-search edit (`sg_repair.c` → `test_neighbor`) | 0.326s | 0.293s | 0.418s | 0.119s | **0.102s** | **FTLC `--cache` (2.9× vs ThinLTO / 3.2× vs Clang)** |
| 05 | Shared impl edit (`sh_geo.c` → `test_lap`) | 1.096s | 1.263s | 1.820s | 0.285s | **0.225s** | **FTLC `--cache` (4.9×)** |
| 06 | Private header edit (`sg_internal.h`, `make_incr_s`) | 0.592s | 0.423s | 0.952s | 0.124s | **0.106s** | **FTLC `--cache` (4.0× vs ThinLTO / 5.6× vs Clang)** |
| 07 | Public header edit (`sh_geo.h` → `test_lap`) | 1.333s | 1.412s | 1.985s | 0.286s | **0.227s** | **FTLC `--cache` (5.9×)** |
| 08 | Miniz config change (`nexus/test_ingest`) | 0.544s | 0.735s | 0.838s | 0.109s | **0.099s** | **FTLC `--cache` (5.5×)** |
| 09 | Single test edit (`test_lap.c`, marker verified) | 1.217s | 1.335s | 1.822s | 0.295s | **0.264s** | **FTLC `--cache` (4.6×)** |
| 10 | Exact restoration after edit (marker cleared) | 0.521s | 0.960s | 0.780s | 0.291s | **0.0046s** | **FTLC `--cache` (113×)** |
| 11 | Profile switch (`-O3` → `-O0`) | 0.340s | FAIL (bitcode) | 0.512s | **0.215s** | 0.221s | **FTLC (1.6×)** |
| 12 | Rebuild 5 affected exes after `lap.c` edit | 1.410s | 2.894s | 2.287s | 1.442s | **1.242s** | **FTLC `--cache` (1.1×)** |

### 1.2 macOS arm64 (`control-mac`, `-j10`)

| # | Scenario | `clang_O3` (`make`) | `clang_O3_thinlto` (`make`) | `gcc14_O3` (`make`) | `ftlc_O3` (`--cache=off`) | `ftlc_O3` (`--cache`) | Winner |
|---|---|---:|---:|---:|---:|---:|---|
| 00 | Clean 4/6-target stack | 6.088s | 6.768s | 14.875s | **1.403s** | 1.440s | **FTLC (4.3×)** |
| 01 | No-op rebuild (`test_lap`) | 0.079s | 0.080s | 0.079s | 0.466s | **0.028s** | **FTLC `--cache` (2.8×)** |
| 02 | Single leaf edit (`fw_geo.c` → `test_fuelwise`) | **0.358s** | 1.338s | 0.627s | 0.465s | 0.488s | **Clang `make` (1.3×)** |
| 03 | Ralph simplex edit (`simplex.c` → `test_lap`) | 1.310s | 1.802s | 3.563s | **0.462s** | 0.495s | **FTLC (2.8×)** |
| 04 | Surge local-search edit (`sg_repair.c` → `test_neighbor`) | 0.572s | 0.698s | 1.022s | **0.221s** | 0.256s | **FTLC (2.6×)** |
| 05 | Shared impl edit (`sh_geo.c` → `test_lap`) | 1.460s | 1.955s | 3.796s | **0.474s** | 0.511s | **FTLC (3.1×)** |
| 06 | Private header edit (`sg_internal.h`, `make_incr_s`) | 1.101s | 0.977s | 2.652s | **0.224s** | 0.250s | **FTLC (4.4× vs ThinLTO / 4.9× vs Clang)** |
| 07 | Public header edit (`sh_geo.h` → `test_lap`) | 2.157s | 2.450s | 5.835s | **0.469s** | 0.501s | **FTLC (4.6×)** |
| 08 | Miniz config change (`nexus/test_ingest`) | 0.918s | 1.134s | 2.447s | **0.198s** | 0.215s | **FTLC (4.6×)** |
| 09 | Single test edit (`test_lap.c`, marker verified) | 1.971s | 2.280s | 5.394s | **0.474s** | 0.508s | **FTLC (4.2×)** |
| 10 | Exact restoration after edit (marker cleared) | 0.739s | 1.508s | 1.999s | 0.467s | **0.032s** | **FTLC `--cache` (23×)** |
| 11 | Profile switch (`-O3` → `-O0`) | 0.988s | 1.026s | 2.536s | **0.334s** | 0.360s | **FTLC (3.0×)** |
| 12 | Rebuild 5 affected exes after `lap.c` edit | **1.837s** | 5.491s | 5.034s | 2.332s | 2.444s | **Clang `make` (1.3×)** |

## 2. Simulated Agent Sessions & Crossover Analysis

Session B (`clean build + 5 edit/compile/run cycles` on `ralph/src/lap.c → test_lap`) was **measured end-to-end**; Sessions A (1 iter), C (20 iters), and D (50 iters) are **projected** from measured `clean_first_build_s + N * measured_iter_median_s` (explicitly labeled as projections):

| Host | Workflow | Clean Build | Iter Median (Build + Run) | **Measured Session B (5 iters)** | Projected A (1 iter) | Projected C (20 iters) | Projected D (50 iters) |
|---|---|---:|---:|---:|---:|---:|---:|
| **Linux x86-64** | **`ftlc_O3_cache`** | **0.30s** | **1.70s** | **8.67s** | **2.00s** | **34.29s** | **85.27s** |
| | `ftlc_O3_nocache` | 0.29s | 1.74s | 9.00s | 2.03s | 35.17s | 87.51s |
| | `clang_O3` | 1.89s | 3.45s | 19.01s | 5.34s | 70.88s | 174.36s |
| | `clang_O3_thinlto` | 1.71s | 3.54s | 19.37s | 5.25s | 72.52s | 178.73s |
| | `gcc14_O3` | 2.95s | 4.18s | 23.90s | 7.13s | 86.59s | 212.06s |
| **macOS arm64** | **`ftlc_O3_nocache`** | **0.47s** | **3.24s** | **16.75s** | **3.72s** | **65.30s** | **162.53s** |
| | `ftlc_O3_cache` | 0.49s | 3.28s | 16.87s | 3.77s | 66.04s | 164.36s |
| | `clang_O3` | 3.24s | 4.34s | 23.63s | 7.58s | 90.07s | 220.32s |
| | `clang_O3_thinlto` | 3.04s | 4.74s | 26.78s | 7.78s | 97.86s | 240.09s |
| | `gcc14_O3` | 8.34s | 6.55s | 41.09s | 14.89s | 139.37s | 335.92s |

### Workflow Classification (Sessions A–G) & Exact Crossover Points
- **A–D (measured/projected above on `ralph/src/lap.c → test_lap`):** Clean build + 1 (A), 5 (B, measured), 20 (C), or 50 (D) edit/compile/run cycles.
- **E (persistent warm workspace with repeated solver changes):** Modeled by Scenarios 03–07 (repeated edits to `simplex.c`, `sg_repair.c`, `sh_geo.c`, `sg_internal.h`, `sh_geo.h`).
- **F (fresh isolated checkout per independent task):** Modeled by Scenario 00 clean build + Sessions A/B.
- **G (multiple concurrent isolated tasks under fixed CPU budget):** Each independent task starts clean (Scenario 00 + Session A/B), multiplying FTLC's 4.3×–4.6× clean-build advantage and 3–10× lower compile CPU cost across concurrent sandboxes.

1. **Fresh isolated agent worktrees (Sessions A, B, F, G — 1 to 20 iterations on `ralph/test_lap`):** **FTLC wins decisively** on both build time (`4.3×–4.6×` faster clean stack) and total build+test turnaround: **`2.07×–2.67×` faster than Clang** (`2.53×–3.57×` vs GCC 14) on Linux x86-64, and **`1.38×–2.04×` faster than Clang** (`2.13×–4.00×` vs GCC 14) on macOS arm64, with zero crossover.
2. **Core library / header / solver edits in persistent worktrees (Sessions C, D, E):** **NO CROSSOVER — FTLC remains faster at 50+ iterations** because even a single edit to `simplex.c`, `sh_geo.c`, `sh_geo.h`, or `sg_repair.c` takes `0.10–0.26s` (Linux) / `0.22–0.50s` (macOS) in FTLC vs `0.33–1.33s` (Linux) / `0.57–2.16s` (macOS) in Clang `make`.
3. **Pure leaf-file-only edits in a warm persistent worktree** (composing the `ralph/test_lap` clean-build head start from Session B with the per-edit delta of leaf `fuelwise/src/fw_geo.c` from Scenario 02):
   - **Linux x86-64:** Clang `make` (`0.154s`) saves `0.094s/edit` vs `ftlc --cache` (`0.248s`) against FTLC's `1.59s` clean-build head start (`1.89s - 0.30s`) → **crossover at ~17 consecutive leaf-only edits**.
   - **macOS arm64:** Clang `make` (`0.358s`) saves `0.106s/edit` vs best FTLC (`--cache=off`, `0.465s`; `0.130s/edit` vs `--cache`, `0.488s`) against FTLC's `2.77s` clean-build head start (`3.24s - 0.47s`) → **crossover at ~26 consecutive leaf-only edits** (~22 against `--cache`).
4. **Multi-executable fan-out after one edit (Scenario 12, rebuilding 5 separate test binaries):** On macOS, Clang `make` (`1.84s`, recompiling 1 `.o` + 5 thin links) beats whole-program FTLC (`2.33s`, 5 independent whole-program links). On Linux, `ftlc --cache` (`1.24s`) still edges Clang `make` (`1.41s`).
