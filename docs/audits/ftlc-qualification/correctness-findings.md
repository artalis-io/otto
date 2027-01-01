# Correctness Findings, Remediation & Diagnostic Audit

## 1. Master Classification of All FTLC Findings

Every diagnostic surfaced by FTLC 0.5.10 on both `ad177d22` and `42a62df9` (plus defects uncovered during deep audit of the flagged sites) is classified below:

| # | Site | Original Diagnostic | Final Classification | Resolution / PR |
|---|---|---|---|---|
| 1 | `nexus/Makefile:139-143`, `nexus/src/nx_xlsx.c:18-19` | `conflicting types for 'mz_zip_get_cfile'` | **Confirmed production defect** (C11 §6.2.7 cross-TU incompatible types, uninitialized `m_time` stack hazard, 32-bit `time_t` struct-size mismatch, `-Wlto-type-mismatch`, plus `STAMP_ARTIFACTS` gap & `sh_inflate.c` macro drift) | Fixed in **PR #260** (`78c92f3e`) |
| 2 | `shared/src/sh_render.c:21-24` | `'arm_neon.h' file not found` | **Confirmed portability defect** + **4 confirmed production defects** uncovered on audit: (a) SSE2 & NEON alpha-blending bug (`sa` not shifted left by 8 → `A=1` instead of `A=128`), (b) `SH_HAVE_AVX2` disabled `SH_HAVE_SSE2` alpha blending, (c) unaligned `uint32_t *` cast UB (and `__m128i *` in `ct_png.c`), (d) missing negative-dimension guard in `sh_clear_buffer()` | Fixed in **PR #261** (`14f5adee`) |
| 3 | `ralph/src/simplex.c:824-828` | `-Wduplicated-branches` (`is_artificial`) | **Intentional redundancy** (Phase 2 requires `c_original[j] = 0.0` for both artificials and slacks/surpluses so stuck basic artificials cannot corrupt duals/RCs) | Retained unchanged |
| 4 | `ralph/src/simplex_phase1_zones.c:158-165` | `-Wduplicated-branches` (`P1_DIR_DEFER_COOLDOWN` vs `LADDER`) | **Intentional redundancy** (commit `3a91bc5a3` intentionally removed cooldown refresh from both arms to break a no-pivot fixed-point livelock; arms still differ at line 198) | Retained unchanged |
| 5 | `ralph/src/cuts.c:1176-1182` & `1207-1211` | `-Wduplicated-branches` (`sub_type[j] == 0`, ×2) | **Intentional redundancy** (both `x - lb` and `ub - x` are isometries onto `[0, ub - lb]`; mirror pair in `cmir_build_cut()` was collapsed in `79683362`) | Retained unchanged |
| 6 | `ralph/src/benders.c:1544-1547` | `-Wduplicated-branches` (`cuts_at_lp_nodes`) | **Incomplete / stub feature** (classic multi-tree Benders is mathematically exact; modern single-tree B&B&C is unimplemented, already documented in `docs/internals/ralph-architecture.md:246`) | Retained unchanged; documented |
| 7 | `ralph/src/lap.c:3356` (+ lines `1714`, `3364`, `3440`, `3824`) | `-Wunused-parameter` (`objective`) | **Benign unused param + 7 confirmed mathematical/aliasing production defects** uncovered in adjacent priority/cardinality/sparse/square code: (a) `cost[0]` infinity seed corrupted `M` to `~1.1e30`; (b) `apply_priorities_dense` scanned flat `m*n` on a `k×k` strided padded matrix; (c) constant `M = 1.1*range + 1` failed dominance on multi-edge alternating paths (`r >= 3`); (d) dummy-to-dummy `0.0` allowed exceeding `max_assignments` under priorities `>= 6`, negative costs, or `MAXIMIZE`; (e) native sparse `MAXIMIZE` negated `RALPH_LAP_INFINITY` to `-1e30`; (f) square `m == n` path skipped `min_assignments` infeasibility and `r_max < effective_max` forced forbidden edges (fixed via iterative Hopcroft-Karp `lap_max_feasible_cardinality()`); (g) `cost == ws->work_cost` aliasing negated `*total_cost` on square `MAXIMIZE` with explicit forbidden pairs (and caused overlapping `memcpy` UB on `MINIMIZE`) plus `warm_start` bypass in `ralph_lap_solve_ex` | Fixed in **PR #262** (`f7e29d6e`) |
| 8 | `carta/src/ct_api.c:406-408` | `-Wunreachable-code` (`(void)ctx;`) | **Confirmed dead code / misplaced suppression** (verified zero omitted cleanup or ownership defect) | Fixed in **PR #263** (`731a700a`) |
| 9 | `locus/src/lc_normalize.c:452-454` | `-Wduplicated-branches` (`is_space > 0`) | **Confirmed redundant branch** (+ dead `p -= char_len; p += char_len;` no-op at L418-419; exact Unicode policy preserved) | Fixed in **PR #264** (`1bf595e2`) |
| 10 | `carta/benchmarks/bench_carta.c` (+ 7 other benchmark files) | Whole-program DCE of `latlon_to_tile` (`1,000,072 M ops/s`) | **Confirmed benchmark defects** (DCE in `bench_carta` & `bench_locus`, libc `rand()` drift in `bench_lap_perf` & `bench_netflow`, non-monotonic `timespec_get(TIME_UTC)`/`gettimeofday`/`clock()`, macOS `ru_maxrss` 1024× bug, netflow warm-start PRNG desync, Cordeau BKS aggregation on failed solves, `velo_route_bench` ignoring built landmarks) | Fixed in **PR #265** (`8d67b9a8`) |
| 11 | `shared/src/sh_metrics.c:335, 657` | `-Wunused-variable` (`num_tags`), `-Wunused-parameter` (`path`) | **Dead `va_list` pass (L335) / unwired API param `path` (L657)** (no correctness bug in active callers; logged as low-priority cleanup outside this correctness PR set) | Documented |
| 12 | `vendor/tre/regcomp.c:859,918,921`, `regexec.c:217` | `-Wimplicit-fallthrough` (×3), `-Wsign-compare` (×1) | **Vendored code** (upstream musl TRE; `-isystem vendor/tre` suppresses in consumers) | Untouched (upstream) |
| 13 | `surge/tests/test_loading_v2_oom.c` (on `42a62df9`) | `multiple definition of 'sg_loading_v2_clear_error'` | **Experimental harness / linker-model difference**: test `#include "../src/sg_loading_v2.c"` to hook `malloc`/`calloc`, colliding with FTLC's eager archive ingestion of `libsurge.a(sg_loading_v2.o)`. Passes cleanly (`47 failpoints`) when `sg_loading_v2.o` is excluded from the link list | Classified; no production defect |

