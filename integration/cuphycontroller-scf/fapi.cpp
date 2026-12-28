/* SPDX-License-Identifier: Apache-2.0 */
#include "fapi.hpp"

#include <scf_5g_fapi.h>

#include <algorithm>
#include <bit>
#include <stdexcept>
#include <utility>

namespace aerial::offline::fapi {
namespace {
static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(scf_fapi_dl_tti_req_t) == 12);
static_assert(sizeof(scf_fapi_ul_tti_req_t) == 15);
static_assert(sizeof(scf_fapi_tl_t) == 4);

constexpr unsigned NoMeasurement = UINT16_MAX;
constexpr uint16_t WrongCrcRnti = Rnti ^ 1;
constexpr UlGrant FirstUl{0x1001, Rnti, 1, 0, 1};
constexpr UlGrant SecondUl{0x1002, Rnti, 5, 0, 1};
constexpr UlGrant NoDlTbUl{0x1003, Rnti, 9, 0, 1};
constexpr UlGrant InvalidDciUl{0x1004, Rnti, 7, 0, 1};
constexpr unsigned RetryHarq = 8;
constexpr uint32_t HarqHandleBase = 0x2000;

template<class T>
void append(Packet &packet, const T &part)
{
    const auto *raw = reinterpret_cast<const uint8_t *>(&part);
    packet.control.insert(packet.control.end(), raw, raw + sizeof(part));
}

template<class T, class... Parts>
Packet make_packet(unsigned type, SlotId at, T message, const Parts &...parts)
{
    message.msg_hdr = {uint16_t(type), sizeof(T) - sizeof(message.msg_hdr) + (sizeof(parts) + ... + 0)};
    message.sfn = at.frame;
    message.slot = at.slot;
    Packet packet;
    append(packet, scf_fapi_header_t{1, 0});
    append(packet, message);
    (append(packet, parts), ...);
    return packet;
}

class Reader {
public:
    explicit Reader(const Packet &p) : bytes_(p.control) {}

    template<class T>
    T take()
    {
        T part{};
        if (bytes_.size() < sizeof(T)) {
            valid_ = false;
        } else {
            std::memcpy(&part, bytes_.data(), sizeof(T));
            bytes_ = bytes_.subspan(sizeof(T));
        }
        return part;
    }

    template<class T>
    T message(unsigned type)
    {
        const auto prefix = take<scf_fapi_header_t>();
        const auto size = bytes_.size();
        const auto req = take<T>();
        valid_ = valid_ && prefix.message_count == 1 && prefix.handle_id == 0
            && req.msg_hdr.type_id == type && sizeof(req.msg_hdr) + req.msg_hdr.length == size;
        return req;
    }

