# 控制信道与广播信道的 RV64 验证

已有设备计算阶段改用 RV64 标量入口，包括 PRACH 长短序列检测、PUCCH F0/F1/F2/F3、Polar 编解码和 UCI、PDCCH 及 SSB/PBCH 映射。各组配置和判据见 `test_*.py`。此目录提供独立计算和验证入口，用于后续接入统一时隙调度。

验证先用 x86 运行移植阶段，与独立的 NumPy 和标量参考比较，再记录同一批输入和检查规则。QEMU 运行完整记录，gem5 支持运行完整记录或为每个套件选择覆盖全部已记录阶段的代表性用例。只回放本项目生成的记录。

```bash
export AERIAL_SDK="$HOME/aerial-cuda-accelerated-ran"
export AERIAL_XSAI_CONTROL_ROOT="$HOME/xsai-control"
bash control/run.sh preflight
bash control/run.sh gem5-smoke
```

可在模式后指定 `control`、`polar`、`downlink`、`uci`、`f3` 或 `access`。显式选择 `access` 会运行模拟 UE 的 SSB 搜网与短 PRACH 前导检测，记录硬件计算阶段并在 RV64 上回放。该用例使用预配置 PRACH occasion。需要 NumPy、G++、RV64 交叉工具链、QEMU、Aerial 26-2 的源码表和 gem5-XSAI。成功标记为 `XSAI_CONTROL_REPLAY_PASS`。
