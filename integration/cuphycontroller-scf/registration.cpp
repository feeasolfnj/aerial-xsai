/* SPDX-License-Identifier: Apache-2.0 */
#include "registration.hpp"
#include "access.hpp"
#include "rrc_wire.h"

#include <algorithm>

namespace aerial::offline::registration {
namespace {
constexpr unsigned Transaction = 2, Srb1 = 1, PaddingLcid = 0x3f, MaxSdu = 1024;
constexpr unsigned SnMask = 4095;

pdsch::Config downlink_config(SlotId at)
{
    return {at.slot, dci::DlStart, dci::DlDmrs, access::Pci, 0, access::TcRnti, access::Pci, 1.f, 1.f, false};
}

bool queue_rrc(BearerTx &tx, xsai_nas_rrc_kind kind, const Bytes &pdu)
{
    std::array<uint8_t, MaxSdu> rrc;
    const auto encoded = xsai_rrc_nas_encode(kind, Transaction, pdu.data(), pdu.size(), rrc.data(), rrc.size());
    return encoded && tx.enqueue(std::span(rrc).first(encoded));
}

std::optional<Bytes> unpack_rrc(xsai_nas_rrc_kind kind, const Bytes &rrc)
{
    Bytes data(MaxSdu);
    const auto decoded = xsai_rrc_nas_decode(kind, Transaction, rrc.data(), rrc.size(), data.data(), data.size());
    if (!decoded)
        return std::nullopt;
    data.resize(decoded);
    return data;
}
}

UlGrant grant(SlotId at)
{
    const unsigned index = (at.frame + 1024 - FirstFrame) % 1024 * 4 + at.slot - K2;
    return {0x4000u + index, access::TcRnti, uint8_t(index % 16), 0, 1};
}

std::vector<uint32_t> downlink(CpuPhy &phy, SlotId at, DlPayload *payload, bool uplink_grant)
{
    auto grid = payload ? phy.downlink(downlink_config(at), *payload) : std::vector<uint32_t>(2 * pdsch::GridSamples);
    if (payload)
        dci::transmit(at, dci::downlink(0, access::TcRnti), access::TcRnti, grid);
    if (uplink_grant) {
        const SlotId future{at.frame, at.slot + K2};
        dci::transmit(at, dci::uplink(0, grant(future), access::TcRnti), access::TcRnti, grid);
    }
    return grid;
}

std::optional<DlPayload> receive_downlink(SimulatedUe &phy, const SimulatedRu &ru, SlotId at,
                                           const std::vector<uint32_t> &grid)
{
    const auto iq = ru.downlink(at, grid);
    if (!dci::receive(at, dci::DlCce, access::TcRnti, iq).grant)
        return std::nullopt;
    const auto result = phy.downlink(downlink_config(at), iq);
    return result.crc ? std::nullopt : std::optional(result.payload);
}

bool receive_grant(const SimulatedRu &ru, SlotId at, const std::vector<uint32_t> &grid)
{
    const auto grant = dci::receive(at, dci::UlCce, access::TcRnti, ru.downlink(at, grid)).grant;
    return grant && !grant->downlink && grant->k == K2
        && grant->harq == registration::grant({at.frame, at.slot + K2}).harq;
}

bool BearerTx::enqueue(std::span<const uint8_t> sdu)
{
    if (pending() || sdu.empty() || sdu.size() > MaxSdu)
        return false;
    // The SRB PDCP header precedes the RRC SDU. The 4-byte MAC-I is zero
    // before access-stratum security activation. NAS integrity is separate.
    data_ = {uint8_t((lcid_ == Srb1 ? 0 : 0x80) | (sn_ >> 8)), uint8_t(sn_)};
    data_.insert(data_.end(), sdu.begin(), sdu.end());
    if (lcid_ == Srb1)
        data_.insert(data_.end(), 4, 0);
    return true;
}

bool BearerTx::enqueue_protected_srb(std::span<const uint8_t> pdu)
{
    if (pending() || lcid_ != Srb1 || pdu.size() < 7 || pdu.size() > MaxSdu + 6 ||
        pdu[0] != (sn_ >> 8) || pdu[1] != uint8_t(sn_))
        return false;
    data_.assign(pdu.begin(), pdu.end());
    return true;
}

bool BearerTx::take(std::span<uint8_t> tb)
{
    if (!pending() || tb.size() < 7)
        return false;
    const unsigned header = offset_ ? 4 : 2;
    const unsigned remaining = data_.size() - offset_;
    const unsigned mac = tb.size() > 257 && remaining + header > 255 ? 3 : 2;
    const unsigned count = std::min<unsigned>(remaining, std::min<size_t>(mac == 3 ? 65535 : 255, tb.size() - mac) - header);
    const bool last = count == remaining;
    const unsigned si = offset_ ? (last ? 2 : 3) : (last ? 0 : 1);
    std::ranges::fill(tb, 0);
    tb[0] = lcid_ | (mac == 3 ? 0x40 : 0);
    if (mac == 3)
        tb[1] = (header + count) >> 8;
    tb[mac - 1] = header + count;
    tb[mac] = 0x80 | si << 4 | (sn_ >> 8);
    tb[mac + 1] = sn_;
    if (offset_) {
        tb[mac + 2] = offset_ >> 8;
        tb[mac + 3] = offset_;
    }
    std::copy_n(data_.begin() + offset_, count, tb.begin() + mac + header);
    if (mac + header + count < tb.size())
        tb[mac + header + count] = PaddingLcid;
    if (last) {
        data_.clear();
        offset_ = 0;
        sn_ = (sn_ + 1) & SnMask;
    } else {
        offset_ += count;
    }
    return true;
}

std::optional<Bytes> BearerRx::receive(std::span<const uint8_t> tb)
{
    if (tb.size() < 5 || (tb[0] & 0xbf) != lcid_)
        return std::nullopt;
    const unsigned mac = tb[0] & 0x40 ? 3 : 2;
    const unsigned length = mac == 3 ? (unsigned(tb[1]) << 8 | tb[2]) : tb[1];
    if (length < 3 || mac + length > tb.size())
        return std::nullopt;
    const auto padding = tb.subspan(mac + length);
    if (!padding.empty() && padding[0] != PaddingLcid)
        return std::nullopt;
    return receive_rlc(lcid_, tb.subspan(mac, length));
}

std::optional<Bytes> BearerRx::receive_rlc(unsigned lcid, std::span<const uint8_t> pdu)
{
    if (lcid != lcid_ || pdu.size() < 3)
        return std::nullopt;
    const unsigned si = (pdu[0] >> 4) & 3, seq = (pdu[0] & 15) << 8 | pdu[1];
    if (!(pdu[0] & 0x80) || seq != sn_ || ((si < 2) != data_.empty()))
        return std::nullopt;
    const unsigned header = si >= 2 ? 4 : 2;
    const unsigned mac_i_size = lcid_ == Srb1 ? 4 : 0;
    if (pdu.size() <= header || data_.size() + pdu.size() - header > MaxSdu + 2 + mac_i_size)
        return std::nullopt;
    if (si >= 2 && unsigned(pdu[2] << 8 | pdu[3]) != data_.size())
        return std::nullopt;
    data_.insert(data_.end(), pdu.begin() + header, pdu.end());
    if (si == 1 || si == 3)
        return Bytes{};
    if (data_.size() < 3 + mac_i_size || data_[0] != ((lcid_ == Srb1 ? 0 : 0x80) | (sn_ >> 8))
        || data_[1] != uint8_t(sn_)
        || !std::ranges::all_of(std::span(data_).last(mac_i_size), [](uint8_t value) { return value == 0; }))
        return std::nullopt;
    Bytes sdu(data_.begin() + 2, data_.end() - mac_i_size);
    data_.clear();
    sn_ = (sn_ + 1) & SnMask;
    return sdu;
}

bool Ue::start() { return queue_rrc(tx_, xsai_setup_complete, nas_.start()); }

bool Ue::on_downlink(SimulatedUe &phy, const SimulatedRu &ru, SlotId at, const std::vector<uint32_t> &grid)
{
    const auto iq = ru.downlink(at, grid);
    const auto ul = dci::receive(at, dci::UlCce, access::TcRnti, iq);
    const auto dl = dci::receive(at, dci::DlCce, access::TcRnti, iq);
    if (!ul.grant || ul.grant->downlink || ul.grant->k != K2)
        return false;
#ifdef AERIAL_SCF_IP
    if (at.frame == RequestFrame && at.slot == 0
        && (!ready() || !queue_rrc(tx_, xsai_ul_information, nas_.request_session())))
        return false;
#endif
    if (dl.grant) {
        const auto decoded = phy.downlink(downlink_config(at), iq);
        if (decoded.crc)
            return false;
#ifdef AERIAL_SCF_IP
        if (at.frame == IpFrame) {
            const auto packet = drb_rx_.receive(decoded.payload);
            if (!session_ || !packet || packet->size() != userplane::IpBytes + 1 || packet->front() != session_->qfi)
                return false;
            const auto reply = userplane::reply_to_downlink(std::span(*packet).subspan(1), *session_);
            if (!reply)
                return false;
            Bytes sdu{uint8_t(0x80 | session_->qfi)};
            sdu.insert(sdu.end(), reply->begin(), reply->end());
            ip_delivered_ = drb_tx_.enqueue(sdu);
            if (!ip_delivered_)
                return false;
        } else
#endif
        {
            const auto rrc = rx_.receive(decoded.payload);
            if (!rrc || rrc->empty())
                return false;
#ifdef AERIAL_SCF_IP
            if (at.frame == ConfigureFrame) {
                std::array<uint8_t, MaxSdu> protected_pdu, complete;
                unsigned session_id = 0, qfi = 0;
                const auto count = xsai_rrc_read_reconfigure(rrc->data(), rrc->size(), &session_id, &qfi,
                                                             protected_pdu.data(), protected_pdu.size());
                session_ = nas_.accept_session(std::span(protected_pdu).first(count));
                const auto length = xsai_rrc_reconfiguration_complete(complete.data(), complete.size());
                if (!session_ || session_->id != session_id || session_->qfi != qfi || !length
                    || !tx_.enqueue(std::span(complete).first(length)))
                    return false;
            } else
#endif
            {
                const auto pdu = unpack_rrc(xsai_dl_information, *rrc);
                const auto reply = pdu ? nas_.receive(*pdu) : std::nullopt;
                if (!reply || !queue_rrc(tx_, xsai_ul_information, *reply))
                    return false;
            }
        }
    } else if (dl.status != dci::Status::absent) {
        return false;
    }
    return grants_.emplace(at.index() + ul.grant->k, ul.grant->harq).second;
}

std::optional<UlIq> Ue::on_uplink(SimulatedUe &phy, const SimulatedRu &ru, SlotId at)
{
    const auto g = grants_.find(at.index());
    if (g == grants_.end() || g->second != grant(at).harq)
        return std::nullopt;
    grants_.erase(g);
    UlPayload tb;
#ifdef AERIAL_SCF_IP
    auto &bearer = at.frame == IpFrame ? drb_tx_ : tx_;
#else
    auto &bearer = tx_;
#endif
    if (!bearer.take(tb))
        return std::nullopt;
    return ru.uplink(at, phy.uplink(at, 0, tb));
}

std::optional<CoreResult> Core::on_fapi(SlotId at, const fapi::Batch &indications)
{
    const auto decoded = fapi::read_uplink(at, grant(at), indications);
    const auto rrc = decoded ? rx_.receive(decoded->payload) : std::nullopt;
    if (!rrc)
        return std::nullopt;
    if (rrc->empty())
        return CoreResult{};
#ifdef AERIAL_SCF_IP
    if (at.frame == ConfigureFrame) {
        if (!awaiting_reconfiguration_ || !xsai_rrc_check_reconfiguration_complete(rrc->data(), rrc->size()))
            return std::nullopt;
        awaiting_reconfiguration_ = false;
        upf_.emplace(session_);
        return CoreResult{1, std::nullopt};
    }
#endif
    const auto nas = unpack_rrc(at.frame == FirstFrame ? xsai_setup_complete : xsai_ul_information, *rrc);
#ifdef AERIAL_SCF_IP
    if (at.frame == RequestFrame) {
        const auto reply = nas ? amf_.establish_session(*nas, session_) : std::nullopt;
        if (!reply)
            return std::nullopt;
        std::array<uint8_t, MaxSdu> config;
        const auto length = xsai_rrc_reconfigure(reply->data(), reply->size(), session_.id, session_.qfi,
                                                 config.data(), config.size());
        DlPayload tb;
        if (!length || !tx_.enqueue(std::span(config).first(length)) || !tx_.take(tb) || tx_.pending())
            return std::nullopt;
        awaiting_reconfiguration_ = true;
        return CoreResult{1, tb};
    }
#endif
    const auto reply = nas ? amf_.receive(*nas) : std::nullopt;
    if (!reply)
        return std::nullopt;
    if (reply->empty())
        return CoreResult{1, std::nullopt};
    DlPayload tb;
    if (!queue_rrc(tx_, xsai_dl_information, *reply) || !tx_.take(tb) || tx_.pending())
        return std::nullopt;
    return CoreResult{1, tb};
}
}
