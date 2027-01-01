# Qualification Methodology & Resource Discipline

## 1. Separation of Comparison Profiles

To prevent conflating missing features (OpenMP, SIMD intrinsics, stack hardening) with compiler codegen efficiency, all compiler configurations are evaluated under three explicitly separated profiles:

| Profile | Name | Definition | Purpose |
|---|---|---|---|
| **Profile A** | Matched Portable Core | Identical sources, `-O3 -std=c11 -ffp-contract=off -fno-finite-math-only`, OpenMP disabled, `-DSH_RENDER_FORCE_SCALAR -DCT_PNG_FORCE_SCALAR -DVL_LANDMARKS_FORCE_SCALAR` | Pure scalar codegen & optimizer comparison without SIMD or OpenMP skew |
| **Profile B** | Best Supported Serial | Native SIMD enabled (`-march=native` on Clang/GCC; native AVX2 on x86-64 FTLC, scalar fallback on arm64 FTLC), strict IEEE FP (`-ffp-contract=off -fno-finite-math-only`), OpenMP disabled; evaluated at `-O2`, `-O3`, ThinLTO, and Full LTO | Best single-threaded runtime performance per compiler under OTTO's numerical contract |
| **Profile C** | Actual Production | Existing `mk/toolchain.mk` flags including production hardening (`-fstack-protector-strong -D_FORTIFY_SOURCE=2 -fPIE -fno-common`, plus `-pie -Wl,-z,relro,-z,now` on Linux) and OpenMP where supported | Production deployment baseline. **FTLC is explicitly unsupported in Profile C** (rejects `-fopenmp`; `-D_FORTIFY_SOURCE=2` is a no-op; `-fstack-protector-strong` is unimplemented on `a64-macos`). |

Aggressive floating-point flags (`-ffast-math`, `-ffp-contract=fast`) are excluded from all qualification comparisons per `mk/toolchain.mk` and `CLAUDE.md` (except as a single isolated ablation cell in Section 6.1, labeled separately).

## 2. Measurement Discipline

- **Single workload per host:** No overlapping performance measurements were executed on the same physical machine. `control-mac` (arm64 macOS) and `rtx-85b4` (x86-64 Linux) ran independently on separate physical hardware.
- **Host cleanliness:**
  - `rtx-85b4` load average before start: `0.11, 0.19, 0.23`; both GPUs at `0%` utilization; 452 GiB free RAM; build parallelism capped at `-j16` default (`-j32` max scaling point out of 64 physical / 128 logical threads).
  - `control-mac` (8 Performance + 2 Efficiency cores, 32 GiB RAM): no competing build or inference jobs; P-core vs E-core scheduling behavior explicitly measured at `-j1, -j4, -j8, -j10`.
- **Warmup & Interleaving:**
  - Every runtime benchmark executed 1 untimed warmup run per binary prior to measurement (critical on macOS to eliminate first-launch Gatekeeper/AMFI ~0.3s startup overhead).
  - Repetitions were interleaved in deterministic shuffled order (`random.Random(20261231)`) across all compiler profiles to neutralize thermal drift and background variance.
- **Repetition counts:**
  - Short workloads (`bench_sizes 500`, `bench_routing`, `bench_carta`, `bench_locus`): **7 measured repetitions**.
  - Medium workloads (`bench_lap_perf`): **5 measured repetitions**.
  - Long workloads (`bench_solomon`, 6 instances × 2,000 ALNS iterations): **3 measured repetitions**.
- **Summary statistics:** Every benchmark reports sample count `n`, median, min, max, IQR (`Q3 - Q1`), standard deviation, peak resident set size (`ru_maxrss` via `/usr/bin/time -l` on macOS and `/usr/bin/time -f` on Linux), and executable size.
- **Output validation:** Every benchmark validates checksums/objectives outside timed regions.

## 3. Staged Matrix Coverage & Deliberate Omissions

| Stage | Covered Cells | Deliberate Omissions & Reasons |
|---|---|---|
| **Stage 1 (Correctness & Full 59-Suite Builds)** | Full 59-suite compile+link+run on `ftlc_O3`, `clang_O3`, `gcc14_O3`, `clang_O3_thinlto`, `gcc14_O3_lto` (both hosts). All remaining profiles (`-O0`, `-O2`, scalar, full LTO, `ftlc_O3_cache`, `prod_clang`, `prod_gcc14`, Linux `gcc13_O3`) built all 214 TUs + 10 archives + 6 benchmarks + 3 focused smoke suites (`test_render`, `test_ingest`, `test_lap`). | Running all 59 suites (especially `test_surge` at 90–187s each) on all 19 profiles × 2 hosts would add >4 hours with zero additional correctness signal over the 5 primary profiles + smoke suites. `prod_clang` on `rtx-85b4` failed cleanly at compile time (`<omp.h>` / `libomp-dev` not installed on system — recorded as unsupported without modifying system packages). |
| **Stage 2 (Build Scaling & Cold E2E)** | 214-TU library build scaling at `-j1,4,8,10` (macOS) and `-j1,4,8,16,32` (Linux) across 5 profiles (`ftlc_O3`, `clang_O3`, `clang_O3_thinlto`, `gcc14_O3`, `gcc14_O3_lto`). Cold E2E builds of `bench_sizes` (120 `.c`) and `bench_solomon` (77 `.c`) at `-j1` and `-j10`/`-j16` across 7 profiles including `ftlc_O3_cache` cold/warm. | True cold page-cache benchmarks (`echo 3 > /proc/sys/vm/drop_caches`) omitted because flushing OS caches requires root/sudo, which is prohibited. All clean-build timings reflect clean output directories + warm OS filesystem cache + disabled compiler cache (`--cache=off`) unless labeled `--cache`. |
| **Stage 3 (Runtime Benchmarks)** | All 6 compute benchmarks across 13–14 profiles on both hosts. `bench_solomon` (3 reps × 6 instances) evaluated on the 8–9 primary profiles (`ftlc_O3`, `clang_O3`, `clang_O3_thinlto`, `clang_O3_lto`, `gcc14_O3`, `gcc14_O2`, `gcc14_O3_lto`, `prod_clang`, Linux `gcc13_O3`). | Scalar-only profiles (`*_scalar`) omitted from `bench_solomon` because Surge contains zero SIMD intrinsics (verified in the cross-library SIMD audit documented in [correctness-findings.md](correctness-findings.md)). |
| **Stage 4 (Incremental, Differential, Root-Cause)** | All 13 incremental edit scenarios + observable-marker check + measured 5-iteration Agent Session B across 5 workflows on both hosts; 1,000 LPs + 1,000 LAPs + 1,000 Velo routes + 100 Surge VRP runs + 10,000 render + 10,000 norm across 5 compilers × 2 hosts; GCC Surge ablation + Mach-O SDK crossover + `libm` microbench. | Linux `perf stat` omitted on `rtx-85b4` because `perf` binary is not installed; root cause was already causally isolated via cross-platform comparison and Mach-O `sdk_version` crossover on macOS. |