    bool done() const { return valid_ && bytes_.empty(); }
private:
    std::span<const uint8_t> bytes_;
    bool valid_ = true;
};

uint16_t message_type(const Packet &p)
{
    Reader reader(p);
    reader.take<scf_fapi_header_t>();
    return reader.take<scf_fapi_body_header_t>().type_id;
}

template<class T>
bool for_slot(const T &msg, SlotId at) { return msg.sfn == at.frame && msg.slot == at.slot; }

bool bwp_matches(const scf_fapi_bwp_ts38_213_sec_12_t &bwp, unsigned size)
{
    return bwp.bwp_size == size && bwp.bwp_start == 0 && bwp.scs == 1 && bwp.cyclic_prefix == 0;
}

constexpr unsigned PdcchSize = sizeof(scf_fapi_generic_pdu_info_t) + sizeof(scf_fapi_pdcch_pdu_t)
    + sizeof(scf_fapi_dl_dci_t) + sizeof(scf_fapi_tx_precoding_beamforming_t)
    + sizeof(scf_fapi_pdcch_tx_power_info_t) + sizeof(scf_fapi_pdcch_dci_payload_t) + sizeof(dci::WireBits);

Packet pdcch_parts(const dci::Pdu &control)
{
    const scf_fapi_generic_pdu_info_t hdr{DL_TTI_PDU_TYPE_PDCCH, PdcchSize};
    scf_fapi_pdcch_pdu_t pdu{};
    pdu.bwp = {pdsch::Carrier / 12, 0, 1, 0};
    pdu.duration_sym = 1;
    pdu.freq_domain_resource[0] = 0xff; // Eight contiguous six-RB groups.
    pdu.reg_bundle_size = 6;
    pdu.coreset_type = 1;
    pdu.num_dl_dci = 1;
    const scf_fapi_dl_dci_t bits{control.crc_rnti, dci::ScramblingId, Rnti,
                                uint8_t(control.cce), dci::Aggregation};
    const scf_fapi_tx_precoding_beamforming_t bf{};
    const scf_fapi_pdcch_tx_power_info_t power{0, 1};
    const scf_fapi_pdcch_dci_payload_t payload{dci::PayloadBits};
    Packet body;
    append(body, hdr);
    append(body, pdu);
    append(body, bits);
    append(body, bf);
    append(body, power);
    append(body, payload);
    append(body, control.payload);
    return body;
}

void add_control(Packet &packet, const dci::Pdu &control)
{
    const auto body = pdcch_parts(control);
    packet.control.insert(packet.control.end(), body.control.begin(), body.control.end());
    scf_fapi_body_header_t header;
    auto *raw = packet.control.data() + sizeof(scf_fapi_header_t);
    std::memcpy(&header, raw, sizeof(header));
    header.length += body.control.size();
    std::memcpy(raw, &header, sizeof(header));
}

std::optional<dci::Pdu> read_pdcch(Reader &reader, bool downlink)
{
    const auto hdr = reader.take<scf_fapi_generic_pdu_info_t>();
    const auto pdu = reader.take<scf_fapi_pdcch_pdu_t>();
    const auto bits = reader.take<scf_fapi_dl_dci_t>();
    const auto bf = reader.take<scf_fapi_tx_precoding_beamforming_t>();
    const auto power = reader.take<scf_fapi_pdcch_tx_power_info_t>();
    const auto size = reader.take<scf_fapi_pdcch_dci_payload_t>();
    const auto payload = reader.take<dci::WireBits>();
    constexpr uint8_t frequency[]{0xff, 0, 0, 0, 0, 0};
    const auto grant = dci::parse(payload);
    if (!reader.done() || hdr.pdu_type != DL_TTI_PDU_TYPE_PDCCH || hdr.pdu_size != PdcchSize
        || !bwp_matches(pdu.bwp, pdsch::Carrier / 12) || pdu.start_sym_index || pdu.duration_sym != 1
        || std::memcmp(pdu.freq_domain_resource, frequency, sizeof(frequency)) || pdu.cce_reg_mapping_type
        || pdu.reg_bundle_size != 6 || pdu.interleaver_size || pdu.coreset_type != 1 || pdu.shift_index
        || pdu.precoder_granularity || pdu.num_dl_dci != 1
        || !bits.rnti || bits.scrambling_id != dci::ScramblingId || bits.scrambling_rnti != Rnti
        || bits.cce_index != (downlink ? dci::DlCce : dci::UlCce) || bits.aggregation_level != dci::Aggregation
        || bf.num_prgs || bf.prg_size || bf.dig_bf_interfaces || power.beta_pdcch_1_0 || power.power_control_offset_ss != 1
        || size.payload_size_bits != dci::PayloadBits || (payload.back() & 0x7f) || !grant || grant->downlink != downlink)
        return std::nullopt;
    return dci::Pdu{payload, bits.rnti, bits.cce_index};
}

Packet ul_dci_request(SlotId at, const dci::Pdu &control)
{
    scf_fapi_ul_dci_t req{};
    req.num_pdus = 1;
    auto packet = make_packet(SCF_FAPI_UL_DCI_REQUEST, at, req);
    add_control(packet, control);
    return packet;
}

std::optional<dci::Pdu> read_ul_dci(const Packet &packet, SlotId at)
{
    Reader reader(packet);
    const auto req = reader.message<scf_fapi_ul_dci_t>(SCF_FAPI_UL_DCI_REQUEST);
    if (!packet.data.empty() || !for_slot(req, at) || at.slot >= FirstUlSlot || req.num_pdus != 1)
        return std::nullopt;
    return read_pdcch(reader, false);
}

Packet dl_request(SlotId at, uint16_t index, std::optional<dci::Pdu> control = std::nullopt)
{
    scf_fapi_dl_tti_req_t req{};
    req.num_pdus = control ? 2 : 1;
    scf_fapi_pdsch_pdu_t pdu{0, Rnti, index, {pdsch::Carrier / 12, 0, 1, 0}, 1};
    const auto decoded = control ? dci::parse(control->payload) : std::nullopt;
    scf_fapi_pdsch_codeword_t cw{5530, 4, 14, 0, uint8_t(decoded ? decoded->rv : 0), pdsch::PayloadBytes};
    scf_fapi_pdsch_pdu_end_t tail{};
    tail.data_scrambling_id = dci::ScramblingId;
    tail.num_of_layers = 1;
    tail.dl_dmrs_sym_pos = dci::DlDmrs;
    tail.dl_dmrs_scrambling_id = dci::ScramblingId;
    tail.num_dmrs_cdm_grps_no_data = 1;
    tail.dmrs_ports = 1;
    tail.resource_alloc = 1;
    tail.rb_size = DlTones / 12;
    tail.start_sym_index = dci::DlStart;
    tail.num_symbols = 13;
    scf_fapi_tx_precoding_beamforming_t bf{};
    scf_fapi_tx_power_info_t power{8, 1};
    scf_fapi_generic_pdu_info_t hdr{DL_TTI_PDU_TYPE_PDSCH,
        sizeof(hdr) + sizeof(pdu) + sizeof(cw) + sizeof(tail) + sizeof(bf) + sizeof(power)};
    auto packet = make_packet(SCF_FAPI_DL_TTI_REQUEST, at, req, hdr, pdu, cw, tail, bf, power);
    if (control)
        add_control(packet, *control);
    return packet;
}

DlPayload make_payload(unsigned sequence)
{
    DlPayload data;
    uint32_t state = 0x5b84b7c1u ^ sequence;
    for (auto &byte : data) {
        state = state * 1664525u + 1013904223u;
        byte = state >> 24;
    }
    return data;
}

Packet tx_request(SlotId at, uint16_t index, const DlPayload &payload)
{
    scf_fapi_tx_data_req_t req{};
    req.num_pdus = 1;
    scf_fapi_tl_t tl{SCF_TX_DATA_OFFSET, pdsch::PayloadBytes};
    scf_fapi_tx_data_pdu_info_t pdu{sizeof(pdu) + sizeof(tl) + sizeof(uint32_t), index, 1};
    auto p = make_packet(SCF_FAPI_TX_DATA_REQUEST, at, req, pdu, tl, uint32_t{0});
    p.data.assign(payload.begin(), payload.end());
    return p;
}

Packet ul_request(SlotId at, const UlGrant &grant)
{
    scf_fapi_ul_tti_req_t req{};
    req.num_pdus = req.num_ulsch = 1;
    scf_fapi_pusch_pdu_t pdu{};
    pdu.pdu_bitmap = 1;
    pdu.rnti = grant.rnti;
    pdu.handle = grant.handle;
    pdu.bwp = {RB, 0, 1, 0};
    pdu.target_code_rate = RATE10;
    pdu.qam_mod_order = QM;
    pdu.mcs_index = MCS;
    pdu.transform_precoding = 1;
    pdu.num_of_layers = 1;
    pdu.ul_dmrs_sym_pos = 4;
    pdu.ul_dmrs_scrambling_id = 41;
    pdu.num_dmrs_cdm_groups_no_data = 2;
    pdu.dmrs_ports = 1;
    pdu.resource_alloc = 1;
    pdu.rb_size = RB;
    pdu.tx_direct_current_location = 4095;
    pdu.start_symbol_index = 2;
    pdu.num_of_symbols = 12;
    scf_fapi_pusch_data_t data{grant.rv, grant.harq, grant.ndi, A / 8, 0};
    scf_fapi_rx_beamforming_t bf{};
    scf_fapi_generic_pdu_info_t hdr{UL_TTI_PDU_TYPE_PUSCH, sizeof(hdr) + sizeof(pdu) + sizeof(data) + sizeof(bf)};
    return make_packet(SCF_FAPI_UL_TTI_REQUEST, at, req, hdr, pdu, data, bf);
}

std::optional<Downlink> read_dl(const Packet &packet, SlotId at)
{
    Reader reader(packet);
    const auto req = reader.message<scf_fapi_dl_tti_req_t>(SCF_FAPI_DL_TTI_REQUEST);
    const auto hdr = reader.take<scf_fapi_generic_pdu_info_t>();
    const auto pdu = reader.take<scf_fapi_pdsch_pdu_t>();
    const auto cw = reader.take<scf_fapi_pdsch_codeword_t>();
    const auto tail = reader.take<scf_fapi_pdsch_pdu_end_t>();
    const auto bf = reader.take<scf_fapi_tx_precoding_beamforming_t>();
    const auto power = reader.take<scf_fapi_tx_power_info_t>();
    std::optional<dci::Pdu> pdcch;
    if (req.num_pdus == 2) {
        pdcch = read_pdcch(reader, true);
        if (!pdcch)
            return std::nullopt;
    }
    if (!reader.done() || !packet.data.empty() || !for_slot(req, at) || at.slot >= FirstUlSlot
        || (req.num_pdus != 1 && req.num_pdus != 2) || req.ngroup || hdr.pdu_type != DL_TTI_PDU_TYPE_PDSCH
        || hdr.pdu_size != sizeof(hdr) + sizeof(pdu) + sizeof(cw) + sizeof(tail) + sizeof(bf) + sizeof(power)
        || pdu.pdu_bitmap || pdu.rnti != Rnti || pdu.num_codewords != 1 || !bwp_matches(pdu.bwp, pdsch::Carrier / 12)
        || cw.target_code_rate != 5530 || cw.qam_mod_order != 4 || cw.mcs_index != 14 || cw.mcs_table || cw.rv_index > 3
        || cw.tb_size != pdsch::PayloadBytes || tail.num_of_layers != 1 || tail.transmission_scheme || tail.ref_point
        || tail.dmrs_config_type || tail.sc_id > 1 || tail.num_dmrs_cdm_grps_no_data != 1 || tail.dmrs_ports != 1
        || tail.resource_alloc != 1 || tail.rb_start || tail.rb_size != DlTones / 12 || tail.vrb_to_prb_mapping
        || tail.num_symbols != 13 || tail.start_sym_index != dci::DlStart || tail.dl_dmrs_sym_pos != dci::DlDmrs
        || tail.data_scrambling_id != dci::ScramblingId || tail.dl_dmrs_scrambling_id != dci::ScramblingId || tail.sc_id
        || bf.num_prgs || bf.prg_size || bf.dig_bf_interfaces || power.power_control_offset != 8
        || power.power_control_offset_ss != 1)
        return std::nullopt;

    return Downlink{{at.slot, tail.start_sym_index, tail.dl_dmrs_sym_pos, tail.dl_dmrs_scrambling_id,
                     tail.sc_id, pdu.rnti, tail.data_scrambling_id, 1.f, 1.f, false, cw.rv_index}, {}, pdu.pdu_index, pdcch};
}

std::optional<uint16_t> read_tx(const Packet &packet, SlotId at)
{
    Reader reader(packet);
    const auto req = reader.message<scf_fapi_tx_data_req_t>(SCF_FAPI_TX_DATA_REQUEST);
    const auto pdu = reader.take<scf_fapi_tx_data_pdu_info_t>();
    const auto tl = reader.take<scf_fapi_tl_t>();
    const auto offset = reader.take<uint32_t>();
    if (!reader.done() || !for_slot(req, at) || at.slot >= FirstUlSlot || req.num_pdus != 1
        || pdu.num_tlv != 1 || pdu.pdu_len != sizeof(pdu) + sizeof(tl) + sizeof(offset)
        || tl.tag != SCF_TX_DATA_OFFSET || tl.length != pdsch::PayloadBytes || offset
        || packet.data.size() != pdsch::PayloadBytes)
        return std::nullopt;
    return pdu.pdu_index;
}

std::optional<UlGrant> read_ul(const Packet &packet, SlotId at)
{
    Reader reader(packet);
    const auto req = reader.message<scf_fapi_ul_tti_req_t>(SCF_FAPI_UL_TTI_REQUEST);
    const auto hdr = reader.take<scf_fapi_generic_pdu_info_t>();
    const auto pdu = reader.take<scf_fapi_pusch_pdu_t>();
    const auto data = reader.take<scf_fapi_pusch_data_t>();
    const auto bf = reader.take<scf_fapi_rx_beamforming_t>();
    if (!reader.done() || !packet.data.empty() || !for_slot(req, at) || at.slot < FirstUlSlot
        || req.num_pdus != 1 || req.ngroup || req.rach_present || req.num_ulsch != 1 || req.num_ulcch
        || hdr.pdu_type != UL_TTI_PDU_TYPE_PUSCH || hdr.pdu_size != sizeof(hdr) + sizeof(pdu) + sizeof(data) + sizeof(bf)
        || pdu.pdu_bitmap != 1 || pdu.rnti != Rnti || !bwp_matches(pdu.bwp, RB)
        || pdu.target_code_rate != RATE10 || pdu.qam_mod_order != QM || pdu.mcs_index != MCS || pdu.mcs_table
        || pdu.transform_precoding != 1 || pdu.data_scrambling_id || pdu.num_of_layers != 1
        || pdu.ul_dmrs_sym_pos != 4 || pdu.dmrs_config_type || pdu.ul_dmrs_scrambling_id != 41 || pdu.pusch_identity
        || pdu.scid || pdu.num_dmrs_cdm_groups_no_data != 2 || pdu.dmrs_ports != 1 || pdu.resource_alloc != 1
        || pdu.rb_start || pdu.rb_size != RB || pdu.vrb_to_prb_mapping || pdu.frequency_hopping
        || pdu.tx_direct_current_location != 4095 || pdu.ul_frequency_shift_7p5_khz
        || pdu.start_symbol_index != 2 || pdu.num_of_symbols != 12
        || data.rv_index > 3 || data.harq_process_id >= 16 || data.new_data_indicator > 1 || data.tb_size != A / 8
        || data.num_cb || bf.num_prgs || bf.prg_size || bf.dig_bf_interfaces)
        return std::nullopt;
    return UlGrant{pdu.handle, pdu.rnti, data.harq_process_id, data.rv_index, data.new_data_indicator};
}

Packet pucch_request(SlotId at, uint32_t handle)
{
    scf_fapi_ul_tti_req_t req{};
    req.num_pdus = req.num_ulcch = 1;
    scf_fapi_pucch_pdu_t pdu{};
    pdu.rnti = Rnti;
    pdu.handle = handle;
    pdu.bwp = {RB, 0, 1, 0};
    pdu.format_type = UL_TTI_PUCCH_FORMAT_0;
    pdu.prb_start = harq::Prb;
    pdu.prb_size = 1;
    pdu.start_symbol_index = harq::Symbol;
    pdu.num_of_symbols = 1;
    pdu.hopping_id = harq::HoppingId;
    pdu.initial_cyclic_shift = harq::InitialShift;
    pdu.bit_len_harq = 1;
    const scf_fapi_rx_beamforming_t bf{};
    const scf_fapi_generic_pdu_info_t hdr{UL_TTI_PDU_TYPE_PUCCH, sizeof(hdr) + sizeof(pdu) + sizeof(bf)};
    return make_packet(SCF_FAPI_UL_TTI_REQUEST, at, req, hdr, pdu, bf);
}

std::optional<uint32_t> read_pucch(const Packet &packet, SlotId at)
{
    Reader reader(packet);
    const auto req = reader.message<scf_fapi_ul_tti_req_t>(SCF_FAPI_UL_TTI_REQUEST);
    const auto hdr = reader.take<scf_fapi_generic_pdu_info_t>();
    const auto pdu = reader.take<scf_fapi_pucch_pdu_t>();
    const auto bf = reader.take<scf_fapi_rx_beamforming_t>();
    if (!reader.done() || !packet.data.empty() || !for_slot(req, at) || at.slot < FirstUlSlot
        || req.num_pdus != 1 || req.ngroup || req.rach_present || req.num_ulsch || req.num_ulcch != 1
        || hdr.pdu_type != UL_TTI_PDU_TYPE_PUCCH || hdr.pdu_size != sizeof(hdr) + sizeof(pdu) + sizeof(bf)
        || pdu.rnti != Rnti || !bwp_matches(pdu.bwp, RB) || pdu.format_type != UL_TTI_PUCCH_FORMAT_0
        || pdu.prb_start != harq::Prb || pdu.prb_size != 1 || pdu.start_symbol_index != harq::Symbol
        || pdu.num_of_symbols != 1 || pdu.hopping_id != harq::HoppingId || pdu.initial_cyclic_shift != harq::InitialShift
        || pdu.freq_hop_flag || pdu.group_hop_flag || pdu.seq_hop_flag || pdu.multi_slot_tx_indicator || pdu.pi_2_bpsk
        || pdu.sr_flag || pdu.bit_len_harq != 1 || pdu.bit_len_csi_part_1 || pdu.bit_len_csi_part_2
        || bf.num_prgs || bf.prg_size || bf.dig_bf_interfaces)
        return std::nullopt;
    return pdu.handle;
}
} // namespace

