# OAI MAC 与 XSAI PUSCH 的录制 IQ 回放

OAI 的 gNB MAC 调度器生成上行授权和 FAPI `UL_TTI.request`。回放入口检查授权与录制波形的参数是否匹配，将对应时隙的 IQ 交给 RV64 PUSCH 程序。程序返回 TB CRC 状态和解码字节，回放入口将其封装成 FAPI `CRC.indication` 和 `RX_DATA.indication`，送入 OAI 自己注册的 `NR_UL_indication` 回调。测试观察真实 `nr_rx_sdu` 的参数和 HARQ 状态。

回放配置为 4 RB、MCS 2、QPSK、30 kHz、单层、两路接收和 24 字节 TB。使用 OAI PHY-test 配置初始化一个 UE。基站在 SFN 1 的时隙 4 生成授权，对应时隙 10 的 PUSCH，K2 为 6。录制波形由 CUDA TDL-A 仿真生成。本地 FAPI 结构体连接 MAC 与回放适配器，适配器通过进程和文件与 gem5 客体交换数据。这项测试的验收边界是 OAI MAC 收到 TB 和更新 HARQ 状态。

## 运行

使用 Linux 或 WSL。OAI 源码目录需已有 `build/nr_ulsim`、`build/compile_commands.json` 和 `build/CMakeFiles/nr_ulsim.dir/link.txt`，回放构建复用其中的编译及链接参数。在本机 `207aac94d1` 构建上验证过。还需要 Aerial-XSAI 的 RV64 工具链和 QEMU 做预检查，以及已构建的 gem5-XSAI 跑正式回放。`AERIAL_GEM5_REPO` 和 `AERIAL_GEM5_BINARY` 可覆盖 gem5 路径。

从 Aerial-XSAI 仓库根目录运行。输出目录使用尚未创建的路径，gem5 的工作、输入和输出路径使用无空格的 Linux 路径。

```bash
export AERIAL_XSAI_WORK="$HOME/.cache/aerial-xsai"
oai="$HOME/srk-benchmark-lab/oai-cpu-test"
capture=/path/to/exported-capture
out=/path/to/new-replay-output
bash integration/oai-fapi/run-replay.sh "$oai" "$capture" 0 "$out"
```

录制 IQ 导出目录包含 `iq.bin`、`slot.bin` 和 `payload.bin`。可用 `python3 notebook/prepare_capture.py CAPTURE.npz CAPTURE_DIR` 从相应的录制文件导出。XSAI 解码仅使用录制 IQ 和 PHY 参数，正向测试在 MAC 收到数据后才读取 `payload.bin` 进行逐字节校验。CRC 失败样本使用参数 `1` 和新的输出目录，检查 OAI 丢弃候选载荷并将 HARQ 进程放入重传队列。设置 `XSAI_FAPI_BACKEND=qemu` 可快速跑通同一 FAPI 流程。

设置 `XSAI_FAPI_PHY=cuphy` 可经 cuPHY CPU 后端执行同一个回放。此模式在每次回放内用官方 cuPHY 接口创建和运行接收句柄。PUSCH 客体只读取 IQ 和时隙号，OAI 在收到结果后独立检查原始载荷。SDK 头文件和环境变量见 [cuPHY PUSCH RX 手册](../cuphy-pusch-rx/README.md)。默认模式继续使用 notebook 客体。

`mac.log` 记录调度、FAPI 指示和 MAC 结果。`result.bin` 的首字节是 CRC 状态（0 通过，1 失败），后续是解码器产生的 TB 字节。`harq_acked=0` 和 `harq_retransmission=0` 中的 0 是 HARQ 进程编号。`result.bin.gem5.*` 保存模拟器日志和客体输出。此回放每个授权启动一次模拟器，跨时隙持续 HARQ 目前由 cuPHY 测试入口单独覆盖。

## PUSCH UCI.indication 到 MAC

RV64 cuPHY 接收程序从 FP16 IQ 提取 HARQ-ACK、CSI Part 1 和 CSI Part 2，并按实际译码结果导出每段长度、状态和载荷。导出模式只读取 IQ 和调度参数。OAI 主机回放在接收结果后读取独立的测试参考。

主机用 OAI 的 P7 编解码器构造和解析 `NFAPI_NR_UCI_PUSCH_PDU_TYPE` 消息体，再经 OAI 实际注册的 `NR_UL_indication` 进入 MAC。OAI `207aac94d1` 的该分支原先只记录未处理消息，回放构建在输出目录生成两份替换源码，接入 PUSCH UCI 分派和处理。HARQ 在已有的 OAI DL HARQ 队列中执行 ACK 释放与 NACK 重传。MAC 接收回调核对原始 CSI 字节和 CRC，当前覆盖回报层，CSI 解析与链路自适应仍待接入。

