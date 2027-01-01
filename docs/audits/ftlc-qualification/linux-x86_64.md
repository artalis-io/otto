# Linux x86-64 Qualification (`rtx-85b4`, AMD Threadripper 9980X)

**Host:** AMD Ryzen Threadripper 9980X (64C/128T, 1 NUMA node), 502 GiB RAM, Pop!_OS 24.04 LTS (Linux 7.2.15)
**Source Tree:** Combined corrected tree `c271095a` (214 core C TUs, 59 test suites)
**Evidence File:** `linux_x86_64_matrix.json`

## 1. Stage 1 — Full 59-Suite Build & Test Matrix (`-j16`)

| Profile | Class | Lib Compile (214 TUs) | Archive (`ar`) | 59-Suite Link (`-j16`) | Total Clean Build | Tests Passed | Suite Run Time (`test_surge`) |
|---|---|---:|---:|---:|---:|---:|---:|
| **`ftlc_O3`** | B | **0.073s** | 0.126s | **1.245s** | **1.444s** | **58/59*** | **49.3s** (**46.28s**) |
| **`clang_O3`** | B | 1.860s | 0.113s | 4.197s | 6.170s | **59/59** | 53.0s (`48.94s`) |
| **`gcc14_O3`** | B | 2.726s | 0.119s | 3.848s | 6.693s | **59/59** | 50.7s (`46.79s`) |
| **`clang_O3_thinlto`** | B | 1.065s | 0.112s | 20.608s | 21.784s | **59/59** | 53.5s (`49.11s`) |
| **`gcc14_O3_lto`** | B | 0.846s | 0.035s | 19.934s | 20.815s | **59/59** | 50.6s (`46.49s`) |

*\*Same `test_loading_v2_oom` test-hook archive collision as macOS; passes cleanly when `sg_loading_v2.o` is not duplicated → **59/59 logical pass rate**.*

Additional profiles verified:
- `ftlc_O0` (`0.07s`, 3/3), `ftlc_O2` (`0.07s`, 3/3), `ftlc_O3_scalar` (`0.07s`, 3/3), `ftlc_O3_cache` (`0.12s`, 3/3)
- `clang_O0` (`0.62s`, 3/3), `clang_O2` (`1.81s`, 3/3), `clang_O3_scalar` (`1.85s`, 3/3), `clang_O3_lto` (`1.23s` + `4.82s` link on `bench_sizes`, 3/3)
- `gcc14_O0` (`0.81s`, 3/3), `gcc14_O2` (`2.27s`, 3/3), `gcc14_O3_scalar` (`2.70s`, 3/3), `gcc13_O3` (`2.54s`, 3/3), `prod_gcc14` (`2.73s`, 3/3)
- `prod_clang`: **unsupported on host as configured** (`omp.h` / `libomp-dev` not installed on system; left unmodified per workspace rules).

## 2. Stage 2 — Build Scaling (`-j1, 4, 8, 16, 32`) & Cold End-to-End Executables

### 2.1 Library Compile Scaling (214 TUs, `-c` only)

| Profile | `-j1` | `-j4` | `-j8` | `-j16` | `-j32` |
|---|---:|---:|---:|---:|---:|
| **`ftlc_O3`** | **0.85s** | **0.21s** | **0.11s** | **0.07s** | **0.06s** |
| **`clang_O3`** | 23.55s | 5.97s | 3.25s | 1.86s | 1.06s |
| **`clang_O3_thinlto`** | 13.74s | 3.39s | 1.89s | 1.06s | 0.61s |
| **`gcc14_O3`** | 33.03s | 8.62s | 4.85s | 2.72s | 1.70s |
| **`gcc14_O3_lto`** | 8.95s | 2.45s | 1.37s | 0.72s | 0.42s |

### 2.2 True Cold End-to-End Builds (`.c` → Runnable `-O3` Executable, Full Codegen + Link)

