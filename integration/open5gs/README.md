# gem5-XSAI 与 Open5GS 离线联调

从新的 GitHub 检出复现原生 OAI、Open5GS 与 gem5-XSAI 端到端用例，可直接使用[一键复现指南](REPRODUCE.md)。下面保留各阶段独立构建和调试方法。

这个用例在本机启动 Open5GS 2.8.0 的 AMF、SMF、UPF 和依赖网元。N2 使用 SCTP/NGAP，N4 使用 PFCP，N3 使用 UDP/GTP-U。UPF 的 TUN 接口通过 Linux 路由和 veth 连接独立网络命名空间中的数据网主机。MongoDB、订户、套接字和网络设置都在单次用例的隔离环境中创建。

gem5-XSAI 执行单核单线程 RV64 基站控制器和 PHY。宿主侧 QEMU 执行模拟 O-RU 和 UE 的无线收发。原生 Open5GS 测试库提供模拟 UE 的 NAS 和 gNB 的 NGAP/N3 适配。NAS 和 IP SDU 经 SRB 或 DRB、实际 PDSCH/PUSCH 编译码及模拟 IQ 传输。Open5GS 适配器用从无线链路恢复的字节继续执行 NGAP、NAS 或 GTP-U，并逐字节检查。注册和会话经过真实网元处理。

SIB1 广播与 Open5GS 样板一致的 PLMN 99970、TAC 1 和 NR 小区 ID 0x40001。用例使用一个测试订户、DNN `internet`、会话 5、DRB 1 和 QFI 1。SMF 分配 UE IP，N3 的两个 TEID 分别来自核心网和 gNB 会话上下文。

用例检查从搜网和四步随机接入开始的注册过程，随后检查 PDU Session Establishment、RRC 重配置、一次 ICMP Echo 及一次双向 UDP 应用交换。模拟 UE 的 Echo Request 经过 PUSCH 和真实 UPF 后，由另一网络命名空间的 Linux 网络栈回复 Echo Reply。UDP 数据网应用核对 `XSAIUP` 并经同一路径返回 `NET-OK`。本用例采用固定实验无线配置，由模拟 UE 实现接入和数据收发。AS 安全和真实射频联调属于后续验收范围。

## 复现

