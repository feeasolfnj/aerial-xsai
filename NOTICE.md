# Attribution

- NVIDIA Aerial CUDA-Accelerated RAN, Release 26-2, [commit 4f65f97](https://github.com/NVIDIA/aerial-cuda-accelerated-ran/tree/4f65f97c1d5f701ce911f7dda8f1b1f3f0c7693c). NVIDIA copyright notices remain in the files derived from Aerial. See `LICENSE` and `AERIAL_ATTRIBUTION.rst` for the upstream license and third-party notices.
- [Aerial-Vortex, commit c9b4dad](https://github.com/feeasolfnj/aerial-vortex/tree/c9b4dad05cf4a3874dd9533807f3ad390caa4661), supplies the separately fetched PHY stage sources. Those sources remain under their stated licenses. The Aerial-XSAI FFT build selects the floating-point stages. The Vortex repository's separate OAI-derived fixed-point code stays in that dependency.
- [gem5-xsai](https://github.com/sada22222/gem5-xsai/tree/64fcdc7b73131d04b6b2abee5e397bd7c57633dc) is a separate simulator dependency. It is used here with the RISC-V SE configuration.
