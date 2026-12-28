/* SPDX-License-Identifier: Apache-2.0 */
#include "userplane.hpp"

#include <algorithm>

namespace aerial::offline::userplane {
namespace {
using View = std::span<const uint8_t>;
using Ip = std::array<uint8_t, IpBytes>;
using Address = std::array<uint8_t, 4>;
using Body = std::array<uint8_t, 6>;
constexpr Address DataNetwork{198, 51, 100, 7};
constexpr unsigned UePort = 51001, ServerPort = 51002;
constexpr Body Challenge{'X', 'S', 'A', 'I', 'I', 'P'};
constexpr unsigned IpHeader = 20, UdpHeader = 8;

unsigned be16(View bytes, size_t offset)
{
    return unsigned(bytes[offset]) << 8 | bytes[offset + 1];
}

void put16(std::span<uint8_t> bytes, size_t offset, unsigned value)
{
    bytes[offset] = value >> 8;
    bytes[offset + 1] = value;
}

unsigned words(View bytes)
{
    unsigned sum = 0;
    for (size_t i = 0; i + 1 < bytes.size(); i += 2)
        sum += be16(bytes, i);
    if (bytes.size() & 1)
        sum += unsigned(bytes.back()) << 8;
    return sum;
}

unsigned checksum(unsigned sum)
{
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return ~sum & 0xffff;
}

unsigned udp_checksum(View ip)
{
    const auto udp = ip.subspan(IpHeader);
    return checksum(words(ip.subspan(12, 8)) + 17 + udp.size() + words(udp));
}

Ip datagram(const Address &source, const Address &destination, unsigned src_port, unsigned dst_port, const Body &body)
{
    Ip ip{};
    ip[0] = 0x45;
    put16(ip, 2, ip.size());
    put16(ip, 4, 1);
    put16(ip, 6, 0x4000);
    ip[8] = 64;
    ip[9] = 17;
    std::ranges::copy(source, ip.begin() + 12);
    std::ranges::copy(destination, ip.begin() + 16);
    put16(ip, 10, checksum(words(View(ip).first(IpHeader))));
    put16(ip, 20, src_port);
    put16(ip, 22, dst_port);
    put16(ip, 24, ip.size() - IpHeader);
    std::ranges::copy(body, ip.begin() + IpHeader + UdpHeader);
    const auto check = udp_checksum(ip);
    put16(ip, 26, check ? check : 0xffff);
    return ip;
}

bool valid_ip(View ip, const Address &ue, bool downlink)
{
    return ip.size() == IpBytes && ip[0] == 0x45 && be16(ip, 2) == ip.size()
        && ip[8] && ip[9] == 17 && !(be16(ip, 6) & 0xbfff)
        && std::ranges::equal(ip.subspan(12, 4), downlink ? DataNetwork : ue)
        && std::ranges::equal(ip.subspan(16, 4), downlink ? ue : DataNetwork)
        && checksum(words(ip.first(IpHeader))) == 0
        && be16(ip, 20) == (downlink ? ServerPort : UePort)
        && be16(ip, 22) == (downlink ? UePort : ServerPort)
        && be16(ip, 24) == ip.size() - IpHeader && be16(ip, 26) && udp_checksum(ip) == 0;
}

std::array<uint8_t, 16> gtpu_header(bool downlink, uint8_t qfi)
{
    const uint32_t teid = downlink ? DlTeid : UlTeid;
    return {0x34, 0xff, 0, TunnelBytes - 8,
            uint8_t(teid >> 24), uint8_t(teid >> 16), uint8_t(teid >> 8), uint8_t(teid),
            0, 0, 0, 0x85, 1, uint8_t(downlink ? 0 : 0x10), qfi, 0};
}
}

std::optional<nas::Bytes> read_tunnel(const Tunnel &packet, bool downlink, const nas::Session &session)
{
    const auto header = gtpu_header(downlink, session.qfi);
    const auto ip = View(packet).subspan(header.size());
    if (!std::ranges::equal(View(packet).first(header.size()), header) || !valid_ip(ip, session.address, downlink))
        return std::nullopt;
    return nas::Bytes(ip.begin(), ip.end());
}

std::optional<Tunnel> tunnel(std::span<const uint8_t> ip, bool downlink, const nas::Session &session)
{
    if (!valid_ip(ip, session.address, downlink))
        return std::nullopt;
    const auto header = gtpu_header(downlink, session.qfi);
    Tunnel out;
    std::ranges::copy(header, out.begin());
    std::ranges::copy(ip, out.begin() + header.size());
    return out;
}

std::optional<nas::Bytes> reply_to_downlink(std::span<const uint8_t> ip, const nas::Session &session)
{
    if (!valid_ip(ip, session.address, true))
        return std::nullopt;
    Body body;
    std::ranges::reverse_copy(ip.subspan(IpHeader + UdpHeader), body.begin());
    const auto reply = datagram(session.address, DataNetwork, UePort, ServerPort, body);
    return nas::Bytes(reply.begin(), reply.end());
}

std::optional<Tunnel> Upf::downlink()
{
    if (sent_)
        return std::nullopt;
    sent_ = true;
    return tunnel(datagram(DataNetwork, session_.address, ServerPort, UePort, Challenge), true, session_);
}

bool Upf::uplink(const Tunnel &packet)
{
    const auto ip = read_tunnel(packet, false, session_);
    Body expected;
    std::ranges::reverse_copy(Challenge, expected.begin());
    if (!sent_ || delivered_ || !ip || !std::ranges::equal(View(*ip).last(expected.size()), expected))
        return false;
    delivered_ = true;
    return true;
}
}
