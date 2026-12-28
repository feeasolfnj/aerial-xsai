/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include "fapi.hpp"
#include "rrc_wire.h"

#include <optional>

namespace aerial::offline::access {
#ifdef AERIAL_SCF_NAS
inline constexpr SlotId SsbSlot{1016, 0}, SibSlot{1016, 1}, PrachSlot{1016, 9};
inline constexpr SlotId RarSlot{1017, 0}, Msg3Slot{1017, 6}, Msg4Slot{1018, 1}, AckSlot{1018, 6};
#else
inline constexpr SlotId SsbSlot{1022, 0}, SibSlot{1022, 1}, PrachSlot{1022, 9};
inline constexpr SlotId RarSlot{1023, 0}, Msg3Slot{1023, 6}, Msg4Slot{0, 1}, AckSlot{0, 6};
#endif
inline constexpr unsigned Pci = 41, Preamble = 17, SiRnti = 65535;
inline constexpr uint16_t TcRnti = 1234;
inline constexpr xsai_rach_config Cell{157, 0, 7, 0, 5, 15, 3};
inline constexpr unsigned PrachTones = 144, PrachRepetitions = 12;
using PrachIq = std::array<IQ, PrachTones * PrachRepetitions>;
using ContentionId = std::array<uint8_t, 6>;
struct PreambleReport { unsigned index, ta, power; };

unsigned ra_rnti(SlotId occasion);
std::vector<uint32_t> broadcast_ssb(SlotId at);
bool broadcast_mib_iq(SlotId at, uint32_t mib, unsigned kssb, unsigned pci, uint64_t &packets);
std::vector<uint32_t> broadcast_data(CpuPhy &phy, SlotId at, unsigned rnti, DlPayload &tb);
PrachIq short_prach(const xsai_rach_config &cfg, unsigned preamble);
std::optional<PreambleReport> detect_preamble(const xsai_rach_config &cfg, const PrachIq &iq);
DlPayload sib1();
DlPayload rar(unsigned preamble, unsigned ta, uint16_t temporary_rnti);
std::optional<ContentionId> read_msg3(const Decoded<UlPayload> &tb);
DlPayload msg4(const ContentionId &identity);

class Mac {
public:
    std::optional<DlPayload> receive(SlotId at, const fapi::Batch &messages);
private:
    bool sent_rar_ = false, sent_setup_ = false;
};

class Ue {
public:
    bool downlink(SimulatedUe &phy, const SimulatedRu &ru, SlotId at, const std::vector<uint32_t> &grid);
    std::optional<PrachIq> prach(SlotId at);
    std::optional<decltype(Buffers::iq)> msg3(SimulatedUe &phy, const SimulatedRu &ru, SlotId at);
    std::optional<decltype(Buffers::iq)> ack(const SimulatedRu &ru, SlotId at);
    bool established() const { return state_ == State::connected; }

private:
    enum class State { searching, have_mib, have_sib, sent_prach, have_rar, sent_msg3, have_msg4, connected };
    State state_ = State::searching;
    xsai_rach_config config_{};
    unsigned pci_ = 0, rapid_ = 0, ra_rnti_ = 0, temporary_rnti_ = 0;
    SlotId msg3_at_{}, ack_at_{};
    ContentionId identity_{};
};
} // namespace aerial::offline::access
