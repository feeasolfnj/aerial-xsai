# 运行手册

## 准备

从仓库根目录执行 `bash scripts/setup.sh`，校验并展开随仓库提供的合成数据。构建使用 `kernels/` 中的计算源码，准备与普通测试可以离线完成。

`AERIAL_XSAI_WORK` 指向用来保存测试数据、构建产物和结果的 Linux 目录。供 gem5 SE 传入测试程序的路径需要避免空格。源码目录可以位于 WSL 的 Windows 挂载盘。`AERIAL_GEM5_REPO` 和 `AERIAL_GEM5_BINARY` 指定已构建的模拟器。`AERIAL_GEM5_TIMEOUT` 表示单次 PUSCH、变换、MIMO 或参考信号仿真允许等待的宿主机秒数。

## 测试模块

与 Aerial‑Vortex 2026‑12‑07 负载对齐的八项独立 Benchmark 使用 `python3 benchmarks/bench.py --backend gem5 all`。详见[对齐运行手册](../benchmarks/README_CN.md)。

| 命令 | 测试内容 |
| --- | --- |
| `bash run_encoder.sh all` | 17 个 LDPC 码块、3 组完整 DLSCH 编码和一位错误的负例 |
| `bash run_encoder.sh 5gmodel FIXTURE_DIR` | BG1/Zc224 DLSCH 与 [NVIDIA 5GModel 参考](../validation/5gmodel/README_CN.md)逐比特比较 |
| `bash run_phy.sh fft all` | 浮点 FFT／IFFT、DFT／IDFT、OFDM；全量向量先在 x86/QEMU 检查，再在 gem5 选测 |
| `bash run_phy.sh mimo all` | 两层、四层和双用户，检查到均衡后的 LLR 与分流 |
| `bash run_phy.sh rs all` | CSI-RS 的映射与信道估计、SRS 的信道估计 |
| `bash notebook/run_pusch.sh all rb4-mcs2` | 4 RB、QPSK，验证 RV0–RV3 和软比特合并 |
| `bash notebook/run_pusch.sh all rb4-mcs14 --rv0-only` | 4 RB、16‑QAM 的 RV0 首传 |
| `bash notebook/run_pusch.sh all rb50-mcs2 --rv0-only` | 50 RB、QPSK 的 RV0 首传 |

时域 OFDM 集成用例先构建 FFT，再复用其 RISC‑V 和 x86 阶段对象：

```bash
bash run_phy.sh fft preflight
AERIAL_PUSCH_TIME_DOMAIN=1 bash notebook/run_pusch.sh all rb4-mcs2 --rv0-only
python3 notebook/check_pusch_negative.py "${AERIAL_XSAI_WORK:-$HOME/.cache/aerial-xsai}/results/pusch-negative"
```

编码负例打印 `FAILED` 后，运行脚本会核对恰好报告一位速率匹配和一位最终输出错误。PUSCH 负例先构造一个独立的参考副本，再检查 QEMU 和 gem5 是否均报告 `grid_errors=1`。

## 官方 IQ 对照

固定 4 RB、MCS 2 的官方 MATLAB PUSCH 参考从同一份录制 IQ 独立计算，复现见 [5GModel 接收对照](../validation/5gmodel/README_CN.md#pusch-接收对照)。

发布包包含合成向量及已有的[统计汇总](validation/)，供离线快速验证。要复跑官方 CUDA IQ，需要 NumPy、之前保存的 `.npz` 样本、`config.json` 和同源的 Vortex `part-*.jsonl` 归档。`check_iq_corpus.py` 按 SHA‑256 校验输入，再逐样本对比 CRC 与载荷误码。

```bash
export AERIAL_IQ_CORPUS=/path/to/cuda-vortex-captures
export AERIAL_XSAI_WORK="${AERIAL_XSAI_WORK:-$HOME/.cache/aerial-xsai}"
# 先用上一节的命令构建三个 PUSCH profile，并构建 rb4-mcs2 的时域版本。
for dataset in rb4-mcs2-tdla rb4-mcs14-tdlc rb50-mcs2-tdla; do
    python3 notebook/check_iq_corpus.py "$dataset" "$AERIAL_XSAI_WORK/results/iq-$dataset" \
        --paired "$AERIAL_IQ_CORPUS"
done
bash notebook/run_paired_iq.sh
```

启用 `AERIAL_REGENERATE_FIXTURES=1` 会用本仓库内的独立参考程序和系数重新生成变换、MIMO 或参考信号的测试数据。重新生成需要 Python 和 NumPy。SRS 与 CSI‑RS 的常量默认使用包内资产，可用 `AERIAL_RS_ASSETS` 指定其他来源。

## 结果位置

`$AERIAL_XSAI_WORK/results`（默认 `~/.cache/aerial-xsai/results`）按模块保存输出。gem5 的 `program.out` 是应用的正确性结果，`stats.txt` 是整个 guest 进程的模拟统计，`sim.log` 记录配置和退出原因。QEMU 的周期字段用于诊断。CPU 性能比较应使用相同 gem5 配置下的模拟周期，并记录测量边界。
