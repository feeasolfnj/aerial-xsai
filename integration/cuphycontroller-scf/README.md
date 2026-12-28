# cuphycontroller_scf CPU 离线上下行闭环

构建时从 Aerial 26-2 的 `cuPHY-CP/cuphycontroller/examples/cuphycontroller_scf.cpp` 生成带 CPU 离线分支的源码副本，保留原入口及原版生产分支。离线分支直接初始化 cuPHY PDSCH TX 和 PUSCH RX CPU 后端。两个句柄在多个时隙间复用。构建日志记录上游源码的 SHA256。

统一时钟按 SFN 和时隙推进。基站每个时隙生成 `SLOT.indication`。模拟 MAC 依据时隙方向和收到的上行结果生成 `DL_TTI.request`、`TX_DATA.request`、`UL_DCI.request` 和 `UL_TTI.request`。30 kHz TDD 配置中每帧前五个时隙为下行，后十五个时隙为上行。

控制消息采用 Aerial `scf_5g_fapi.h` 中的 SCF 222.10.02 布局。下行 `DL_TTI` 携带 PDSCH 和 PDCCH PDU，按 SFN、时隙及 PDU index 将 PDSCH 与 `TX_DATA` 配对。上行 `UL_DCI` 调度要在下行发送的 PDCCH，`UL_TTI` 单独通知 DU 准备接收对应的 PUSCH。结果通过 `CRC.indication` 和 `RX_DATA.indication` 交给模拟 MAC。无上行 IQ 时回报失败状态和零字节载荷。

PDCCH 复用控制信道的 CRC24C、Polar 编码、速率匹配及 QPSK 映射阶段。两种 DCI 均为 41 位，聚合等级 AL4。预配置 CORESET 占第 0 个 OFDM 符号的前 48 RB，模拟 UE 监测 CCE 0 和 4。它从接收 IQ 估计 PDCCH 的信道，执行软解调、解扰、逆速率匹配、Polar SC 译码及 C-RNTI 掩码校验。从通过 CRC 的 DCI 读取方向、资源、MCS、HARQ ID 和时域分配索引。UE 只在解出的目标时隙发射上行。测试接口传输时隙和网格，UE 侧的授权及 PDSCH 接收参数由预配置小区和空口 DCI 提供。

| 方向 | 软件链路 |
| --- | --- |
| 下行 | 基站合成 PDCCH 和 PDSCH 网格 → 模拟 O-RU 的 IQ 分节、IFFT 和 CP → 平坦信道 → UE FFT、DCI 1_0 校验 → PDSCH 均衡、16-QAM 软解调、LDPC 和 CRC |
| 上行 | UE 从下行 TB 构造应答，在 DCI 0_0 指定的时隙发送 → PUSCH 编码、调制、OFDM 和双路平坦信道 → 模拟 O-RU 的 FFT 和 FP16 IQ 分节 → cuPHY PUSCH RX → 基站 TB 和 CRC |

PDSCH 使用 106 RB 载波上的 50 RB 分配、MCS 14、16-QAM、单层和 1857 字节 TB。PUSCH 使用 4 RB、MCS 2、QPSK、单层双收和 24 字节 TB。上下行分别用 2048 和 128 点 FFT。

| 离线工况 | 调度及验收 |
| --- | --- |
| 第一笔闭环 | SFN 1 时隙 1 接收 PDSCH，并从 DCI 读取 K2=6，在时隙 7 发送 PUSCH |
| 第二笔闭环 | 第一笔上行核验通过后，SFN 2 时隙 2 接收 PDSCH，并从新 DCI 读取 K2=8，在时隙 10 发送 PUSCH |
| 上行 DCI 校验失败 | SFN 2 时隙 3 发往时隙 9 的 DCI 使用错误 CRC 掩码。UE 虽有待发数据，时隙 9 仍不发射。此前为时隙 10 解出的有效授权继续执行 |
| 下行 DCI 校验失败 | SFN 2 时隙 4 的 PDSCH 照常映射，DCI 使用错误 CRC 掩码。UE 跳过 PDSCH，时隙 14 虽有有效上行 DCI，仍因无待发数据保持静默 |
| PUCCH Format 0 / 下行 HARQ | 在 SFN 3 时隙 1 保留 PDCCH 并擦除 PDSCH。UE 按 DCI 的 K1=5 在时隙 6 发 NACK，DU 从 IQ 检测后向 MAC 回报 SCF `UCI.indication`。MAC 在 SFN 4 时隙 1 对 HARQ 进程 8 重发同一 TB，UE 恢复 1,857 字节且 CRC 通过，时隙 6 的 ACK 释放该进程。试验使用相同 NDI、RV0，未测软合并 |
| 请求检查 | 拒绝错误的下行 PDU 索引、重复授权、发往下行时隙的 UL 请求、缺少 TX_DATA 的 DL 请求和过期的 UL 请求。合法 TX_DATA 可先于 DL_TTI 进入同一批次 |

