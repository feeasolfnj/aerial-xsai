/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "nas.hpp"

namespace aerial::offline::userplane {
inline constexpr unsigned Lcid = 4, IpBytes = 34, TunnelBytes = 16 + IpBytes;
inline constexpr uint32_t UlTeid = 0x10010001, DlTeid = 0x10010002;
using Tunnel = std::array<uint8_t, TunnelBytes>;

std::optional<nas::Bytes> read_tunnel(const Tunnel &packet, bool downlink, const nas::Session &session);
std::optional<Tunnel> tunnel(std::span<const uint8_t> ip, bool downlink, const nas::Session &session);
std::optional<nas::Bytes> reply_to_downlink(std::span<const uint8_t> ip, const nas::Session &session);

class Upf {
public:
    explicit Upf(const nas::Session &session) : session_(session) {}
    std::optional<Tunnel> downlink();
    bool uplink(const Tunnel &packet);
    bool delivered() const { return delivered_; }
private:
    nas::Session session_;
    bool sent_ = false, delivered_ = false;
};
}
