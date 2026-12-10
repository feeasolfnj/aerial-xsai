# 八项 Aerial‑XSAI 对齐 Benchmark

用例沿用 Aerial‑Vortex 2026‑12‑07 的主表输入、参考输出和计算阶段。内核、合成测试向量和参考文件都随 Aerial‑XSAI 仓库提供。运行时需要 GCC/G++ 11 或更新版本及对应 RISC‑V 交叉编译器。gem5 测量还需要已构建的 gem5‑XSAI。QEMU 用于交叉编译产物的功能预检。[Vortex 对齐测试定义](https://github.com/feeasolfnj/aerial-vortex/blob/c9b4dad05cf4a3874dd9533807f3ad390caa4661/validation/phy_mpm/evidence/20261207/summary.md)

| 参数名 | 测试条件 | 程序核验范围 |
| --- | --- | --- |
| `encoding` | 50 RB、MCS9、BG1/Z224、2 CB、9,480 bit 输入、14,400 bit 输出 | `seed20261022` 输入展开、TB CRC、分段、编码和最终输出 |
| `decoder50` | 50 RB、MCS14、BG1/Z384、2 CB、30,000 LLR、BPSK AWGN 20 dB、8 位量化、RV0、最多 5 轮 | 速率恢复软值、全部硬判决、每 CB 译码迭代与校验方程、TB/CB CRC、载荷 |
| `estimation` | 50 RB、13 符号、3 DMRS、单层单收、WFreq4 | DMRS、LS、频域插值和残差噪声，另输出到频域插值为止的周期 |
| `symbol` | 50 RB 分配、106 RB 载波、13 符号、3 DMRS、单层单收、16-QAM | 清零、均衡系数、均衡及 LLR、布局转换、解扰，核对中间输出及全部 27,600 个末级 LLR |
| `measurement` | OAI 定点测量，50 RB 分配、106 RB 载波、FFT2048、13 符号、首个 DMRS、单层单收 | 逐符号功率、接收通道功率、噪声和最终 RSSI/CQI 等字段 |
| `llr` | INT16、600 RE、608 RE 对齐输入、16-QAM | 全部 2,400 个 LLR |
| `dft` | 2048 点、复数 INT16/Q15、`scale=1` | 正变换的每个 I/Q 分量 |
| `idft` | 2048 点、复数 INT16/Q15、`scale=1` | 逆变换的每个 I/Q 分量 |

## 命令

从仓库根目录执行。脚本为每次运行建立独立的编译和数据目录，先检查打包向量的 SHA-256。

```bash
python3 benchmarks/bench.py --backend native all
python3 benchmarks/bench.py --backend qemu all

export AERIAL_GEM5_REPO="$HOME/gem5-xsai/source"
export AERIAL_GEM5_BINARY="$AERIAL_GEM5_REPO/build/RISCV_MATRIX/gem5.opt"

python3 benchmarks/bench.py --backend gem5 --jobs 4 all
python3 benchmarks/bench.py --backend gem5 --repeat 3 decoder50
```

结果默认保存在 `~/.cache/aerial-xsai/aligned-<backend>-<时间>/`，也可使用 `--output` 自定义目录。每次 gem5 仿真为单核 SE 用户态，512 MB SimpleMemory。并行运行多个独立用例时，各用例仍各用一个模拟核心。

`--timeout` 按宿主机秒数设置单次仿真的等待上限，默认 1,800 秒。50 RB 两码块的 LDPC 译码在详细 CPU 模型上通常是用时最长的用例。

## 周期和正确性

每个计算阶段用 `rdcycle` 和 `rdinstret` 包围，输入读取、参考比对和日志输出位于计数区间以外。结果取实测计算阶段之和，`--repeat` 多次运行时取中位数。gem5 输出周期、退休指令和 IPC。x86 和 QEMU 结果用于正确性检查。

每个用例保存 `command.txt`、`program.out`，gem5 还生成 `sim.log`、`config.ini` 和 `stats.txt`。全部所选用例通过后生成 `results.csv`。借助 `program.out` 可追到单阶段周期，`stats.txt` 提供整个客体进程统计。

定点测量、INT16 LLR 和 Q15 正反变换的计时采用 OAI/XSAI 兼容路径。Vortex 报告使用 2 核、每核 4 Warp 和每 Warp 32 线程。本目录的 XSAI 结果使用单模拟 CPU 核心，固定输入用于对齐功能和测量范围。

[2026-12-10 首轮单核 gem5 数据](evidence/gem5-20261210.csv)记录固定提交 `64fcdc7` 的模拟器上每项一次测量。八项均通过正确性验证，50 RB 译码的两个码块均在第 1 轮停止，TB 和 CB CRC 全部通过。