需要 Linux 用户网络命名空间、SCTP、`/dev/net/tun`、Python 3、MongoDB、已安装的 Open5GS 2.8.0、Open5GS 编译依赖、RISC-V 交叉工具链和 QEMU。RV64 构建依赖沿用 [离线控制器](../cuphycontroller-scf/README.md) 的 PUSCH/PDSCH、ASN.1 和 Nettle 资产。Open5GS 适配器以独立进程运行，链接其上游测试库并沿用 AGPL-3.0-or-later。基站代码通过 Unix 套接字与它交换 SDU。[Open5GS 官方构建说明](https://open5gs.org/open5gs/docs/guide/02-building-open5gs-from-sources/)

```bash
repo=$(pwd)
lab="$HOME/xsai-live-core"
bash "$repo/integration/open5gs/build-adapter.sh" "$lab"
export AERIAL_SCF_CORE_MODE=1
bash "$repo/integration/cuphycontroller-scf/run.sh" build "$lab/radio" "$pdsch_tables" "$pdsch_build"

export XSAI_GEM5="$HOME/gem5-xsai/source/build/RISCV_MATRIX/gem5.opt"
export XSAI_LAB_AMF="$lab/build/src/amf/open5gs-amfd"
export XSAI_LAB_TIMEOUT=2700
cd "$HOME/gem5-xsai/source"
unshare -Urn bash "$repo/integration/open5gs/run-lab.sh" gem5 "$lab/gem5-run" \
    "$lab/build/tests/registration/xsai-radio" "$lab/build/configs/sample.yaml" \
    "$lab/radio/build/cuphycontroller_scf" "$AERIAL_PUSCH_ASSETS" "$pdsch_tables"
```

构建脚本在实验 AMF 构建中把 T3550、T3555、T3560 和 T3570 默认设为 300 秒，以容纳 O3 仿真的宿主运行时间。构建时可用 `XSAI_LAB_NAS_TIMER_SECONDS` 调整。运行时通过 `XSAI_LAB_AMF` 指向实验 AMF 的原构建目录，以便正确加载同次构建的共享库。可独立运行 `qemu` 模式检查协议和用户面。用例没有实时吞吐或空口时序验收指标。

查看运行目录中的 `radio.log`、`adapter.log`、`dn.log` 及 `core.pcap`。运行 `verify-capture.py` 时，把 `OPEN5GS_SESSION_PASS` 行中的 `ue`、`ul_teid` 和 `dl_teid` 传给同名参数。抓包验收要同时看到双向 NGAP、PFCP 会话建立及修改，以及 N3 与 N6 上的双向 ICMP 和 UDP。

## 接入 OAI MAC 的连续时隙与 HARQ 验证

在上述实验环境基础上，另准备已构建的 OAI `nr_ulsim`。联调进程复用 OAI 的调度器和上行回调，作为宿主侧 MAC。gem5 内的 CPU PHY 连续上报 SCF `SLOT.indication`，接收网关返回的 `DL_TTI.request`、`TX_DATA.request`、`UL_DCI.request` 和 `UL_TTI.request`，并根据接收结果回传 CRC、数据和 UCI。网关在同机 Unix 套接字上传递实验配置所需字段，按固定无线配置重构 SCF 消息与 DCI。下行 RLC PDU 由实验承载适配层提交给 OAI MAC。上行则由 OAI MAC 解析收到的 PUSCH 传输块，把提取的 RLC PDU 交给同一承载适配层重组，再继续处理 NAS 或 IP。

```bash
oai="$HOME/srk-benchmark-lab/oai-cpu-test"
mkdir -p "$lab/oai"
python3 "$repo/integration/oai-fapi/build-oai-replay.py" "$oai" "$lab/oai" --live-mac

export AERIAL_SCF_CORE_MODE=1 AERIAL_SCF_OAI_MODE=1
bash "$repo/integration/cuphycontroller-scf/run.sh" build "$lab/radio-oai" "$pdsch_tables" "$pdsch_build"

export XSAI_OAI_MAC="$lab/oai/oai-xsai-fapi-replay"
export XSAI_OAI_BUILD="$oai/build"
cd "$HOME/gem5-xsai/source"
unshare -Urn bash "$repo/integration/open5gs/run-lab.sh" gem5 "$lab/gem5-oai-run" \
    "$lab/build/tests/registration/xsai-radio" "$lab/build/configs/sample.yaml" \
    "$lab/radio-oai/build/cuphycontroller_scf" "$AERIAL_PUSCH_ASSETS" "$pdsch_tables"
```

搜网和 Msg1–4 先由现有离线接入流程完成。OAI MAC 使用预配置的该 UE 上下文，从注册和数据传输阶段接管时隙。上行采用 4 RB、MCS 2，下行采用 50 RB、MCS 14，均为单层。上下行时隙连续推进，每次上层事务由实验适配层提交数据或通知待发上行分段。OAI 的 PHY-test 调度场景一次配置一个活动逻辑信道，在 SRB1 和 DRB 之间按事务切换。

Ping 和双向 UDP 通过后，用已从真实 UPF 返回的 UDP 数据做一次专门的 HARQ 测试。模拟链路擦除第一个 PDSCH 并保留承载调度的 PDCCH。UE 用实际译码 CRC 结果生成 PUCCH。验收要求从 IQ 解出 NACK，OAI 将同一 HARQ 进程加入重传队列，发出的 RV2 保持进程号、NDI 和传输块内容。UE 译码通过后发送 ACK，OAI 将进程移回可用队列。对照 `radio.log`、`oai.log`、`adapter.log` 和 `capture-check.log` 可以核对各阶段。QEMU 可用相同命令将运行模式从 `gem5` 改为 `qemu`，使用单独的输出目录。

## 原生 OAI gNB 与 NVIPC 接入

`run-native-probe.sh` 在同一个 Open5GS 隔离环境启动正式的 `nr-softmodem --nfapi AERIAL`。gNB 自行发起 N2 NG Setup，并通过 NVIDIA NVIPC 共享内存完成 SCF FAPI 启动流程。用例驱动时隙并保留 gNB 原样发出的控制消息和下行数据缓冲区到 `fapi.bin`。

先构建宿主进程。构建需要 Ninja、libyaml、yaml-cpp、libpcap 开发头和已可用的 OAI 编译依赖。通过 `XSAI_PCAP_INCLUDE_DIR` 可以指定独立解包的 libpcap 头文件路径。

```bash
bash integration/cuphycontroller-scf/nvipc/build-native.sh \
    "$sdk" "$oai" "$simde" "$asn1c" "$native"

unshare -Urn bash integration/open5gs/run-native-probe.sh "$lab/native-start" \
    "$lab/build/configs/sample.yaml" "$native/oai/nr-softmodem" \
    "$native/oai-source/ci-scripts/conf_files/gnb-vnf.sa.band78.273prb.aerial.conf" \
    "$native/nvipc/scf-nvipc-native-probe"
```

在启用 ASN.1 的 RV64 构建上，`--xsai-offline-prach-report` 输出针对此接入配置从模拟 IQ 中检测到的前导。把 guest 的标准输出路径设为 `XSAI_NATIVE_PRACH_REPORT` 后，用例等待原生 SSB/SIB1 调度和 PRACH 接收请求，再把该前导检测结果通过 `RACH.indication` 送入 OAI。验收检查真实 RAR 的 RAPID、临时 RNTI，以及同一 RNTI 的 Msg3 PUSCH 授权。

`--xsai-offline-msg3-report "$AERIAL_PUSCH_ASSETS" "$pdsch_tables"` 可导出固定 PUSCH 工况经编译码得到的 Msg3 内容。将其标准输出路径设为 `XSAI_NATIVE_MSG3_FIXTURE`，用例把这个内容填到 OAI 实际授予的 TB 长度并回放 CRC、数据和 Msg4 ACK。通过标记是 OAI 日志中的 `CBRA procedure succeeded (UE Connected)`。已验证的一轮原生授权为 8 RB、MCS 1、起始符号 0、13 个符号、36 字节 TB。该回放验证 FAPI、MAC 和 RRC 处理。

针对上述授权的直接 PHY 验收使用独立的 RV64 构建。在构建前生成与实际授权匹配的 profile，再将生成目录设为 `AERIAL_PUSCH_ASSETS`，运行现有 `cuphycontroller-scf/run.sh build`。

```bash
python3 notebook/prepare_pusch_profile.py "$sdk" "$msg3_assets" \
    --rb 8 --mcs 1 --first 0 --symbols 13 --dmrs-mask 0x421 --tb-bytes 36

export XSAI_NATIVE_MSG3_PHY_RUNNER="$(pwd)/integration/open5gs/run-msg3-phy.sh"
export XSAI_MSG3_GUEST="$msg3_build/build/cuphycontroller_scf"
export XSAI_MSG3_ASSETS="$msg3_assets" XSAI_MSG3_TABLES="$pdsch_tables"
```

使用新的输出目录复跑原生用例，并保留 `XSAI_NATIVE_PRACH_REPORT`。PHY runner 从 OAI 授权读取 RNTI、时隙和扰码参数，验证资源配置与目标二进制一致后，在 gem5 生成和接收 Msg3 的模拟 OFDM IQ。只有 CRC 和全部 36 字节通过核对，才会向 OAI 发送 `CRC.indication` 和 `RX_DATA.indication`。也可以设 `XSAI_MSG3_BACKEND=qemu` 做预检。

`python3 integration/open5gs/verify-native-msg3.py "$out"` 交叉检查 gem5 输出、FAPI 上行传输块、OAI 发出的 Msg4 和随机接入结果。已验证的原生 OAI 样本在 101.5 上报 36 字节 Msg3，在 102.1 发出 225 字节 Msg4。Msg4 中的六字节竞争解决标识与译出的 Msg3 匹配，同一传输块还携带 187 字节 SRB0 数据。

可另设 `XSAI_NATIVE_MSG4_ACK_RUNNER="$(pwd)/integration/open5gs/run-msg4-pucch.sh"`，让 RV64 CPU PHY 按原生授权发射并检测 PUCCH 格式 0 的模拟 IQ。只配置此 runner 时，测试用例提供 ACK 值，适配器按检测结果向 OAI 回报 UCI。给验证器加 `--require-pucch-phy` 可强制检查这一段。

### 原生 Msg4 PDSCH 和 PUCCH 联调

同时配置 Msg4 PDSCH runner 后，适配器按时隙和 PDU 索引配对原生 OAI 的 `DL_TTI.request` 与 `TX_DATA.request`，将授权参数和原始 225 字节送入 RV64。当前配置为 48 RB、QPSK、MCS 1、单层、RV0、起始符号 1、13 个符号和 DMRS 掩码 `0x0884`。CPU 路径复用移植的 LDPC 编解码和速率匹配阶段，采用单码块 BG2/Zc192、CRC16 和 11,520 个速率匹配输出位。OFDM 使用调度子带的 1024 点基带模型和固定复数增益，DMRS 序列使用 OAI 授权的 CRB 起点。

~~~bash
export AERIAL_SDK="$sdk"
export XSAI_MSG4_BUILD="$lab/msg4-rv64"
bash integration/open5gs/run-msg4-pdsch.sh build "$XSAI_MSG4_BUILD"
export XSAI_NATIVE_MSG4_PDSCH_RUNNER="$(pwd)/integration/open5gs/run-msg4-pdsch.sh"
export XSAI_NATIVE_MSG4_ACK_RUNNER="$(pwd)/integration/open5gs/run-msg4-pucch.sh"
export XSAI_NATIVE_TIMEOUT=1400 AERIAL_GEM5_TIMEOUT=540
~~~

保留前文的 Msg3 配置，然后用新的输出目录运行 `run-native-probe.sh`。模拟 UE 从接收的 IQ 计算 CRC 并核对 Msg3 的 6 字节竞争标识。CRC 失败生成 NACK，CRC 通过但标识不匹配时保持静默。原生联调用例要求收到 ACK。PDSCH 运行的结果传入 PUCCH 发射端，CPU 从 PUCCH IQ 检测反馈，再以对应授权的时隙、RNTI 和 handle 回报 OAI。运行以下命令会逐字节核对 Msg4 输出与 OAI TX_DATA，并同时检查 gem5 输出、FAPI 反馈和 OAI 的竞争解决日志。

~~~bash
python3 integration/open5gs/verify-native-msg3.py "$out" --require-pdsch-phy
~~~

QEMU 预检使用 `XSAI_MSG3_BACKEND=qemu`，调用验证器时加 `--backend qemu`。当前为离线时隙驱动和模拟基带链路。

### 前传 IQ 和接入后时隙

将 `XSAI_NATIVE_PRACH_RUNNER` 设为 `integration/open5gs/run-native-prach.sh` 的绝对路径。此模式在原生 OAI 的 PRACH 接收机会出现时启动 RV64 检测。原有 `XSAI_NATIVE_PRACH_REPORT` 提供小区配置，发送给 OAI 的前导及 TA 来自当次 IQ。PRACH、Msg3、Msg4 和 PUCCH 经过模拟前传的无压缩 16 位 IQ 分组后再进入接收或检测。通过 `XSAI_NATIVE_POST_ACK_SLOTS=160` 可在 Msg4 ACK 后继续驱动 160 个逻辑时隙，记录同一 RNTI 的后续授权。

~~~bash
export XSAI_NATIVE_PRACH_RUNNER="$(pwd)/integration/open5gs/run-native-prach.sh"
export XSAI_NATIVE_POST_ACK_SLOTS=160
python3 integration/open5gs/verify-native-msg3.py "$out" --require-fronthaul
~~~

验证器检查在线 PRACH 的前导和 TA、四段 IQ 的方向与时隙、Msg3/Msg4 的真实传输块、PUCCH UCI，以及 NVIPC 抓包内的连续 SLOT.indication。当前原生 AERIAL 路径在 PRACH 前通过 FAPI 观察 SSB/SIB1，并从 FAPI TX_DATA 接收 RAR。接入后的首个上行授权使用独立验证项记录。

### 同一原生会话中的 RRCSetupComplete

设置 `XSAI_NATIVE_SRB1_RUNNER` 为 `run-msg3-phy.sh` 的绝对路径，另外设置 `XSAI_NATIVE_DBCTL` 为 Open5GS 的 `open5gs-dbctl`。测试配置在原生 OAI 中将接入后的上行 MCS 固定为 9，使首次 5 RB、13 符号的授权提供一个 101 字节 TB。8 RB Msg3 沿用独立的原生随机接入 MCS。为 SRB1 单独生成 RV64 profile，DMRS 掩码为 `0x0421`。

~~~bash
python3 notebook/prepare_pusch_profile.py "$sdk" "$srb1_assets" \
    --rb 5 --mcs 9 --first 0 --symbols 13 --dmrs-mask 0x0421 --tb-bytes 101
export XSAI_NATIVE_SRB1_ASSETS="$srb1_assets"
AERIAL_PUSCH_ASSETS="$srb1_assets" bash integration/cuphycontroller-scf/run.sh build \
    "$srb1_build" "$pdsch_tables" "$pdsch_build"
export XSAI_NATIVE_SRB1_GUEST="$srb1_build/build/cuphycontroller_scf"
~~~

该 RV64 构建需要离线控制器的 ASN.1 和 Nettle 依赖。UE 从实际译出的 Msg4 读取 RRC 事务号，生成 SRB1 上的 RRCSetupComplete 和 NAS Initial Registration Request。用例检查 OAI 在同一 RNTI 接受上行 RRC，以及真实 Open5GS AMF 收到注册请求。复跑时可向 `verify-native-msg3.py` 追加 `--require-native-srb1` 核对这段证据。

### 同一原生 OAI 会话的首个连接态下行

保留默认小区配置时，Open5GS 首条专用 NAS 消息在本测试中使用 19 RB、QPSK MCS 0、66 字节 TB。启用可选下行 runner 后，探针按 SFN、时隙和 PDU 索引匹配原生 FAPI PDSCH 授权与 TX_DATA，使用已分配的 RNTI 生成并传递频域 IQ。模拟 UE 从 IQ 做译码，核对 CRC 和完整 TB。用 OAI 的 ASN.1 解析解出的 TB，可确认 RRC DLInformationTransfer 携带明文 NAS Authentication Request，类型为 0x56。

~~~bash
bash integration/open5gs/run-msg4-pdsch.sh build "$connected_dl_build" 19 0 66
export XSAI_NATIVE_CONNECTED_DL_RUNNER="$PWD/integration/open5gs/run-msg4-pdsch.sh"
export XSAI_CONNECTED_DL_BUILD="$connected_dl_build"
# XSAI_CONNECTED_DL_BACKEND 可单独覆盖本段运行方式，默认沿用 XSAI_MSG3_BACKEND。
python3 integration/open5gs/verify-native-msg3.py "$run" --require-fronthaul --require-native-srb1 --backend gem5 --connected-downlink-backend gem5
~~~

本用例用原生 NR MAC 日志记录真实反馈时隙和 DAI。实测 104.1 和 104.2 分别以 DAI 1、2 对应 104.5 的两个 HARQ 位。Format 2 用实际译码结果生成 PUCCH IQ，RV64 对重放的前端和 Polar 输出进行逐项校验。随后探针将 ACK 送回原生 MAC，并用 Format 0 的正 SR 触发上行授权。实验在 Format 2 的实际长度里保留 CSI 位置，回报只包含通过验证的 HARQ 和 SR。后续 5 RB PUSCH 使用同一 RNTI 和原生调度的 101 字节 TB。

| 阶段 | 关键时隙 | 核验 |
| --- | --- | --- |
| 初次连接态 HARQ | 104.5 | 原生 MAC 处理两个 ACK |
| 认证响应 | 105.5 | PUSCH CRC 通过，Open5GS 在 N2 返回 NAS Security Mode Command |
| NAS 安全命令 | 106.1 | 12 RB、42 字节 PDSCH，译出的 NAS 与 N2 抓包逐字节一致 |
| NAS Security Mode Complete | 107.5 | 受保护响应经 PUSCH 转发，真实 Open5GS 发送 Initial Context Setup Request |
| 接入层安全命令 | 108.1 | 7 RB、24 字节 PDSCH，原生 RRC 命令及 PDCP 完整性校验通过 |
| RRC SecurityModeComplete | 109.5 | 同一原生 OAI 会话接受受保护的 SRB1 并发出 UE Capability Enquiry |
| UE 能力查询与回报 | 110.1、111.5 | gem5 验证上下行 IQ、CRC 和受保护的 SRB1，N2 抓包包含同一 UE 的能力回报和 Initial Context Setup Response |
| NAS Registration Accept 与 Registration Complete | 112.1、113.5 | gem5 验证 20 RB PDSCH、5 RB PUSCH、PDCP 和 NAS 完整性，N2 抓包与译出的注册接受一致，真实 AMF 记录注册完成 |
| Configuration Update 与 PDU Session Establishment Request | 114.1、115.5 | gem5 译出实际配置更新并验证 NAS 完整性。请求经 5 RB PUSCH 到达真实 Open5GS，核心网回送 PDU Session Resource Setup Request，OAI 生成 RRCReconfiguration |

序号、TB 大小和算法选择来自本测试配置。UE 使用独立实验数据库所配置的公开测试订户，能力回报包含实验小区的 n78。认证使用 Open5GS 现成的 NAS、Milenage 和 KDF 例程，NAS 与接入层分别验证 NIA2 完整性。这个用例的加密选择为 NEA0。前传 IQ 以锁步方式执行，原生 OAI 授权从 FAPI 获取。注册完成和后续 PDU 会话分别核验，数据面验收核对 RRC 重配置、DRB 和实际 N3/N6 流量。

在已配置 Msg4、SRB1 和连接态下行的同一个环境中，可依次启用：

~~~bash
bash integration/open5gs/build-native-auth.sh "$open5gs_build_root" "$native_oai_asn1" "$auth_helper"
bash integration/open5gs/run-msg4-pdsch.sh build "$security_dl_build" 12 0 42
bash integration/open5gs/run-msg4-pdsch.sh build "$as_security_dl_build" 7 0 24
bash integration/open5gs/run-msg4-pdsch.sh build "$capability_dl_build" 8 0 28
bash integration/open5gs/run-msg4-pdsch.sh build "$registration_dl_build" 20 0 72
bash integration/open5gs/run-msg4-pdsch.sh build "$configuration_dl_build" 18 0 63
bash integration/open5gs/run-msg4-pdsch.sh build "$reconfiguration_head_build" 48 0 169
bash integration/open5gs/run-msg4-pdsch.sh build "$reconfiguration_tail_build" 6 0 21
export AERIAL_XSAI_CONTROL_ROOT="$control_build"
export XSAI_NATIVE_CONNECTED_UCI_RUNNER="$PWD/integration/open5gs/run-native-connected-pucch.sh"
export XSAI_NATIVE_AUTH_TOOL="$auth_helper"
export XSAI_NATIVE_AUTH_PUSCH_RUNNER="$PWD/integration/open5gs/run-native-auth-pusch.sh"
export XSAI_NATIVE_SECURITY_DL_RUNNER="$PWD/integration/open5gs/run-msg4-pdsch.sh"
export XSAI_NATIVE_SECURITY_BUILD="$security_dl_build"
export XSAI_NATIVE_SECURITY_UL_RUNNER="$PWD/integration/open5gs/run-native-security-pusch.sh"
export XSAI_NATIVE_AS_SECURITY_RUNNER="$PWD/integration/open5gs/run-msg4-pdsch.sh"
export XSAI_NATIVE_AS_SECURITY_BUILD="$as_security_dl_build"
export XSAI_NATIVE_AS_SECURITY_UL_RUNNER="$PWD/integration/open5gs/run-native-as-security-pusch.sh"
export XSAI_NATIVE_CAPABILITY_DL_RUNNER="$PWD/integration/open5gs/run-msg4-pdsch.sh"
export XSAI_NATIVE_CAPABILITY_BUILD="$capability_dl_build"
export XSAI_NATIVE_CAPABILITY_UL_RUNNER="$PWD/integration/open5gs/run-native-capability-pusch.sh"
export XSAI_NATIVE_REGISTRATION_DL_RUNNER="$PWD/integration/open5gs/run-msg4-pdsch.sh"
export XSAI_NATIVE_REGISTRATION_BUILD="$registration_dl_build"
export XSAI_NATIVE_REGISTRATION_UL_RUNNER="$PWD/integration/open5gs/run-native-registration-pusch.sh"
export XSAI_NATIVE_CONFIGURATION_DL_RUNNER="$PWD/integration/open5gs/run-msg4-pdsch.sh"
export XSAI_NATIVE_CONFIGURATION_BUILD="$configuration_dl_build"
export XSAI_NATIVE_SESSION_UL_RUNNER="$PWD/integration/open5gs/run-native-session-pusch.sh"
export XSAI_NATIVE_CONTINUOUS_HARQ=1
export XSAI_NATIVE_RECONFIGURATION_DL_RUNNER="$PWD/integration/open5gs/run-msg4-pdsch.sh"
export XSAI_NATIVE_RECONFIGURATION_HEAD_BUILD="$reconfiguration_head_build"
export XSAI_NATIVE_RECONFIGURATION_TAIL_BUILD="$reconfiguration_tail_build"
export XSAI_NATIVE_RECONFIGURATION_UL_RUNNER="$PWD/integration/open5gs/run-native-reconfiguration-pusch.sh"
export XSAI_NATIVE_DATA_UL_RUNNER="$PWD/integration/open5gs/run-native-data-pusch.sh"
export XSAI_NATIVE_DATA_DL_RUNNER="$PWD/integration/open5gs/run-native-data-pdsch.sh"
export XSAI_NATIVE_POST_ACK_SLOTS=500
export XSAI_NATIVE_TIMEOUT=1900 AERIAL_GEM5_TIMEOUT=540
export XSAI_MSG3_BACKEND=gem5 XSAI_CONNECTED_UCI_BACKEND=gem5
~~~

SRB1 guest 需用当前 RV64 PHY 源码和同一 5 RB profile 重新构建。CU/DU 在整个原生用例中维持同一进程。为缩短单次运行，复测可用 QEMU 完成已有通过记录的阶段，并通过各 runner 的 backend 环境变量在 gem5 重测新阶段。验证器按各阶段实际执行的 backend 核对 FAPI、CRC、PDCP 和 N2。

会话建立前，原生 MAC 日志记录了下行 HARQ 进程用尽导致 RRCReconfiguration 无法调度。启用 `XSAI_NATIVE_CONTINUOUS_HARQ=1` 后，模拟 UE 按 MAC 记录的 DAI 顺序收集各 PDSCH 的实际译码结果，生成 PUCCH Format 0 或 Format 2 IQ，再将译出的 HARQ 位送回 MAC。持续反馈用例应同时构建 48 RB 和 6 RB 的重配置 PDSCH 镜像，并启用 `XSAI_NATIVE_RECONFIGURATION_DL_RUNNER` 与 `XSAI_NATIVE_RECONFIGURATION_UL_RUNNER`。48 RB 配置使用 MCS 0、169 字节 TB，6 RB 配置使用 MCS 0、21 字节 TB。重配置响应根据完整 SRB1 RLC 重组后的真实 RRC 事务号生成。

用户面用例通过原生 MAC 分配的上行授权发送一组 ICMP Echo 和一组 UDP 请求。这个小区的 DRB 1 使用 LCID 4，RLC AM 和 PDCP 都采用 18 位序号，SDAP 头关闭。数据网地址为 `198.51.100.7`，UDP 请求内容为 `XSAIUP`，回复为 `NET-OK`。下行 runner 按收到的 RB、MCS、符号数、DMRS 位置和 TB 大小生成 RV64 镜像。验收对比模拟 UE 的实际 IQ 译码、FAPI 的 TX_DATA 和 RX_DATA、真实 Open5GS 的上下行 GTP-U TEID，以及 N6 的 Ping 和 UDP。

一次同会话联调由 QEMU 执行接入、注册和会话建立，gem5-XSAI 执行用户面 PUSCH 和 PDSCH。UE 地址为 `10.45.0.2`，Ping 收到一组 Echo Reply，UDP 收到 `NET-OK`。FAPI 记录从 PRACH 到 121.7 共 419 个连续时隙。抓包核对真实 Open5GS 的 N2、N4，以及 N3 和 N6 的双向 ICMP 与 UDP。本轮用户面数据通过后旧版探针继续处理重复下行并超时。探针现已在两种回包译码并提交 HARQ 后结束，QEMU 复测通过。

全部阶段启用 gem5 的一轮实验中，Open5GS 在第一次认证请求后 326.422 秒又发出认证请求。原生 OAI 将重复消息排入同一 123 字节 TB，现有的固定认证 PDSCH 仅覆盖 66 字节 TB。单独构建延长墙钟定时器的实验 AMF 后，联跑通过认证并在 107.5 收到 NAS 安全回报。实验 AMF 被移出构建目录后加载了系统安装版的共享库，并在该处退出。将实验可执行文件留在对应构建目录后，确认其链接同次构建的共享库，QEMU 全链路回归通过。本组测试使用锁步 IQ 和实验定时器，验证结果用于功能检查。

~~~bash
python3 integration/open5gs/verify-native-reconfiguration.py "$run" \
    --dl-backend gem5 --ul-backend gem5 --helper "$auth_helper"
python3 integration/open5gs/verify-native-data.py "$run" --backend gem5
~~~

### 原生 OAI 搜网起始 IQ

启用起始 IQ 后，模拟 UE 先从实际 FAPI MIB 生成的 SSB IQ 中搜索 PSS 和 SSS，并验证 PBCH CRC。SIB1 和 Msg2 使用同一 OAI 进程发出的 PDSCH 授权及 TX_DATA，经模拟 O-RU 转换为 IQ 后重新译码。SIB1 在原生用例中使用 16 RB、MCS 5、129 字节 TB，Msg2 使用 8 RB、MCS 0、28 字节 TB。用于译码的 PDSCH 授权来自 SCF FAPI。

同一次原生 OAI 联跑中，gem5-XSAI 执行 SSB、SIB1、Msg2 以及最终 Ping 和 UDP 的上下行 IQ，QEMU 执行中间的接入和信令阶段。FAPI 抓包从 SSB 所在的 100.0 到 120.5 共 406 个连续时隙，真实 Open5GS 注册、PDU Session、Ping 和双向 UDP 全部通过。SSB 的四符号子带实现另经 gem5 独立核验，QEMU 也已使用该版本跑完整流程。

修复分开到达的 `DL_TTI.request` 和 `TX_DATA.request` 的配对后，使用同一个原生 OAI 进程完成了各阶段均启用 gem5-XSAI 的复测。FAPI 从 100.0 到 120.5 记录了 406 个连续时隙。Open5GS 确认 UE 注册和 PDU Session 建立，N3 与 N6 抓包均包含双向 ICMP 和 UDP，模拟 UE 从下行 IQ 译出 Echo Reply 和 `NET-OK`。本轮仿真用时约 133 分钟。复现时可用 `XSAI_LAB_NAS_TIMER_SECONDS=3600` 构建实验 AMF，将外层 `XSAI_NATIVE_TIMEOUT` 设为 9900 秒。各阶段沿用 gem5 后端，若从混合模式复跑，需取消之前为个别阶段设置的 QEMU 后端覆盖。

~~~bash
bash integration/open5gs/run-msg4-pdsch.sh build "$sib1_build" 16 5 129 0x0244 10 2
bash integration/open5gs/run-msg4-pdsch.sh build "$rar_build" 8 0 28
export XSAI_NATIVE_SSB_IQ=1
export XSAI_NATIVE_BOOTSTRAP_DL_RUNNER="$PWD/integration/open5gs/run-native-bootstrap-pdsch.sh"
export XSAI_NATIVE_SIB1_BUILD="$sib1_build" XSAI_NATIVE_RAR_BUILD="$rar_build"
python3 integration/open5gs/verify-native-bootstrap.py "$run" --backend gem5
~~~

### 原生 OAI RFsim 端到端对照

`run-native-rfsim.sh` 使用普通 OAI 构建的 `nr-softmodem` 和 `nr-uesoftmodem`，运行 24 RB 的原生 RFsim。gNB 保持同一个进程，模拟 UE 在独立网络命名空间内从搜网到注册和 PDU Session，经真实 UPF 完成 Ping 和 UDP 请求回复。脚本从 gNB 日志提取上下行 TEID，再核对抓包中的 N2、N4、N3 和 N6 包。

~~~bash
riscv64-linux-gnu-g++ -std=c++20 -O3 -static -march=rv64gc -mabi=lp64d \
    integration/open5gs/rfsim-iq-bridge.cpp -o "$lab/rfsim-bridge.rv64"
export XSAI_RFSIM_BRIDGE_GUEST="$lab/rfsim-bridge.rv64"
export XSAI_RFSIM_BRIDGE_MODE=qemu
unshare -Urn bash integration/open5gs/run-native-rfsim.sh "$lab/rfsim-run" \
    "$lab/build/configs/sample.yaml" "$oai_rfsim_build" \
    "$oai/ci-scripts/conf_files/gnb.sa.band78.24prb.rfsim.conf" "$lab/src/misc/db/open5gs-dbctl"
~~~

这个对照的基带编译码由 OAI RFsim 的 PHY 执行。RV64 前传桥处理带时间戳的时域 IQ，使用 eCPRI IQ Data 帧和本地传输通道，与原生 AERIAL 用例中的频域分组分开记录。两条用例使用同一 Open5GS 实验配置。取消 `XSAI_RFSIM_BRIDGE_GUEST` 可以直接跑原生 RFsim 作为对照。

### 已验证的连续 gem5 IQ 对照

本地测试使用 24 RB、30 kHz。为让独立 RFsim 在 gem5 的运行速度下稳定进入完整注册，模拟 UE 的 RFsim 预热从 50 次 readFrame 缩短到 1 次，仍从实际 IQ 进行搜网。gNB 上行 MCS 固定为 9，使 SRB1 有足够传输空间。gNB 使用原生 OAI RFsim 构建，基带编译码仍由 OAI PHY 执行。UE 获得 10.45.0.2，向数据网 198.51.100.7 发送三次 Ping 并全部收到回复，同时验证 UDP 上行与下行。真实 Open5GS 抓包通过 N2、N4、N3 和 N6 核对。

~~~bash
python3 integration/open5gs/build-rfsim-short-ue.py "$oai_rfsim_build" \
    "$oai_source/executables/nr-ue.c" "$ue_build"
export XSAI_RFSIM_UE_BIN="$ue_build/nr-uesoftmodem" XSAI_RFSIM_UL_MCS=9
export XSAI_RFSIM_BRIDGE_MODE=gem5 XSAI_RFSIM_ATTACH_TIMEOUT=2400 XSAI_RFSIM_PACKET_TIMEOUT=500
~~~

沿用上面的 RFsim 执行命令，随后用 verify-native-rfsim.py RUN --bridge gem5 核验。墙钟受 gem5 模拟速度影响，这些流程结果用于功能验证。