## 复现

准备 [PUSCH 资产](../cuphy-pusch-rx/README.md) 和 [PDSCH 预检输出](../../pdsch/README.md)。本入口复用预检产生的 PDSCH BG1 表和 RV64 编码、映射对象。构建使用 Python 3 和 NumPy 从 Aerial SDK 的源表生成固定配置的 Polar 和 CORESET 表。

```bash
export AERIAL_SDK="$HOME/aerial-cuda-accelerated-ran"
export AERIAL_CUDA_HEADERS=/path/to/cuda/include
export AERIAL_PUSCH_ASSETS="$HOME/.cache/aerial-xsai/fixtures/pusch/rb4-mcs2"
work="$HOME/xsai-pdsch"
bash integration/cuphycontroller-scf/run.sh all "$HOME/xsai-scf-cpu-link" \
    "$work/tables" "$work/run"
```

`all` 先运行 QEMU 单进程回归，再运行基站与模拟端点分离的单核 gem5-XSAI 80 时隙闭环，并逐行核对结果。也可单独选择 `qemu` 或 `gem5`。通过标记为 `XSAI_SCF_FAPI_DCI_LINK_PASS` 和 `XSAI_SCF_PUCCH_HARQ_PASS`。

单进程回归在内存中传递 SCF 消息和 IQ 分节。拆分运行时，单核 gem5-XSAI 执行控制器、FAPI 接入和基站 cuPHY CPU 后端，宿主侧 QEMU 执行测试用模拟 MAC、O-RU 与 UE。两侧通过本地文件传递 SCF 消息、独立 TB 缓冲区和 IQ 数据。每份消息写完后才发布。

验收覆盖单 UE、固定 CORESET 下的 PDSCH/PUSCH 数据路径，以及模拟 MAC 的下行 HARQ 反馈与重传。启用下面的冷启动模式后，UE 先完成搜网和四步随机接入，再进入同一条数据链路。生产版软件仍需接通生产 IPC、eCPRI C-plane 和真实 O-RU。

## 从搜网到首次数据收发

准备本机 OAI 的 NR RRC 生成源码和对应的 `libasn1_nr_rrc.a` 文件。脚本使用该归档的源文件清单交叉编译 RV64 库，MIB、SIB1、RRCSetupRequest、RRCSetup 都使用 OAI 的 ASN.1 UPER 编解码。也可用 `AERIAL_RV64_ASN1` 指向同一套源码已经生成的 RV64 库。

```bash
export AERIAL_OAI_ASN1_DIR="$HOME/srk-benchmark-lab/oai-cpu-test/build/openair2/RRC/NR/MESSAGES"
bash integration/cuphycontroller-scf/run.sh all "$HOME/xsai-scf-cold-access" \
    "$work/tables" "$work/run"
```

| 逻辑时隙 | 冷启动用例 |
| --- | --- |
| 1022.0 和 1022.1 | UE 从模拟 IQ 搜索 PSS/SSS，解出 PBCH/MIB，再经 SI-RNTI 的 PDCCH 和 PDSCH 获取 SIB1。SIB1 给出 PRACH 索引、根序列、零相关区及 Msg3 的 K2 |
| 1022.9 和 1023.0 | UE 按索引 157 的 FR1 TDD B4 时机发送短前导 17。DU 从 IQ 检出前导，通过 SCF `RACH.indication` 触发模拟 MAC 生成 RAR。UE 从 RA-RNTI 127 的下行数据解出 RAPID 和 TC-RNTI 1234 |
| 1023.6 | UE 使用 RAR 的 Msg3 资源发送承载 RRCSetupRequest 的 UL-CCCH。DU 译码并回报 `CRC.indication` 与 `RX_DATA.indication`。MAC 使用实际收到的六字节竞争解决标识生成 Msg4 |
| 0.0、0.1 和 0.6 | UE 拒绝错误标识的 Msg4。正确 Msg4 校验通过后解出 RRCSetup，并在 PUCCH 回 ACK。通过这一检查后才进入既有 SCF 数据时隙 |
| 1.1 和 1.7 | 首个 PDSCH TB 1,857 字节及由其内容生成的 PUSCH 应答 TB 24 字节均逐字节一致，CRC 通过 |