Packet slot_indication(SlotId at)
{
    return make_packet(SCF_FAPI_SLOT_INDICATION, at, scf_fapi_slot_ind_t{});
}

#ifdef AERIAL_SCF_OAI
std::optional<SlotId> read_slot(const Packet &packet)
{
    Reader reader(packet);
    const auto req = reader.message<scf_fapi_slot_ind_t>(SCF_FAPI_SLOT_INDICATION);
    if (!packet.data.empty() || !reader.done() || req.sfn >= 1024 || req.slot >= SlotsPerFrame)
        return std::nullopt;
    return SlotId{req.sfn, req.slot};
}

Batch from_oai(SlotId at, const xsai_mac_slot &slot, const DlPayload &tb)
{
    Batch out;
    if (slot.has_dl) {
        if (!slot.dl_k1 || slot.dl_k1 > 8 || slot.dl_rv > 3 || slot.dl_harq >= 16)
            throw std::runtime_error("Unsupported OAI PDSCH HARQ configuration");
        out.push_back(dl_request(at, slot.dl_index, dci::downlink(slot.dl_harq, Rnti, slot.dl_rv, slot.dl_ndi, slot.dl_k1)));
        out.push_back(tx_request(at, slot.dl_index, tb));
    }
    if (slot.has_grant) {
        if (slot.grant_slot != at.slot + 6 || slot.grant_rv > 3 || slot.grant_harq >= 16)
            throw std::runtime_error("Unsupported OAI UL DCI");
        const UlGrant grant{0, Rnti, uint8_t(slot.grant_harq), uint8_t(slot.grant_rv), uint8_t(slot.grant_ndi)};
        out.push_back(ul_dci_request(at, dci::uplink(0, grant, Rnti)));
    }
    if (slot.has_ul)
        out.push_back(ul_request(at, {slot.ul_handle, Rnti, uint8_t(slot.ul_harq), uint8_t(slot.ul_rv), uint8_t(slot.ul_ndi)}));
    if (slot.has_pucch)
        out.push_back(pucch_request(at, slot.pucch_handle));
    return out;
}