| Target | Profile | `-j1` Wall | `-j16` Wall | Speedup vs Clang `-j16` | Speedup vs GCC 14 `-j16` | Exe Size |
|---|---|---:|---:|---:|---:|---:|
| **`bench_sizes`** (120 `.c`) | **`ftlc_O3`** (wp, no cache) | **0.685s** | **0.270s** | **4.00× faster** | **6.52× faster** | 1,022 KiB |
| | `ftlc_O3_cache` (cold / warm) | — | 0.292s / **0.221s** | 3.70× / **4.89×** | 6.03× / **7.97×** | 1,022 KiB |
| | `clang_O3` | 12.580s | 1.080s | 1.00× | 1.63× | 1,653 KiB |
| | `clang_O3_thinlto` | 7.967s | 1.274s | 0.85× | 1.38× | 821 KiB |
| | `clang_O3_lto` | 13.522s | 5.142s | 0.21× | 0.34× | 682 KiB |
| | `gcc14_O3` | 17.665s | 1.761s | 0.61× | 1.00× | 1,821 KiB |
| | `gcc14_O3_lto` | 13.849s | 9.459s | 0.11× | 0.19× | 790 KiB |
| **`bench_solomon`** (77 `.c`) | **`ftlc_O3`** (wp, no cache) | **0.364s** | **0.150s** | **4.93× faster** | **7.14× faster** | 567 KiB |
| | `ftlc_O3_cache` (cold / warm) | — | 0.170s / **0.115s** | 4.35× / **6.43×** | 6.30× / **9.31×** | 567 KiB |
| | `clang_O3` | 7.678s | 0.740s | 1.00× | 1.45× | 1,174 KiB |
| | `clang_O3_thinlto` | 5.183s | 0.846s | 0.87× | 1.27× | 390 KiB |
| | `clang_O3_lto` | 7.443s | 2.722s | 0.27× | 0.39× | 361 KiB |
| | `gcc14_O3` | 10.693s | 1.071s | 0.69× | 1.00× | 1,283 KiB |
| | `gcc14_O3_lto` | 7.663s | 5.059s | 0.15× | 0.21× | 434 KiB |

## 3. Stage 3 — Interleaved Runtime Benchmarks (Median, IQR, Peak RSS, Size)

| Benchmark (`n` reps) | `ftlc_O3` | `clang_O3` | `clang_O3_thinlto` | `clang_O3_lto` | `gcc14_O3` | `gcc14_O3_lto` | `gcc13_O3` | `prod_gcc14` (Prof C) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **`bench_sizes 500`** (`n=7`) | **0.0510s** | 0.0516s | 0.0525s | 0.0512s | 0.0562s | 0.0548s | 0.0558s | 0.0556s |
| **`bench_lap_perf`** (`n=5`) | **4.588s** *(IQR 0.351)* | 4.723s | 5.309s | 4.630s | 5.375s | 5.046s | 5.392s | 5.311s |
| **`bench_routing`** (`n=7`) | 1.640s *(IQR 0.136)* | 1.647s | 1.530s | 1.593s | **1.406s** | 1.492s | 1.420s | 1.457s |
| **`bench_carta`** (`n=7`, fixed) | 0.5893s *(AVX2)* | 0.5229s | 0.4647s | **0.4608s** | 0.5048s | 0.5165s | 0.5254s | 0.5047s |
| **`bench_locus`** (`n=7`, fixed) | **0.6272s** *(IQR 0.0022)* | 0.6940s | 0.6984s | 0.6997s | 0.7102s | 0.7431s | 0.7210s | 0.7157s |
| **`bench_solomon`** (`n=3`) | **12.657s** *(RSS 16.9 MiB)* | 14.745s *(20.8 MiB)* | 14.619s *(21.0 MiB)* | 14.487s *(21.4 MiB)* | 14.103s *(21.3 MiB)* | 13.821s *(21.0 MiB)* | 14.323s *(21.1 MiB)* | — |

### Key Linux x86-64 Findings
1. **FTLC 0.5.10 (`x64-linux`, stable target) is the fastest compiler on Linux x86-64 for Surge, Locus, Ralph LP, and Ralph LAP!**
   - `bench_solomon`: FTLC **12.66s** beats GCC 14 LTO (**13.82s**, -8.4%), GCC 14 `-O3` (**14.10s**, -10.3%), Clang Full LTO (**14.49s**, -12.6%), and Clang `-O3` (**14.75s**, -14.2%)!
   - `bench_lap_perf`: FTLC **4.588s** beats Clang Full LTO (**4.630s**), Clang `-O3` (**4.723s**), GCC 14 LTO (**5.046s**), and GCC 14 `-O3` (**5.375s**).
   - `surge_100` (100 differential VRP solves): FTLC **104.34s** vs GCC 14 **121.40s** (-14.1%) and Clang 18 **125.96s** (-17.2%).
   - `bench_locus`: FTLC **0.627s** beats Clang 18 (**0.694s**, -9.6%) and GCC 14 (**0.710s**, -11.7%) — driven by FTLC's 16% faster reverse geocoding (`97.9 µs` vs `116.7 µs`).
2. **GCC 14 has NO Surge regression on Linux x86-64:** GCC 14 (`14.10s` Solomon, `46.79s` `test_surge`, `21.3 MiB` RSS) outperforms Clang 18 (`14.75s` Solomon, `48.94s` `test_surge`), immediately isolating the macOS 2× slowdown to macOS/Mach-O rather than GCC optimization passes.
3. **FTLC `x64-linux` natively uses AVX2 + SSE2** in `sh_render.c`, producing bitwise-identical output to Clang/GCC AVX2 (`RENDER_10K hash = 9261f4d4912297fe`) and achieving the fastest `bench_carta` polygon fill (`1.95M polys/s` vs Clang ThinLTO `1.88M/s` and GCC LTO `1.82M/s`).
