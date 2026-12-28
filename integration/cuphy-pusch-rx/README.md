# cuPHY PUSCH RX 的 RV64 CPU 回放

该入口使用 NVIDIA Aerial 26‑2 的 `cuphy_api.h`、`cuphy.h` 和实际 C++ 示例 `cuPHY/examples/pusch_rx_multi_pipe/cuphy_ex_pusch_rx_multi_pipe.cpp`。构建时在输出目录生成带 `AERIAL_XSAI_CPU_REPLAY` 分支的示例副本。这个分支保留官方示例的 `main` 入口，使用 `--xsai-replay` 读取我们已保存的录制 IQ，并通过 `cuphyCreatePuschRx`、`cuphySetupPuschRx`、`cuphyRunPuschRx`、`cuphyDestroyPuschRx` 调用 RV64 后端。原版示例的 CUDA 和 HDF5 路径保留在另一编译分支，CPU 回放只执行录制 IQ 用例。CUDA 头文件用于声明类型，RV64 产物不链接 CUDA 运行库。

接收后端复用 `notebook/pusch.cpp` 的信道估计、均衡、LLR、速率恢复、LDPC 和 CRC 实现。它在创建时加载 BG 表、Gold 表和 WFreq4 系数，复用句柄内的工作缓冲，每个受支持的新数据时隙只需要再次 Setup 和 Run。`pTbCrcs` 返回原始余数，零表示通过。`pTbPayloads` 保存候选 TB，CRC 失败时调用方应按 CRC 状态决定是否交付数据。

目前支持 4 RB、MCS 2、QPSK、30 kHz、单层双收。输入为 CPU 可访问、按 `[Rx][symbol][subcarrier]` 连续排列的复数 FP16 IQ，输出空间由调用方提供。句柄内部为同一 UE 按 HARQ 进程保留 CRC 失败后的软比特，重传时按 RV 合并，CRC 通过后释放软缓冲。支持一次同步完成处理和拷出，也支持分别调用 `FULL_SLOT_PROC` 和 `FULL_SLOT_COPY`。当前形状和参数检查覆盖此固定配置。通用 HDF5 用例支持、生产异步接口和 `cuphycontroller_scf` 仍待接入。

## 复现

准备官方 26‑2 源码、CUDA 类型头、RV64 工具链、gem5-XSAI 和 `scripts/setup.sh` 解包的 `rb4-mcs2` 夹具。已有捕获由 `notebook/prepare_capture.py` 导出。负样本目录还需要 `decoded-result.bin`，格式为此前独立 XSAI 回放的 1 字节 CRC 状态加 24 字节候选载荷。验证器在译码后才读取参考文件。

```bash
export AERIAL_SDK="$HOME/aerial-cuda-accelerated-ran"
export AERIAL_CUDA_HEADERS=/path/to/cuda/include
export AERIAL_PUSCH_ASSETS="$HOME/.cache/aerial-xsai/fixtures/pusch/rb4-mcs2"

bash integration/cuphy-pusch-rx/run.sh all "$HOME/xsai-cuphy-replay" \
    0 "$HOME/captures/positive-slot10" 1 "$HOME/captures/negative-slot10" \
    0 "$HOME/captures/positive-slot11" 0 "$HOME/captures/positive-slot12" \
    0 "$HOME/captures/positive-slot10"
```

`all` 先跑 QEMU，再跑 gem5。也可传 `qemu` 或 `gem5`。输出目录需要尚未存在。使用 gem5 SE 时，把输入和输出放在用户目录，gem5 会重定向客体的 `/tmp`。每个捕获的参数 `0` 表示预期 CRC 通过，`1` 表示预期 CRC 失败。好样本要逐位匹配原始载荷和 CUDA 结果，坏样本要匹配此前的 XSAI CRC 状态和候选载荷。检查还要求同一进程只创建一个句柄，回放至少跨两个不同的时隙编号，并拒绝未重新 Setup 的第二次 Run。成功标记为 `XSAI_CUPHY_PUSCH_RX_PASS`。`gem5/program.out`、`gem5/sim.log`、`gem5/command.txt` 和每次调用的 `tb-*.bin` 保留测量与输出证据。

跨时隙 HARQ 验证可用同一个录制坏样本。首传使用录制 RV0，复用原始 TB 生成下一时隙的无噪声 RV2。测试核验软合并后的载荷，还检查错进程、通过后陈旧重传和分阶段拷出的行为。

```bash
bash integration/cuphy-pusch-rx/run.sh harq-all "$HOME/xsai-cuphy-harq" "$HOME/captures/negative-slot10"
```