std::optional<harq::Feedback> read_harq(SlotId at, const Packet &packet)
{
    Reader reader(packet);
    const auto ind = reader.message<scf_fapi_uci_ind_t>(SCF_FAPI_UCI_INDICATION);
    const auto hdr = reader.take<scf_fapi_uci_pdu_t>();
    const auto pucch = reader.take<scf_fapi_pucch_format_hdr>();
    const auto info = reader.take<scf_fapi_harq_info_t>();
    const auto value = reader.take<uint8_t>();
    if (!reader.done() || !packet.data.empty() || !for_slot(ind, at) || ind.num_ucis != 1
        || hdr.pdu_type != UCI_IND_PDU_TYPE_PUCCH_FORMAT_0_1 || pucch.rnti != Rnti
        || info.num_harq != 1 || value > uint8_t(harq::Feedback::dtx))
        return std::nullopt;
    return harq::Feedback(value);
}
#endif

SlotWork admit(SlotId at, const Batch &requests)
{
    SlotWork work;
    // Locate the grant first, allowing TX_DATA to precede DL_TTI in the batch.
    for (const auto &packet : requests)
        if (message_type(packet) == SCF_FAPI_DL_TTI_REQUEST) {
            const auto dl = read_dl(packet, at);
            if (dl && !work.dl)
                work.dl = dl;
            else
                ++work.rejected;
        }

    bool has_payload = false;
    for (const auto &packet : requests) {
        switch (message_type(packet)) {
        case SCF_FAPI_TX_DATA_REQUEST: {
            const auto index = read_tx(packet, at);
            if (work.dl && index && *index == work.dl->index && !has_payload) {
                std::copy(packet.data.begin(), packet.data.end(), work.dl->payload.begin());
                has_payload = true;
            } else {
                ++work.rejected;
            }
            break;
        }
        case SCF_FAPI_UL_TTI_REQUEST: {
            const auto ul = read_ul(packet, at);
            const auto pucch = read_pucch(packet, at);
            if (ul && !work.ul && !work.pucch)
                work.ul = ul;
            else if (pucch && !work.ul && !work.pucch)
                work.pucch = pucch;
            else
                ++work.rejected;
            break;
        }
        case SCF_FAPI_UL_DCI_REQUEST: {
            const auto pdcch = read_ul_dci(packet, at);
            if (pdcch && !work.ul_pdcch)
                work.ul_pdcch = pdcch;
            else
                ++work.rejected;
            break;
        }
        case SCF_FAPI_DL_TTI_REQUEST:
            break;
        default:
            ++work.rejected;
        }
    }
    if (work.dl && (!has_payload || !work.dl->pdcch)) {
        work.dl.reset();
        ++work.rejected;
    }
    return work;
}

