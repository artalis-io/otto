# Numerical Differential Qualification (Section 5)

## 1. Test Matrix & Scope

Self-contained deterministic C differential harnesses (`qual_differential.py`, preserved in durable evidence) were compiled and executed on **both `control-mac` (arm64 macOS) and `rtx-85b4` (x86-64 Linux)** across **five compiler configurations** (`ftlc_O3`, `clang_O3`, `clang_O3_thinlto`, `gcc14_O3`, `gcc14_O3_lto`) — **10 compiler × architecture combinations** total — using strict IEEE floating-point flags (`-ffp-contract=off -fno-finite-math-only`) and deterministic SplitMix64 instance generation.

| Domain | Instances | Seeds / Corpus | Independent Checks Verified |
|---|---:|---|---|
| **Ralph LP** (`lp_1000`) | 1,000 | Seed `0x20261231`; 10 problem classes (sparse, dense 85%, nonzero lower bounds, equality-heavy, forced-infeasible, degenerate at lb, `>=` constraints, ill-conditioned `1e-3..1e4`, unbounded) | Termination status, objective value (`%.12e`), simplex iteration count, independently computed primal constraint residual (`max_pviol`), variable bound violation (`max_bviol`), `abs(c^T x - obj)` |
| **Ralph LAP** (`lap_1000`) | 1,000 | Seed `0x20261232`; 5 classes (square, rectangular `m≠n`, forbidden `(0,0)`, prioritized rows `1..10`, min & max, negative & positive costs) | Status, optimal cost (`%.12e`), `ralph_lap_verify` / independent permutation + forbidden-edge + cost-sum validation |
| **Velo Routing** (`velo_1000`) | 1,000 (×3 algos = 3,000 solves) | Seed `0x20261233`; 35×35 random-weight grid, 1,000 random `(s,t)` pairs | Dijkstra, Bidirectional Dijkstra, and A* cross-algorithm exact distance agreement, status, and explored node count |
| **Surge VRP** (`surge_100`) | 100 | 10 Solomon instances (`C101/102, C201/202, R101/102, R201/202, RC101, RC201`) × 10 seeds (`42 + 1000k`), 200 fixed ALNS iterations | Status, vehicle count, total distance (`%.6f`), `unassigned == 0`, independent `sg_route_solution_validate()` |
| **Shared Render** (`rn_10000`) | 10,000 | Seed `0x20261234`; random widths `1..64`, heights `1..16`, clipping, `a ∈ {0, 1..254, 255}` | Per-case `sh_fill_span` vs `sh_fill_span_scalar` `memcmp == 0`, cumulative 64-bit FNV-1a digest |
| **Locus Normalize** (`rn_10000`) | 10,000 | Seed `0x20261234`; multi-script UTF-8, NBSP/Unicode spaces, punctuation, truncated/invalid UTF-8 | Per-case idempotence `norm(norm(s)) == norm(s)`, cumulative 64-bit FNV-1a digest |

## 2. Results Across All 10 Compiler × Architecture Combinations

**Zero divergent instances and zero correctness violations were observed across all 23,100 test cases on all 5 compilers and both CPU architectures (arm64 macOS and x86-64 Linux).**

### 2.1 Ralph LP (`lp_1000`)

