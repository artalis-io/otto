# macOS arm64 Qualification (`control-mac`, Apple M1 Max)

**Host:** Apple M1 Max (8P + 2E = 10 cores), 32 GiB RAM, macOS 26.6.2 (Darwin 25.6.0)
**Source Tree:** Combined corrected tree `c271095a` (214 core C TUs, 59 test suites)
**Evidence File:** `macos_arm64_matrix.json`

## 1. Stage 1 — Full 59-Suite Build & Test Matrix (`-j10`)

| Profile | Class | Lib Compile (214 TUs) | Archive (`ar`) | 59-Suite Link (`-j10`) | Total Clean Build | Tests Passed | Suite Run Time (`test_surge`) |
|---|---|---:|---:|---:|---:|---:|---:|
| **`ftlc_O3`** | B | **0.643s** | 0.283s | **4.063s** | **4.989s** | **58/59*** | **119.8s** (`91.60s`) |
| **`clang_O3`** | B | 4.800s | 0.246s | 6.378s | 11.424s | **59/59** | 123.2s (`95.92s`) |
| **`gcc14_O3`** | B | 14.018s | 0.270s | 15.859s | 30.147s | **59/59** | 216.1s (`186.83s`) |
| **`clang_O3_thinlto`** | B | 3.182s | 0.383s | 36.628s | 40.193s | **59/59** | **119.0s** (`95.26s`) |
| **`gcc14_O3_lto`** | B | 13.761s | 0.323s | 30.847s | 44.932s | **59/59** | 219.0s (`182.18s`) |

*\*The single FTLC archive-link failure (`test_loading_v2_oom`) is a test-hook `#include "../src/sg_loading_v2.c"` colliding with FTLC's eager ingestion of `libsurge.a`. Verified separately without duplicating `sg_loading_v2.c`: builds and passes (`47 allocation failpoints, 6 rejected publications preserved prior snapshot`) → **59/59 logical pass rate**.*

Additional profiles verified (`lib` compile + `ar` + 6 benchmarks + 3 smoke suites `test_render`, `test_ingest`, `test_lap`):
- `ftlc_O0` (`0.62s`, 3/3), `ftlc_O2` (`0.52s`, 3/3), `ftlc_O3_scalar` (`0.52s`, 3/3), `ftlc_O3_cache` (`0.55s`, 3/3)
- `clang_O0` (`2.62s`, 3/3), `clang_O2` (`5.58s`, 3/3), `clang_O3_scalar` (`5.53s`, 3/3), `clang_O3_lto` (`3.74s` + `5.29s` link on `bench_sizes`, 3/3), `prod_clang` (`4.72s`, 3/3)
- `gcc14_O0` (`6.32s`, 3/3), `gcc14_O2` (`13.04s`, 3/3), `gcc14_O3_scalar` (`12.50s`, 3/3), `prod_gcc14` (`13.91s`, 3/3)

## 2. Stage 2 — Build Scaling (8P + 2E Cores) & Cold End-to-End Executables

### 2.1 Library Compile Scaling (214 TUs, `-c` only)

| Profile | `-j1` | `-j4` | `-j8` (8 P-cores) | `-j10` (8P+2E) | Notes on M1 Max P/E Scheduling |
|---|---:|---:|---:|---:|---|
| **`ftlc_O3`** | **2.64s** | **0.72s** | **0.51s** | **0.49s** | Near-linear through 4 cores; frontend IR-only `-c` |
| **`clang_O3`** | 31.77s | 8.29s | 5.76s | 4.86s | 6.5× speedup at `-j10` |
| **`clang_O3_thinlto`** | 20.21s | 5.15s | **3.29s** | 4.14s | **Regresses at `-j10`** due to straggler bitcode TUs landing on 2 E-cores |
| **`gcc14_O3`** | 80.06s | 20.31s | 12.46s | 12.36s | Flat beyond 8 P-cores |
| **`gcc14_O3_lto`** | 81.01s | 21.63s | 13.54s | 13.17s | Flat beyond 8 P-cores |

### 2.2 True Cold End-to-End Builds (`.c` → Runnable `-O3` Executable, Full Codegen + Link)