Packet harq_indication(SlotId at, uint32_t handle, harq::Feedback value)
{
    scf_fapi_uci_ind_t ind{};
    ind.num_ucis = 1;
    const scf_fapi_pucch_format_hdr f0{2, handle, Rnti, 0, UINT8_MAX, NoMeasurement, NoMeasurement};
    const scf_fapi_harq_info_t feedback{1, uint8_t(value == harq::Feedback::dtx)};
    const scf_fapi_uci_pdu_t hdr{UCI_IND_PDU_TYPE_PUCCH_FORMAT_0_1,
                                 sizeof(hdr) + sizeof(f0) + sizeof(feedback) + 1};
    return make_packet(SCF_FAPI_UCI_INDICATION, at, ind, hdr, f0, feedback, uint8_t(value));
}

Batch uplink_indications(SlotId at, const UlGrant &grant, const Decoded<UlPayload> &decoded)
{
    scf_fapi_crc_ind_t crc{};
    crc.num_crcs = 1;
    scf_fapi_crc_info_t status{grant.handle, grant.rnti, grant.harq, uint8_t(decoded.crc != 0), 0};
    scf_fapi_crc_end_info_t measurements{UINT8_MAX, NoMeasurement, NoMeasurement};
    scf_fapi_rx_data_ind_t rx{};
    rx.num_pdus = 1;
    scf_fapi_rx_data_pdu_t data{grant.handle, grant.rnti, grant.harq, decoded.crc ? 0u : uint32_t(decoded.payload.size()),
                               UINT8_MAX, NoMeasurement, NoMeasurement};
    auto received = make_packet(SCF_FAPI_RX_DATA_INDICATION, at, rx, data);
    if (!decoded.crc)
        received.data.assign(decoded.payload.begin(), decoded.payload.end());
    return {make_packet(SCF_FAPI_CRC_INDICATION, at, crc, status, measurements), std::move(received)};
}

