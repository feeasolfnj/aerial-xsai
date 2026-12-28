# cuPHY PUCCH F0–F4 CPU 接收

实现 Aerial 26-2 的 `cuphyCreatePucchRx`、`cuphySetupPucchRx`、`cuphyRunPucchRx` 和 `cuphyDestroyPucchRx`。输入是宿主可访问的复数 FP16 时隙网格，形状为 `subcarrier × 14 × Rx`，子载波连续。Setup 按 PDU 提取 PRB 的 IQ，Run 调用已移植的计算阶段。F0/F1 输出 HARQ 位、SR 和置信度。F2/F3 运行信道估计、均衡、软解调、解扰和 Simplex、Reed–Muller 或 Polar 译码，将 UCI 的 HARQ、SR、CSI Part 1 打包到 cuPHY 输出缓冲，并返回偏移、CRC 和检测状态。运行使用 CPU 主存和同步调用。

当前覆盖 30 kHz、单小区、最多四路接收、每时隙每种格式至多一个 PDU。F0 支持组跳和两符号跳频。F1 支持 4–14 个符号及时间域 OCC。F2 支持 1–16 RB 和两符号跳频。F3 支持 1/2/3/4/8/12/16 RB、QPSK、π/2-BPSK 及额外 DMRS，沿用独立实现中验证过的能量判据。F4 支持单 RB、不跳频、OCC 长度 2 或 4、QPSK、π/2-BPSK 和额外 DMRS。F1/F3/F4 跳频、CSI Part 2 及生产异步模式仍待接入。

先完成[控制信道预检](../../control/README.md)，然后在仓库根目录运行。CUDA 路径用于官方头文件类型，程序仅链接 CPU 后端。

```bash
export AERIAL_SDK="$HOME/aerial-cuda-accelerated-ran"
export AERIAL_CUDA_HEADERS=/path/to/cuda/include
bash integration/cuphy-pucch-rx/run.sh all "$HOME/xsai-control" "$HOME/xsai-cuphy-pucch"
```

`preflight` 在 x86 和 QEMU 运行，`gem5` 复用该目录中已生成的程序和向量。F0/F1 回归覆盖 7 个时隙。F2/F3/F4 回归覆盖 19 个时隙、20 个 UCI，检查连续句柄、多格式同槽、打包偏移、静默 DTX、CRC 失败和含 365 位载荷的双 Polar 码块。向量由独立参考生成。判据还覆盖 Setup 拒绝无效配置及一次 Setup 只允许一次 Run。成功标记为 `XSAI_CUPHY_PUCCH_PASS` 和 `XSAI_CUPHY_PUCCH_LONG_PASS`。

F4 复用 F3 的信道估计、均衡和 IDFT，再根据 OCC 进行去扩频。26‑2 的 `cuphyPucchUciPrm_t` 缺少 F4 预 DFT OCC 的长度和索引字段。CPU 调用方通过 `aerialXsaiSetPucchF4Occ(handle, length, index)` 传入这两项，再用 cuPHY 的 F4 PDU 完成 Setup 和 Run。验证包括短码、Polar CRC 通过、π/2-BPSK 和静默 DTX，OAI P7 回放检查 F4 格式和 UCI 字段，MAC 回归检查 ACK、NACK 和 DTX 对应的 HARQ 状态。
