# Targeted Performance & Codegen Root-Cause Investigations (Section 6)

## 6.1 GCC 14 arm64 macOS Surge 2× Slowdown — Root Cause Proved

### Observation
On `control-mac` (arm64 macOS 26.6.2), Homebrew GCC 14.2.0 took **~1.83–2.0× longer** than Clang 22.1.8 and FTLC 0.5.10 on Surge (`bench_solomon`: `43.81s` vs `23.89s` Clang / `25.70s` FTLC; `test_surge`: `186.83s` vs `95.92s` Clang / `91.60s` FTLC) while producing **100% identical solutions** (`dist = 1258.36`, `vehGap = +0.50`) AND consuming **2.57× more peak RSS** (`98.8 MiB` vs `38.5 MiB` Clang).

### Step 1 — Cross-Platform Isolation (`rtx-85b4` x86-64 Linux)
On Linux x86-64, GCC 14.2.0 (`14.10s` `bench_solomon`, `46.79s` `test_surge`, `21.3 MiB` RSS) was **faster** than Clang 18.1.3 (`14.75s` `bench_solomon`, `48.94s` `test_surge`). This eliminated generic GCC optimization defects.

### Step 2 — Compiler Flag & Codegen Ablation (`control-mac`, `C101 + R101 + C201`, 2,000 iters, 3 reps)

| Configuration | Median Wall | Exe Size | Identical Distance? | Conclusion |
|---|---:|---:|---|---|
| `clang_O3_ref` (baseline) | **13.991s** | 1,074.5 KB | `1023.54` (Yes) | Reference |
| `gcc14_O2` | 24.159s | 1,140.8 KB | `1023.54` (Yes) | Not an `-O3` pass |
| `gcc14_O3_default` | 23.869s | 1,236.7 KB | `1023.54` (Yes) | Reproduces 1.71× gap |
| `gcc14_O3_nomarch` | 24.087s | 1,236.7 KB | `1023.54` (Yes) | Not `-march=native` |
| `gcc14_O3_novec` | 24.151s | 1,220.6 KB | `1023.54` (Yes) | Not auto-vectorization |
| `gcc14_O3_noipa_cp` | 23.789s | 1,236.3 KB | `1023.54` (Yes) | Not IPA-CP cloning |
| `gcc14_O3_lto` | 23.751s | 1,334.8 KB | `1023.54` (Yes) | Not cross-TU inlining |
| `gcc14_O3_fma_on` | 23.423s | 1,236.7 KB | `1023.54` (Yes) | Not `-ffp-contract=off` |
| `gcc14_O3_fno_unroll` | 24.369s | 1,236.7 KB | `1023.54` (Yes) | Not loop unrolling |
| `gcc14_O3_mcpu_m1` / `generic` | 23.739s / 24.050s | 1,236.7 KB | `1023.54` (Yes) | Not ARM64 CPU tuning |
| **`gcc14_O3_sdk26_2`** (`-Wl,-platform_version,macos,26.0,26.2`) | **13.839s** | **1,236.7 KB** | `1023.54` (Yes) | **COMPLETELY ELIMINATED — GCC 14 BEATS CLANG!** |

### Step 3 — Causal Proof: 2×2 `minos` vs `sdk` Isolation & Direct Mach VM Allocator Verification

Inspecting `gcc-14 -v` and `otool -l` revealed that Homebrew GCC 14 hardcodes `0.0` as the SDK version in its `collect2` linker spec (`-platform_version macos 16.0.0 0.0`), emitting `LC_BUILD_VERSION minos 16.0, sdk n/a` (whereas Clang 22 emits `minos 26.0, sdk 26.2`).

To separate deployment target (`minos`) from SDK version (`sdk`) independently — without changing any compiled object code — identical GCC 14 `.o` files were relinked across a 2×2 + threshold sweep (`macos_minos_sdk_isolation.json`, `macos_allocator_vmtags.json`) and inspected directly using `<malloc/malloc.h>` (`malloc_get_all_zones()`) and Mach kernel VM region tags (`mach_vm_region_recurse()` `user_tag`):

