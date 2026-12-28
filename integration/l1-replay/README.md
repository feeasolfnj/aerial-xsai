# 同一 RV64 进程内的 PUSCH、PDSCH 和控制信道回放

这个入口将上下行 CPU 后端和控制信道计算阶段链接为一个 RV64 程序。程序依次运行一组 PUSCH 接收、两组 PDSCH 网格、PRACH/PUCCH F0/F1 和 Polar 回放，最后再次运行 PUSCH。宿主机检查最后一次接收的 CRC 和 24 字节载荷。各后端使用独立的工作项坐标和局部暂存区。

先按 [PDSCH 手册](../../pdsch/README.md) 和[控制信道手册](../../control/README.md) 完成预检，分别产生 RV64 对象和测试向量。准备 [PUSCH 手册](../cuphy-pusch-rx/README.md) 中的资产、SDK 头文件和一个 4 RB CRC 通过的录制样本。

```bash
bash integration/l1-replay/run.sh all "$HOME/xsai-l1-run" \
    "$HOME/xsai-pdsch" "$HOME/xsai-control" "$HOME/captures/positive-slot10"
```

也可选 `qemu` 或 `gem5`；输出目录必须尚未创建。`qemu.log` 和 `gem5/program.out` 的成功标记为 `XSAI_L1_LINKED_REPLAY_PASS`。此入口按指定次序执行固定用例，统一时隙调度和完整 FAPI 仍待集成。
