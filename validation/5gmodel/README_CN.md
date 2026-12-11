# NVIDIA 5GModel 参考验证

## DLSCH 编码对照

用 NVIDIA Aerial `5GModel/nr_matlab` 的 `add_CRC_LUT`、`code_block_segment`、`LDPC_encode` 和 `rate_match` 生成参考。GNU Octave 在宿主机执行官方函数，gem5‑XSAI 中的 RV64 程序执行本仓库的 `encoder.c`。检查器在每个阶段完成计算后读取对应答案。

当前工况为 BG1/Zc224、QPSK、RV0、2 个码块、9,480 bit 载荷。检查范围包括 TB CRC、CB CRC 和填充、30,464 bit 未打孔码字、29,568 bit 打孔后码字、14,400 bit 速率匹配及交织输出。`DLSCH_FULL_CODEWORD` 记录完整码字的逐比特比较。`DLSCH` 记录各阶段错误数和 LDPC 校验方程异常数。

### 重新生成参考并运行

需要本地 NVIDIA Aerial 源码、GNU Octave、RV64 交叉编译器、QEMU 和已编译的 gem5‑XSAI。在本仓库根目录执行以下命令。工作路径和向量路径使用无空格的 Linux 路径，向量目录使用新目录。

```bash
export AERIAL_XSAI_WORK="$HOME/.cache/aerial-xsai"
export XSAI_OFFICIAL_MODEL="$(realpath "$HOME/aerial-cuda-accelerated-ran/5GModel/nr_matlab")"
export XSAI_REFERENCE_OUTPUT="$AERIAL_XSAI_WORK/ref-bg1-z224"
bash scripts/setup.sh --fixtures-only
octave-cli --quiet --no-init-file --no-site-file \
  --eval 'addpath("validation/5gmodel"); generate_bg1_z224(getenv("XSAI_OFFICIAL_MODEL"), getenv("XSAI_REFERENCE_OUTPUT"))'
bash run_encoder.sh 5gmodel "$XSAI_REFERENCE_OUTPUT"
```

脚本先用 QEMU 检查同一个 RV64 程序，再在 gem5‑XSAI 单核用户态中执行。模拟器结果在 `$AERIAL_XSAI_WORK/results/gem5-5gmodel-bg1-z224/program.out`。参考中的 `-1` 填充标记在保存码块时转换为 XSAI 使用的零位表示。交织前的参考由官方速率匹配输出逆排列得到。

### 实测结果

2026 年 12 月 11 日在 gem5‑XSAI 上验证了固定种子 `20261211` 生成的一个 TB。完整码字和最终输出均逐比特一致，各阶段错误数和 LDPC 校验方程异常数均为零。参考由 Octave 8.4 调用 NVIDIA Aerial `4f65f97` 的官方函数生成。另在 QEMU 上翻转了未打孔参考码字的首位，检查器报告一位错误并退出失败。[gem5 比较日志](evidence/20261211/gem5.log) · [参考来源及哈希](evidence/20261211/reference.txt)

按上述固定种子和官方源码版本运行，即可重新生成这次使用的参考向量。

## PUSCH 接收对照

接收测试使用 4 RB、MCS 2、QPSK、30 kHz、单层双收、一个 DMRS 符号、RV0 和 192 bit TB。Octave 运行官方 5GModel 的信道估计、MMSE 均衡、软解调、解扰、速率恢复、LDPC 译码和 CRC 函数。参考脚本使用和 XSAI 相同的 Aerial WFreq4 系数，并按 XSAI 当前固定配置用 DMRS 残差形成对角噪声协方差。白化后用官方等化函数进行单位噪声 MMSE。两个接收机独立读取同一份 FP16 IQ，也各自生成 DMRS 和解扰序列。

需要 GNU Octave、Python NumPy 以及 gem5‑XSAI。`CAPTURE` 是 `notebook/prepare_capture.py` 导出的录制目录，含 `iq.bin`、`slot.bin` 和 `payload.bin`。工作目录、输入和输出路径使用无空格的 Linux 路径。

```bash
export AERIAL_XSAI_WORK="$HOME/.cache/aerial-xsai"
bash scripts/setup.sh --fixtures-only
bash validation/5gmodel/run_pusch_rb4.sh \
  "$HOME/aerial-cuda-accelerated-ran/5GModel/nr_matlab" \
  "$CAPTURE" "$AERIAL_XSAI_WORK/results/pusch-5gmodel-new"
```

`comparison.json` 保存 DMRS、LS、信道估计、噪声、解扰前及解扰后 LLR 的最大误差和逐元素容限结果。比较器另外要求 LLR 符号一致、两边 CRC 通过，以及两边恢复的载荷与原始载荷逐比特一致。

2026 年 12 月 11 日用 TDL‑A、0 dB、时隙 10 的录制 IQ 完成一次 192 bit TB 对照。24 个 DMRS 完全一致，96 个复数信道估计的最大绝对差为 `2.98e-7`。解扰后 1,056 个 LLR 的最大绝对差为 `4.77e-6`，符号差异为零。两端都在第 2 轮完成 LDPC 译码，CRC 通过，192 bit 载荷逐比特一致。

如已在本地保存录制输入和两边的阶段输出，可用 `compare_pusch_rb4.py CAPTURE OFFICIAL_STAGE XSAI_STAGE` 重新汇总。 [实测比较结果](evidence/20261211-pusch/comparison.json) · [参考源码与系数版本](evidence/20261211-pusch/versions.txt)