旧版 OAI 字段中，CRC `0` 表示通过，`1` 表示失败，`2` 表示短码无 CRC。失败段的载荷置零。CSI Part 1 CRC 失败且无法确定 CSI Part 2 长度时，指示消息省略 CSI Part 2。短码状态 5 映射为无 CRC 状态，DTX 尚未检查。

使用与 [cuPHY PUSCH RX](../cuphy-pusch-rx/README.md) 相同的 SDK、CUDA 类型头、RV64 资产和 gem5 设置。OAI 源码路径下需有已构建的 `build/nr_ulsim`。

```bash
oai=/path/to/oai-source
work=$(mktemp -d "$HOME/xsai-pusch-fapi-uci.XXXXXXXX")
python3 control/prepare.py "$AERIAL_SDK" "$work/control/assets"
python3 integration/cuphy-pusch-rx/make_uci_vectors.py \
    "$AERIAL_PUSCH_ASSETS" "$work/control/assets" "$work/vectors"
cases=("$work/vectors/simplex-rm" "$work/vectors/dynamic" "$work/vectors/bad-csi1")
bash integration/cuphy-pusch-rx/run.sh fapi-uci-all "$work/phy" "${cases[@]}"
bash integration/oai-fapi/run-pusch-uci.sh "$oai" "$work/phy/gem5" "$work/mac" "${cases[@]}"
```

三个时隙分别验证 1 bit ACK 与短码 CSI、混合 ACK/NACK 与 16 bit 动态 CSI Part 2，以及 CSI Part 1 CRC 失败时的回报。通过标记为 `XSAI_OAI_PUSCH_UCI_MAC_PASS`。RV64 接收端运行在 gem5-XSAI，OAI MAC 在 x86 主机进程中运行。MAC 回放预置待反馈的 DL HARQ 进程，本测试使用离线输入与 P7 消息体，实际调度生成带 UCI 的 PUSCH 和前传联调仍待接入。

## PUCCH UCI.indication 编解包

`pucch_uci.cpp` 将 cuPHY 的 F2/F3/F4 输出映射到 OAI 使用的 P7 `UCI.indication` 消息体。包括时隙、RNTI、句柄、格式、HARQ、SR、CSI Part 1 和旧版 CRC 字段。DTX 和 CRC 失败转换为旧版的失败值，并将对应载荷清零。OAI 编码器对整字节长度会额外读取一个填充字节，适配器给每段使用独立的零填充缓冲。链路质量与定时字段在本入口使用不可用值。

完成 [PUCCH CPU 预检](../cuphy-pucch-rx/README.md)后，从仓库根目录运行。OAI 工作区和既有 PUSCH 回放使用同一个构建，本入口链接其中的 `libnfapi_common.a`。

```bash
bash integration/oai-fapi/run-pucch-uci.sh \
    "$HOME/srk-benchmark-lab/oai-cpu-test" "$HOME/xsai-control" "$HOME/xsai-cuphy-pucch"
```

`oai-fapi-uci.log` 中的 `XSAI_OAI_PUCCH_UCI_PASS` 表示该时隙的 OAI P7 编解包检查通过。设置 `XSAI_OAI_PUCCH_MAC=1` 后，还会将 F2/F3/F4 的选定消息送入 OAI 的 `NR_UL_indication`，验证真实 MAC HARQ 处理函数是否将 ACK 的进程释放，并把 NACK、CRC 失败和 DTX 对应的进程送入重传队列。此用例提前建立等待反馈的下行 HARQ 进程，只向 MAC 注入 HARQ 字段。SR 和 CSI Part 1 由编解包用例检查，实际排程产生 PUCCH 授权和真实前传仍待联调。

## PRACH RACH.indication 回放

`prach_rach.cpp` 将 PRACH 前导、检测时延、功率和 RSSI 转成 OAI P7 `RACH.indication` 消息体。按小区分别封包。当前 OAI 处理函数每个 PDU 只读取一个前导，因此同一 occasion 检出的每个前导各产生一个 PDU。静默 occasion 产生零个 PDU。验证用例检查两小区四个前导的编码、解码、定时提前量及功率。

完成 [PRACH CPU 预检](../cuphy-prach-rx/README.md)后，可追加一次 OAI MAC 接收入口回放。

```bash
XSAI_OAI_PRACH_MAC=1 bash integration/oai-fapi/run-prach-rach.sh \
    "$HOME/srk-benchmark-lab/oai-cpu-test" "$HOME/xsai-control" "$HOME/xsai-cuphy-prach"
```

`oai-fapi-rach-ingress.log` 记录 `NR_UL_indication` 传给 `nr_initiate_ra_proc` 的前导编号、频域位置、符号、TA 和功率。该回放在随机接入函数入口捕获参数，后续 Msg2–Msg4 的调度和 UE 连接仍待验证。
