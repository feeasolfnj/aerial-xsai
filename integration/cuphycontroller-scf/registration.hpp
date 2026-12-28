/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include "fapi.hpp"
#include "nas.hpp"
#ifdef AERIAL_SCF_IP
#include "userplane.hpp"
#endif

#include <map>

namespace aerial::offline::registration {
inline constexpr unsigned FirstFrame = 1019;
inline constexpr std::array<unsigned, 4> Segments{2, 2, 3, 1};
inline constexpr unsigned K2 = 6;
#ifdef AERIAL_SCF_IP
inline constexpr unsigned RequestFrame = 1023, ConfigureFrame = 0, IpFrame = 1;
#endif
using Bytes = nas::Bytes;
using UlIq = decltype(Buffers::iq);

UlGrant grant(SlotId at);
std::vector<uint32_t> downlink(CpuPhy &phy, SlotId at, DlPayload *payload, bool uplink_grant = true);
std::optional<DlPayload> receive_downlink(SimulatedUe &phy, const SimulatedRu &ru, SlotId at,
                                           const std::vector<uint32_t> &grid);
bool receive_grant(const SimulatedRu &ru, SlotId at, const std::vector<uint32_t> &grid);

// One fixed SRB1 data PDU per MAC TB. PDCP uses the 12-bit SRB SN and
// RLC AM uses the 12-bit SN, SI and SO fields with in-order delivery.
class BearerTx {
public:
    explicit BearerTx(uint8_t lcid = 1, unsigned sn = 0) : lcid_(lcid), sn_(sn) {}
    bool enqueue(std::span<const uint8_t> rrc);
    bool enqueue_protected_srb(std::span<const uint8_t> pdu);
    bool take(std::span<uint8_t> tb);
    bool pending() const { return !data_.empty(); }
private:
    uint8_t lcid_;
    unsigned sn_ = 0, offset_ = 0;
    Bytes data_;
};

class BearerRx {
public:
    explicit BearerRx(uint8_t lcid = 1) : lcid_(lcid) {}
    // An empty value is an accepted partial SDU. nullopt is malformed.
    std::optional<Bytes> receive(std::span<const uint8_t> tb);
    std::optional<Bytes> receive_rlc(unsigned lcid, std::span<const uint8_t> pdu);
private:
    uint8_t lcid_;
    unsigned sn_ = 0;
    Bytes data_;
};

class Ue {
public:
    bool start();
    bool on_downlink(SimulatedUe &phy, const SimulatedRu &ru, SlotId at, const std::vector<uint32_t> &grid);
    std::optional<UlIq> on_uplink(SimulatedUe &phy, const SimulatedRu &ru, SlotId at);
    bool ready() const { return nas_.registered() && !tx_.pending() && grants_.empty(); }
#ifdef AERIAL_SCF_IP
    bool ip_delivered() const { return ip_delivered_ && !drb_tx_.pending() && grants_.empty(); }
#endif
private:
    nas::Ue nas_;
    BearerTx tx_;
    BearerRx rx_;
    std::map<unsigned, unsigned> grants_;
#ifdef AERIAL_SCF_IP
    std::optional<nas::Session> session_;
    BearerTx drb_tx_{userplane::Lcid};
    BearerRx drb_rx_{userplane::Lcid};
    bool ip_delivered_ = false;
#endif
};

struct CoreResult {
    unsigned complete = 0;
    std::optional<DlPayload> reply;
};

class Core {
public:
    std::optional<CoreResult> on_fapi(SlotId at, const fapi::Batch &indications);
    bool ready() const { return amf_.registered(); }
#ifdef AERIAL_SCF_IP
    std::optional<userplane::Tunnel> downlink_ip() { return upf_ ? upf_->downlink() : std::nullopt; }
    bool uplink_ip(const userplane::Tunnel &packet) { return upf_ && upf_->uplink(packet); }
    bool ip_delivered() const { return upf_ && upf_->delivered(); }
#endif
private:
    nas::Amf amf_;
    BearerTx tx_;
    BearerRx rx_;
#ifdef AERIAL_SCF_IP
    nas::Session session_;
    bool awaiting_reconfiguration_ = false;
    std::optional<userplane::Upf> upf_;
#endif
};
}
