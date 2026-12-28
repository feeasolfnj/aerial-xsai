/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include "../../notebook/pusch_rx.hpp"
#include "../../pdsch/tx.hpp"
#include "fronthaul-iq.hpp"
#include <cuphy_api.h>
#include <vector>

namespace aerial::offline {

struct SlotId {
    unsigned frame, slot;
    unsigned index() const { return frame * 20 + slot; }
    bool operator==(const SlotId &) const = default;
};

using DlPayload = std::array<uint8_t, pdsch::PayloadBytes>;
using UlPayload = std::array<uint8_t, A / 8>;

struct UlGrant {
    uint32_t handle;
    uint16_t rnti;
    uint8_t harq, rv, ndi;
    uint16_t data_id = 0, dmrs_id = 41;
    uint8_t scid = 0;
};

template<class Payload>
struct Decoded {
    Payload payload{};
    uint32_t crc = UINT32_MAX;
};

class CpuPhy {
public:
    CpuPhy() = default;
    ~CpuPhy();
    CpuPhy(const CpuPhy &) = delete;
    CpuPhy &operator=(const CpuPhy &) = delete;

    void start(const char *rx_assets, const char *tx_tables);
    std::vector<uint32_t> downlink(const pdsch::Config &config, DlPayload &payload) const;
    Decoded<UlPayload> uplink(SlotId at, const UlGrant &grant, const decltype(Buffers::iq) &samples) const;

private:
    cuphyPdschTxHndl_t tx_{};
    cuphyPuschRxHndl_t rx_{};
    cuphyTensorDescriptor_t dl_grid_{};
    cuphyTensorDescriptor_t ul_grid_{};
};

class SimulatedUe {
public:
    SimulatedUe(const std::string &rx_assets, const std::filesystem::path &tx_tables);
    Decoded<DlPayload> downlink(const pdsch::Config &config, const std::vector<IQ> &grid) const;
    std::vector<IQ> uplink(SlotId at, unsigned rv, const UlPayload &payload, uint16_t rnti = 1234);
    std::vector<IQ> uplink(SlotId at, unsigned rv, const UlPayload &payload, PuschScrambling scrambling);
private:
    Buffers ul_{};
    pdsch::Tables dl_tables_;
};

class SimulatedRu {
public:
    std::vector<IQ> downlink(SlotId at, const std::vector<uint32_t> &grid) const;
    decltype(Buffers::iq) uplink(SlotId at, const std::vector<IQ> &wave) const;
    uint64_t iq_packets(IqDirection direction) const { return fronthaul_.packets(direction); }

private:
    mutable FronthaulIq fronthaul_;
};

inline constexpr unsigned DlTones = 600;
inline constexpr unsigned DlFft = 2048;
inline constexpr unsigned UlFft = 128;
std::vector<uint32_t> cyclic_prefix(unsigned fft_size);

} // namespace aerial::offline
