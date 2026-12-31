# OTTO — FTLC 0.5.10 Remediation & Cross-Platform Compiler Qualification

**Campaign Date:** 2026-12-31
**Frozen Baseline (`origin/main`):** `42a62df91c708671cdd48473f7be7437aaf037d3` (tree `362f7c2c155141ce2f81be06ffe6f5dd0c23cc67`, tag `v0.1.0`)
**Historical Experiment Revision:** `ad177d22752cb8f30dc4666496984e4056c52397` (tree `fa9a32f661368b851adec66371e60eb76b8a2427`, preserved unchanged)
**Combined Qualification Tree (PRs #260–#265 on `42a62df9`):** `c271095a22a6c21ab68f6f3502c05c6951492d7e` (tree `2902f6cac5aa33ce5fe3dfc4ee0cfa2c72c4e48b`)
**Hosts Qualified:** `control-mac` (Apple M1 Max, arm64 macOS 26.6.2, 8P+2E cores) and `rtx-85b4` (AMD Ryzen Threadripper 9980X, x86-64 Pop!_OS 24.04 LTS, 64C/128T)

## Purpose

This audit package documents the investigation, remediation, independent verification, and cross-platform compiler qualification triggered by evaluating **FTLC 0.5.10** against **Clang** (Homebrew 22.1.8 on macOS, Ubuntu 18.1.3 on Linux) and **GCC** (14.2.0 on both hosts; 13.3.0 on Linux) across OTTO's nine core C libraries (`shared`, `arbor`, `ralph`, `fuelwise`, `velo`, `carta`, `locus`, `surge`, `nexus` — 214 core C translation units including vendored `miniz` and `tre`, and 59 test suites).

No default production compiler was changed, no permanent FTLC build dependency was introduced, and no PR was merged without explicit approval.

## Document Index

| Document | Contents |
|---|---|
| [methodology.md](methodology.md) | Comparison profiles (A/B/C), repetition & interleaving discipline, matrix cell coverage and deliberate omissions |
| [baseline.md](baseline.md) | Frozen commits, tree hashes, compiler versions & SHA-256 digests, hardware topology, dataset checksums, historical vs current-main separation |
| [correctness-findings.md](correctness-findings.md) | Classification of every FTLC diagnostic, remediation PRs #260–#265, sensitivity proofs, vendor audit, and 87-struct `-Wpadding` classification |
| [numerical-differential.md](numerical-differential.md) | Cross-compiler & cross-architecture differential qualification (1,000 LPs, 1,000 LAPs, 1,000 Velo routes, 100 Surge VRP runs, 10,000 render + 10,000 norm cases) |
| [macos-arm64.md](macos-arm64.md) | Full `control-mac` (Apple M1 Max, arm64 macOS) build scaling, 59-suite builds, cold E2E, interleaved runtime benchmarks, RSS, and binary sizes |
| [linux-x86_64.md](linux-x86_64.md) | Full `rtx-85b4` (Threadripper 9980X, x86-64 Linux) build scaling, 59-suite builds, cold E2E, interleaved runtime benchmarks, RSS, and binary sizes |
| [incremental-builds.md](incremental-builds.md) | 13 edit-build-test scenarios, observable-artifact verification, measured & projected agent sessions (A–D) plus workflow guidance (E–G), and compiler crossover points |
| [compiler-codegen.md](compiler-codegen.md) | Root-cause investigations: GCC 14 arm64 macOS Surge 2× slowdown (`LC_BUILD_VERSION sdk n/a` → `libmalloc`), FTLC `libm` & geospatial analysis, FTLC wins vs LTO |
| [recommendations.md](recommendations.md) | Independent GO / CONDITIONAL GO / NO-GO verdicts across 9 adoption categories (including Hull WASM separation) and best compiler profile per library & platform |

## Submitted Remediation PRs (All Signed, Independently Reviewed, CI Green, Unmerged)

| PR | Branch | Signed Commit | Tree Hash | CI Status | Scope |
|---|---|---|---|---|---|
| [#260](https://github.com/artalis-io/otto/pull/260) | `fix/nexus-miniz-config-consistency` | `6a9b0e7f` | `97cb2f10` | 71/71 pass | Authoritative `MINIZ_DEFS` in `mk/toolchain.mk`, `sh_miniz.h`, `STAMP_ARTIFACTS`, compile-time & two-sentinel runtime ABI regression test |
| [#261](https://github.com/artalis-io/otto/pull/261) | `fix/shared-simd-portability-and-alpha` | `cec7fcce` | `49160115` | 71/71 pass | Two-step `__has_include` SIMD guards, SSE2/NEON alpha-blending formula fix (`sa << 8`), AVX2→SSE2 enablement, alignment UB fix, `sh_clear_buffer` bounds guard, `test_render` parity suite |
| [#262](https://github.com/artalis-io/otto/pull/262) | `fix/ralph-lap-priority-penalty` | `eed2d228` | `a4be3ac7` | 71/71 pass | Prioritized LAP infinity-seeding & rectangular row-stride dominance fixes, forbidden sentinel preservation, 1×1 guard, 416-assertion `test_lap` |
| [#263](https://github.com/artalis-io/otto/pull/263) | `fix/carta-unreachable-suppression` | `e432eb0e` | `51d6e260` | 71/71 pass | Move unreachable `(void)ctx;` suppression before `return buffer;` in `ct_api_generate_health()` |
| [#264](https://github.com/artalis-io/otto/pull/264) | `fix/locus-normalize-redundant-branch` | `502da172` | `1b4f9377` | 71/71 pass | Collapse redundant `else if (is_space > 0)` branch in `lc_remove_punctuation()`, drop dead no-op in `lc_normalize_whitespace()`, add 6 normalization tests |
| [#265](https://github.com/artalis-io/otto/pull/265) | `fix/benchmark-validity-and-determinism` | `1ab4c277` | `e0d598f9` | 71/71 pass | Eliminate DCE in `bench_carta` & `bench_locus`, replace libc `rand()` with SplitMix64, switch to `sh_monotonic_ns()`, fix macOS `ru_maxrss`, netflow warm-start PRNG desync, Cordeau BKS gating, and Velo landmark wiring |

## Durable Raw Evidence Location

Raw JSON artifacts, reproduction harnesses, bundles, and SHA-256 manifests are preserved outside Git (and outside `/tmp`) in:
- **macOS (`control-mac`):** `<scratch>/ftlc-qual-2026-12-31/evidence/` (19 artifacts indexed in `evidence_manifest.sha256`; original `ad177d22` experiment preserved unchanged in `<scratch>/ftlc/`)
- **Linux (`rtx-85b4`):** `/home/lab/ftlc-otto-qual-20261231/evidence/`
