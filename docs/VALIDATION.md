# 验证记录

记录的是 Aerial‑XSAI 在固定配置上的功能验证。整数链路逐比特检查，浮点链路与独立 FP64 结果按数值误差比对。接收链路同时检查传输块、CRC 和代表阶段的输出。

| 验证对象 | 完整回归或代表性 gem5 结果 |
| --- | --- |
| LDPC／DLSCH | 17 个码块、258,944 bit，错误和校验方程异常均为 0。3 组 TB 的各阶段与参考一致，能检出一位人为错误 |
| FFT／IFFT、DFT／IDFT、OFDM | 150 项 x86/QEMU 回归通过；gem5 通过 128 点 FFT、600 点 DFT 的正反变换，以及 2048 点、106 RB OFDM |
| PUSCH 时域收发 | 4 RB、MCS2、QPSK、RV0，128 点 FFT，14 个 OFDM 符号。gem5 恢复全部 192 个载荷比特，CRC 通过 |
| PUSCH 官方 IQ | 4 RB、16‑QAM 和 50 RB、QPSK 的两个代表性高信噪比样本在 gem5 载荷零误码，CRC 通过 |
| MIMO | 8 个用例在 x86/QEMU 通过；2 层/4 Rx、4 层/8 Rx、双用户/4 Rx 在 gem5 通过，LLR 符号和分流错误均为 0 |
| 参考信号 | 19 个用例在 x86/QEMU 通过。gem5 验证了 CSI‑RS 行 6 和行 18，以及 272 RB、comb2、1 发 4 收 SRS |

BG1/Zc224 DLSCH 还使用 [NVIDIA 5GModel 生成的参考](../validation/5gmodel/README_CN.md) 在 gem5 进行独立逐比特核验。

4 RB、QPSK 的 PUSCH 也已用同源 IQ 与官方 5GModel 函数逐阶段对照。信道估计与 LLR 全部满足数值容限，CRC 和 192 bit 载荷一致。 [阶段比较](../validation/5gmodel/evidence/20261211-pusch/comparison.json)

同源 IQ 全量回放使用 Vortex 测试中保存的 932 个官方 CUDA 信道样本，各输入 SHA‑256 均匹配。在这批样本上，QEMU 中的 RISC‑V CPU 版与 Vortex 的 CRC 通过／失败判决逐样本一致。部分失败样本的误比特数或 CRC 数值存在差异。

| 工况 | 样本数 | 香山 CPU 误块 | Vortex 误块 | CUDA 误块 |
| --- | ---: | ---: | ---: | ---: |
| 4 RB、QPSK、TDL‑A | 600 | 328 | 328 | 340 |
| 4 RB、16‑QAM、TDL‑C | 300 | 144 | 144 | 148 |
| 50 RB、QPSK、TDL‑A | 32 | 9 | 9 | 9 |

每档信噪比的统计见[保存的 JSON 汇总](validation/)。四种 RV 在较重配置的 gem5 整组测试达到当时 300 秒的宿主机等待上限。16‑QAM 和 50 RB 的 RV0 已在 gem5 实跑，四种 RV 的整组结果已在 QEMU 验证。

## CPU 接口与控制信道

