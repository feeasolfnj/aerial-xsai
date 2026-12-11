# 验证记录

记录的是 Aerial‑XSAI 在固定配置上的功能验证。整数链路逐比特检查，浮点链路与独立 FP64 结果按数值误差比对。接收链路同时检查传输块、CRC 和代表阶段的输出。

| 验证对象 | 完整回归或代表性 gem5 结果 |
| --- | --- |
| LDPC／DLSCH | 17 个码块、258,944 bit，错误和校验方程异常均为 0。3 组 TB 的各阶段与参考一致，能检出一位人为错误 |
| FFT／IFFT、DFT／IDFT、OFDM | 150 项 x86/QEMU 回归通过；gem5 通过 128 点 FFT、600 点 DFT 的正反变换，以及 2048 点、106 RB OFDM |
| PUSCH 时域收发 | 4 RB、MCS2、QPSK、RV0，128 点 FFT，14 个 OFDM 符号。gem5 恢复全部 192 个载荷比特，CRC 通过 |
| PUSCH 官方 IQ | 4 RB、16‑QAM 和 50 RB、QPSK 的两个代表性高信噪比样本在 gem5 载荷零误码，CRC 通过 |
| MIMO | 8 个用例在 x86/QEMU 通过；2 层/4 Rx、4 层/8 Rx、双用户/4 Rx 在 gem5 通过，LLR 符号和分流错误均为 0 |
| 参考信号 | 19 个用例在 x86/QEMU 通过。gem5 验证了 CSI‑RS 行 6 和行 18，以及 272 RB、comb2、1 发 4 收 SRS |

BG1/Zc224 DLSCH 还使用 [NVIDIA 5GModel 生成的参考](../validation/5gmodel/README_CN.md) 在 gem5 进行独立逐比特核验。

4 RB、QPSK 的 PUSCH 也已用同源 IQ 与官方 5GModel 函数逐阶段对照。信道估计与 LLR 全部满足数值容限，CRC 和 192 bit 载荷一致。 [阶段比较](../validation/5gmodel/evidence/20261211-pusch/comparison.json)

同源 IQ 全量回放使用 Vortex 测试中保存的 932 个官方 CUDA 信道样本，各输入 SHA‑256 均匹配。在这批样本上，QEMU 中的 RISC‑V CPU 版与 Vortex 的 CRC 通过／失败判决逐样本一致。部分失败样本的误比特数或 CRC 数值存在差异。

| 工况 | 样本数 | 香山 CPU 误块 | Vortex 误块 | CUDA 误块 |
| --- | ---: | ---: | ---: | ---: |
| 4 RB、QPSK、TDL‑A | 600 | 328 | 328 | 340 |
| 4 RB、16‑QAM、TDL‑C | 300 | 144 | 144 | 148 |
| 50 RB、QPSK、TDL‑A | 32 | 9 | 9 | 9 |

每档信噪比的统计见[保存的 JSON 汇总](validation/)。四种 RV 在较重配置的 gem5 整组测试达到当时 300 秒的宿主机等待上限。16‑QAM 和 50 RB 的 RV0 已在 gem5 实跑，四种 RV 的整组结果已在 QEMU 验证。
