/* SPDX-License-Identifier: Apache-2.0 */
/*
 * RV64 reference bridge for the native OAI RFsim gNB and UE. RFsim
 * time-domain IQ and timestamps travel through this guest, with eCPRI IQ Data
 * packets on a local stream between its two transport endpoints.
 */
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <signal.h>
#include <span>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <vector>

namespace {
struct Samples {
    uint32_t count, antennas;
    uint64_t timestamp;
    uint32_t option_value, option_flag;
};
static_assert(std::endian::native == std::endian::little && sizeof(Samples) == 24);

struct Direction {
    uint64_t blocks = 0, samples = 0, packets = 0, end = 0, gaps = 0;
    uint8_t sequence = 0;
};

int checked(int rc, const char *operation)
{
    if (rc < 0)
        throw std::system_error(errno, std::generic_category(), operation);
    return rc;
}

unsigned port(std::string_view value)
{
    unsigned result;
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, result);
    if (parsed.ec != std::errc{} || parsed.ptr != end || !result || result > UINT16_MAX)
        throw std::invalid_argument("Invalid loopback port");
    return result;
}

sockaddr_in loopback(unsigned value)
{
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(value);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return address;
}

int stream()
{
    const int fd = checked(socket(AF_INET, SOCK_STREAM, 0), "socket");
    const int yes = 1;
    checked(setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes)), "TCP_NODELAY");
    return fd;
}

bool read_all(int fd, void *data, size_t size)
{
    auto *next = static_cast<uint8_t *>(data);
    const size_t expected = size;
    while (size) {
        const auto got = read(fd, next, size);
        if (got == 0) {
            if (size != expected)
                throw std::runtime_error("Truncated RFsim IQ block");
            return false;
        }
        checked(got, "read RFsim");
        next += got;
        size -= size_t(got);
    }
    return true;
}

void write_all(int fd, const void *data, size_t size)
{
    auto *next = static_cast<const uint8_t *>(data);
    while (size) {
        const auto wrote = checked(write(fd, next, size), "write RFsim");
        if (!wrote)
            throw std::runtime_error("Zero-length RFsim write");
        next += wrote;
        size -= size_t(wrote);
    }
}

void transport(const std::array<int, 2> &channel, unsigned flow, Direction &state, std::span<uint16_t> iq)
{
    // The RFsim endpoints agree on little-endian Q15 payload words. Keep the
    // eCPRI header in network order and copy the opaque sample payload in bulk.
    constexpr size_t MaxWords = 30000;
    std::array<uint16_t, MaxWords + 4> wire;
    while (!iq.empty()) {
        auto payload = iq.first(std::min(iq.size(), MaxWords));
        std::array<uint16_t, 4> header{htons(0x1000), htons(4 + payload.size_bytes()), htons(flow),
                                       htons(unsigned(state.sequence) << 8 | 0x80)};
        std::memcpy(wire.data(), header.data(), sizeof(header));
        std::memcpy(wire.data() + header.size(), payload.data(), payload.size_bytes());
        write_all(channel[0], wire.data(), sizeof(header) + payload.size_bytes());
        std::array<uint16_t, 4> received;
        if (!read_all(channel[1], received.data(), sizeof(received)) || received != header
            || !read_all(channel[1], payload.data(), payload.size_bytes()))
            throw std::runtime_error("RFsim eCPRI IQ header or payload length mismatch");
        iq = iq.subspan(payload.size());
        ++state.sequence;
        ++state.packets;
    }
}