| 验证对象 | 工况和通过条件 |
| --- | --- |
| PUSCH HARQ | 4 RB、MCS2。时隙 10 的录制 RV0 报 CRC 失败（余数 57,338），时隙 11 的同 TB 无噪声 RV2 合并后通过，24 字节载荷零误码。拒绝错误进程和 CRC 通过后的陈旧重传 |
| PUSCH UCI 与 UL-SCH | 单核 gem5-XSAI 同一 cuPHY 句柄处理三个 4 RB、MCS 2 时隙。两个正常样本的 HARQ-ACK、CSI 和 192 bit TB 逐位一致。动态样本从 CSI Part 1 得到 16 bit CSI Part 2，两个 CSI CRC 通过。故意破坏 CSI Part 1 CRC 后，回报零长度 CSI Part 2 并拒绝 TB |
| PUSCH 仅 UCI 和多 CSI Part 2 报告 | 4 RB、MCS 2、单层双收的三个扩展时隙通过 gem5-XSAI。仅 UCI 的两个时隙回报零个 TB。两份映射得到 24 bit CSI Part 2，输出逐位一致，两个 CSI CRC 通过。三份 gem5 回报继续通过 OAI MAC HARQ 与 CSI 核验 |
| PUCCH F4 | 四组 gem5-XSAI 用例覆盖 OCC 长度 2/4、短码、Polar、π/2-BPSK 和静默 DTX。OAI P7 编解包与 MAC HARQ 检查通过 |
| PUSCH HDF5 回放 | 两份 cuPHY 数据集布局的输入通过 gem5-XSAI，FP16/FP32 接收数据均恢复 192 bit 且 CRC 通过。参考载荷和编码比特来自官方 5GModel，IQ 为本地合成 |
| PUSCH UCI → OAI MAC | 宿主 OAI 用 P7 编解包读取三个 gem5-XSAI 时隙的 PUSCH UCI。MAC 收到的 HARQ-ACK、CSI 和 CRC 字段与独立参考一致。动态样本的 12 bit CSI1 和 16 bit CSI2 均通过 CRC。负样本的 CSI1 回报 CRC 失败并省略 CSI2。ACK 释放对应 DL HARQ 进程，NACK 入重传队列 |
| OAI FAPI → cuPHY CPU 接收 | OAI 实际生成 PUSCH 授权。gem5 的通过样本由 MAC 接收 24 字节，零误码。失败样本不交付载荷，对应进程进入重传队列 |
| PDSCH TX | 50 RB、MCS14、2 个 BG1/Z352 码块。gem5 中 FP32 网格的 35,616 个 I/Q 分量、FP16 网格的 17,808 个复数位置与独立参考完全一致，分配外的 RE 均保持原值 |
| PRACH、PUCCH、Polar/UCI、PDCCH、SSB/PBCH | 五套 x86/QEMU 完整回归通过。gem5 从每套回归选择覆盖其所有已记录计算阶段的输入进行验证 |
| cuPHY PUCCH F0/F1 | 同一 CPU 句柄连续处理 7 个合成时隙，对应 8 个 UCI，逐项验证 HARQ、SR 和 DTX。覆盖 F0 跳频、同槽 F0/F1 及错误配置回退 |
| cuPHY PUCCH F2/F3 | 同一 CPU 句柄处理 15 个合成时隙、16 个 UCI。覆盖同槽 F2/F3、F2 跳频、QPSK 与 π/2-BPSK、DTX、CRC 失败以及含 365 位载荷的双 Polar 码块。无误场景的各段载荷逐比特一致 |
| OAI P7 UCI.indication | 15 个时隙的 F2/F3 结果用 OAI P7 原实现编解包，核验 16 个 UCI 的字段、有效载荷、失败状态转换和填充位 |
| OAI PUCCH HARQ 回放 | 将 F2/F3 结果注入 OAI `NR_UL_indication`。核验 ACK 后释放进程，NACK、CRC 失败及 DTX 后安排重传 |
| cuPHY PRACH RX | 同一句柄处理两小区，短前导检测到 3、17，长前导检测到 7、41。静默 occasion 返回零检测。时延、峰值功率、RSSI 和干扰与 NumPy 参考吻合 |
| OAI PRACH 回报 | 两小区分别进行 P7 `RACH.indication` 编解包。OAI 接收入口将单小区有效样本的两个检测结果交到随机接入函数入口。静默样本触发零次随机接入回调 |
| cuphycontroller_scf CPU / SCF FAPI 上下行闭环 | 单核 gem5-XSAI 处理 40 个逻辑时隙。模拟 UE 从 PDCCH IQ 解出 DCI 1_0 和 0_0，按 K2=6 和 K2=8 收发。两个 1,857 字节下行 TB 和两个 24 字节上行 TB 均零误码，CRC 通过。两条掩码错误的 DCI 被拒绝，分别阻止下行接收和上行发射。7 个 PDCCH 候选的 2,016 个 RE 通过独立参考核验。拒绝五个无效 FAPI 请求，整套日志与单进程 QEMU 逐行一致 |
| PUCCH Format 0 和下行 HARQ 重传 | 单核 gem5-XSAI 80 时隙。首次 PDSCH 擦除后，UE 通过 PUCCH 发出 NACK。MAC 接收实际检测出的 UCI 后，以相同 HARQ 进程、NDI 和 RV0 重发，UE 恢复 1,857 字节且零误码，随后 ACK 释放进程。共收到 3 个 ACK、1 个 NACK，与 QEMU 逐行一致 |
| SSB 搜网至短 PRACH 检测 | x86 模拟端恢复 PCI 41、SSB 2、MIB 和 SFN 低四位，预配置 occasion 检测到前导 17，空白时隙零检测。gem5 和 QEMU 回放 15 次计算阶段调用，14 项对照均通过。将实际检测结果送入 OAI，`NR_UL_indication` 调用随机接入入口，收到前导 17 和 TA=1。SIB1 和 Msg2–Msg4 仍待接入 |
| SIB1 / 四步随机接入 / 首次收发 | 单核 gem5-XSAI 的 CPU 离线控制器与模拟端点完成从 SSB/MIB、SIB1、Msg1–Msg4 到首次上下行收发。模拟 MAC 经 `RACH.indication` 取得前导 17，再经 Msg3 的 CRC 与 RX_DATA 获取 RRCSetupRequest 和竞争解决标识。UE 拒绝错误标识的 Msg4，接受正确 RRCSetup 并在 PUCCH 回 ACK。接入后首个 1,857 字节下行 TB 和首个 24 字节上行 TB 均零误码且 CRC 通过 |
| RRCSetupComplete / NAS 注册 / 注册后收发 | 单核 gem5-XSAI 与宿主侧模拟 O-RU、UE、MAC 和 AMF 从搜网推进到 `Registration Complete`。注册使用 8 个上行 PUSCH TB，覆盖模拟 AKA、NIA2 完整性保护和 NEA2 加密。通过独立报文核对验证安全字段和调度顺序。注册后首个 1,857 字节下行 TB 和首个 24 字节上行 TB 的 CRC 和内容核对均通过。后续 80 时隙回归完成，gem5 正常退出，控制器日志与 QEMU 逐字节一致。数据试验覆盖离线 PHY/MAC 传输块 |
| PDU Session / 模拟 UPF / 双向 IPv4 UDP | 单核单线程 gem5-XSAI 从冷启动完成 NAS 注册、PDU Session 建立与 RRC 重配置，激活 DRB 1 和 QFI 9。UE 获得 10.45.0.2，经 PDSCH 收到模拟数据网的 34 字节 IPv4/UDP 包，再通过两个 PUSCH TB 回传 34 字节 IPv4/UDP 应答。独立解析核对了 NAS 会话消息、两方向 GTP-U、IP/UDP 校验和和应用数据。UPF 拒绝错误 TEID 与损坏的 UDP 校验和，gem5 与 QEMU 控制器输出逐字节一致 |
| Open5GS / NGAP / 真实 UPF | 单核单线程 gem5-XSAI O3 从 SSB/SIB1 和四步随机接入推进到真实 Open5GS 2.8.0 的 NAS 注册和 PDU Session 5 建立。SMF 分配 UE 地址 10.45.0.2。经真实 UPF 和 N6 数据网主机 198.51.100.7 验证一次 ICMP Echo 往返和一次双向 UDP 应用交换。独立抓包核对 N2 的 SCTP/NGAP、N4 的 PFCP 建立及修改，以及 N3 和 N6 两类数据的双向流量。gem5 正常退出，QEMU 和 gem5 的无线侧日志逐字节一致。实验 AMF 延长 NAS 定时器以容纳仿真宿主耗时 |
| 官方 NVIPC UDP 和离线 eCPRI U-plane | 119 条实际闭环 SCF 消息和 11,190 字节 TB 经 NVIDIA UDP 传输实现环回后逐字节一致。独立 U-plane 封包回放检验 588 个数据报、114,912 个 IQ 位置，量化误差在 Q15 舍入范围内，拒绝了两种错误长度。生产前传和硬件时序仍待验收 |
| 同进程回放 | gem5 和 QEMU 在同一 RV64 进程内连续运行 PUSCH、两种 PDSCH 网格、控制信道与 Polar，最后再次核验 PUSCH 的 24 字节载荷 |
| 原生 OAI / NVIPC / 全 gem5-XSAI 基带联跑 | 模拟 O-RU 和 UE，原生 OAI 连续驱动 406 个时隙（100.0 至 120.5）。在 gem5-XSAI 验证搜网、SIB1、Msg1–Msg4、注册信令、RRC 重配置及用户面的上下行 IQ。真实 Open5GS 完成注册并建立 PDU Session，N3 和 N6 抓包确认 ICMP 往返及双向 UDP。复现入口见 [Open5GS 联调](../integration/open5gs/README.md#原生-oai-搜网起始-iq) |

复现入口见 [PUSCH](../integration/cuphy-pusch-rx/README.md)、[OAI FAPI](../integration/oai-fapi/README.md)、[PDSCH](../pdsch/README.md)、[控制信道](../control/README.md)、[PUCCH CPU 接口](../integration/cuphy-pucch-rx/README.md)、[SCF FAPI 闭环](../integration/cuphycontroller-scf/README.md)和[同进程回放](../integration/l1-replay/README.md)。这些结果对应规定配置下的离线计算与软件调度。真实 O-RU 与终端的整机链路仍需集成和验收。
