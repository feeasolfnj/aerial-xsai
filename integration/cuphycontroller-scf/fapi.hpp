/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include "dci.hpp"
#include "harq.hpp"

#include <optional>
#ifdef AERIAL_SCF_OAI
#include "../oai-fapi/live-wire.h"
#endif

namespace aerial::offline::fapi {

inline constexpr unsigned SlotsPerFrame = 20, FirstUlSlot = 5, Rnti = 1234;
inline constexpr unsigned LastFrame = 4;
inline constexpr unsigned MaxControlBytes = 256, MaxMessages = 6;

// One SCF PHY API message and its out-of-line TB buffer, as in the Aerial
// adapter. The offline mailbox supplies their transport, not their format.
struct Packet {
    std::vector<uint8_t> control, data;
};
using Batch = std::vector<Packet>;

struct Downlink {
    pdsch::Config config;
    DlPayload payload;
    uint16_t index;
    std::optional<dci::Pdu> pdcch;
};

struct SlotWork {
    std::optional<Downlink> dl;
    std::optional<UlGrant> ul;
    std::optional<dci::Pdu> ul_pdcch;
    std::optional<uint32_t> pucch;
    unsigned rejected = 0;
};

Packet slot_indication(SlotId at);
SlotWork admit(SlotId at, const Batch &requests);
Batch uplink_indications(SlotId at, const UlGrant &grant, const Decoded<UlPayload> &decoded);
Packet harq_indication(SlotId at, uint32_t handle, harq::Feedback value);
#ifdef AERIAL_SCF_OAI
Batch from_oai(SlotId at, const xsai_mac_slot &slot, const DlPayload &tb);
std::optional<SlotId> read_slot(const Packet &packet);
std::optional<harq::Feedback> read_harq(SlotId at, const Packet &packet);
#endif
#ifdef AERIAL_SCF_ACCESS
Packet rach_indication(SlotId at, unsigned pci, unsigned preamble, unsigned ta, unsigned power);
std::optional<std::array<unsigned, 2>> read_rach(SlotId at, unsigned pci, const Batch &messages);
std::optional<Decoded<UlPayload>> read_uplink(SlotId at, const UlGrant &grant, const Batch &messages);
#endif
UlPayload response(const DlPayload &payload);

class Mac {
public:
    Batch schedule(const Packet &slot);
    bool receive(SlotId at, const Batch &indications);
    bool passed() const;

private:
    unsigned next_ = SlotsPerFrame;
    unsigned dl_ = 0, crc_ok_ = 0, crc_failed_ = 0, received_ = 0;
    std::optional<UlGrant> awaiting_;
    std::optional<uint32_t> awaiting_pucch_;
    std::optional<DlPayload> harq_tb_;
    enum class HarqState { idle, awaiting_first, retransmit, awaiting_retry, released };
    HarqState dl_harq_ = HarqState::idle;
    bool receive_harq(SlotId at, const Packet &packet);
    unsigned harq_acks_ = 0, harq_nacks_ = 0;
    UlPayload expected_{};
};

} // namespace aerial::offline::fapi