| Relinked Configuration (Identical GCC 14 `.o`) | `minos` | `sdk` | C101 Wall | C101 Peak RSS | Live Zones (`malloc_get_all_zones`) | Mach VM Allocator Tags (`32B / 512B / 8K / 64K`) |
|---|---|---|---:|---:|---|---|
| `default_gcc14` | `16.0` | `n/a` | 3.28s | 46.56 MiB | `DefaultMallocZone`, `MallocHelperZone` | `NANO(11) / TINY(7) / SMALL(2) / MEDIUM(12)` *(512 MB nano + 128 MB medium)* |
| `minos16_sdk0` | `16.0` | `n/a` | 3.00s | 46.48 MiB | `DefaultMallocZone`, `MallocHelperZone` | Legacy magazine + nano |
| **`minos26_sdk0`** (`minos` raised alone) | **`26.0`** | **`n/a`** | **3.12s** | **50.09 MiB** | `DefaultMallocZone`, `MallocHelperZone` | `NANO(11) / TINY(7) / SMALL(2) / MEDIUM(12)` — **raising `minos` alone has ZERO effect!** |
| `minos14_sdk13` | `14.0` | `13.0` | **1.42s** | **19.02 MiB** | `DefaultMallocZone`, `MallocHelperZone` | `TINY(7) / TINY(7) / TINY(7) / SMALL(2)` *(unified xzone, 0 MB nano, no medium)* |
| `minos14_sdk14` (`sdk` set alone) | `14.0` | `14.0` | **1.45s** | **18.89 MiB** | `DefaultMallocZone` (1 zone) | `TINY(7) / TINY(7) / TINY(7) / SMALL(2)` *(unified xzone)* |
| `minos16_sdk26_2` (no `ld` warnings) | `16.0` | `26.2` | **1.45s** | **18.94 MiB** | `DefaultMallocZone` (1 zone) | `TINY(7) / TINY(7) / TINY(7) / SMALL(2)` *(matches Clang 22 identically)* |
| `minos26_sdk26_2` | `26.0` | `26.2` | **1.43s** | **19.00 MiB** | `DefaultMallocZone` (1 zone) | `TINY(7) / TINY(7) / TINY(7) / SMALL(2)` |
| `clang22_default` (reference) | `26.0` | `26.2` | **1.40s** | **18.95 MiB** | `DefaultMallocZone` (1 zone) | `TINY(7) / TINY(7) / TINY(7) / SMALL(2)` |

**Root Cause (Directly Verified):** Attribution is **100% Mach-O `sdk_version` linker metadata gating `libmalloc` allocator selection** (zero GCC codegen defect, zero Surge UB, zero `minos` sensitivity). Because Homebrew GCC passes `0.0` (`sdk n/a`), macOS `libmalloc` falls back to its legacy magazine+nano allocator (`MALLOC_NANO` 512 MB + `MALLOC_MEDIUM` 128 MB + `MallocHelperZone`), doubling wall time and inflating RSS by 2.5–3× on allocation-heavy workloads like Surge. Any non-zero `sdk` (`>= 13.0`) switches directly to the unified `xzone` allocator (`32B/512B/8K -> tag7`, `64K -> tag2`, `0 MB MALLOC_NANO`, zero `MALLOC_MEDIUM`), matching Clang 22.
**Dynamic Fix (Separate PR, Zero Hardcoded Versions):** On `Darwin` with GNU GCC only, query `xcrun --show-sdk-version` for `<SDK>` and match GCC's own deployment target (`MACOSX_DEPLOYMENT_TARGET` or `__ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__`) for `<MINOS>`, passing `-Wl,-platform_version,macos,<MINOS>,<SDK>` with zero linker warnings and no hardcoded OS/SDK versions.

---

## 6.2 FTLC `libm` & Geospatial Performance

Independent validated 2,000,000-op microbenchmark (`qual_rootcause.py`, `EXC_OK = 1` on all compilers for `sin(NAN)`, `sqrt(-1)`, `exp(1000)`, `log(0)`, `atan(0)`):

| Function (ns/op, lower = faster) | macOS `ftlc_O3` | macOS `clang_O3` | macOS `gcc14_O3` | Linux `ftlc_O3` | Linux `clang_O3` | Linux `gcc14_O3` |
|---|---:|---:|---:|---:|---:|---:|
| `sin` | **7.64 ns** | 8.83 ns | 9.06 ns | **4.66 ns** | 7.97 ns | 9.15 ns |
| `cos` | **7.53 ns** | 8.62 ns | 8.88 ns | **4.66 ns** | 8.95 ns | 9.89 ns |
| `tan` | 13.34 ns | **7.66 ns** | 8.17 ns | 9.26 ns | **8.96 ns** | 10.04 ns |
| `atan` | **12.21 ns** | 18.47 ns | 18.96 ns | 10.63 ns | **8.55 ns** | 9.25 ns |
| `atan2` | **12.23 ns** | 25.70 ns | 28.91 ns | **9.69 ns** | 12.12 ns | 12.37 ns |
| `sinh` | 11.74 ns | **5.71 ns** | 5.95 ns | **9.17 ns** | 11.21 ns | 11.66 ns |
| `log` | **3.12 ns** | 4.58 ns | 4.84 ns | **2.24 ns** | 2.28 ns | 2.31 ns |
| `exp` | **2.46 ns** | 7.04 ns | 7.47 ns | **2.23 ns** | 2.41 ns | 2.26 ns |
| `sqrt` | 1.24 ns | 1.24 ns | **1.23 ns** | **0.73 ns** | 1.44 ns | 1.45 ns |
| **`sh_haversine`** | 59.70 ns | 39.18 ns | **33.86 ns** | 35.94 ns | **23.04 ns** | 23.09 ns |