| Host & Compiler | Status Eq | Obj Bitwise Eq | Iter Eq | Feasibility Violations | `max_pviol` | `max_bviol` | `max abs(c^Tx - obj)` | Wall Time |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| macOS `ftlc_O3` | 1000/1000 | 1000/1000 | 1000/1000 | 0 | `9.592e-14` | `0.0` | `1.455e-11` | 0.423s |
| macOS `clang_O3` | 1000/1000 | 1000/1000 | 1000/1000 | 0 | `9.592e-14` | `0.0` | `1.455e-11` | 0.387s |
| macOS `clang_O3_thinlto` | 1000/1000 | 1000/1000 | 1000/1000 | 0 | `9.592e-14` | `0.0` | `1.455e-11` | 0.410s |
| macOS `gcc14_O3` | 1000/1000 | 1000/1000 | 1000/1000 | 0 | `9.592e-14` | `0.0` | `1.455e-11` | 0.487s |
| macOS `gcc14_O3_lto` | 1000/1000 | 1000/1000 | 1000/1000 | 0 | `9.592e-14` | `0.0` | `1.455e-11` | 0.520s |
| Linux `ftlc_O3` | 1000/1000 | 1000/1000 | 1000/1000 | 0 | `9.592e-14` | `0.0` | `1.455e-11` | 0.041s |
| Linux `clang_O3` | 1000/1000 | 1000/1000 | 1000/1000 | 0 | `9.592e-14` | `0.0` | `1.455e-11` | 0.042s |
| Linux `clang_O3_thinlto` | 1000/1000 | 1000/1000 | 1000/1000 | 0 | `9.592e-14` | `0.0` | `1.455e-11` | 0.051s |
| Linux `gcc14_O3` | 1000/1000 | 1000/1000 | 1000/1000 | 0 | `9.592e-14` | `0.0` | `1.455e-11` | 0.051s |
| Linux `gcc14_O3_lto` | 1000/1000 | 1000/1000 | 1000/1000 | 0 | `9.592e-14` | `0.0` | `1.455e-11` | 0.038s |

Every single pivot trajectory (`iter_eq = 1000/1000`) and maximum primal residual (`9.592e-14`) matched identically across arm64 and x86-64 and across FTLC, Clang, Clang ThinLTO, GCC 14, and GCC 14 LTO — confirming that FTLC honors `-ffp-contract=off` and strict IEEE-754 arithmetic for simplex pivoting.

### 2.2 Ralph LAP (`lap_1000`), Velo Routing (`velo_1000`), Surge VRP (`surge_100`)

| Campaign | Metric | All 5 Compilers (macOS arm64) | All 5 Compilers (Linux x86-64) | Divergent Cases |
|---|---|---|---|---:|
| **`lap_1000`** | Status & optimal cost bitwise eq; valid assignments | **1000/1000** eq, **1000/1000** valid | **1000/1000** eq, **1000/1000** valid | **0** |
| **`velo_1000`** | Cross-algorithm agree, distance bitwise eq, nodes eq | **1000/1000** eq | **1000/1000** eq | **0** |
| **`surge_100`** | Exact `(status, veh, dist, unass)` eq, `feas_ok`, `unass==0` | **100/100** exact eq, **100/100** feasible | **100/100** exact eq, **100/100** feasible | **0** |

Notable `surge_100` execution wall times (exact same 100 VRP solves):
- **Linux x86-64:** `ftlc_O3` **104.34s** vs `gcc14_O3` 121.40s vs `gcc14_O3_lto` 122.15s vs `clang_O3_thinlto` 123.20s vs `clang_O3` 125.96s (**FTLC 17.2% faster than Clang, 14.1% faster than GCC 14**).
- **macOS arm64:** `clang_O3_thinlto` 187.27s vs `clang_O3` 189.13s vs `ftlc_O3` **215.24s** vs `gcc14_O3` 533.43s (due to Homebrew GCC's `sdk n/a` `libmalloc` regression; see [compiler-codegen.md](compiler-codegen.md)).

### 2.3 Rendering & Normalization Bitwise Equivalence (`rn_10000`)

Across **three completely different SIMD/scalar code paths** (`arm64 scalar` on FTLC macOS, `arm64 NEON` on Clang/GCC macOS, and `x86-64 AVX2/SSE2` on FTLC/Clang/GCC Linux):

- **`sh_render` (10,000 randomized spans):** `mismatches = 0` on all 10 configs; identical 64-bit FNV-1a digest **`9261f4d4912297fe`** on all 10 configs.
- **`lc_normalize` (10,000 multi-script & invalid-UTF-8 strings):** `idemp_fail = 0` on all 10 configs; identical 64-bit FNV-1a digest **`57258c6915335c85`** on all 10 configs.