通过标记为 `XSAI_SCF_COLD_ACCESS_DATA_PASS`。冷启动用例使用一个 FR1 TDD 配置、固定的接收 CORESET 和 CPU 后端已有的 PDSCH/PUSCH 资源配置。SIB1 携带本用例的公共 PRACH/PUSCH 参数，UE 实现该 PRACH 索引的时隙映射。PRACH 使用 B4 几何的模拟 IQ、软件 OFDM 和固定信道，TA 在 RAR 中传递。基础模式以 Msg4 的竞争解决和 ACK 作为接入通过条件。启用注册模式后，数据时隙还要等模拟核心网完成 NAS 注册。

## 从搜网到 NAS 注册和数据收发

保留冷启动设置，再将 `AERIAL_RV64_NETTLE_ROOT` 指向已解包的 Ubuntu RISC-V `nettle-dev`，其中包括 `usr/include/nettle` 和 `usr/lib/riscv64-linux-gnu/libnettle.a`。Nettle 用于 NAS 的 HMAC-SHA256、NIA2 和 NEA2。构建日志记录静态库的 SHA256。

```bash
dpkg-deb -x /path/to/nettle-dev_riscv64.deb "$HOME/xsai-rv64-nettle"
export AERIAL_RV64_NETTLE_ROOT="$HOME/xsai-rv64-nettle"
export AERIAL_GEM5_TIMEOUT=1800
bash integration/cuphycontroller-scf/run.sh all "$HOME/xsai-scf-nas-registration" \
    "$work/tables" "$work/run"
```

注册模式在 gem5 中默认允许执行 8,000 万条指令。需要调整实验预算时可设置 `AERIAL_GEM5_MAX_INSTS`。

该模式从 SFN 1016 开始冷启动，Msg4 ACK 后使用实际下行 DCI 分配 PUSCH 时隙。PUSCH TB 为 24 字节，较长的 SRB1 消息跨多个 TB 分段，模拟核心网从基站 FAPI 的 `CRC.indication` 和 `RX_DATA.indication` 重组 RRC 和 NAS。NAS 在 SRB1 上通过 OAI 生成的 RRC UPER 类型承载。核心网下行回复经 PDSCH 和模拟 O-RU 的 IQ 送达 UE。

| SFN | 上行消息 | 下行消息 |
| --- | --- | --- |
| 1019 | `RRCSetupComplete` 承载 `Registration Request` | 上行调度授权 |
| 1020 | `Authentication Response` | `Authentication Request` |
| 1021 | `Security Mode Complete` | `Security Mode Command` |
| 1022 | `Registration Complete` | `Registration Accept` |
| 1 | 首个 24 字节上行测试 TB | 首个 1,857 字节下行测试 TB |