*(Incidental observation in `locus/src/lc_normalize.c:283-315`: `lc_char_to_base` matched `ß` (`U+00DF`) and `İ`/`ı` (`U+0130`/`U+0131`) before lines 299–315, shadowing the `"ss"` expansion. Following maintainer product approval, this was resolved in separate compatibility-aware **PR #269** (`fe210d05`), which normalizes `ß`/`ẞ` → `"ss"`, fixes `İ`/`ı` → `"i"`, bumps `.lcx` index format to v5, and deterministically rejects stale v4 indexes with actionable reindex instructions.)*

## 2. Sensitivity Proofs & Verification Summary

- **PR #260 (Nexus miniz):** Compiling `nx_xlsx.c` without `MINIZ_DEFS` fails immediately at `sh_miniz.h:14` + `_Static_assert`/`_Generic` under both Clang and GCC 14. Linking `test_ingest` against a `miniz_zip.o` compiled without `-DMINIZ_NO_TIME` fails the two-sentinel (`0xA5`/`0x5A`) runtime ABI test (`Assertion failed: (pad[i]) == (pat)`). `cppcheck` passes 0 diagnostics on both `shared` and `nexus`.
- **PR #261 (Shared SIMD):** Running `test_render` against baseline `42a62df9` fails immediately with `SIMD=1, scalar=128` on `a=128` over `da=0` AND triggers UBSan `runtime error: store to misaligned address for type 'uint32_t'` at `sh_render.c:147`. After fix: 8/8 parity tests pass across Clang (NEON, scalar, ASan+UBSan, `-std=c11 -Wpedantic -Werror`), GCC 14 (NEON, scalar), Linux x86-64 AVX2/SSE2, and FTLC 0.5.10 (scalar on arm64 without `-U__aarch64__`, AVX2 on x86-64).
- **PR #262 (Ralph LAP):** All prioritized-LAP, sub-cap partial-matching, and `cost == ws->work_cost` aliasing failure modes were reproduced and verified against an independent exhaustive partial-matching DFS oracle. After fix: `test_lap` passes `473/473` assertions (including 5,000 embedded exhaustive cases + cold/warm/perturbed `MAXIMIZE` & `MINIMIZE` forbidden checks) under Clang, GCC 14, ASan+UBSan, MSVC, and FTLC, plus `20,000/20,000` (0 failures) on the standalone exhaustive reference oracle across both hosts. *(Separate out-of-scope follow-up logged: pre-existing `cost == ws->work_cost` aliasing when `num_forbidden > 0` in `lap_solve_k_best_unified` and `lap_solve_bottleneck_unified`.)*
- **PR #265 (Benchmarks):** `bench_carta` verified bit-identical checksums across Clang `-O3`, Clang `-O3 -flto`, GCC 14 `-O3 -flto`, and FTLC 0.5.10 `-O3`, with `--scale 2` scaling linearly (`1.93×–2.16×` on `latlon_to_tile`, `1.86×–2.14×` on `tile_bounds`).

## 3. Vendor Dependency Audit Summary

- **`vendor/miniz/`**: Only `nexus/src/nx_xlsx.c` and `shared/src/sh_inflate.c` include miniz headers. PR #260 unifies all build sites via `mk/toolchain.mk` `MINIZ_DEFS` + `sh_miniz.h` without modifying `vendor/miniz/`. (Separate hygiene note: `carta/api/Makefile:48-50,76-78` carries a dead `VENDOR_OBJS` fallback referencing a nonexistent `vendor/miniz/Makefile`, redundant with `libshared.a`.)
- **`vendor/tre/`**: Clean cross-TU ABI (zero layout-altering macros in `tre_regex.h`). `TRE_OBJS` added to `STAMP_ARTIFACTS` in PR #260.
- **`vendor/keel/`**: Clean cross-TU ABI; all 6 API Makefiles already embed `VERSION` in `STAMP_FLAGS_EXTRA`.
- **`vendor/clay/`**: Clean cross-TU ABI across `clayshards/` (none of `CLAY_WASM`/`CLAY_DLL`/`CLAY_DISABLE_SIMD` diverge).

## 4. Classification of FTLC `-Wpadding` Diagnostics

Across all 214 core TUs on `42a62df9`, FTLC emitted **1,329 raw `-Wpadding` lines**, which deduplicate (after `os.path.normpath()` path normalization) to **87 unique struct definitions**:

| Category | Unique Structs | Policy | Notes |
|---|---:|---|---|
| **Public Header ABI (`*/include/*.h`)** | 64 | **DO NOT REORDER** | Public API/ABI structures (e.g., `ARALNSParams`, `CTFeature`, `CTOSMWay`, `CTMVTOptions`) |
| **Vendored (`vendor/miniz/`, `vendor/tre/`)** | 4 | **DO NOT MODIFY** | Upstream `mz_stream_s`, `tre_pos_and_tags_t`, `tnfa_transition`, `tnfa` |
| **Internal Source (`*/src/*.{c,h}`)** | 19 | **Optional future cleanup only** | No correctness defect; almost all are cold singleton context/parser structs saving 8–16 bytes each |

### Internal Struct Candidates (All 19, Optional — Not Modified in This Campaign)

| Location | Struct | Current → Reordered | Bytes Saved | Est. Population | Cache / Working-Set Impact |
|---|---|---:|---:|---|---|
| `ralph/src/simplex_phase2_zones.h:35` | `P2IterState` | 120 → 104 B | 16 B | 1 per simplex solve (stack) | Negligible (fits in 2 cache lines) |
| `shared/src/sh_pdf2struc_internal.h:224` | `ShPdf2strucCtx` | 368 → 352 B | 16 B | 1 per PDF parse | Negligible (cold singleton) |
| `ralph/src/lu_sparse.c:528` | `SparseLUWork` | 136 → 128 B | 8 B | 1 per LU context | Minor (fits cleanly into 2×64B lines) |
| `ralph/src/lu_sparse.c:1433` | `LPBasisStructure` | 112 → 104 B | 8 B | 1 per LP solve | Negligible |
| `ralph/src/lu_sparse.c:1668` | `BTFSCCContext` | 80 → 72 B | 8 B | 1 per BTF pass | Negligible |
| `ralph/src/ralph_parse_lp.c:88` | `LPStringParser` | 624 → 616 B | 8 B | 1 per LP parse | Negligible |
| `surge/src/sg_axle.h:12` | `SGAxleProfile` | 624 → 616 B | 8 B | Per vehicle type (small) | Negligible |
| `surge/src/sg_loading_v2.c:23` | `SGLoadingV2Report` | 160 → 152 B | 8 B | 1 per validation | Negligible |
| `surge/src/sg_reader.c:10,20,627` | `SGSolomonRow` / `SGLiLimRow` / `SGCordeauRow` | 48→40 / 56→48 / 48→40 B | 8 B each | 100–1,000 during file load | Cold I/O only |
| `shared/src/sh_pdf2struc_internal.h:151,210` | `PdfFont` / `PdfPageInfo` | 616→608 / 56→48 B | 8 B each | Tens per PDF | Negligible |
| `shared/src/sh_worker_pool.c:20` | `Worker` | 32 → 24 B | 8 B | 1 per worker thread | Negligible (prefer false-sharing padding anyway) |
| `shared/src/sh_dist.c:37` | `SHRng` | 40 → 32 B | 8 B | 1 per solver thread | Minor (fits half cache line) |
| `shared/src/sh_json.c:20` | `ShJsonParser` | 48 → 40 B | 8 B | 1 per JSON parse | Negligible |
| `carta/src/ct_api.c:21` | `CTAPIContext` | 248 → 240 B | 8 B | 1 per server | Negligible |
| `nexus/src/nx_csv.c:28` | `CsvTable` | 40 → 32 B | 8 B | 1 per CSV | Negligible |
| `nexus/src/nx_validate.c:76` | `NxValidationDetail` | 544 → 536 B | 8 B | Per validation error | Cold error path |

**Conclusion:** Zero internal padding candidates justify layout churn in a correctness campaign; none are hot inner-loop arrays with meaningful working-set impact.
