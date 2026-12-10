# Synthetic fixture archive

`synthetic-fixtures.tar.gz` is a deterministic archive of the data required by the CPU test drivers. `SHA256SUMS` checks the archive. `fixture-manifest.json` records the individual file digests.

| Directory | Provenance |
| --- | --- |
| `encoder` | Packed synthetic BG1/Zc224 code blocks and independent GF(2) reference, plus the three `aerial-vortex` full-DLSCH fixtures derived from py3gpp. The negative fixture contains a one-bit change to the expected output. |
| `pusch` | Synthetic PUSCH profile assets generated for the Aerial-Vortex port, with independent packed codeword, rate-matching and resource-grid references, plus Aerial 26-2 interpolation coefficients. |
| `fft` | Independent NumPy FP64 reference with the 53 DFT-s-OFDM lengths specified in Aerial. |
| `mimo` | Synthetic channel, payload, and independent NumPy FP64 LS, covariance, MMSE and max-log references. |
| `rs` | Synthetic CSI-RS and SRS reference signals, plus the Gold and 24×24 SRS coefficient tables derived from the upstream Aerial assets. |

The archive contains data files and generated profile headers. The official CUDA channel capture corpus is a separate input for optional paired replay. No ELF files, device binaries or CUDA runtime files are in this archive.

## Aligned benchmark fixtures

`aligned-fixtures.tar.gz` contains the 2026-12-07 Aerial-Vortex-aligned inputs and independent expected outputs. `ALIGNED_SHA256SUMS` verifies the archive and `aligned-fixture-manifest.json` records each individual file digest. The encoding case uses the existing `encoder/dlsch/seed20261022` fixture from the primary archive. The 50-RB decoder, single-Rx estimation and symbol inputs, and 600-RE INT16 LLR use the original recorded numeric fixtures. The OAI measurement fixture uses the original xorshift32 input and the independent OAI x86 oracle; the Q15 expected outputs come from the original XSAI RVV reference. The [aligned benchmark documentation](../benchmarks/README_CN.md) lists the test conditions.
