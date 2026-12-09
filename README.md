# Aerial-XSAI

NVIDIA Aerial 5G PHY 的 RISC-V CPU 移植实验。项目沿用 [Aerial-Vortex](https://github.com/feeasolfnj/aerial-vortex) 的算子和验证方法，把设备内核的工作项改为 CPU 顺序执行。程序交叉编译为 `rv64gc` ELF，在 [gem5-xsai](https://github.com/sada22222/gem5-xsai) 的单核 RISC-V 用户态模式运行。

## 当前覆盖

| 模块 | 已验证的范围 |
| --- | --- |
| DLSCH | CRC、分段、LDPC 编码、速率匹配和交织。17 个码块与 3 组完整 TB |
| PUSCH | 代表性单层双收配置的编码、CP-OFDM 收发、信道估计、均衡、LLR、译码与 CRC |
| FFT、IFFT、DFT、IDFT、OFDM | 浮点变换和 CP 插入、去除。DFT-s-OFDM 的变换单独验证 |
| MIMO | 2 层、4 层和双用户的估计、均衡、LLR 与分流 |
| CSI-RS、SRS | CSI-RS 映射与解扩，272 RB 单端口 SRS 的序列、滤波与信道估计 |

完整 cuPHY API、官方 notebook 外层循环、多层 TB 译码及控制信道仍在移植范围之外。详见[验证记录](docs/VALIDATION.md)。

## 本地复现

验证环境为 x86‑64 Linux 或 WSL2 Ubuntu 22.04，使用 GCC/G++ 11、RISC‑V GCC/G++ 11 以及 `qemu-riscv64`。快速用例使用仓库内的合成向量。`setup.sh` 校验并展开测试数据，同时检出固定版本的 Aerial‑Vortex 源码。运行 gem5 用例时需要先构建模拟器，参考 [gem5-xsai Quickstart](https://github.com/sada22222/gem5-xsai/tree/64fcdc7b73131d04b6b2abee5e397bd7c57633dc/quickstart)。

在仓库根目录运行：

```bash
bash scripts/setup.sh
bash run_encoder.sh preflight
bash run_phy.sh fft preflight
bash run_phy.sh mimo preflight
bash run_phy.sh rs preflight
```

运行 gem5 时，指定模拟器源码和二进制路径，再跑一组完整的 PUSCH 时域测试：

```bash
export AERIAL_GEM5_REPO="$HOME/gem5-xsai/source"
export AERIAL_GEM5_BINARY="$AERIAL_GEM5_REPO/build/RISCV_MATRIX/gem5.opt"
AERIAL_PUSCH_TIME_DOMAIN=1 bash notebook/run_pusch.sh all rb4-mcs2 --rv0-only
```

`preflight` 跑 x86 和 QEMU；`all` 还会运行 gem5；`gem5` 复用已经编译的 RISC‑V ELF。默认把依赖、展开的向量、程序和日志放在 `~/.cache/aerial-xsai/`，可用 `AERIAL_XSAI_WORK` 改到其他 Linux 目录。更多配置、负例和官方 IQ 回放见[复现手册](docs/REPRODUCING.md)。

## 版本和许可

- NVIDIA Aerial Release 26‑2，`4f65f97c1d5f701ce911f7dda8f1b1f3f0c7693c`
- Aerial‑Vortex，`c9b4dad05cf4a3874dd9533807f3ad390caa4661`
- gem5‑xsai，`64fcdc7b73131d04b6b2abee5e397bd7c57633dc`

项目使用 [Apache‑2.0](LICENSE)。外部依赖和派生代码的归属见 [NOTICE](NOTICE.md)。
