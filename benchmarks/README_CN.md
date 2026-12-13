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

## gem5-XSAI 分阶段性能分析

在原有命令中加上 `--profile`，即可在每个计算阶段分别采集模拟器统计量。需要 Python 3.10 或更新版本、RISC-V 交叉编译器，以及带有 Top-down、TEA 和 DIP 统计的 [gem5-XSAI 版本 64fcdc7](https://github.com/sada22222/gem5-xsai/tree/64fcdc7b73131d04b6b2abee5e397bd7c57633dc)。请确保源码目录中的 `include/gem5/asm/generic/m5ops.h`、SE 配置和模拟器二进制来自同一版本。此模式不需要修改模拟器源码，不支持 native 和 QEMU。

### 运行方法

以下命令从仓库根目录运行。先检查短用例，再按需选择译码或全部八项。

```bash
export AERIAL_GEM5_REPO="$HOME/gem5-xsai/source"
export AERIAL_GEM5_BINARY="$AERIAL_GEM5_REPO/build/RISCV_MATRIX/gem5.opt"
python3 benchmarks/bench.py --backend gem5 --profile llr
python3 benchmarks/bench.py --backend gem5 --profile --timeout 3600 decoder50

out="$HOME/.cache/aerial-xsai/profile-$(date +%Y%m%d-%H%M%S)"
python3 benchmarks/bench.py --backend gem5 --profile --jobs 4 --timeout 3600 --output "$out" all
```

`--output` 指向尚未创建的目录。省略时查看终端的 `Results` 行。若需要重复采集，在模块名前加 `--repeat 3`。每轮保留独立结果。`--jobs 4` 允许同时运行四个单核实例，内存紧张时可改成 `--jobs 1`。详细采集会增加宿主机运行时间和日志量。

### 从结果定位瓶颈

| 文件 | 用途 |
| --- | --- |
| `results.csv` | 原有汇总表。多轮时分别取周期和退休指令数的中位数，再计算 IPC |
| `modules.csv`、`profile.json` | 每模块每轮一条，包含完整的模块级指标及通过状态 |
| `stages.csv` | 每阶段每轮一条。八项各跑一轮共 29 条 |
| `branch-hotspots.csv` | 每模块每轮按 TEA 分支恢复采样权重列出最多 6 个程序地址（PC） |
| `profile.elf` | 本次运行的 RISC-V 可执行文件，可反汇编查找热点 PC |
| `<模块>/trial-1/stage-01/` | 第一轮第一阶段的 `stats.txt`、`system.cpu.tea.csv` 和 `system.cpu.dip.csv` |

以 `decoder50` 为例，先在 `modules.csv` 查总周期和 IPC，再在 `stages.csv` 比较 `rate_recovery`、`ldpc_decode`、`cb_crc`、`tb_crc_and_pack` 的周期。对最耗时的阶段进一步检查以下指标。

| 字段 | 统计口径 |
| --- | --- |
| `cycles`、`instructions`、`ipc` | 客体程序读出的周期、退休指令数和两者之比。模块 IPC 为总指令数除以总周期 |
| `roi_cycles`、`roi_ipc` | 模拟器在两个标记之间的周期和 IPC。区间包含读计数器等边界开销，与客体读数略有差异 |
| `retiring_pct`、`frontend_pct`、`bad_spec_pct`、`backend_pct` | Top-down 的有效退休、前端受限、错误推测和后端受限。模块值按阶段 ROI 周期加权 |
| `core_pct`、`memory_pct` | 后端受限的细分，不再与后端比例相加。短阶段的残差可能为负，保留模拟器原值 |
| `icache_demand_hit_pct`、`dcache_demand_hit_pct`、`l2_demand_hit_pct` | 指令、数据和二级缓存的需求命中数除以需求访问数。L2 合并各分片，访问量见 `l2_demand_accesses` |
| `mean_load_cycles` | 从加载到使用的平均周期，按加载样本数加权 |
| `mispredicted_conditional_branches`、`conditional_branch_miss_pct` | 条件分支预测失败次数及其占条件分支总数的百分比 |
| `iew_stall_events` 及六个分类计数 | 发射队列满、访存队列满、分发带宽用尽、ROB 回溯、缓存未命中和地址转换。事件可能重叠，不能直接换算为损失周期 |
| `tea_stalled_pct`、`tea_flushed_pct`、`dip_misspeculation_pct` | TEA 停顿和冲刷各占 TEA 样本的百分比。DIP 错误推测占全部采样槽位的百分比，分母包含待归类槽位 |

百分比没有有效分母时 CSV 留空，JSON 记为 `null`。热点权重用于定位值得查看的指令，不能当作该指令独占的停顿周期。比较优化前后时保持相同的模拟器版本、输入和采集方式。

### 采集是怎样接入的

1. [bench.py](bench.py) 仅在详细模式下定义 `AERIAL_GEM5_PROFILE`，链接 [m5_exit.S](m5_exit.S)，并启用 TEA 和 DIP，采样周期均设为 1。
2. [aligned.cpp](aligned.cpp) 在公共函数 `Measurement::stage()` 的起止计数外各调用一次 `m5_exit(0)`。不需要生成 `aligned-stages.cpp`。读取输入、打印结果和核验输出都在测量区间外。
3. [se-stages.py](se-stages.py) 调用模拟器自带的 SE 配置。遇到起始标记就清零统计，遇到结束标记就导出快照并继续仿真。标记只控制采集边界，客体会继续执行后续阶段和正确性检查。
4. [collect_profile.py](collect_profile.py) 核对程序通过状态、模拟器退出状态、阶段数、周期与指令总数及采样计数。保留完整输出目录后，可以单独重新汇总，无需重跑模拟器。

```bash
# 将 out 指向上面已经完成的一次详细采集
python3 benchmarks/collect_profile.py "$out"
riscv64-linux-gnu-objdump -d -C "$out/profile.elf" > "$out/profile.asm"
```

如果汇总失败，先看相应模块的 `trial-1/program.out`、`sim.log` 和 `exit_code.txt`。详细模式下请使用各 `stage-XX` 子目录的快照，外层 `stats.txt` 包含多段统计。

## 周期和正确性

每个计算阶段用 `rdcycle` 和 `rdinstret` 包围，输入读取、参考比对和日志输出位于计数区间以外。结果取实测计算阶段之和，`--repeat` 多次运行时取中位数。gem5 输出周期、退休指令和 IPC。x86 和 QEMU 结果用于正确性检查。

每个用例保存 `command.txt`、`program.out`，gem5 还生成 `sim.log`、`config.ini` 和 `stats.txt`。全部所选用例通过后生成 `results.csv`。借助 `program.out` 可追到单阶段周期，未启用 `--profile` 时 `stats.txt` 提供整个客体进程统计。

定点测量、INT16 LLR 和 Q15 正反变换的计时采用 OAI/XSAI 兼容路径。Vortex 报告使用 2 核、每核 4 Warp 和每 Warp 32 线程。本目录的 XSAI 结果使用单模拟 CPU 核心，固定输入用于对齐功能和测量范围。

[2026-12-10 首轮单核 gem5 数据](evidence/gem5-20261210.csv)记录固定提交 `64fcdc7` 的模拟器上每项一次测量。八项均通过正确性验证，50 RB 译码的两个码块均在第 1 轮停止，TB 和 CB CRC 全部通过。