#ifdef AERIAL_SCF_ACCESS
Packet rach_indication(SlotId at, unsigned pci, unsigned preamble, unsigned ta, unsigned power)
{
    scf_fapi_rach_ind_t ind{};
    ind.num_pdus = 1;
    scf_fapi_prach_ind_pdu_t pdu{uint16_t(pci), 0, uint8_t(at.slot), 0, UINT8_MAX, UINT8_MAX, 1};
    scf_fapi_prach_preamble_info_t rap{uint8_t(preamble), uint16_t(ta), power};
    return make_packet(SCF_FAPI_RACH_INDICATION, at, ind, pdu, rap);
}

std::optional<std::array<unsigned, 2>> read_rach(SlotId at, unsigned pci, const Batch &messages)
{
    if (messages.size() != 1 || !messages[0].data.empty())
        return std::nullopt;
    Reader reader(messages[0]);
    const auto ind = reader.message<scf_fapi_rach_ind_t>(SCF_FAPI_RACH_INDICATION);
    const auto pdu = reader.take<scf_fapi_prach_ind_pdu_t>();
    const auto rap = reader.take<scf_fapi_prach_preamble_info_t>();
    if (!reader.done() || !for_slot(ind, at) || ind.num_pdus != 1 || pdu.phys_cell_id != pci
        || pdu.slot_index != at.slot || pdu.symbol_index || pdu.freq_index || pdu.num_preamble != 1
        || rap.preamble_index >= 64 || rap.timing_advance > 3846)
        return std::nullopt;
    return std::array<unsigned, 2>{rap.preamble_index, rap.timing_advance};
}

