# 原生 OAI 与 Open5GS 的全 gem5-XSAI 复现

一个原生 OAI gNB 通过 NVIPC 和 SCF FAPI 驱动连续时隙。模拟 O-RU 和 UE 使用 IQ 完成搜网、随机接入、Open5GS 注册、PDU Session、Ping 和双向 UDP。基带阶段使用单核 gem5-XSAI，OAI 和 Open5GS 网元运行在宿主 Linux。一次完整仿真约用 133 分钟，首次编译另计。

## 安装宿主依赖

使用 x86-64 Ubuntu 22.04 或 WSL2 Ubuntu 22.04。仓库和工作目录应在 Linux 文件系统上，路径不含空格。系统需要 Linux 用户网络命名空间、TUN、veth 和 SCTP。

```bash
sudo apt-get update
sudo apt-get install -y \
  git git-lfs curl ca-certificates gnupg build-essential binutils-gold \
  cmake ninja-build meson pkg-config autoconf automake libtool bison flex rsync xxd \
  python3-dev python3-numpy python3-h5py python3-venv \
  gcc-riscv64-linux-gnu g++-riscv64-linux-gnu qemu-user \
  libblas-dev liblapack-dev liblapacke-dev libreadline-dev libconfig-dev \
  libsctp-dev libssl-dev zlib1g-dev libyaml-dev libyaml-cpp-dev libpcap-dev \
  libmongoc-dev libtalloc-dev libgnutls28-dev libgcrypt20-dev libidn11-dev \
  libnghttp2-dev libcurl4-openssl-dev libmicrohttpd-dev libtins-dev \
  libboost-all-dev libprotobuf-dev protobuf-compiler libprotoc-dev libgoogle-perftools-dev \
  libsqlite3-dev zstd libzstd-dev libhdf5-dev libpng-dev libcap-dev libnuma-dev \
  iproute2 procps util-linux tcpdump
```

从 [MongoDB 8.0 官方 Ubuntu 软件源](https://www.mongodb.com/zh-cn/docs/v8.0/tutorial/install-mongodb-on-ubuntu/)安装 `mongod` 和 `mongosh`。联跑会启动独立的 MongoDB 实例，订户数据库随本次用例创建。

```bash
curl -fsSL https://pgp.mongodb.com/server-8.0.asc |
  sudo gpg --dearmor --yes -o /usr/share/keyrings/mongodb-server-8.0.gpg
printf '%s\n' 'deb [arch=amd64 signed-by=/usr/share/keyrings/mongodb-server-8.0.gpg] https://repo.mongodb.org/apt/ubuntu jammy/mongodb-org/8.0 multiverse' |
  sudo tee /etc/apt/sources.list.d/mongodb-org-8.0.list >/dev/null
sudo apt-get update
sudo apt-get install -y mongodb-org-server mongodb-mongosh

command -v mongod mongosh
test -c /dev/net/tun
unshare -Urn true
```

首次构建 gem5 时，在独立 Python 环境安装 SCons。如果已有固定版本的 gem5-XSAI，可设置 `AERIAL_GEM5_REPO` 指向其源码目录，脚本会使用该目录下的 `build/RISCV_MATRIX/gem5.opt`。

```bash
python3 -m venv --system-site-packages "$HOME/.venvs/aerial-xsai-open5gs"
source "$HOME/.venvs/aerial-xsai-open5gs/bin/activate"
python3 -m pip install 'scons==4.8.1'
```

## 下载和运行

```bash
git clone https://github.com/feeasolfnj/aerial-xsai.git "$HOME/aerial-xsai"
cd "$HOME/aerial-xsai"
bash integration/open5gs/reproduce.sh
```

脚本从公开上游检出固定版本的 Aerial、OAI、SIMDe、ASN.1 编译器、Open5GS 和 gem5-XSAI，只拉取用到的 Aerial LFS 系数文件。它校验并在工作目录解包 CUDA 编译头文件和 RISC-V Nettle。基带以 RV64 CPU 程序运行，宿主机可以没有 NVIDIA 显卡。构建 Open5GS 时使用 3600 秒的实验 NAS 定时器，外层运行上限默认 9900 秒。

工作目录默认为 `$HOME/aerial-xsai-open5gs-repro`。只编译可用 `prepare`，使用该提交的现有构建重新运行可用 `run`。更换检出版本或重试未完成的构建时，可通过 `XSAI_REPRO_LAB` 选一个新目录。默认编译并发度为 8，内存紧张时可设置 `XSAI_BUILD_JOBS=4`。

```bash
bash integration/open5gs/reproduce.sh prepare
bash integration/open5gs/reproduce.sh run
```

## 看进度和确认结果

启动命令显示 `Simulation output` 后，可以在第二个终端查看时隙进度。

```bash
lab=${XSAI_REPRO_LAB:-$HOME/aerial-xsai-open5gs-repro}
run=$(cat "$lab/latest-run.path")
tail -F "$run/phy.log"
```

脚本结束后读取 `$run/verification.log`。核验包括 SSB、SIB1 和 Msg2 的真实 IQ、Msg3 与 Msg4 的 CRC 和 HARQ、Open5GS 注册、PDU Session、RRC 重配置以及 N3 和 N6 的双向流量。已验证的一轮，从 100.0 到 120.5 共 406 个连续时隙，模拟 UE 收到 Echo Reply 和 UDP 回复 `NET-OK`。

```bash
grep -E 'SCF_NATIVE_BOOTSTRAP_VERIFIED|SCF_NATIVE_REGISTRATION_VERIFIED|SCF_NATIVE_RECONFIGURATION_VERIFIED|OPEN5GS_CAPTURE_PASS|SCF_NATIVE_DATA_VERIFIED' \
  "$run/verification.log"

# 重新核验本次运行的实际输出和抓包。
cd "$HOME/aerial-xsai"
bash integration/open5gs/reproduce.sh verify "$run" "$lab/native-auth"
```

联跑失败时，先看 `$(dirname "$run")/runner.log` 和 `$run/phy.log`。每个 gem5 阶段保留 `command.txt`、`simulator.log` 和 `program.out`。NVIPC 记录和 Open5GS 抓包分别保存在 `fapi.bin` 和 `core.pcap`。本用例面向模拟射频和功能验证。
