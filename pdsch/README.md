# cuPHY PDSCH TX 的 CPU 后端

后端使用 Aerial 26-2 的 `cuphyCreatePdschTx`、`cuphySetupPdschTx`、`cuphyRunPdschTx` 和 `cuphyDestroyPdschTx` 接口声明。使用 CPU 缓冲同步执行传输块 CRC、码块分段和 CRC、BG1/Z352 编码、RV0 速率匹配、加扰、16-QAM 调制以及 DMRS 与数据的资源网格映射。当前配置固定为 106 RB 载波、50 RB 分配、单用户单层、MCS14、30 kHz、13 个符号、1857 字节载荷和 2 个码块。测试使用两个时隙和两种网格精度，并检查分配外的 RE 保持原值。

需要 Aerial 26-2 源码、CUDA 声明头文件、G++、RV64 交叉工具链、Python NumPy 和 gem5-XSAI。计算及参考不需要 CUDA 运行库。参考由独立的 GF(2) 消元、CRC、Gold 递推和资源网格映射产生，读取 NVIDIA 源码作为基图参数来源。

```bash
export AERIAL_SDK="$HOME/aerial-cuda-accelerated-ran"
export AERIAL_CUDA_HEADERS=/path/to/cuda/include
work="$HOME/xsai-pdsch"
python3 pdsch/prepare.py "$AERIAL_SDK" "$work"
bash pdsch/run.sh all "$work/tables" "$work/fixtures" "$work/run"
```

`preflight` 跑 x86 和 QEMU，`gem5` 复用已有 RV64 程序。成功标记为 `XSAI_PDSCH_TX_PASS`。
