/* SPDX-License-Identifier: Apache-2.0 */
#include <nv_ipc.h>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

// This is the factory called by NVIDIA's generic NVIPC dispatcher in UDP mode.
extern "C" nv_ipc_t *create_udp_nv_ipc_interface(const nv_ipc_config_t *);

namespace {
constexpr unsigned ControlCapacity = 256, DataCapacity = 2048;

struct BoundSocket {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    int port()
    {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof(address);
        if (fd < 0 || bind(fd, reinterpret_cast<sockaddr *>(&address), size)
            || getsockname(fd, reinterpret_cast<sockaddr *>(&address), &size))
            throw std::runtime_error("Could not allocate a local UDP port");
        return ntohs(address.sin_port);
    }
    ~BoundSocket() { if (fd >= 0) close(fd); }
};

using Endpoint = std::unique_ptr<nv_ipc_t, void (*)(nv_ipc_t *)>;
Endpoint endpoint(int local, int remote, nv_ipc_module_t role)
{
    nv_ipc_config_t config{};
    config.module_type = role;
    config.ipc_transport = NV_IPC_TRANSPORT_UDP;
    auto &udp = config.transport_config.udp;
    udp.local_port = local;
    udp.remote_port = remote;
    std::strcpy(udp.local_addr, "127.0.0.1");
    std::strcpy(udp.remote_addr, "127.0.0.1");
    udp.msg_buf_size = ControlCapacity;
    udp.data_buf_size = DataCapacity;
    Endpoint result(create_udp_nv_ipc_interface(&config), [](nv_ipc_t *ipc) { ipc->ipc_destroy(ipc); });
    if (!result)
        throw std::runtime_error("Could not create NVIDIA NVIPC UDP endpoint");
    return result;
}

void forward(nv_ipc_t *src, nv_ipc_t *dst, const std::vector<char> &body, const std::vector<char> &payload)
{
    nv_ipc_msg_t message{};
    message.msg_len = body.size();
    message.data_len = payload.size();
    if (src->tx_allocate(src, &message, 0) < 0)
        throw std::runtime_error("NVIPC TX allocation failed");
    std::memset(message.msg_buf, 0, ControlCapacity);
    std::memcpy(message.msg_buf, body.data(), body.size());
    if (!payload.empty())
        std::memcpy(message.data_buf, payload.data(), payload.size());
    if (src->tx_send_msg(src, &message) < 0)
        throw std::runtime_error("NVIPC TX failed");

    nv_ipc_msg_t received{};
    for (unsigned attempt = 0; attempt < 500; ++attempt) {
        if (dst->rx_recv_msg(dst, &received) == 0) {
            const bool exact = received.msg_len == ControlCapacity && received.data_len == int(payload.size())
                && std::memcmp(received.msg_buf, body.data(), body.size()) == 0
                && (payload.empty() || std::memcmp(received.data_buf, payload.data(), payload.size()) == 0);
            dst->rx_release(dst, &received);
            if (!exact)
                throw std::runtime_error("SCF control or transport block changed in NVIPC");
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    throw std::runtime_error("NVIPC RX timed out");
}
} // namespace

int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    try {
        std::ifstream trace(argv[1], std::ios::binary);
        if (!trace)
            throw std::runtime_error("Cannot open SCF trace");
        int mac_port, phy_port;
        {
            BoundSocket mac, phy;
            mac_port = mac.port();
            phy_port = phy.port();
        }
        auto mac = endpoint(mac_port, phy_port, NV_IPC_MODULE_MAC);
        auto phy = endpoint(phy_port, mac_port, NV_IPC_MODULE_PHY);
        std::map<unsigned, unsigned> counts;
        unsigned bytes = 0;
        for (int direction; (direction = trace.get()) != EOF;) {
            std::array<uint32_t, 2> sizes;
            if (direction > 1 || !trace.read(reinterpret_cast<char *>(sizes.data()), sizeof(sizes))
                || sizes[0] < 8 || sizes[0] > ControlCapacity || sizes[1] > DataCapacity)
                throw std::runtime_error("Invalid SCF trace entry");
            std::vector<char> control(sizes[0]), data(sizes[1]);
            if (!trace.read(control.data(), control.size()) || !trace.read(data.data(), data.size()))
                throw std::runtime_error("Truncated SCF trace entry");
            const auto kind = uint8_t(control[2]) | (uint8_t(control[3]) << 8);
            forward(direction == 0 ? mac.get() : phy.get(), direction == 0 ? phy.get() : mac.get(), control, data);
            ++counts[kind];
            bytes += data.size();
        }
        for (const auto &[kind, count] : counts)
            std::printf("SCF_NVIPC msg=0x%02x exact=%u\n", kind, count);
        if (!counts[0x82] || !counts[0x84] || !counts[0x85] || !counts[0x86] || !counts[0x87] || !bytes)
            throw std::runtime_error("Incomplete SCF trace for NVIPC replay");
        std::printf("XSAI_SCF_NVIPC_PASS data_bytes=%u\n", bytes);
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