验收检查模拟 AMF 收到 `Registration Complete`，随后验证上下行测试 TB 的 CRC 和逐字节结果。通过标记为 `XSAI_SCF_NAS_TO_DATA_PASS`。NAS 的负向自检覆盖错误 AUTN、错误 RES*、错误完整性标签和重放。NAS 报文及安全参数分别参考 [3GPP TS 24.501](https://www.etsi.org/deliver/etsi_ts/124500_124599/124501/15.02.01_60/ts_124501v150201p.pdf) 和 [3GPP TS 33.501](https://www.etsi.org/deliver/etsi_ts/133500_133599/133501/15.02.00_60/ts_133501v150200p.pdf)。

这是单 UE、固定无线配置的离线集成用例。模拟 USIM 和 AMF 使用公开的固定 AKA 测试向量及合成订户。默认以离线测试 TB 验证注册后的数据路径。gem5-XSAI 运行基站控制器和基站 PHY，模拟 O-RU、UE、MAC 和 AMF 由宿主侧 QEMU 提供。

## 从搜网到 PDU Session 和双向 IPv4/UDP

沿用 NAS 版的环境变量和构建资产，增设 `AERIAL_SCF_IP_MODE=1`。该用例结束于双向传包检查，常规 HARQ 压测仍通过默认用例执行。

```bash
export AERIAL_SCF_IP_MODE=1
bash integration/cuphycontroller-scf/run.sh all "$HOME/xsai-scf-ip" \
    "$work/tables" "$work/run"
python3 integration/cuphycontroller-scf/verify-ip.py "$HOME/xsai-scf-ip/gem5/iq-mailbox" \
    --pcap "$HOME/xsai-scf-ip/ipv4-udp.pcap"
```

| 逻辑时隙 | 验收 |
| --- | --- |
| 1023.6–1023.7 | 通过 SRB1 的两个 24 字节 PUSCH TB 重组受保护的 UL NAS Transport，模拟 AMF/SMF 接受 PDU Session Establishment Request |
| 0.0 和 0.6 | 下行 RRCReconfiguration 承载 NAS Establishment Accept 和 DRB/SDAP 配置，UE 取得 IPv4 地址 10.45.0.2、会话 1、DRB 1 和 QFI 9。模拟核心网在收到 RRCReconfigurationComplete 后启用会话对应的 UPF 路由 |
| 1.0 | 模拟数据网络端点生成 34 字节 IPv4/UDP 包，经模拟 UPF 的下行 GTP-U、基站 SDAP/PDCP/RLC、PDSCH IQ 抵达 UE 端点 |
| 1.6–1.7 | UE 按 DCI 授权将 IPv4/UDP 应答分两段经 PUSCH 发送。基站检查 CRC，经 SCF 上行指示重组 DRB，封装成上行 GTP-U。UPF 解封装后核对应用应答，并拒绝错误 TEID 和错误 UDP 校验和 |

GTP-U G-PDU 及带 QFI 的 PDU Session Container 以实际字节在模拟 N3 两端传输。验证脚本从 mailbox 独立解析两方向报文，核对 IP/UDP 校验和、TEID、QFI、应用数据和两条拒绝记录。PCAP 只包含两个接受的内层 IPv4 包，时间戳按模拟 SFN 和时隙换算。通过标记为 `XSAI_SCF_IP_SESSION_PASS`。[3GPP TS 29.281](https://www.etsi.org/deliver/etsi_ts/129200_129299/129281/18.02.00_60/ts_129281v180200p.pdf)

模拟核心网在宿主侧 QEMU 运行。会话和隧道参数采用单 UE、一个 IPv4 会话的一组固定配置。测试以软件端点收发 UDP 应用数据，覆盖模拟 N3 上的真实 G-PDU 字节。生产版 NGAP、PFCP、AS 安全、真实 N3/N6 网卡、外部数据网络和射频设备属于另行联调的范围。

使用真实 AMF、SMF 和 UPF 的同一离线无线链路见 [Open5GS 核心网联调](../open5gs/README.md)。

## 独立验证搜网与前传报文

使用 `bash control/run.sh all access` 运行独立的 SSB/PRACH 试验。模拟 UE 从 OFDM 信号检测 PSS/SSS、恢复 PCI、通过 PBCH 的 Polar/CRC24C 检查并恢复 MIB，随后在预配置 PRACH occasion 发送短前导。x86 验证该独立实验流程，gem5 回放其中记录的计算阶段。设置 `AERIAL_XSAI_ACCESS_RACH_P7` 可导出检测结果，交给[现有 OAI MAC 回放](../oai-fapi/README.md)的随机接入输入入口。

`nvipc/` 下的环回工具验证控制消息和用户面封包。CMake 编译上游 NVIPC 的 UDP 实现，在本地双端逐字节重放闭环中的 SCF 消息和 TB。U-plane 工具读取同一次运行保存的上下行 IQ，在本地数据报通道中封装和解析无压缩 16 位 IQ，核对 eAxC、时序、PRB 范围和量化误差。两个验证入口与实时控制器分开运行。真实前传还需 C-plane、链路同步、设备队列及硬件验收。

```bash
cmake -S integration/cuphycontroller-scf/nvipc -B "$HOME/scf-nvipc-build"
cmake --build "$HOME/scf-nvipc-build" --parallel
mailbox="$HOME/xsai-scf-cpu-link/gem5/iq-mailbox"
python3 integration/cuphycontroller-scf/nvipc/export_trace.py "$mailbox" "$HOME/scf-trace.bin"
"$HOME/scf-nvipc-build/scf-nvipc-replay" "$HOME/scf-trace.bin"
python3 integration/cuphycontroller-scf/nvipc/replay_uplane.py "$mailbox"
```