`harq-qemu` 和 `harq-gem5` 可单独运行，成功标记为 `XSAI_CUPHY_HARQ_PASS`。

## PUSCH 上的 UCI 与 UL-SCH

`uci-build` 构建启用 UCI 的 cuPHY CPU 后端。`uci-all`、`uci-qemu` 和 `uci-gem5` 可回放带 UCI 的 IQ。当前支持同一 4 RB、MCS 2、单层双收工况中的 HARQ-ACK、CSI Part 1，以及由 FAPI v3 报告表决定长度的 CSI Part 2。后端支持对多个报告依次查表并累加长度，再对合并的 CSI Part 2 译码。仅携带 UCI 的 PUSCH 使用无 UL-SCH 的资源分配规则，回报零个 TB。CSI Part 2 的尺寸映射表在创建句柄时传入，报告字段的位置和宽度在每次 Setup 时传入。CPU 后端要求映射表位于 CPU 可访问的内存。开启动态 CSI Part 2 时，CSI Part 1 需使用带 CRC 的 Polar 编码。UCI 与数据共用一次信道估计、均衡和软解调。

接收端先提取并解扰 HARQ-ACK 和 CSI Part 1，再用译出的 CSI Part 1 计算 CSI Part 2 长度，最后把剩余的软比特按实际长度送入 UL-SCH 速率恢复。短 HARQ 覆盖的原数据或 CSI Part 2 位置保留在序列中，LLR 置零。UCI 结果通过 cuPHY 的载荷、检测状态、CRC 标志和偏移字段回报，载荷按最低有效位优先打包并按 4 字节对齐。结果在 Copy 阶段写给调用方。短码使用 FAPI 状态 5 表示未检查 DTX。CSI Part 1 CRC 失败时，动态长度不可用，接收端回报失败的 TB CRC 和零长度 CSI Part 2，并将 TB 缓冲区清零。

以下命令用已知 LDPC 码字和独立发送参考生成 FP16 IQ。前三组用例覆盖短 HARQ 和短码 CSI、动态 Polar CSI 和故意损坏的 CSI CRC。后三组覆盖仅 UCI、两个 CSI Part 2 报告、以及仅 UCI 同时携带两个报告。参考向量留在用例目录，模拟结果位于 `gem5/program.out`。

```bash
work=$(mktemp -d "$HOME/xsai-pusch-uci.XXXXXXXX")
python3 control/prepare.py "$AERIAL_SDK" "$work/control/assets"
python3 integration/cuphy-pusch-rx/make_uci_vectors.py \
    "$AERIAL_PUSCH_ASSETS" "$work/control/assets" "$work/vectors"
bash integration/cuphy-pusch-rx/run.sh uci-all "$work/replay" \
    "$work/vectors/simplex-rm" "$work/vectors/dynamic" "$work/vectors/bad-csi1" \
    "$work/vectors/uci-only" "$work/vectors/multi-csi2" "$work/vectors/uci-only-multi"
```

这些用例运行在离线 cuPHY CPU 回放入口。仅 UCI 时的 1 bit HARQ 与 CSI Part 1 共传特例，以及生产 DTX 门限仍待接入。OAI MAC 的离线回报见 [PUSCH UCI.indication 验证手册](../oai-fapi/README.md#pusch-uciindication-到-mac)。

## cuPHY HDF5 离线回放

`run-hdf5.sh` 读取 cuPHY 的 `gnb_pars`、`ueGrp_pars`、`tb_pars`、`DataRx` 和 `tb_data`。宿主端用 h5py 解包 HDF5，CPU 后端通过现有 cuPHY 接口接收 FP16 IQ。回放检查 TB CRC 和 192 bit 原始载荷。当前覆盖 4 RB、MCS 2、RV0、单层双收、仅 UL-SCH 的成功样本。验证使用按 cuPHY 数据集布局封装的官方 5GModel 编码参考，接收波形由独立发送端生成。

```bash
bash integration/cuphy-pusch-rx/run-hdf5.sh gem5 "$HOME/xsai-pusch-hdf5" slot-16.h5 slot-17.h5
```

宿主 Python 需能导入 NumPy 和 h5py。也可将 `gem5` 改为 `qemu`。成功标记为 `XSAI_CUPHY_PUSCH_HDF5_PASS`。当前入口是固定工况的测试向量适配器，原版 CUDA/HDF5 应用的全部动态调度、失败样本和异步接口仍待覆盖。