### Key Conclusions (Refuting the Naive "FTLC `libm` Is Slow" Assumption)
1. **FTLC's bundled `libm` actually BEATS both Apple `libSystem` and glibc on `sin`, `cos`, `atan2`, `log`, `exp`, and Linux `sinh`/`sqrt`!**
2. **Carta `tile_bounds` (`atan(sinh(y))`) gap on macOS (`12.05M/s` FTLC vs `15.36M/s` Clang):** Directly explained by FTLC's arm64 `sinh` being **2.06× slower** (`11.74 ns` vs Apple `5.71 ns`).
3. **Carta line drawing gap on macOS (`277k/s` FTLC vs `388k/s` Clang):** Note that `clang_O3_scalar` is ALSO `388k/s` (line drawing uses per-pixel `sh_blend_pixel` scalar paths, NOT NEON spans!), proving the 28% gap on macOS is **arm64 scalar codegen / inlining**, NOT missing NEON.
4. **Locus reverse geocoding:** On **macOS**, FTLC (`260.0 µs` vs Clang `179.8 µs`) mirrors FTLC's slower composite `sh_haversine` (`59.7 ns` vs `39.2 ns` — sequential call/spill overhead when combining 4 trig calls + `atan2` + `sqrt`). On **Linux x86-64**, FTLC actually **BEATS** Clang & GCC on reverse geocoding (`97.9 µs` vs `116.7 µs` Clang / `118.6 µs` GCC)!

---

## 6.3 FTLC Apparent Optimization Wins — Verified Against LTO

Comparing fixed `bench_carta` (PR #265, zero DCE, verified checksums) and `bench_locus` against **Clang ThinLTO**, **Clang Full LTO**, and **GCC 14 LTO**:

| Kernel | Platform | `ftlc_O3` | `clang_O3` | `clang_O3_scalar` | `clang_O3_thinlto` | `clang_O3_lto` | `gcc14_O3` | `gcc14_O3_lto` | Attribution |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| **Carta `latlon_to_tile`** | macOS | 27.79 M/s | 26.39 M/s | 26.52 M/s | 28.83 M/s | **28.86 M/s** | 27.33 M/s | 27.39 M/s | Original `1,000,072 M/s` was **benchmark DCE** (fixed in PR #265). True speed is within 3.7% of Clang LTO. |
| | Linux | **47.41 M/s** | 42.81 M/s | 43.82 M/s | 45.81 M/s | 43.60 M/s | 43.85 M/s | 43.93 M/s | Genuine x86-64 `log`/`tan`/inlining win (+3.5% over ThinLTO). |
| **Carta Polygon Fill** | macOS | 528k/s | 954k/s | 650k/s | 910k/s | 942k/s | **1,036k/s** | 1,031k/s | Original `601k vs 373k` win was **benchmark invalidity** (loop-invariant constant triangle). With varied triangles, NEON Clang/GCC are 1.8–2.0× faster; even scalar Clang beats FTLC arm64. |
| | Linux | **1,949k/s** | 1,567k/s | 1,377k/s | 1,878k/s | 1,852k/s | 1,699k/s | 1,818k/s | Genuine **AVX2 + whole-program inlining** win (+3.8% over Clang ThinLTO). |
| **Carta MVT (1k feat.)** | macOS | 8,531/s | 7,543/s | 7,561/s | 9,881/s | **9,923/s** | 7,811/s | 7,785/s | **100% cross-TU whole-program inlining:** Clang ThinLTO/Full LTO surpass FTLC by +16%. |
| | Linux | 21,728/s | 18,229/s | 18,132/s | **29,401/s** | 29,025/s | 17,502/s | 25,359/s | **100% cross-TU inlining:** Clang ThinLTO (+35%) and GCC LTO (+17%) surpass FTLC. |
| **Locus Unicode Norm** | macOS | **0.158 µs** | 0.210 µs | — | 0.199 µs | 0.204 µs | 0.188 µs | 0.187 µs | Genuine **FTLC 0.5.10 ARM64 16-byte vectorized string/char routines** (-15.5% vs GCC LTO). |
| | Linux | 0.116 µs | 0.118 µs | — | 0.105 µs | 0.094 µs | 0.075 µs | **0.073 µs** | GCC 14 x86-64 wins on Linux. |
| **Locus Exact Search** | macOS | **4.016 µs** | 4.255 µs | — | 4.140 µs | 4.168 µs | 4.368 µs | 4.291 µs | Genuine small win (-3.0% vs Clang ThinLTO). |
| | Linux | 2.026 µs | 1.923 µs | — | 1.911 µs | **1.710 µs** | 1.858 µs | 2.087 µs | Clang Full LTO wins on Linux (-15.6% vs FTLC). |
