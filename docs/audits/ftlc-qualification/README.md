# OTTO — FTLC 0.5.10 Remediation & Cross-Platform Compiler Qualification

**Campaign Date:** 2026-12-31 – 2027-01-01
**Historical Experiment Revision:** `ad177d22752cb8f30dc4666496984e4056c52397` (tree `fa9a32f661368b851adec66371e60eb76b8a2427`, preserved unchanged)
**Frozen Baseline (`origin/main`, `v0.1.0`):** `42a62df91c708671cdd48473f7be7437aaf037d3` (tree `362f7c2c155141ce2f81be06ffe6f5dd0c23cc67`)
**Pre-Merge Qualification Tree (PRs #260–#265 on `42a62df9`):** `c271095a22a6c21ab68f6f3502c05c6951492d7e` (tree `2902f6cac5aa33ce5fe3dfc4ee0cfa2c72c4e48b`)
**Final Integrated `main` (PRs #260–#265, #267–#269):** `f7e29d6e8f89ec93c31522529ff2556a332e3fca` (tree `58ac51b7355450201af771e15cd477c5117e8dd2`)
**Hosts Qualified:** `control-mac` (Apple M1 Max, arm64 macOS 26.6.2, 8P+2E cores) and `rtx-85b4` (AMD Ryzen Threadripper 9980X, x86-64 Pop!_OS 24.04 LTS, 64C/128T)

## Purpose

This audit package documents the investigation, remediation, independent verification, and cross-platform compiler qualification triggered by evaluating **FTLC 0.5.10** against **Clang** (Homebrew 22.1.8 on macOS, Ubuntu 18.1.3 on Linux) and **GCC** (14.2.0 on both hosts; 13.3.0 on Linux) across OTTO's nine core C libraries (`shared`, `arbor`, `ralph`, `fuelwise`, `velo`, `carta`, `locus`, `surge`, `nexus` — 214 core C translation units including vendored `miniz` and `tre`, 59 pre-merge matrix suites, and 60 core suites in `scripts/ftlc-check.sh`).

No default production compiler was changed, no permanent FTLC build dependency was introduced, and no PR was merged without explicit approval.

## Document Index

| Document | Contents |
|---|---|
| [methodology.md](methodology.md) | Comparison profiles (A/B/C), repetition & interleaving discipline, matrix cell coverage and deliberate omissions |
| [baseline.md](baseline.md) | Frozen commits, tree hashes, compiler versions & SHA-256 digests, hardware topology, dataset checksums, historical vs current-main separation |
| [correctness-findings.md](correctness-findings.md) | Classification of every FTLC diagnostic, remediation PRs #260–#265 and #269, sensitivity proofs, vendor audit, and 87-struct `-Wpadding` classification |
| [numerical-differential.md](numerical-differential.md) | Cross-compiler & cross-architecture differential qualification (1,000 LPs, 1,000 LAPs, 1,000 Velo routes, 100 Surge VRP runs, 10,000 render + 10,000 norm cases) |
| [macos-arm64.md](macos-arm64.md) | Full `control-mac` (Apple M1 Max, arm64 macOS) build scaling, 59-suite builds, cold E2E, interleaved runtime benchmarks, RSS, and binary sizes |
| [linux-x86_64.md](linux-x86_64.md) | Full `rtx-85b4` (Threadripper 9980X, x86-64 Linux) build scaling, 59-suite builds, cold E2E, interleaved runtime benchmarks, RSS, and binary sizes |
| [incremental-builds.md](incremental-builds.md) | 13 edit-build-test scenarios, observable-artifact verification, measured & projected agent sessions (A–D) plus workflow guidance (E–G), and compiler crossover points |
| [compiler-codegen.md](compiler-codegen.md) | Root-cause investigations: GCC 14 arm64 macOS Surge 2× slowdown (`LC_BUILD_VERSION sdk n/a` → `libmalloc`), FTLC `libm` & geospatial analysis, FTLC wins vs LTO |
| [recommendations.md](recommendations.md) | Independent GO / CONDITIONAL GO / NO-GO verdicts across 9 adoption categories (including Hull WASM separation) and best compiler profile per library & platform |

## Integrated Remediation & Follow-Up PRs (All Independently Reviewed, GPG-Signed, 71/71 CI Green, Merged to `main`)

| PR | Branch | Squash Commit on `main` | CI Status | Scope |
|---|---|---|---|---|
| [#260](https://github.com/artalis-io/otto/pull/260) | `fix/nexus-miniz-config-consistency` | `78c92f3e` | 71/71 pass | Authoritative `MINIZ_DEFS` in `mk/toolchain.mk`, `sh_miniz.h`, `STAMP_ARTIFACTS`, compile-time & two-sentinel runtime ABI regression test |
| [#261](https://github.com/artalis-io/otto/pull/261) | `fix/shared-simd-portability-and-alpha` | `14f5adee` | 71/71 pass | Two-step `__has_include` SIMD guards, SSE2/NEON alpha-blending formula fix (`sa << 8`), AVX2→SSE2 enablement, alignment UB fix, `sh_clear_buffer` bounds guard, `test_render` parity suite |
| [#262](https://github.com/artalis-io/otto/pull/262) | `fix/ralph-lap-priority-penalty` | `f7e29d6e` | 71/71 pass | Iterative Hopcroft-Karp `lap_max_feasible_cardinality()`, unified dense square+rectangular dispatch, priority penalty dominance scaling & forbidden preservation, `cost == ws->work_cost` aliasing + `warm_start` dispatch fix, 5,000-case embedded exhaustive oracle (`473/473` `test_lap`) |
| [#263](https://github.com/artalis-io/otto/pull/263) | `fix/carta-unreachable-suppression` | `731a700a` | 71/71 pass | Move unreachable `(void)ctx;` suppression before `return buffer;` in `ct_api_generate_health()` |
| [#264](https://github.com/artalis-io/otto/pull/264) | `fix/locus-normalize-redundant-branch` | `1bf595e2` | 71/71 pass | Collapse redundant `else if (is_space > 0)` branch in `lc_remove_punctuation()`, drop dead no-op in `lc_normalize_whitespace()`, add 6 normalization tests |
| [#265](https://github.com/artalis-io/otto/pull/265) | `fix/benchmark-validity-and-determinism` | `8d67b9a8` | 71/71 pass | Eliminate DCE in `bench_carta` & `bench_locus`, replace libc `rand()` with SplitMix64, switch to `sh_monotonic_ns()`, fix macOS `ru_maxrss`, netflow warm-start PRNG desync, Cordeau BKS gating, and Velo landmark wiring |
| [#267](https://github.com/artalis-io/otto/pull/267) | `fix/macos-gcc-sdk-version-link` | `ad14fdb4` | 71/71 pass | Dynamic `xcrun --show-sdk-version` + deployment target `-Wl,-platform_version,macos,<MINOS>,<SDK>` in `mk/toolchain.mk` for GNU GCC on Darwin (zero hardcoded versions; eliminates legacy `MALLOC_NANO` fallback) |
| [#268](https://github.com/artalis-io/otto/pull/268) | `feat/ftlc-check-script` | `5e0706a3` | 71/71 pass | Opt-in `scripts/ftlc-check.sh` diagnostic & fast-test helper covering all 214 core TUs and all 60 core suites (`--fast` explicitly logs `test_surge` skip; `--all` runs 60/60) |
| [#269](https://github.com/artalis-io/otto/pull/269) | `fix/locus-sharp-s-normalization-v5` | `fe210d05` | 71/71 pass | Normalize German `ß`/`ẞ` → `"ss"`, fix Turkish `İ`/`ı` shadowing, bump `.lcx` index format to v5 with deterministic v4 rejection & reindex instructions |

## Final Combined-Tree Qualification (`f7e29d6e`, Tree `58ac51b7`)

All nine merged code/tooling PRs were qualified end-to-end on `f7e29d6e` across both `control-mac` (arm64 macOS) and `rtx-85b4` (x86-64 Linux):
- **`scripts/ftlc-check.sh --all`**: **214/214 core TUs** (`0.44s` macOS / `0.10s` Linux), **60/60 core suites** linked (`6.72s` / `2.57s`) and **60/60 PASSED** (`rc=0`, `122.34s` macOS / `52.29s` Linux).
- **Numerical Differential Qualification (`23,100` cases × 10 compiler/arch configs = `231,000` executions)**: **0 divergences** across `lp_1000`, `lap_1000`, `velo_1000`, `surge_100`, and `rn_10000` (identical FNV-1a digests `9261f4d4912297fe` and `57258c6915335c85`).
- **Ralph LAP Exhaustive Reference Oracle**: **5,000/5,000** embedded in `test_lap` (`473/473` assertions across Clang, GCC 14, FTLC, and ASan+UBSan) + **20,000/20,000** standalone (`18,747` full-cap, `1,124` sub-cap, `129` infeasible, **0 failures** across Clang, GCC 14, and FTLC on both hosts).
- **macOS GCC 14 Dynamic SDK & Allocator Proof**: `make -C surge CC=/opt/homebrew/bin/gcc-14 bench_solomon` emits `LC_BUILD_VERSION minos 16.0, sdk 26.2`, activates unified `xzone` (`zones=1 [DefaultMallocZone] tags=7/7/7/2`), and drops 6-instance `bench_solomon` from `43.81s` → **`25.25s`** (`C101`: `1.58s / 18.94 MiB` vs Clang `1.46s / 18.89 MiB`).

## Durable Raw Evidence Location

Raw JSON artifacts, reproduction harnesses, bundles, and SHA-256 manifests are preserved outside Git (and outside all agent-managed scratch/cache directories):
- **macOS (`control-mac`):** `/Users/mark/otto-ftlc-qualification-evidence-2027-01-01/` (durable user-owned archive) and `<scratch>/ftlc-qual-2026-12-31/evidence/` (original working evidence; historical `ad177d22` experiment preserved unchanged in `<scratch>/ftlc/`)
- **Linux (`rtx-85b4`):** `/home/lab/otto-ftlc-qualification-evidence-2027-01-01/` (durable copy) and `/home/lab/ftlc-otto-qual-20261231/evidence/`