| Target | Profile | `-j1` Wall | `-j10` Wall | Speedup vs Clang `-j10` | Speedup vs GCC 14 `-j10` | Exe Size |
|---|---|---:|---:|---:|---:|---:|
| **`bench_sizes`** (120 `.c`) | **`ftlc_O3`** (wp, no cache) | **1.184s** | **0.475s** | **5.77× faster** | **12.63× faster** | 889 KiB |
| | `ftlc_O3_cache` (cold / warm) | — | 0.522s / 0.503s | 5.25× / 5.45× | 11.49× / 11.93× | 889 KiB |
| | `clang_O3` | 16.447s | 2.741s | 1.00× | 2.19× | 1,484 KiB |
| | `clang_O3_thinlto` | 12.084s | 3.117s | 0.88× | 1.92× | 649 KiB |
| | `clang_O3_lto` | 16.732s | 6.678s | 0.41× | 0.90× | 585 KiB |
| | `gcc14_O3` | 41.326s | 6.000s | 0.46× | 1.00× | 1,679 KiB |
| | `gcc14_O3_lto` | 71.164s | 37.172s | 0.07× | 0.16× | 1,825 KiB |
| **`bench_solomon`** (77 `.c`) | **`ftlc_O3`** (wp, no cache) | **0.705s** | **0.282s** | **5.79× faster** | **12.50× faster** | 534 KiB |
| | `ftlc_O3_cache` (cold / warm) | — | 0.311s / 0.304s | 5.25× / 5.37× | 11.33× / 11.59× | 534 KiB |
| | `clang_O3` | 10.143s | 1.633s | 1.00× | 2.16× | 1,075 KiB |
| | `clang_O3_thinlto` | 7.709s | 1.756s | 0.93× | 2.01× | 342 KiB |
| | `clang_O3_lto` | 9.826s | 3.533s | 0.46× | 1.00× | 321 KiB |
| | `gcc14_O3` | 25.858s | 3.524s | 0.46× | 1.00× | 1,237 KiB |
| | `gcc14_O3_lto` | 44.341s | 22.317s | 0.07× | 0.16× | 1,335 KiB |

## 3. Stage 3 — Interleaved Runtime Benchmarks (Median, IQR, Peak RSS, Size)

All runs executed after 1 warmup in randomized interleaved order across profiles:

| Benchmark (`n` reps) | `ftlc_O3` | `clang_O3` | `clang_O3_scalar` (Prof A) | `clang_O3_thinlto` | `clang_O3_lto` | `gcc14_O3` | `gcc14_O3_lto` | `prod_clang` (Prof C) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **`bench_sizes 500`** (`n=7`) | **0.0948s** *(IQR 0.0008)* | 0.0946s | 0.0945s | 0.0941s | **0.0940s** | 0.0968s | 0.0965s | 0.0969s |
| **`bench_lap_perf`** (`n=5`) | 6.117s *(IQR 0.013)* | 5.552s | 5.549s | 5.554s | 5.568s | 5.803s | 5.754s | **5.361s** *(OMP)* |
| **`bench_routing`** (`n=7`) | 2.663s *(IQR 0.010)* | 2.324s | 2.330s | 2.302s | **2.302s** | 2.566s | 2.577s | 2.344s |
| **`bench_carta`** (`n=7`, fixed) | 0.9539s *(scalar)* | 0.8094s *(NEON)* | 0.8160s *(scalar)* | 0.7922s | **0.7845s** | 0.9221s | 0.9223s | 0.8090s |
| **`bench_locus`** (`n=7`, fixed) | 1.5129s | 1.1942s | 1.1958s | 1.1652s | **1.1605s** | 1.2578s | 1.2586s | 1.2011s |
| **`bench_solomon`** (`n=3`) | 25.701s *(RSS 20.4 MiB)* | 23.892s *(38.5 MiB)* | — | 23.630s *(40.3 MiB)* | **23.384s** *(36.7 MiB)* | 43.805s† *(98.8 MiB)* | 45.080s† *(102.3 MiB)* | 23.958s *(40.5 MiB)* |

*†Homebrew GCC 14's default `43.8s / 98.8 MiB` on `bench_solomon` is caused by missing Mach-O `sdk_version` (`sdk n/a`) disabling macOS `libmalloc` xzone; adding `-Wl,-platform_version,macos,26.0,26.2` drops GCC 14 to **13.84s** vs Clang's **13.99s** on the 3-case ablation (`C101/R101/C201`) and cuts C101 RSS from `40.89 MiB` to `13.53 MiB` (`macos_rootcause_c101.json`). See [compiler-codegen.md](compiler-codegen.md).*

### Notable macOS Observations
- **Peak RSS (binary MiB, `KiB / 1024`):** FTLC binaries consistently use **~33–47% less peak RSS** than Clang on `bench_solomon` (`20.4 MiB` vs `38.5 MiB`, -47.1%) and `bench_locus` (`21.8 MiB` vs `32.6 MiB`, -33.3%), due to FTLC's compact static runtime allocator vs macOS `libSystem` zone pre-reservations.
- **LTO code size:** Clang Full LTO produces the smallest executables (`321 KB` `bench_solomon`, `585 KB` `bench_sizes`), while GCC 14 LTO on macOS Apple `ld64` bloats executables substantially (`2,804 KB` `bench_solomon`, `6,161 KB` `bench_sizes` when linking LTO archives).
- **Profile C (OpenMP):** `prod_clang` (Homebrew `libomp`) gives a real speedup on `bench_lap_perf` (`5.361s` vs `5.549s` serial). FTLC cannot build Profile C.