std::optional<Decoded<UlPayload>> read_uplink(SlotId at, const UlGrant &grant, const Batch &messages)
{
    if (messages.size() != 2 || !messages[0].data.empty())
        return std::nullopt;
    Reader crc_reader(messages[0]), rx_reader(messages[1]);
    const auto crc = crc_reader.message<scf_fapi_crc_ind_t>(SCF_FAPI_CRC_INDICATION);
    const auto status = crc_reader.take<scf_fapi_crc_info_t>();
    crc_reader.take<scf_fapi_crc_end_info_t>();
    const auto rx = rx_reader.message<scf_fapi_rx_data_ind_t>(SCF_FAPI_RX_DATA_INDICATION);
    const auto data = rx_reader.take<scf_fapi_rx_data_pdu_t>();
    const auto &payload = messages[1].data;
    if (!crc_reader.done() || !rx_reader.done() || !for_slot(crc, at) || !for_slot(rx, at)
        || crc.num_crcs != 1 || rx.num_pdus != 1 || status.num_cb || status.tb_crc_status
        || status.handle != grant.handle || data.handle != grant.handle || status.harq_id != grant.harq
        || data.harq_id != grant.harq || status.rnti != grant.rnti || data.rnti != grant.rnti
        || data.pdu_len != payload.size() || payload.size() != UlPayload{}.size())
        return std::nullopt;
    Decoded<UlPayload> decoded;
    decoded.crc = 0;
    std::ranges::copy(payload, decoded.payload.begin());
    return decoded;
}
#endif

UlPayload response(const DlPayload &payload)
{
    UlPayload reply;
    for (unsigned i = 0; i < reply.size(); ++i)
        reply[i] = payload[(i * 79) % payload.size()] ^ uint8_t(i + 0x41);
    return reply;
}

Batch Mac::schedule(const Packet &packet)
{
    Reader reader(packet);
    const auto ind = reader.message<scf_fapi_slot_ind_t>(SCF_FAPI_SLOT_INDICATION);
    const SlotId at{ind.sfn, ind.slot};
    if (!reader.done() || !packet.data.empty() || at.slot >= SlotsPerFrame || at.index() != next_
        || awaiting_ || awaiting_pucch_)
        throw std::runtime_error("MAC received an invalid SLOT.indication or a missing UL result");
    ++next_;

    if (at == SlotId{1, 1}) {
        const auto payload = make_payload(1);
        expected_ = response(payload);
        ++dl_;
        auto dl = dl_request(at, 3, dci::downlink(2, Rnti));
        return {tx_request(at, 99, payload), tx_request(at, 3, payload), dl, dl,
                ul_request(at, {0x1000, Rnti, 0, 0, 1}), ul_dci_request(at, dci::uplink(0, FirstUl, Rnti))};
    }
    if (at == SlotId{1, 3})
        return {dl_request(at, 4, dci::downlink(2, Rnti))};
    if (at == SlotId{1, 7}) {
        awaiting_ = FirstUl;
        return {ul_request({1, 6}, *awaiting_), ul_request(at, *awaiting_)};
    }
    // The second transaction is generated only when the first UL CRC and TB
    // have both been received and validated by MAC.
    if (at == SlotId{2, 2} && crc_ok_ == 1 && received_ == 1) {
        const auto payload = make_payload(2);
        expected_ = response(payload);
        ++dl_;
        return {dl_request(at, 8, dci::downlink(4, Rnti)), tx_request(at, 8, payload),
                ul_dci_request(at, dci::uplink(1, SecondUl, Rnti))};
    }
    if (at == SlotId{2, 3} && dl_ == 2)
        return {ul_dci_request(at, dci::uplink(0, InvalidDciUl, WrongCrcRnti))};
    if (at == SlotId{2, 4} && dl_ == 2) {
        ++dl_;
        return {dl_request(at, 11, dci::downlink(6, WrongCrcRnti)), tx_request(at, 11, make_payload(3)),
                ul_dci_request(at, dci::uplink(2, NoDlTbUl, Rnti))};
    }
    if (at == SlotId{2, 9} && dl_ == 3) {
        awaiting_ = InvalidDciUl;
        return {ul_request(at, *awaiting_)};
    }
    if (at == SlotId{2, 10} && dl_ == 3) {
        awaiting_ = SecondUl;
        return {ul_request(at, *awaiting_)};
    }
    if (at == SlotId{2, 14} && crc_ok_ == 2 && received_ == 2) {
        awaiting_ = NoDlTbUl;
        return {ul_request(at, *awaiting_)};
    }
    if (at == SlotId{3, 1} && crc_ok_ == 2) {
        harq_tb_ = make_payload(4);
        dl_harq_ = HarqState::awaiting_first;
        return {dl_request(at, 20, dci::downlink(RetryHarq, Rnti)), tx_request(at, 20, *harq_tb_)};
    }
    if (at == SlotId{4, 1} && dl_harq_ == HarqState::retransmit && harq_tb_) {
        dl_harq_ = HarqState::awaiting_retry;
        return {dl_request(at, 21, dci::downlink(RetryHarq, Rnti)), tx_request(at, 21, *harq_tb_)};
    }
    if (at == SlotId{1, 6} || at == SlotId{2, 7}
        || (at == SlotId{3, 6} && dl_harq_ == HarqState::awaiting_first)
        || (at == SlotId{4, 6} && dl_harq_ == HarqState::awaiting_retry)) {
        awaiting_pucch_ = HarqHandleBase + at.index();
        return {pucch_request(at, *awaiting_pucch_)};
    }
    return {};
}