bool forward(int source, int destination, const std::array<int, 2> &channel, unsigned flow,
             Direction &state, std::vector<uint16_t> &words)
{
    Samples header;
    if (!read_all(source, &header, sizeof(header)))
        return false;
    if (header.count > 65536 || !header.count || !header.antennas || header.antennas > 8)
        throw std::runtime_error("Unsupported RFsim IQ block geometry");
    words.resize(2 * header.count * header.antennas);
    if (!read_all(source, words.data(), words.size() * sizeof(uint16_t)))
        throw std::runtime_error("Missing RFsim IQ samples");
    transport(channel, flow, state, words);
    write_all(destination, &header, sizeof(header));
    write_all(destination, words.data(), words.size() * sizeof(uint16_t));
    // RFsim may omit intervals during TDD switching.
    if (state.blocks && state.end < header.timestamp)
        state.gaps += header.timestamp - state.end;
    state.end = header.timestamp + header.count;
    state.samples += header.count;
    state.blocks++;
    if (state.blocks == 1 || state.blocks % 250 == 0)
        std::printf("XSAI_RFSIM_IQ direction=%s blocks=%llu samples=%llu packets=%llu timestamp=%llu gaps=%llu\n",
                    flow ? "ul" : "dl", static_cast<unsigned long long>(state.blocks),
                    static_cast<unsigned long long>(state.samples), static_cast<unsigned long long>(state.packets),
                    static_cast<unsigned long long>(state.end), static_cast<unsigned long long>(state.gaps));
    return true;
}

int run(unsigned ue_port, unsigned gnb_port, const char *bind_address, bool gem5_se)
{
    auto local = loopback(ue_port);
    const auto remote = loopback(gnb_port);
    if (inet_pton(AF_INET, bind_address, &local.sin_addr) != 1)
        throw std::invalid_argument("Invalid RFsim bind address");
    int ue;
    if (gem5_se) {
        // Host shim accepts the simulated UE. Start SE as an outgoing peer
        // so the guest cannot stall in accept() while OAI boots.
        ue = stream();
        checked(connect(ue, reinterpret_cast<const sockaddr *>(&local), sizeof(local)), "connect UE IQ shim");
        std::puts("XSAI_RFSIM_IQ_BRIDGE_READY");
    } else {
        const int listener = stream();
        checked(bind(listener, reinterpret_cast<const sockaddr *>(&local), sizeof(local)), "bind UE IQ port");
        checked(listen(listener, 1), "listen UE IQ port");
        std::puts("XSAI_RFSIM_IQ_BRIDGE_READY");
        sockaddr_in peer{};
        socklen_t peer_size = sizeof(peer);
        ue = checked(accept(listener, reinterpret_cast<sockaddr *>(&peer), &peer_size), "accept UE IQ");
        close(listener);
    }
    std::puts("XSAI_RFSIM_IQ_BRIDGE_UE_CONNECTED");
    const int gnb = stream();
    checked(connect(gnb, reinterpret_cast<const sockaddr *>(&remote), sizeof(remote)), "connect gNB IQ");
    std::puts("XSAI_RFSIM_IQ_BRIDGE_GNB_CONNECTED");
    std::array<int, 2> channel;
    checked(socketpair(AF_UNIX, SOCK_STREAM, 0, channel.data()), "create local eCPRI IQ channel");
    std::array<pollfd, 2> sockets{{{gnb, POLLIN, 0}, {ue, POLLIN, 0}}};
    std::array<Direction, 2> state;
    std::vector<uint16_t> words;
    for (;;) {
        // This gem5-XSAI fork exposes Linux poll on the legacy RISC-V
        // syscall number. glibc poll normally uses ppoll, which SE lacks.
        constexpr long Gem5Poll = 1068;
        const int ready = gem5_se ? syscall(Gem5Poll, sockets.data(), sockets.size(), -1)
                                   : poll(sockets.data(), sockets.size(), -1);
        checked(ready, "poll RFsim IQ");
        for (unsigned flow = 0; flow < sockets.size(); ++flow)
            if (sockets[flow].revents && !forward(sockets[flow].fd, sockets[1 - flow].fd, channel, flow,
                                                  state[flow], words))
                return state[0].blocks && state[1].blocks ? 0 : 1;
    }
}
} // namespace

int main(int argc, char **argv)
{
    try {
        if (argc < 3 || argc > 5 || (argc == 5 && std::string_view(argv[4]) != "--gem5-se"))
            throw std::invalid_argument("Expected UE_LISTEN_PORT GNB_RFSIM_PORT [BIND_ADDRESS [--gem5-se]]");
        std::setvbuf(stdout, nullptr, _IOLBF, 0);
        signal(SIGPIPE, SIG_IGN);
        return run(port(argv[1]), port(argv[2]), argc >= 4 ? argv[3] : "127.0.0.1", argc == 5);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
