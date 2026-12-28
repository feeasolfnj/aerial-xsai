/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "registration.hpp"

namespace aerial::offline::core_radio {
enum Op : uint32_t { UlSetup = 1, UlNas, DlNas, UlIp, DlIp, Finish, DlSession, UlReconfigured, DlProbe };
inline constexpr unsigned MaxWire = 768, Qfi = 1, SessionId = 5;
using Command = std::array<uint32_t, 3>; // operation, wire length, UL grant count

bool uplink(unsigned op);
bool data(unsigned op);
nas::Bytes encode(unsigned op, std::span<const uint8_t> wire);
nas::Bytes decode(unsigned op, std::span<const uint8_t> sdu);

class Peer {
public:
    ~Peer();
    Command next();
    std::span<const uint8_t> downlink_wire() const { return wire_; }
    bool grant(const SimulatedRu &ru, SlotId at, const std::vector<uint32_t> &grid);
    std::optional<registration::UlIq> uplink_iq(SimulatedUe &ue, const SimulatedRu &ru, SlotId at);
    bool downlink_iq(SimulatedUe &ue, const SimulatedRu &ru, SlotId at, const std::vector<uint32_t> &grid);
    bool reply(std::span<const uint8_t> wire);
#ifdef AERIAL_SCF_OAI
    fapi::Batch mac_tick(const fapi::Packet &slot);
    bool mac_command(const xsai_mac_request &request, std::span<const uint8_t> bytes, xsai_mac_ul_sdu *ul);
    bool scheduled_grant(const SimulatedRu &ru, SlotId at, const std::vector<uint32_t> &grid);
    unsigned scheduled_downlink(SimulatedUe &ue, const SimulatedRu &ru, SlotId at, const std::vector<uint32_t> &grid);
    std::optional<registration::UlIq> scheduled_feedback(const SimulatedRu &ru, SlotId at);
    bool release_downlink();
#endif
private:
    int socket_ = -1;
    unsigned op_ = 0;
    nas::Bytes wire_;
    registration::BearerTx srb_tx_, drb_tx_{userplane::Lcid};
    registration::BearerRx srb_rx_, drb_rx_{userplane::Lcid};
    std::map<unsigned, bool> grants_;
#ifdef AERIAL_SCF_OAI
    int mac_socket_ = -1;
    std::map<unsigned, dci::Grant> scheduled_grants_;
    std::map<unsigned, harq::Feedback> feedback_;
    nas::Bytes delivered_;
#endif
};
}
