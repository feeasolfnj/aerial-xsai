# cuPHY PRACH RX 的 CPU 后端

实现 Aerial 26-2 默认接口的 `cuphyValidatePrachParams`、`cuphyCreatePrachRx`、`cuphySetupPrachRx`、`cuphyRunPrachRx` 和 `cuphyDestroyPrachRx`。`Create` 根据 NVIDIA 源码中的格式、根序列、循环移位和门限表生成参考。`Setup` 按动态 occasion 索引读取 CPU 可访问的复数 FP16 频域 IQ。`Run` 调用 CPU 相关、IFFT、功率延迟谱、RSSI 和门限检测阶段，并填入 cuPHY 输出张量。

当前覆盖无受限集的 Format 0 和 Format B4、15/30 kHz 小区子载波间隔、最多 32 路接收和单句柄多小区多 occasion。输入按 `[Rx][重复][子载波]` 存储，支持扁平二维或显式三维描述符。检测时延以秒为单位，峰值功率为线性值。当前仅支持非零循环移位步长、CPU 主存和同步调用。动态重配置接口、波束赋形、官方 HDF5 入口和真实 O-RU 数据仍待集成。

验证使用独立的 NumPy FFT 生成参考和合成接收信号。两小区分别处理 839 点长前导和 139 点短前导，随后复用句柄跑静默的短前导。测试核对前导编号、时延、峰值功率、RSSI 和干扰，覆盖动态输出索引互换、错误索引拒绝及静默零检测。

先完成[控制信道预检](../../control/README.md)，然后在仓库根目录运行。

```bash
export AERIAL_SDK="$HOME/aerial-cuda-accelerated-ran"
export AERIAL_CUDA_HEADERS=/path/to/cuda/include
bash integration/cuphy-prach-rx/run.sh all "$HOME/xsai-control" "$HOME/xsai-cuphy-prach"
```

`preflight` 仅运行 x86 与 QEMU。`gem5` 复用指定输出目录中的 RV64 程序和向量。通过标记为 `XSAI_CUPHY_PRACH_PASS`。
