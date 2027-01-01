# Frozen Baseline Manifest

## 1. Repository Topology & Source Revisions

OTTO is a single monorepo (`https://github.com/artalis-io/otto`) containing all nine core C libraries plus one Git submodule (`vendor/keel`, pinned at `5916635132e69423cc6c1f8735f7ce29d4485b80` on historical branch and updated to Keel v3.6.9 on `origin/main`). Vendored `miniz` (`vendor/miniz/`, 3.1.0), `TRE` (`vendor/tre/`, musl BSD regex), and `Clay` (`vendor/clay/`) are committed in-tree.

Four source states are strictly separated throughout this qualification:

| State | Commit SHA | Tree SHA | Core TUs | Test Suites | Notes |
|---|---|---|---|---|---|
| **Historical experiment** (`fix/surge-audit-counts-and-precision`) | `ad177d22752cb8f30dc4666496984e4056c52397` | `fa9a32f661368b851adec66371e60eb76b8a2427` | 208 | 53 | Preserved untouched in original scratch directory |
| **Frozen `origin/main`** (`v0.1.0`) | `42a62df91c708671cdd48473f7be7437aaf037d3` | `362f7c2c155141ce2f81be06ffe6f5dd0c23cc67` | 214 | 58 | Adds 6 Surge loading/axle `.c` files & 5 Surge tests (`test_axle`, `test_loading`, `test_loading_v2`, `test_loading_v2_oom`, `test_loading_v2_cancel`) |
| **Pre-merge combined tree** (`42a62df9` + PRs #260–#265) | `c271095a22a6c21ab68f6f3502c05c6951492d7e` | `2902f6cac5aa33ce5fe3dfc4ee0cfa2c72c4e48b` | 214 | 59 | Adds `shared/tests/test_render.c` and remediation fixes #260–#265; used for full 14-profile matrix & incremental-build measurements |
| **Final integrated `main`** (PRs #260–#265, #267–#269) | `f7e29d6e8f89ec93c31522529ff2556a332e3fca` | `58ac51b7355450201af771e15cd477c5117e8dd2` | 214 | 60 (core helper) | Adds #262 Hopcroft-Karp/aliasing/5k-oracle fixes, #267 macOS GCC SDK link fix, #268 `scripts/ftlc-check.sh` (includes `test_edge_cases`), and #269 Locus `ß/ẞ -> ss` v5 index bump; re-qualified end-to-end on both hosts (`final_main_macos.json`, `final_main_linux.json`) |

## 2. Host Hardware & OS Inventory

### Host A — `control-mac` (arm64 macOS)
- **Hardware:** Apple M1 Max, 10 physical cores (8 Performance + 2 Efficiency), 32 GiB unified RAM (`34,359,738,368` bytes)
- **OS / Kernel:** macOS 26.6.2 (Build `25G83`), Darwin Kernel `25.6.0` (`RELEASE_ARM64_T6000 arm64`)

### Host B — `rtx-85b4` (x86-64 Linux)
- **Hardware:** AMD Ryzen Threadripper 9980X (64 physical cores / 128 threads, 1 socket, 1 NUMA node, 1.22–5.48 GHz), 502 GiB RAM (452 GiB available), 2× NVIDIA RTX PRO 6000 Blackwell Max-Q (0% utilization during campaign)
- **OS / Kernel:** Pop!_OS 24.04 LTS, Linux `7.2.15-76070215-generic x86_64`

## 3. Toolchain Versions & Executable SHA-256 Digests

### `control-mac` (arm64 macOS)

| Tool | Path | Version | SHA-256 Digest |
|---|---|---|---|
| FTLC | `<scratch>/ftlc/ftlc` | `ftlc 0.5.10 (a64-macos, experimental)` | `b66b962851e7daf73c82ddc1793869667c4e09d4eef013b2ba5fe5b07c2dfdf4` |
| Homebrew Clang | `/opt/homebrew/opt/llvm/bin/clang` | `Homebrew clang version 22.1.8` (`arm64-apple-darwin25.6.0`) | `305697d3868243dca6e4aabf4f628df7de135d701eb4fd78f6a5d7528fef4395` |
| Homebrew GCC 14 | `/opt/homebrew/bin/gcc-14` | `gcc-14 (Homebrew GCC 14.2.0_1) 14.2.0` | `5a09158572b49217716b92bab0d50e073a43e63df0549165c50cc878d26b09fb` |
| Apple Clang (ref) | `/Library/Developer/CommandLineTools/usr/bin/clang` | `Apple clang version 17.0.0 (clang-1700.6.4.2)` | `15339439a6be4a9d33d281ec040a7e0092190b1c8d7de5f94d824b50ffae0769` |
| Apple `ld` | `/Library/Developer/CommandLineTools/usr/bin/ld` | Xcode CLT linker | `d24bf72261b0a8832fa87e841b8e9a857620bb789c78cef4ad97bb2dbd6e1d29` |
| Apple `ar` | `/Library/Developer/CommandLineTools/usr/bin/ar` | Xcode CLT archiver | `eeb07a36180749a4915663753be2efb6d21d054c277e768574884c0b519bc191` |

### `rtx-85b4` (x86-64 Linux)

| Tool | Path | Version | SHA-256 Digest |
|---|---|---|---|
| FTLC | `/home/lab/ftlc-otto-qual-20261231/bin/ftlc` | `ftlc 0.5.10 (x64-linux)` | `855dd1b0cedc05b9b3780219dd28a95a7ead1ddfec97196647e11a4c7832ebc0` |
| Ubuntu Clang 18 | `/usr/bin/clang-18` | `Ubuntu clang version 18.1.3 (1ubuntu1)` | `8ef402d453d1ba4902e4ee0f0f847f6cfa01400c95aa43c24e97818b9c0e3f45` |
| Ubuntu GCC 14 | `/usr/bin/gcc-14` | `gcc-14 (Ubuntu 14.2.0-4ubuntu2~24.04.1) 14.2.0` | `ce298ce0c8fbdaa4b43f6e0596e37d25a35a07b5c743cb26f11815b76fccf90d` *(2026-12-31 pre-merge matrix)*; `ba2a9fe997751b41a28af4443b92baf29c868fa12b0ee563b3c85b40cf21b205` *(2027-01-01 final `main` qualification after host OS package update)* |
| Ubuntu GCC 13 | `/usr/bin/gcc-13` | `gcc-13 (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0` | `1b99826121ae6682a634e5efe09bd3e3df58ce58e0b28f849114ab5b89139c26` |
| GNU `ld` | `/usr/bin/ld` | `GNU ld (GNU Binutils for Ubuntu) 2.42` | `e9ceb054c12207970f2726dfc07e9a66b411602748628baf27399f02a9bbb31b` |
| Ubuntu `lld` | `/usr/bin/ld.lld` | `Ubuntu LLD 18.1.3` | `7ad9a0e8fe6d0e79b71172d731e33872c0274e49fceb7b516d774876d5a58ade` |
| GNU `ar` | `/usr/bin/ar` | `GNU ar (GNU Binutils for Ubuntu) 2.42` | `6452af2eea333b8c65e1adb92964fc8f97863ab003fa13f9d12bff5345cd7dbe` |

Both FTLC binaries matched the official `rysana-os/ftlc` release `0.5.10` SHA-256 digests published in GitHub release metadata.

## 4. Benchmark Datasets & Checksums

| Dataset | Path | SHA-256 Digest / Count |
|---|---|---|
| Monaco OSM PBF | `data/monaco-latest.osm.pbf` | `97533cdce3a6e7c4b450d88734e5a2114392d2f62a86819f075fddb3ca7c5def` (identical on both hosts) |
| Monaco Velo Graph | `data/monaco.vlg` | `23d27f4ad139d6753403556ab521d6139acd40811c7606fb9f082b46d775fd0e` |
| Monaco Locus Index | `data/monaco.lcx` | `fac2d90c1f45cb72913b17098f8f424a2af093d8d5912f969e27148f2505059e` |
| Solomon VRPTW Corpus | `surge/benchmarks/solomon/*.txt` | 56 instances (in-tree under `42a62df9`) |
| Baseline Git Bundle | `otto-42a62df9.bundle` | `05ee700ef17792da2ce09ef851ba36f784f5628f5f7bbfac77858777873d819b` |
| Corrected Git Bundle | `otto-corrected.bundle` | `d517b309ea86fa17f50cd29f64fc4fbf191efdc6e7c529d823762b56ab69a9b7` |
| Evidence Manifest (`evidence_manifest.sha256`) | Durable evidence dir (26 artifacts on macOS; 12 Linux-side artifacts on `rtx-85b4`) | Includes SHA-256 digests of all 17 JSON evidence files (including `final_main_macos.json` & `final_main_linux.json`), 7 Python reproduction scripts (including `qual_final_main.py`), and both Git bundles |

## 5. Baseline Reproduction Summary (`42a62df9`)

| Platform | FTLC 0.5.10 TUs | Clang TUs | GCC 14 TUs | Baseline FTLC Blockers Reproduced |
|---|---|---|---|---|
| **macOS arm64** (`42a62df9`) | 213/214 (fail: `sh_render.c` missing `<arm_neon.h>`) | 214/214 (87 warns) | 214/214 (151 warns) | 1. `sh_render.c:22` `<arm_neon.h>` missing; 2. Nexus `mz_zip_get_cfile` ODR mismatch on 10/11 Nexus suites; 3. `test_loading_v2_oom` duplicate symbol via `#include "../src/sg_loading_v2.c"` |
| **Linux x86-64** (`42a62df9`) | **214/214** (0 fails; `0.07s` `-j16` with `-Wno-padding`, `0.09s` with `-Wpadding` emitting 14 non-padding + 1,329 `-Wpadding` warns) | 214/214 (1.86s, 87 warns) | 214/214 (2.74s, 151 warns) | 1. Nexus `mz_zip_get_cfile` ODR mismatch; 2. `test_loading_v2_oom` archive collision. *(FTLC x86-64 ships `<immintrin.h>`/`<emmintrin.h>` so `sh_render.c` compiled with AVX2!)* |