bool Mac::receive(SlotId at, const Batch &indications)
{
    if (indications.size() == 1 && message_type(indications.front()) == SCF_FAPI_UCI_INDICATION)
        return receive_harq(at, indications.front());
    if (!awaiting_ || at.index() + 1 != next_ || indications.size() != 2)
        return false;
    Reader crc_reader(indications[0]), rx_reader(indications[1]);
    const auto crc = crc_reader.message<scf_fapi_crc_ind_t>(SCF_FAPI_CRC_INDICATION);
    const auto status = crc_reader.take<scf_fapi_crc_info_t>();
    crc_reader.take<scf_fapi_crc_end_info_t>();
    const auto rx = rx_reader.message<scf_fapi_rx_data_ind_t>(SCF_FAPI_RX_DATA_INDICATION);
    const auto data = rx_reader.take<scf_fapi_rx_data_pdu_t>();
    const auto &bytes = indications[1].data;
    const auto &grant = *awaiting_;
    const bool failed = at == SlotId{2, 9} || at == SlotId{2, 14};
    if (!crc_reader.done() || !rx_reader.done() || !for_slot(crc, at) || !for_slot(rx, at)
        || crc.num_crcs != 1 || rx.num_pdus != 1 || status.num_cb || !indications[0].data.empty()
        || status.handle != grant.handle || data.handle != grant.handle || status.harq_id != grant.harq
        || data.harq_id != grant.harq || status.rnti != grant.rnti || data.rnti != grant.rnti
        || status.tb_crc_status != failed || data.pdu_len != bytes.size())
        return false;
    if (failed) {
        if (!bytes.empty())
            return false;
        ++crc_failed_;
    } else {
        if (!std::ranges::equal(bytes, expected_))
            return false;
        ++crc_ok_;
        ++received_;
    }
    awaiting_.reset();
    return true;
}

bool Mac::receive_harq(SlotId at, const Packet &packet)
{
    Reader reader(packet);
    const auto ind = reader.message<scf_fapi_uci_ind_t>(SCF_FAPI_UCI_INDICATION);
    const auto hdr = reader.take<scf_fapi_uci_pdu_t>();
    const auto f0 = reader.take<scf_fapi_pucch_format_hdr>();
    const auto feedback = reader.take<scf_fapi_harq_info_t>();
    const auto raw = reader.take<uint8_t>();
    if (!awaiting_pucch_ || next_ != at.index() + 1 || !reader.done() || !packet.data.empty()
        || !for_slot(ind, at) || ind.num_ucis != 1 || hdr.pdu_type != UCI_IND_PDU_TYPE_PUCCH_FORMAT_0_1
        || hdr.pdu_size != sizeof(hdr) + sizeof(f0) + sizeof(feedback) + 1 || f0.pucch_format
        || f0.pdu_bitmap != 2 || f0.handle != *awaiting_pucch_ || f0.rnti != Rnti || feedback.num_harq != 1
        || feedback.harq_confidence_level || raw > uint8_t(harq::Feedback::nack))
        return false;
    const auto value = harq::Feedback(raw);
    if (dl_harq_ == HarqState::awaiting_first && value == harq::Feedback::nack) {
        dl_harq_ = HarqState::retransmit;
        ++harq_nacks_;
    } else if (value == harq::Feedback::ack && dl_harq_ != HarqState::awaiting_first) {
        if (dl_harq_ == HarqState::awaiting_retry) {
            dl_harq_ = HarqState::released;
            harq_tb_.reset();
        }
        ++harq_acks_;
    } else {
        return false;
    }
    awaiting_pucch_.reset();
    return true;
}

bool Mac::passed() const
{
    return next_ == (LastFrame + 1) * SlotsPerFrame && dl_ == 3 && crc_ok_ == 2 && crc_failed_ == 2
        && received_ == 2 && !awaiting_ && !awaiting_pucch_ && !harq_tb_
        && dl_harq_ == HarqState::released && harq_acks_ == 3 && harq_nacks_ == 1;
}
} // namespace aerial::offline::fapi
