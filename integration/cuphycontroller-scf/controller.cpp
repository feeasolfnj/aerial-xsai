/* SPDX-License-Identifier: Apache-2.0 */
#include "fapi.hpp"
#ifdef AERIAL_SCF_ACCESS
#include "access.hpp"
#endif
#ifdef AERIAL_SCF_NAS
#include "registration.hpp"
#endif
#ifdef AERIAL_SCF_CORE
#include "core-radio.hpp"
#endif

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <memory>
#include <map>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace aerial::offline {
namespace {
enum class Message : uint32_t { slot, downlink, uplink, ul_result, finish
#ifdef AERIAL_SCF_ACCESS
    , access_dl, access_prach, access_msg3, access_ack, access_fapi
#endif
#ifdef AERIAL_SCF_NAS
    , registration_dl, registration_ul, registration_fapi
#endif
#ifdef AERIAL_SCF_IP
    , n3_downlink, n3_uplink, ip_finish
#endif
#ifdef AERIAL_SCF_CORE
    , core_next, core_dl_iq, core_grant, core_ul_iq, core_reply, core_done
#endif
#ifdef AERIAL_SCF_OAI
    , oai_tick, oai_command, oai_grant, oai_dl, oai_pucch, oai_release
#endif
};
using Header = std::array<uint32_t, 3>;

class PeerChannel {
public:
    PeerChannel(std::filesystem::path directory, bool du)
        : transmit_(directory / (du ? "du" : "ue")), receive_(directory / (du ? "ue" : "du")), du_(du) {}

    ~PeerChannel()
    {
        if (tx_ >= 0) close(tx_);
        if (rx_ >= 0) close(rx_);
    }

    template<class T>
    void put(std::span<const T> data)
    {
        if (tx_ < 0) {
            const auto path = file(transmit_, sent_);
            tx_ = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
            if (tx_ < 0)
                throw std::runtime_error("Cannot create outgoing IQ message");
        }
        auto bytes = std::as_bytes(data);
        while (!bytes.empty()) {
            const auto n = write(tx_, bytes.data(), std::min<size_t>(bytes.size(), 16384));
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                throw std::runtime_error("Failed to write IQ message");
            bytes = bytes.subspan(n);
        }
    }

    template<class T>
    void get(std::span<T> data)
    {
        if (rx_ < 0) {
            const auto path = file(receive_, received_);
            const auto ready = path + ".ready";
            int marker = -1;
            constexpr unsigned standard_retries = 120000;
#ifdef AERIAL_SCF_CORE
            // The real AMF/SMF and data host may take longer than a local peer reply.
            const unsigned retries = du_ ? 20000000 : standard_retries;
#else
            const unsigned retries = standard_retries;
#endif
            for (unsigned retry = 0; retry < retries && marker < 0; ++retry) {
                marker = open(ready.c_str(), O_RDONLY);
                if (marker < 0 && errno != ENOENT && errno != EINTR)
                    throw std::runtime_error("Cannot check incoming IQ message");
                if (marker < 0 && !du_)
                    usleep(4000);
            }
            if (marker < 0)
                throw std::runtime_error("Timed out waiting for peer IQ message");
            close(marker);
            rx_ = open(path.c_str(), O_RDONLY);
            if (rx_ < 0)
                throw std::runtime_error("Cannot open published peer IQ message");
        }
        auto bytes = std::as_writable_bytes(data);
        while (!bytes.empty()) {
            const auto n = read(rx_, bytes.data(), std::min<size_t>(bytes.size(), 16384));
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                throw std::runtime_error("Truncated peer IQ message");
            bytes = bytes.subspan(n);
        }
    }

    void send(Message op, SlotId at)
    {
        const Header header{uint32_t(op), at.frame, at.slot};
        put<uint32_t>(header);
    }

    void flush()
    {
        if (tx_ < 0)
            throw std::logic_error("No outgoing IQ message to publish");
        const int status = close(tx_);
        tx_ = -1;
        if (status)
            throw std::runtime_error("Failed to close outgoing IQ message");
        // Publish only after the data is closed. This uses the SE-supported
        // open syscall rather than relying on a filesystem rename.
        const auto ready = file(transmit_, sent_) + ".ready";
        const int marker = open(ready.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (marker < 0 || close(marker))
            throw std::runtime_error("Failed to publish IQ message");
        ++sent_;
    }

    void finish_receive()
    {
        uint8_t extra{};
        if (rx_ < 0 || read(rx_, &extra, 1) != 0)
            throw std::runtime_error("Unexpected bytes in IQ message");
        const int status = close(rx_);
        rx_ = -1;
        if (status)
            throw std::runtime_error("Failed to close IQ message");
        ++received_;
    }

private:
    static std::string file(const std::filesystem::path &prefix, unsigned id)
    {
        return prefix.string() + "-" + std::to_string(id) + ".bin";
    }

    std::filesystem::path transmit_, receive_;
    int tx_ = -1, rx_ = -1;
    unsigned sent_ = 0, received_ = 0;
    bool du_;
};

void send_batch(PeerChannel &link, const fapi::Batch &packets)
{
    const uint32_t count = packets.size();
    link.put<uint32_t>({&count, 1});
    for (const auto &packet : packets) {
        const std::array<uint32_t, 2> sizes{uint32_t(packet.control.size()), uint32_t(packet.data.size())};
        link.put<uint32_t>(sizes);
        link.put<uint8_t>(packet.control);
        if (!packet.data.empty())
            link.put<uint8_t>(packet.data);
    }
}

fapi::Batch receive_batch(PeerChannel &link)
{
    uint32_t count{};
    link.get<uint32_t>({&count, 1});
    if (count > fapi::MaxMessages)
        throw std::runtime_error("Too many SCF FAPI packets in the mailbox");
    fapi::Batch batch(count);
    for (auto &packet : batch) {
        std::array<uint32_t, 2> sizes;
        link.get<uint32_t>(sizes);
        if (sizes[0] > fapi::MaxControlBytes || sizes[1] > pdsch::PayloadBytes)
            throw std::runtime_error("SCF FAPI packet exceeds mailbox bounds");
        packet.control.resize(sizes[0]);
        packet.data.resize(sizes[1]);
        if (!packet.control.empty())
            link.get<uint8_t>(packet.control);
        if (!packet.data.empty())
            link.get<uint8_t>(packet.data);
    }
    link.finish_receive();
    return batch;
}

using UlIq = decltype(Buffers::iq);

enum AirField { DlStatus, DlHarq, UlStatus, UlHarq, UlSlot, TbCrc, AirFields };
struct AirReport {
    std::array<uint32_t, AirFields> control{};
    DlPayload payload{};
};

struct UplinkWave {
    unsigned harq_plus_one = 0;
    std::optional<UlIq> iq;
};

class RadioPeer {
public:
    RadioPeer(const char *assets, const char *tables) : ue_(assets, tables) {}

#ifdef AERIAL_SCF_ACCESS
    bool access_downlink(SlotId at, const std::vector<uint32_t> &grid)
    {
        return access_.downlink(ue_, ru_, at, grid);
    }
    std::optional<access::PrachIq> access_prach(SlotId at) { return access_.prach(at); }
    std::optional<UlIq> access_msg3(SlotId at) { return access_.msg3(ue_, ru_, at); }
    std::optional<UlIq> access_ack(SlotId at)
    {
        auto wave = access_.ack(ru_, at);
#if defined(AERIAL_SCF_NAS) && !defined(AERIAL_SCF_CORE)
        if (wave && !registration_.start())
            return std::nullopt;
#endif
        return wave;
    }
    bool access_complete() const { return access_.established(); }
    bool data_ready() const
    {
#ifdef AERIAL_SCF_NAS
        return access_complete() && registration_.ready();
#else
        return access_complete();
#endif
    }
#endif
#ifdef AERIAL_SCF_NAS
    bool registration_dl(SlotId at, const std::vector<uint32_t> &grid)
    {
        return access_complete() && registration_.on_downlink(ue_, ru_, at, grid);
    }
    std::optional<UlIq> registration_ul(SlotId at)
    {
        return registration_.on_uplink(ue_, ru_, at);
    }
#endif
#ifdef AERIAL_SCF_IP
    bool ip_delivered() const { return registration_.ip_delivered(); }
#endif
#ifdef AERIAL_SCF_CORE
    core_radio::Peer core;
    bool core_downlink(SlotId at, const std::vector<uint32_t> &grid, bool grant)
    {
        return access_complete() && (grant ? core.grant(ru_, at, grid) : core.downlink_iq(ue_, ru_, at, grid));
    }
    std::optional<UlIq> core_uplink(SlotId at) { return core.uplink_iq(ue_, ru_, at); }
#ifdef AERIAL_SCF_OAI
    unsigned oai_grid(SlotId at, const std::vector<uint32_t> &grid, bool grant)
    {
        return grant ? core.scheduled_grant(ru_, at, grid) : core.scheduled_downlink(ue_, ru_, at, grid);
    }
    std::optional<UlIq> oai_pucch(SlotId at) { return core.scheduled_feedback(ru_, at); }
#endif
#endif

    AirReport downlink(SlotId at, const std::vector<uint32_t> &grid)
    {
#ifdef AERIAL_SCF_ACCESS
        if (!data_ready())
            throw std::runtime_error("UE rejected a data grant before the configured access procedure");
#endif
        const auto rx = ru_.downlink(at, grid);
        const auto dl = dci::receive(at, dci::DlCce, fapi::Rnti, rx);
        const auto ul = dci::receive(at, dci::UlCce, fapi::Rnti, rx);
        AirReport report;
        report.control[DlStatus] = uint32_t(dl.status);
        report.control[UlStatus] = uint32_t(ul.status);
        report.control[TbCrc] = UINT32_MAX;
        if (ul.grant) {
            const unsigned target = at.index() + ul.grant->k;
            if (target % fapi::SlotsPerFrame < fapi::FirstUlSlot
                || !ul_grants_.emplace(target, *ul.grant).second)
                throw std::runtime_error("UE decoded an invalid or duplicate PUSCH slot");
            report.control[UlHarq] = ul.grant->harq;
            report.control[UlSlot] = target;
        }
        if (dl.grant) {
            report.control[DlHarq] = dl.grant->harq;
            const pdsch::Config config{at.slot, dl.grant->symbol_start, dci::DlDmrs, dci::ScramblingId,
                                       0, fapi::Rnti, dci::ScramblingId, 1.f, 1.f, false};
            const auto result = ue_.downlink(config, rx);
            report.control[TbCrc] = result.crc;
            report.payload = result.payload;
            if (!pucch_.emplace(at.index() + dl.grant->k1,
                               result.crc ? harq::Feedback::nack : harq::Feedback::ack).second)
                throw std::runtime_error("UE decoded conflicting feedback resources");
            if (!result.crc && ul.grant) {
                if (reply_)
                    throw std::runtime_error("UE still has an unsent uplink TB");
                reply_ = fapi::response(result.payload);
            }
        }
        return report;
    }

    UplinkWave uplink(SlotId at)
    {
        const auto feedback = pucch_.find(at.index());
        if (feedback != pucch_.end()) {
            const auto value = feedback->second;
            pucch_.erase(feedback);
            return {0, ru_.uplink(at, harq::transmit(at, value))};
        }
        const auto cursor = ul_grants_.find(at.index());
        if (cursor == ul_grants_.end())
            return {};
        const auto grant = cursor->second;
        ul_grants_.erase(cursor);
        UplinkWave result{grant.harq + 1, std::nullopt};
        if (reply_) {
            result.iq = ru_.uplink(at, ue_.uplink(at, grant.rv, *reply_));
            reply_.reset();
        }
        return result;
    }

    bool idle() const { return !reply_ && ul_grants_.empty() && pucch_.empty(); }
private:
    SimulatedRu ru_;
    SimulatedUe ue_;
    std::optional<UlPayload> reply_;
    std::map<unsigned, dci::Grant> ul_grants_;
    std::map<unsigned, harq::Feedback> pucch_;
#ifdef AERIAL_SCF_ACCESS
    access::Ue access_;
#endif
#ifdef AERIAL_SCF_NAS
    registration::Ue registration_;
#endif
};

int run_peer(const char *rx_assets, const char *tx_tables, const char *mailbox)
{
    RadioPeer radio(rx_assets, tx_tables);
    fapi::Mac mac;
#ifdef AERIAL_SCF_ACCESS
    access::Mac access_mac;
#endif
#ifdef AERIAL_SCF_NAS
    registration::Core core;
#endif
    PeerChannel link(mailbox, false);
    for (;;) {
        Header header;
        link.get<uint32_t>(header);
        const auto [code, frame, slot] = header;
        const SlotId at{frame, slot};
        switch (Message(code)) {
#ifdef AERIAL_SCF_ACCESS
        case Message::access_dl: {
            std::vector<uint32_t> grid(2 * pdsch::GridSamples);
            link.get<uint32_t>(grid);
            link.finish_receive();
            const uint32_t accepted = radio.access_downlink(at, grid);
            link.put<uint32_t>({&accepted, 1});
            break;
        }
        case Message::access_prach: {
            link.finish_receive();
            const auto iq = radio.access_prach(at);
            const uint32_t present = iq.has_value();
            link.put<uint32_t>({&present, 1});
            if (iq)
                link.put<IQ>(*iq);
            break;
        }
        case Message::access_msg3:
        case Message::access_ack: {
            link.finish_receive();
            const auto iq = Message(code) == Message::access_msg3 ? radio.access_msg3(at) : radio.access_ack(at);
            const uint32_t present = iq.has_value();
            link.put<uint32_t>({&present, 1});
            if (iq)
                link.put<uint32_t>(*iq);
            break;
        }
        case Message::access_fapi: {
            const auto response = access_mac.receive(at, receive_batch(link));
            const uint32_t present = response.has_value();
            link.put<uint32_t>({&present, 1});
            if (response)
                link.put<uint8_t>(*response);
            break;
        }
#endif
#ifdef AERIAL_SCF_NAS
        case Message::registration_dl: {
            std::vector<uint32_t> grid(2 * pdsch::GridSamples);
            link.get<uint32_t>(grid);
            link.finish_receive();
            const uint32_t accepted = radio.registration_dl(at, grid);
            link.put<uint32_t>({&accepted, 1});
            break;
        }
        case Message::registration_ul: {
            link.finish_receive();
            const auto iq = radio.registration_ul(at);
            const uint32_t present = iq.has_value();
            link.put<uint32_t>({&present, 1});
            if (iq)
                link.put<uint32_t>(*iq);
            break;
        }
        case Message::registration_fapi: {
            const auto result = core.on_fapi(at, receive_batch(link));
            const std::array<uint32_t, 3> status{
                result.has_value(), result ? result->complete : 0, result && result->reply.has_value()};
            link.put<uint32_t>(status);
            if (status[2])
                link.put<uint8_t>(*result->reply);
            break;
        }
#endif
#ifdef AERIAL_SCF_IP
        case Message::n3_downlink: {
            link.finish_receive();
            const auto packet = core.downlink_ip();
            const uint32_t present = packet.has_value();
            link.put<uint32_t>({&present, 1});
            if (packet)
                link.put<uint8_t>(*packet);
            break;
        }
        case Message::n3_uplink: {
            userplane::Tunnel packet;
            link.get<uint8_t>(packet);
            link.finish_receive();
            const uint32_t accepted = core.uplink_ip(packet);
            link.put<uint32_t>({&accepted, 1});
            break;
        }
        case Message::ip_finish: {
            link.finish_receive();
            const uint32_t passed = core.ip_delivered() && radio.ip_delivered();
            link.put<uint32_t>({&passed, 1});
            link.flush();
            return passed ? 0 : 1;
        }
#endif
#ifdef AERIAL_SCF_CORE
        case Message::core_next: {
            link.finish_receive();
            const auto command = radio.core.next();
            link.put<uint32_t>(command);
            if (!core_radio::uplink(command[0]) && command[1])
                link.put<uint8_t>(radio.core.downlink_wire());
            break;
        }
        case Message::core_dl_iq:
        case Message::core_grant: {
            std::vector<uint32_t> grid(2 * pdsch::GridSamples);
            link.get<uint32_t>(grid);
            link.finish_receive();
            const uint32_t accepted = radio.core_downlink(at, grid, Message(code) == Message::core_grant);
            link.put<uint32_t>({&accepted, 1});
            break;
        }
        case Message::core_ul_iq: {
            link.finish_receive();
            const auto iq = radio.core_uplink(at);
            const uint32_t present = iq.has_value();
            link.put<uint32_t>({&present, 1});
            if (iq)
                link.put<uint32_t>(*iq);
            break;
        }
        case Message::core_reply: {
            uint32_t size = 0;
            link.get<uint32_t>({&size, 1});
            if (!size || size > core_radio::MaxWire)
                throw std::runtime_error("Invalid decoded NAS/IP packet length");
            nas::Bytes wire(size);
            link.get<uint8_t>(wire);
            link.finish_receive();
            const uint32_t accepted = radio.core.reply(wire);
            link.put<uint32_t>({&accepted, 1});
            break;
        }
        case Message::core_done: {
            link.finish_receive();
            const uint32_t passed = radio.core.reply({});
            link.put<uint32_t>({&passed, 1});
            link.flush();
            return passed ? 0 : 1;
        }
#endif
#ifdef AERIAL_SCF_OAI
        case Message::oai_tick: {
            const auto req = receive_batch(link);
            if (req.size() != 1)
                throw std::runtime_error("Expected one SCF SLOT.indication");
            send_batch(link, radio.core.mac_tick(req.front()));
            break;
        }
        case Message::oai_command: {
            std::array<uint32_t, 3> fields;
            link.get<uint32_t>(fields);
            if (fields[2] > XSAI_MAC_SDU_MAX)
                throw std::runtime_error("OAI command SDU exceeds mailbox limit");
            nas::Bytes bytes(fields[2]);
            if (!bytes.empty())
                link.get<uint8_t>(bytes);
            link.finish_receive();
            xsai_mac_ul_sdu ul{};
            auto *reply = fields[0] == XSAI_MAC_CRC ? &ul : nullptr;
            const uint32_t accepted = radio.core.mac_command({fields[0], frame, slot, fields[1], fields[2]}, bytes, reply);
            link.put<uint32_t>({&accepted, 1});
            if (accepted && reply) {
                const std::array<uint32_t, 2> header{ul.lcid, ul.length};
                link.put<uint32_t>(header);
                link.put<uint8_t>(ul.bytes);
            }
            break;
        }
        case Message::oai_grant:
        case Message::oai_dl: {
            std::vector<uint32_t> grid(2 * pdsch::GridSamples);
            link.get<uint32_t>(grid);
            link.finish_receive();
            const uint32_t status = radio.oai_grid(at, grid, Message(code) == Message::oai_grant);
            link.put<uint32_t>({&status, 1});
            break;
        }
        case Message::oai_pucch: {
            link.finish_receive();
            const auto samples = radio.oai_pucch(at);
            const uint32_t present = samples.has_value();
            link.put<uint32_t>({&present, 1});
            if (samples)
                link.put<uint32_t>(*samples);
            break;
        }
        case Message::oai_release: {
            link.finish_receive();
            const uint32_t accepted = radio.core.release_downlink();
            link.put<uint32_t>({&accepted, 1});
            break;
        }
#endif
        case Message::slot: {
#ifdef AERIAL_SCF_ACCESS
            if (!radio.data_ready())
                throw std::runtime_error("MAC received data-slot scheduling before UE access");
#endif
#ifdef AERIAL_SCF_NAS
            if (!core.ready())
                throw std::runtime_error("MAC received data-slot scheduling before AMF registration");
#endif
            const auto batch = receive_batch(link);
            if (batch.size() != 1)
                throw std::runtime_error("Expected one SLOT.indication");
            send_batch(link, mac.schedule(batch.front()));
            break;
        }
        case Message::downlink: {
            std::vector<uint32_t> grid(2 * pdsch::GridSamples);
            link.get<uint32_t>(grid);
            link.finish_receive();
            const auto decoded = radio.downlink(at, grid);
            link.put<uint32_t>(decoded.control);
            link.put<uint8_t>(decoded.payload);
            break;
        }
        case Message::uplink: {
            link.finish_receive();
            const auto wave = radio.uplink(at);
            const std::array<uint32_t, 2> state{wave.harq_plus_one, wave.iq.has_value()};
            link.put<uint32_t>(state);
            if (wave.iq)
                link.put<uint32_t>(*wave.iq);
            break;
        }
        case Message::ul_result: {
            const uint32_t accepted = mac.receive(at, receive_batch(link));
            link.put<uint32_t>({&accepted, 1});
            break;
        }
        case Message::finish: {
            link.finish_receive();
            const uint32_t passed = mac.passed() && radio.idle();
            link.put<uint32_t>({&passed, 1});
            link.flush();
            return passed ? 0 : 1;
        }
        default:
            throw std::runtime_error("Unknown message on the DU/UE mailbox");
        }
        link.flush();
    }
}

class Controller {
public:
    Controller(const char *rx_assets, const char *tx_tables, const char *mailbox)
    {
        phy_.start(rx_assets, tx_tables);
        if (mailbox)
            peer_ = std::make_unique<PeerChannel>(mailbox, true);
        else
            radio_ = std::make_unique<RadioPeer>(rx_assets, tx_tables);
    }

#ifdef AERIAL_SCF_ACCESS
    bool cold_access()
    {
        using namespace access;
        if (!access_dl(SsbSlot, broadcast_ssb(SsbSlot)))
            return access_failure("SSB/PBCH");
        std::printf("SCF_BOOT_SSB sfn=%u slot=%u pci=%u mib_crc=pass\n", SsbSlot.frame, SsbSlot.slot, Pci);

        auto system_info = sib1();
        if (!access_dl(SibSlot, broadcast_data(phy_, SibSlot, SiRnti, system_info)))
            return access_failure("SIB1");
        std::printf("SCF_BOOT_SIB1 sfn=%u slot=%u prach_index=%u zcz=%u msg3_k2=%u uper=pass\n",
                    SibSlot.frame, SibSlot.slot, Cell.index, Cell.zcz, Cell.msg3_k2);

        const auto prach = peer_ ? access_iq<PrachIq, IQ>(Message::access_prach, PrachSlot) : radio_->access_prach(PrachSlot);
        const auto detected = prach ? detect_preamble(Cell, *prach) : std::nullopt;
        if (!detected || detected->index != Preamble)
            return access_failure("Msg1 PRACH");
        const unsigned address = ra_rnti(PrachSlot);
        auto rar_payload = access_response(PrachSlot,
            {fapi::rach_indication(PrachSlot, Pci, detected->index, detected->ta, detected->power)});
        if (!rar_payload)
            return access_failure("SCF RACH.indication");
        std::printf("SCF_BOOT_MSG1 sfn=%u slot=%u preamble=%u ra_rnti=%u ta=%u fapi=RACH.indication\n",
                    PrachSlot.frame, PrachSlot.slot, detected->index, address, detected->ta);

        if (!access_dl(RarSlot, broadcast_data(phy_, RarSlot, address, *rar_payload)))
            return access_failure("Msg2 RAR");
        std::printf("SCF_BOOT_MSG2 sfn=%u slot=%u ra_rnti=%u rapid=%u tc_rnti=%u\n",
                    RarSlot.frame, RarSlot.slot, address, detected->index, TcRnti);

        const auto iq = peer_ ? access_iq<UlIq, uint32_t>(Message::access_msg3, Msg3Slot) : radio_->access_msg3(Msg3Slot);
        if (!iq)
            return access_failure("Msg3 UL grant");
        const UlGrant msg3_grant{0x3000, TcRnti, 0, 0, 1};
        const auto decoded = phy_.uplink(Msg3Slot, msg3_grant, *iq);
        auto setup = access_response(Msg3Slot, fapi::uplink_indications(Msg3Slot, msg3_grant, decoded));
        if (!setup)
            return access_failure("Msg3 CRC or RRCSetupRequest");
        std::printf("SCF_BOOT_MSG3 sfn=%u slot=%u tc_rnti=%u crc=pass rrc=RRCSetupRequest fapi=CRC+RX_DATA\n",
                    Msg3Slot.frame, Msg3Slot.slot, TcRnti);

        constexpr SlotId wrong_identity_slot{Msg4Slot.frame, 0};
        auto wrong_tb = *setup;
        wrong_tb[1] ^= 1;
        if (access_dl(wrong_identity_slot, broadcast_data(phy_, wrong_identity_slot, TcRnti, wrong_tb)))
            return access_failure("Msg4 wrong contention identity was accepted");
        std::puts("SCF_BOOT_MSG4_REJECT reason=contention_identity");
        if (!access_dl(Msg4Slot, broadcast_data(phy_, Msg4Slot, TcRnti, *setup)))
            return access_failure("Msg4 contention resolution or RRCSetup");
        std::printf("SCF_BOOT_MSG4 sfn=%u slot=%u tc_rnti=%u identity=match rrc=RRCSetup\n",
                    Msg4Slot.frame, Msg4Slot.slot, TcRnti);

        const auto ack = peer_ ? access_iq<UlIq, uint32_t>(Message::access_ack, AckSlot) : radio_->access_ack(AckSlot);
        if (!ack || harq::receive(AckSlot, *ack) != harq::Feedback::ack)
            return access_failure("Msg4 PUCCH ACK");
        std::printf("SCF_BOOT_CONNECTED sfn=%u slot=%u c_rnti=%u pucch=ACK\n", AckSlot.frame, AckSlot.slot, TcRnti);
        return true;
    }
#endif

#ifdef AERIAL_SCF_NAS
    bool nas_registration()
    {
        if (!nas::negative_checks())
            return access_failure("NAS negative validation");
        std::puts("SCF_NAS_NEGATIVE_PASS autn=reject res_star=reject mac=reject replay=reject");
        constexpr std::array<const char *, 4> ul_messages{
            "RRCSetupComplete+RegistrationRequest", "AuthenticationResponse", "SecurityModeComplete", "RegistrationComplete"};
        constexpr std::array<const char *, 3> dl_messages{
            "AuthenticationRequest", "SecurityModeCommand", "RegistrationAccept"};
        std::optional<DlPayload> pending;
        for (unsigned phase = 0; phase < registration::Segments.size(); ++phase) {
            const unsigned frame = registration::FirstFrame + phase;
            const unsigned segments = registration::Segments[phase];
            for (unsigned slot = 0; slot < segments; ++slot) {
                const SlotId at{frame, slot};
                auto grid = registration::downlink(phy_, at, slot == 0 && pending ? &*pending : nullptr);
                if (!registration_dl(at, grid))
                    return access_failure("SRB1 downlink or UL DCI");
                if (slot == 0 && pending) {
                    std::printf("SCF_NAS_DL sfn=%u slot=%u message=%s rrc=DLInformationTransfer\n",
                                frame, slot, dl_messages[phase - 1]);
                    pending.reset();
                }
            }
            for (unsigned slot = 0; slot < segments; ++slot) {
                const SlotId at{frame, slot + registration::K2};
                const auto iq = peer_ ? access_iq<UlIq, uint32_t>(Message::registration_ul, at)
                                      : radio_->registration_ul(at);
                if (!iq)
                    return access_failure("SRB1 uplink IQ");
                const auto grant = registration::grant(at);
                const auto decoded = phy_.uplink(at, grant, *iq);
                const auto result = registration_result(at, fapi::uplink_indications(at, grant, decoded));
                if (!result || result->complete != (slot + 1 == segments))
                    return access_failure("SRB1 reassembly or AMF NAS validation");
                if (result->complete) {
                    std::printf("SCF_NAS_UL sfn=%u slot=%u message=%s segments=%u crc=pass amf=accepted\n",
                                frame, at.slot, ul_messages[phase], segments);
                    pending = result->reply;
                }
            }
            if (pending.has_value() != (phase + 1 < registration::Segments.size()))
                return access_failure("AMF NAS progression");
        }
        std::puts("SCF_NAS_REGISTERED amf=registered ue=registered integrity=NIA2 cipher=NEA2");
        return true;
    }
#endif

#ifdef AERIAL_SCF_IP
    bool ip_session()
    {
        using namespace registration;
        std::optional<DlPayload> pending;
        for (const auto frame : {RequestFrame, ConfigureFrame}) {
            const unsigned segments = frame == RequestFrame ? 2 : 1;
            for (unsigned i = 0; i < segments; ++i) {
                const SlotId at{frame, i};
                if (!registration_dl(at, registration::downlink(phy_, at, pending ? &*pending : nullptr)))
                    return access_failure("session DL or UL grant");
                pending.reset();
            }
            if (frame == ConfigureFrame)
                std::puts("SCF_SESSION_DL sfn=0 slot=0 rrc=RRCReconfiguration nas=PDUSessionEstablishmentAccept");
            for (unsigned i = 0; i < segments; ++i) {
                const SlotId at{frame, i + K2};
                const auto iq = peer_ ? access_iq<UlIq, uint32_t>(Message::registration_ul, at)
                                      : radio_->registration_ul(at);
                if (!iq)
                    return access_failure("session UL IQ");
                const auto grant = registration::grant(at);
                const auto decoded = phy_.uplink(at, grant, *iq);
                const auto result = registration_result(at, fapi::uplink_indications(at, grant, decoded));
                if (!result || result->complete != (i + 1 == segments))
                    return access_failure("session SRB1 or NAS");
                pending = result->reply;
            }
            if (pending.has_value() != (frame == RequestFrame))
                return access_failure("session state");
            if (frame == RequestFrame)
                std::puts("SCF_SESSION_UL sfn=1023 slot=7 nas=PDUSessionEstablishmentRequest segments=2 crc=pass");
        }
        std::puts("SCF_SESSION_ACTIVE sfn=0 slot=6 rrc=RRCReconfigurationComplete id=1 drb=1 qfi=9 ue_ipv4=10.45.0.2");
        return exchange_ip();
    }
#endif

#ifdef AERIAL_SCF_CORE
    bool real_core()
    {
        using namespace core_radio;
        if (!peer_)
            throw std::runtime_error("Open5GS mode requires split DU and peer processes");
        registration::BearerRx srb_rx, drb_rx{userplane::Lcid};
        registration::BearerTx srb_tx, drb_tx{userplane::Lcid};
        unsigned frame = 1;
        for (unsigned exchange = 0; exchange < 64; ++exchange) {
            peer_->send(Message::core_next, {frame, 0});
            peer_->flush();
            Command command{};
            peer_->get<uint32_t>(command);
            const auto [op, size, grants] = command;
            if (size > MaxWire)
                return access_failure("Open5GS radio command length");
            nas::Bytes wire;
            if (size && !uplink(op)) {
                wire.resize(size);
                peer_->get<uint8_t>(wire);
            }
            peer_->finish_receive();
            if (op == Finish) {
                peer_->send(Message::core_done, {frame, 0});
                peer_->flush();
                return read_ack();
            }
            if (uplink(op)) {
                auto &bearer = data(op) ? drb_rx : srb_rx;
                nas::Bytes sdu;
                for (unsigned i = 0; i < grants; ++i) {
                    const SlotId dl_at{frame, i % 4};
                    if (!core_grid(Message::core_grant, dl_at, registration::downlink(phy_, dl_at, nullptr)))
                        return access_failure("Open5GS PDCCH UL grant");
                    const SlotId at{frame, dl_at.slot + registration::K2};
                    const auto iq = access_iq<UlIq, uint32_t>(Message::core_ul_iq, at);
                    if (!iq)
                        return access_failure("Open5GS PUSCH IQ");
                    const auto grant = registration::grant(at);
                    const auto tb = phy_.uplink(at, grant, *iq);
                    const auto admitted = fapi::read_uplink(at, grant, fapi::uplink_indications(at, grant, tb));
                    const auto part = admitted ? bearer.receive(admitted->payload) : std::nullopt;
                    if (!part || part->empty() != (i + 1 < grants))
                        return access_failure("Open5GS UL FAPI CRC or segmentation");
                    sdu = *part;
                    if ((i + 1) % 4 == 0 && i + 1 < grants)
                        ++frame;
                }
                wire = decode(op, sdu);
                if (wire.size() != size)
                    return access_failure("Open5GS decoded UL SDU");
                peer_->send(Message::core_reply, {frame, 0});
                peer_->put<uint32_t>({&size, 1});
                peer_->put<uint8_t>(wire);
                peer_->flush();
                if (!read_ack())
                    return access_failure("Open5GS radio adapter UL reply");
            } else {
                auto &bearer = data(op) ? drb_tx : srb_tx;
                DlPayload tb;
                if (!bearer.enqueue(encode(op, wire)) || !bearer.take(tb) || bearer.pending()
                    || !core_grid(Message::core_dl_iq, {frame, 0}, registration::downlink(phy_, {frame, 0}, &tb, false)))
                    return access_failure("Open5GS PDSCH RRC or user data");
            }
            std::printf("SCF_OPEN5GS_RADIO op=%u sfn=%u bytes=%u pusch_tbs=%u crc=pass\n", op, frame, size, grants);
            ++frame;
        }
        return false;
    }
#endif

#ifdef AERIAL_SCF_OAI
    bool oai_core()
    {
        using namespace core_radio;
        if (!peer_)
            throw std::runtime_error("OAI mode requires split DU and peer");
        registration::BearerRx srb_rx, drb_rx{userplane::Lcid};
        registration::BearerTx srb_tx, drb_tx{userplane::Lcid};
        unsigned clock = fapi::SlotsPerFrame;
        bool erased = false, retry_delivered = false;
        unsigned ul_count = 0, dl_count = 0;
        for (unsigned exchange = 0; exchange < 64; ++exchange) {
            SlotId at{clock / fapi::SlotsPerFrame, clock % fapi::SlotsPerFrame};
            peer_->send(Message::core_next, at);
            peer_->flush();
            Command command{};
            peer_->get<uint32_t>(command);
            const auto [op, size, grants] = command;
            if (size > MaxWire)
                return access_failure("OAI core radio SDU too large");
            nas::Bytes wire;
            if (size && !uplink(op)) {
                wire.resize(size);
                peer_->get<uint8_t>(wire);
            }
            peer_->finish_receive();
            if (op == Finish) {
                if (!erased || !retry_delivered || !oai_command(at, XSAI_MAC_FINISH, 0))
                    return access_failure("OAI MAC HARQ proof or clean completion");
                peer_->send(Message::core_done, at);
                peer_->flush();
                std::printf("XSAI_SCF_OAI_CORE_PASS slots=%u ul_tb=%u dl_tb=%u erased=1 retry_acked=1\n",
                            clock - fapi::SlotsPerFrame, ul_count, dl_count);
                return read_ack();
            }
            if (uplink(op)) {
                const unsigned lcid = data(op) ? userplane::Lcid : 1;
                if (!oai_command(at, XSAI_MAC_UL_CREDIT, (lcid << 8) | grants))
                    return access_failure("OAI UL scheduling window");
            } else {
                auto &bearer = data(op) ? drb_tx : srb_tx;
                DlPayload tb;
                if (!bearer.enqueue(encode(op, wire)) || !bearer.take(tb) || bearer.pending())
                    return access_failure("OAI downlink RLC PDU");
                const unsigned offset = tb[0] & 0x40 ? 3 : 2;
                const unsigned length = offset == 3 ? (unsigned(tb[1]) << 8 | tb[2]) : tb[1];
                if (!oai_command(at, XSAI_MAC_DL_SDU, tb[0] & 0x3f, std::span(tb).subspan(offset, length)))
                    return access_failure("OAI downlink bearer queue");
            }
            bool complete = false;
            std::optional<DlPayload> erased_tb;
            std::optional<dci::Grant> erased_grant;
            for (unsigned step = 0; step < 120 && !complete; ++step, ++clock) {
                at = {clock / fapi::SlotsPerFrame, clock % fapi::SlotsPerFrame};
                peer_->send(Message::oai_tick, at);
                send_batch(*peer_, {fapi::slot_indication(at)});
                peer_->flush();
                const auto work = fapi::admit(at, receive_batch(*peer_));
                if (work.rejected)
                    return access_failure("SCF FAPI rejected OAI scheduling");
                if (work.ul_pdcch) {
                    std::vector<uint32_t> grid(2 * pdsch::GridSamples);
                    dci::transmit(at, *work.ul_pdcch, fapi::Rnti, grid);
                    if (!core_grid(Message::oai_grant, at, grid))
                        return access_failure("UE rejected OAI PDCCH UL grant");
                }
                if (work.ul) {
                    const auto iq = access_iq<UlIq, uint32_t>(Message::core_ul_iq, at);
                    if (!iq)
                        return access_failure("OAI UL_TTI IQ missing");
                    const auto tb = phy_.uplink(at, *work.ul, *iq);
                    const auto result = fapi::read_uplink(at, *work.ul, fapi::uplink_indications(at, *work.ul, tb));
                    xsai_mac_ul_sdu ul{};
                    if (!result || !oai_command(at, XSAI_MAC_CRC, work.ul->harq, result->payload, &ul)
                        || ul.length > sizeof(ul.bytes))
                        return access_failure("OAI UL CRC, RX_DATA or RLC indication");
                    ++ul_count;
                    const auto sdu = (data(op) ? drb_rx : srb_rx).receive_rlc(ul.lcid, std::span(ul.bytes).first(ul.length));
                    if (!sdu)
                        return access_failure("OAI UL DRB/SRB reassembly");
                    if (!sdu->empty()) {
                        wire = decode(op, *sdu);
                        if (wire.size() != size)
                            return access_failure("OAI decoded UL SDU");
                        peer_->send(Message::core_reply, at);
                        peer_->put<uint32_t>({&size, 1});
                        peer_->put<uint8_t>(wire);
                        peer_->flush();
                        if (!read_ack())
                            return access_failure("OAI core UL relay");
                        complete = true;
                    }
                }
                if (work.dl) {
                    auto dl = *work.dl;
                    const auto grant = dci::parse(dl.pdcch->payload);
                    if (!grant)
                        return access_failure("OAI downlink DCI fields");
                    auto grid = phy_.downlink(dl.config, dl.payload);
                    const bool erase = op == DlProbe && !erased;
                    if (erase) {
                        std::ranges::fill(grid, 0);
                        erased = true;
                        erased_tb = dl.payload;
                        erased_grant = grant;
                    } else if (op == DlProbe) {
                        if (!erased_tb || !erased_grant || dl.payload != *erased_tb || grant->harq != erased_grant->harq
                            || grant->ndi != erased_grant->ndi || grant->rv != 2)
                            return access_failure("OAI HARQ retry PID, NDI, RV or retained TB");
                    }
                    dci::transmit(at, *dl.pdcch, fapi::Rnti, grid);
                    if (core_grid(Message::oai_dl, at, grid) == erase)
                        return access_failure("UE PDSCH CRC disagrees with erase/retry expectation");
                    ++dl_count;
                    std::printf("SCF_OAI_PDSCH sfn=%u slot=%u pid=%u ndi=%u rv=%u erased=%u crc=%s\n",
                                at.frame, at.slot, grant->harq, grant->ndi, grant->rv, erase, erase ? "fail" : "pass");
                }
                if (work.pucch) {
                    const auto iq = access_iq<UlIq, uint32_t>(Message::oai_pucch, at);
                    if (!iq)
                        return access_failure("OAI PUCCH missing");
                    const auto value = fapi::read_harq(at, fapi::harq_indication(at, *work.pucch, harq::receive(at, *iq)));
                    if (!value || !oai_command(at, XSAI_MAC_UCI, unsigned(*value)))
                        return access_failure("OAI MAC UCI feedback rejected");
                    std::printf("SCF_OAI_UCI sfn=%u slot=%u feedback=%s\n", at.frame, at.slot,
                                *value == harq::Feedback::ack ? "ACK" : "NACK");
                    if (*value == harq::Feedback::ack) {
                        peer_->send(Message::oai_release, at);
                        peer_->flush();
                        if (!read_ack())
                            return access_failure("OAI core DL relay after ACK");
                        retry_delivered |= op == DlProbe;
                        complete = true;
                    }
                }
            }
            if (!complete)
                return access_failure("OAI scheduler did not finish transaction");
        }
        return false;
    }
#endif

    void tick(SlotId at)
    {
        if (at.index() != next_ || at.slot >= fapi::SlotsPerFrame || at.frame >= 1024)
            throw std::invalid_argument("Non-consecutive or invalid slot indication");
        ++next_;
        auto batch = requests(at);
        auto work = fapi::admit(at, batch);
        if (work.rejected) {
            rejected_ += work.rejected;
            std::printf("SCF_FAPI_REJECT sfn=%u slot=%u requests=%u\n", at.frame, at.slot, work.rejected);
        }
        if (work.dl || work.ul_pdcch)
            run_dl(at, work);
        if (at.slot >= fapi::FirstUlSlot) {
            // Advance the simulated air interface on every UL slot. Whether
            // the DU has a matching UL_TTI is independent of the UE's decision.
            const auto wave = request_iq(at);
            if (work.ul)
                run_ul(at, *work.ul, wave);
            else if (work.pucch)
                run_pucch(at, *work.pucch, wave);
            else if (wave.iq)
                throw std::runtime_error("UE transmitted in a slot without DU receive work");
        }
    }

    bool verify()
    {
        bool passed;
        if (peer_) {
            peer_->send(Message::finish, {});
            peer_->flush();
            passed = read_ack();
        } else {
            passed = mac_.passed() && radio_->idle();
        }
        return passed && next_ == (fapi::LastFrame + 1) * fapi::SlotsPerFrame
            && dl_ == 3 && dl_crc_failed_ == 1 && ul_ == 2 && no_ul_grant_ == 1 && no_ul_tb_ == 1 && rejected_ == 5
            && dl_dci_good_ == 4 && ul_dci_good_ == 3 && bad_dci_ == 2 && harq_feedbacks_ == 4;
    }

private:
#ifdef AERIAL_SCF_OAI
    bool oai_command(SlotId at, unsigned op, unsigned value, std::span<const uint8_t> bytes = {},
                     xsai_mac_ul_sdu *ul = nullptr)
    {
        peer_->send(Message::oai_command, at);
        const std::array<uint32_t, 3> fields{op, value, uint32_t(bytes.size())};
        peer_->put<uint32_t>(fields);
        if (!bytes.empty())
            peer_->put<uint8_t>(bytes);
        peer_->flush();
        if (!ul)
            return read_ack();
        uint32_t accepted{};
        peer_->get<uint32_t>({&accepted, 1});
        if (accepted) {
            std::array<uint32_t, 2> header{};
            peer_->get<uint32_t>(header);
            ul->lcid = header[0];
            ul->length = header[1];
            peer_->get<uint8_t>(ul->bytes);
        }
        peer_->finish_receive();
        return accepted == 1;
    }
#endif
#ifdef AERIAL_SCF_CORE
    bool core_grid(Message message, SlotId at, const std::vector<uint32_t> &grid)
    {
        peer_->send(message, at);
        peer_->put<uint32_t>(grid);
        peer_->flush();
        return read_ack();
    }
#endif
#ifdef AERIAL_SCF_IP
    std::optional<userplane::Tunnel> n3_downlink(SlotId at)
    {
        if (!peer_)
            return core_.downlink_ip();
        peer_->send(Message::n3_downlink, at);
        peer_->flush();
        uint32_t present{};
        peer_->get<uint32_t>({&present, 1});
        std::optional<userplane::Tunnel> packet;
        if (present == 1)
            peer_->get<uint8_t>(packet.emplace());
        peer_->finish_receive();
        return packet;
    }

    bool n3_uplink(SlotId at, const userplane::Tunnel &packet)
    {
        if (!peer_)
            return core_.uplink_ip(packet);
        peer_->send(Message::n3_uplink, at);
        peer_->put<uint8_t>(packet);
        peer_->flush();
        return read_ack();
    }

    bool exchange_ip()
    {
        using namespace registration;
        const nas::Session session;
        const SlotId start{IpFrame, 0};
        const auto packet = n3_downlink(start);
        const auto ip = packet ? userplane::read_tunnel(*packet, true, session) : std::nullopt;
        if (!ip)
            return access_failure("downlink N3 G-PDU");
        BearerTx drb_tx(userplane::Lcid);
        Bytes sdu{session.qfi};
        sdu.insert(sdu.end(), ip->begin(), ip->end());
        DlPayload tb;
        if (!drb_tx.enqueue(sdu) || !drb_tx.take(tb)
            || !registration_dl(start, registration::downlink(phy_, start, &tb))
            || !registration_dl({IpFrame, 1}, registration::downlink(phy_, {IpFrame, 1}, nullptr)))
            return access_failure("downlink PDSCH UDP delivery or UL grant");
        std::puts("SCF_IP_DL sfn=1 slot=0 from=198.51.100.7:51002 to=10.45.0.2:51001 ipv4_bytes=34 udp_payload_bytes=6 crc=pass checksum=pass");
        BearerRx drb_rx(userplane::Lcid);
        std::optional<userplane::Tunnel> uplink;
        for (unsigned i = 0; i < 2; ++i) {
            const SlotId at{IpFrame, K2 + i};
            const auto iq = peer_ ? access_iq<UlIq, uint32_t>(Message::registration_ul, at)
                                  : radio_->registration_ul(at);
            if (!iq)
                return access_failure("uplink IP IQ");
            const auto grant = registration::grant(at);
            const auto decoded = phy_.uplink(at, grant, *iq);
            const auto admitted = fapi::read_uplink(at, grant, fapi::uplink_indications(at, grant, decoded));
            const auto sdu = admitted ? drb_rx.receive(admitted->payload) : std::nullopt;
            if (!sdu || sdu->empty() != (i == 0))
                return access_failure("uplink PUSCH CRC or DRB segmentation");
            if (!sdu->empty() && sdu->front() == (0x80 | session.qfi))
                uplink = userplane::tunnel(std::span(*sdu).subspan(1), false, session);
        }
        if (!uplink)
            return access_failure("uplink IP address or checksum");
        const SlotId finish{IpFrame, K2 + 1};
        auto bad_teid = *uplink;
        bad_teid[7] ^= 1;
        auto bad_ip = *uplink;
        bad_ip.back() ^= 1;
        if (n3_uplink(finish, bad_teid) || n3_uplink(finish, bad_ip) || !n3_uplink(finish, *uplink))
            return access_failure("UPF route or UDP payload");
        std::puts("SCF_IP_UL sfn=1 slot=7 from=10.45.0.2:51001 to=198.51.100.7:51002 ipv4_bytes=34 udp_payload_bytes=6 segments=2 crc=pass checksum=pass");
        std::puts("SCF_UPF_NEGATIVE_PASS wrong_teid=reject bad_udp_checksum=reject");
        if (!peer_)
            return core_.ip_delivered() && radio_->ip_delivered();
        peer_->send(Message::ip_finish, finish);
        peer_->flush();
        return read_ack();
    }
#endif
#ifdef AERIAL_SCF_ACCESS
    static bool access_failure(const char *stage)
    {
        std::fprintf(stderr, "SCF_BOOT_FAILURE stage=%s\n", stage);
        return false;
    }

    bool access_dl(SlotId at, const std::vector<uint32_t> &grid)
    {
        if (!peer_)
            return radio_->access_downlink(at, grid);
        peer_->send(Message::access_dl, at);
        peer_->put<uint32_t>(grid);
        peer_->flush();
        return read_ack();
    }

    template<class Samples, class Element>
    std::optional<Samples> access_iq(Message message, SlotId at)
    {
        peer_->send(message, at);
        peer_->flush();
        uint32_t present{};
        peer_->get<uint32_t>({&present, 1});
        std::optional<Samples> iq;
        if (present == 1)
            peer_->get<Element>(iq.emplace());
        peer_->finish_receive();
        return iq;
    }

    std::optional<DlPayload> access_response(SlotId at, const fapi::Batch &messages)
    {
        if (!peer_)
            return access_mac_.receive(at, messages);
        peer_->send(Message::access_fapi, at);
        send_batch(*peer_, messages);
        peer_->flush();
        uint32_t present{};
        peer_->get<uint32_t>({&present, 1});
        std::optional<DlPayload> response;
        if (present == 1)
            peer_->get<uint8_t>(response.emplace());
        peer_->finish_receive();
        return response;
    }
#endif

#ifdef AERIAL_SCF_NAS
    bool registration_dl(SlotId at, const std::vector<uint32_t> &grid)
    {
        if (!peer_)
            return radio_->registration_dl(at, grid);
        peer_->send(Message::registration_dl, at);
        peer_->put<uint32_t>(grid);
        peer_->flush();
        return read_ack();
    }

    std::optional<registration::CoreResult> registration_result(SlotId at, const fapi::Batch &indications)
    {
        if (!peer_)
            return core_.on_fapi(at, indications);
        peer_->send(Message::registration_fapi, at);
        send_batch(*peer_, indications);
        peer_->flush();
        std::array<uint32_t, 3> status;
        peer_->get<uint32_t>(status);
        registration::CoreResult result{status[1], std::nullopt};
        if (status[2])
            peer_->get<uint8_t>(result.reply.emplace());
        peer_->finish_receive();
        return status[0] ? std::optional(result) : std::nullopt;
    }
#endif

    bool read_ack()
    {
        uint32_t status{};
        peer_->get<uint32_t>({&status, 1});
        peer_->finish_receive();
        return status == 1;
    }

    fapi::Batch requests(SlotId at)
    {
        auto slot = fapi::slot_indication(at);
        if (!peer_)
            return mac_.schedule(slot);
        peer_->send(Message::slot, at);
        send_batch(*peer_, {std::move(slot)});
        peer_->flush();
        return receive_batch(*peer_);
    }

    void check_dci(SlotId at, bool downlink, const std::optional<dci::Pdu> &pdu, const AirReport &received)
    {
        const auto status = dci::Status(received.control[downlink ? DlStatus : UlStatus]);
        if (!pdu) {
            if (status != dci::Status::absent)
                throw std::runtime_error("UE observed an unscheduled PDCCH candidate");
            return;
        }
        const char *format = downlink ? "1_0" : "0_0";
        if (pdu->crc_rnti != fapi::Rnti) {
            if (status != dci::Status::crc_failed)
                throw std::runtime_error("UE did not reject the mismatched DCI CRC mask");
            ++bad_dci_;
            std::printf("SCF_AIR_DCI sfn=%u slot=%u format=%s cce=%u crc=fail grant=0\n",
                        at.frame, at.slot, format, pdu->cce);
            return;
        }
        const auto grant = dci::parse(pdu->payload);
        const unsigned target = at.index() + grant->k;
        if (status != dci::Status::decoded || received.control[downlink ? DlHarq : UlHarq] != grant->harq
            || (!downlink && received.control[UlSlot] != target))
            throw std::runtime_error("UE DCI fields did not match the scheduled grant");
        if (downlink)
            ++dl_dci_good_;
        else
            ++ul_dci_good_;
        std::printf("SCF_AIR_DCI sfn=%u slot=%u format=%s cce=%u crc=pass harq=%u target=%u.%u rb=%u mcs=%u\n",
                    at.frame, at.slot, format, pdu->cce, grant->harq, target / fapi::SlotsPerFrame,
                    target % fapi::SlotsPerFrame, grant->rb_count, grant->mcs);
    }

    void run_dl(SlotId at, fapi::SlotWork &work)
    {
        std::vector<uint32_t> grid;
        if (work.dl) {
            std::printf("SCF_FAPI_DL_TTI_TX_DATA sfn=%u slot=%u rnti=%u pdu_index=%u\n",
                        at.frame, at.slot, work.dl->config.rnti, work.dl->index);
            grid = phy_.downlink(work.dl->config, work.dl->payload);
            dci::transmit(at, *work.dl->pdcch, fapi::Rnti, grid);
        } else {
            grid.resize(2 * pdsch::GridSamples);
        }
        if (work.ul_pdcch) {
            std::printf("SCF_FAPI_UL_DCI sfn=%u slot=%u cce=%u\n", at.frame, at.slot, work.ul_pdcch->cce);
            dci::transmit(at, *work.ul_pdcch, fapi::Rnti, grid);
        }
        AirReport decoded;
        if (peer_) {
            peer_->send(Message::downlink, at);
            peer_->put<uint32_t>(grid);
            peer_->flush();
            peer_->get<uint32_t>(decoded.control);
            peer_->get<uint8_t>(decoded.payload);
            peer_->finish_receive();
        } else {
            decoded = radio_->downlink(at, grid);
        }
        check_dci(at, true, work.dl ? work.dl->pdcch : std::nullopt, decoded);
        check_dci(at, false, work.ul_pdcch, decoded);
        if (!work.dl)
            return;
        if (decoded.control[DlStatus] != uint32_t(dci::Status::decoded)) {
            if (decoded.control[TbCrc] != UINT32_MAX)
                throw std::runtime_error("UE decoded PDSCH without a valid DCI");
            std::printf("SCF_CPU_DL frame=%u slot=%u blocked=no_valid_dci delivered=0\n", at.frame, at.slot);
            return;
        }
        if (at == SlotId{3, 1}) {
            if (!decoded.control[TbCrc])
                throw std::runtime_error("UE accepted the erased HARQ first attempt");
            ++dl_crc_failed_;
            std::printf("SCF_HARQ_PDSCH sfn=%u slot=%u harq=%u attempt=first crc=fail\n",
                        at.frame, at.slot, decoded.control[DlHarq]);
            return;
        }
        if (decoded.control[TbCrc] || decoded.payload != work.dl->payload)
            throw std::runtime_error("UE downlink TB or CRC mismatch");
        ++dl_;
        std::printf("SCF_CPU_DL frame=%u slot=%u crc=0 bytes=%zu bit_errors=0 delivered=1\n",
                    at.frame, at.slot, decoded.payload.size());
        if (at == SlotId{4, 1})
            std::printf("SCF_HARQ_PDSCH sfn=%u slot=%u harq=%u attempt=retry crc=pass bit_errors=0\n",
                        at.frame, at.slot, decoded.control[DlHarq]);
    }

    UplinkWave request_iq(SlotId at)
    {
        if (!peer_)
            return radio_->uplink(at);
        peer_->send(Message::uplink, at);
        peer_->flush();
        std::array<uint32_t, 2> state;
        peer_->get<uint32_t>(state);
        UplinkWave wave{state[0], std::nullopt};
        if (state[1] == 1)
            peer_->get<uint32_t>(wave.iq.emplace());
        peer_->finish_receive();
        return wave;
    }

    void run_ul(SlotId at, const UlGrant &grant, const UplinkWave &wave)
    {
        std::printf("SCF_FAPI_UL_TTI sfn=%u slot=%u rnti=%u handle=%u harq=%u\n",
                    at.frame, at.slot, grant.rnti, grant.handle, grant.harq);
        if ((wave.harq_plus_one && wave.harq_plus_one != unsigned(grant.harq) + 1)
            || (wave.iq && !wave.harq_plus_one))
            throw std::runtime_error("UE uplink does not match the SCF grant");
        const auto decoded = wave.iq ? phy_.uplink(at, grant, *wave.iq) : Decoded<UlPayload>{};
        const auto indications = fapi::uplink_indications(at, grant, decoded);
        if (!indicate(at, indications))
            throw std::runtime_error("MAC rejected SCF FAPI UL indications");
        if (wave.iq && !decoded.crc)
            ++ul_;
        if (!wave.iq) {
            if (wave.harq_plus_one)
                ++no_ul_tb_;
            else
                ++no_ul_grant_;
        }
        std::printf("SCF_FAPI_MAC_RX sfn=%u slot=%u rnti=%u handle=%u harq=%u crc=%u bytes=%zu dtx=%u ue_grant=%u\n",
                    at.frame, at.slot, grant.rnti, grant.handle, grant.harq, unsigned(decoded.crc != 0),
                    indications[1].data.size(), unsigned(!wave.iq), unsigned(wave.harq_plus_one != 0));
    }

    bool indicate(SlotId at, const fapi::Batch &indications)
    {
        if (!peer_)
            return mac_.receive(at, indications);
        peer_->send(Message::ul_result, at);
        send_batch(*peer_, indications);
        peer_->flush();
        return read_ack();
    }

    void run_pucch(SlotId at, uint32_t handle, const UplinkWave &wave)
    {
        if (wave.harq_plus_one)
            throw std::runtime_error("Unexpected PUSCH waveform on the PUCCH resource");
        const auto value = wave.iq ? harq::receive(at, *wave.iq) : harq::Feedback::dtx;
        if (!indicate(at, {fapi::harq_indication(at, handle, value)}))
            throw std::runtime_error("MAC rejected the decoded PUCCH UCI.indication");
        ++harq_feedbacks_;
        std::printf("SCF_HARQ_PUCCH sfn=%u slot=%u handle=%u feedback=%s mac_accepted=1\n",
                    at.frame, at.slot, handle, value == harq::Feedback::ack ? "ACK" : "NACK");
    }

    unsigned next_ = fapi::SlotsPerFrame;
    unsigned dl_ = 0, dl_crc_failed_ = 0, ul_ = 0, no_ul_grant_ = 0, no_ul_tb_ = 0, rejected_ = 0;
    unsigned harq_feedbacks_ = 0;
    unsigned dl_dci_good_ = 0, ul_dci_good_ = 0, bad_dci_ = 0;
    CpuPhy phy_;
    fapi::Mac mac_;
#ifdef AERIAL_SCF_ACCESS
    access::Mac access_mac_;
#endif
#ifdef AERIAL_SCF_NAS
    registration::Core core_;
#endif
    std::unique_ptr<RadioPeer> radio_;
    std::unique_ptr<PeerChannel> peer_;
};
} // namespace
} // namespace aerial::offline

int xsai_scf_cpu_main(int argc, char **argv)
{
    using namespace aerial::offline;
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    const std::string_view mode = argc > 1 ? argv[1] : "";
#ifdef AERIAL_SCF_ACCESS
    if (mode == "--xsai-offline-native-ssb" && argc == 7) {
        std::array<unsigned, 5> values{};
        for (unsigned i = 0; i < values.size(); ++i) {
            const std::string_view arg = argv[i + 2];
            const auto result = std::from_chars(arg.data(), arg.data() + arg.size(), values[i]);
            if (result.ec != std::errc{} || result.ptr != arg.data() + arg.size())
                return 2;
        }
        const auto [sfn, slot, mib, kssb, pci] = values;
        uint64_t packets = 0;
        if (sfn >= 1024 || !access::broadcast_mib_iq({sfn, slot}, mib, kssb, pci, packets))
            return 1;
        std::printf("SCF_FH_IQ sfn=%u slot=%u direction=dl packets=%llu\n", sfn, slot,
                    static_cast<unsigned long long>(packets));
        std::printf("SCF_NATIVE_SSB_RESULT %u %u\n", pci, mib);
        return 0;
    }
#endif
    if (mode == "--xsai-offline-pucch-f0" && argc == 15) {
        std::array<unsigned, 13> params{};
        for (size_t i = 0; i < params.size(); ++i) {
            const std::string_view arg = argv[2 + i];
            const auto end = arg.data() + arg.size();
            const auto parsed = std::from_chars(arg.data(), end, params[i]);
            if (parsed.ec != std::errc{} || parsed.ptr != end)
                return 2;
        }
        const auto [sfn, slot, start, size, prb, second, symbol, symbols, hop, group, id, shift, feedback] = params;
        if (sfn >= 1024 || feedback > unsigned(harq::Feedback::dtx))
            return 2;
        try {
            const harq::Format0Grant grant{start, size, prb, second, symbol, symbols, hop, group, id, shift};
            const auto decoded = harq::transceive_format0({sfn, slot}, grant, harq::Feedback(feedback));
            if (unsigned(decoded) != feedback)
                return 1;
            std::printf("SCF_PUCCH_PHY_HARQ %u\n", unsigned(decoded));
            return 0;
        } catch (const std::exception &error) {
            std::fprintf(stderr, "%s\n", error.what());
            return 2;
        }
    }
#ifdef AERIAL_SCF_ACCESS
    const bool live_prach = mode == "--xsai-offline-native-prach" && argc == 5;
    if ((mode == "--xsai-offline-prach-report" && argc == 2) || live_prach) {
        std::array<unsigned, 3> at{};
        if (live_prach) {
            for (unsigned i = 0; i < at.size(); ++i) {
                const std::string_view value(argv[2 + i]);
                const auto end = value.data() + value.size();
                const auto parsed = std::from_chars(value.data(), end, at[i]);
                if (parsed.ptr != end || parsed.ec != std::errc{})
                    return 2;
            }
            if (at[0] >= 1024 || at[1] >= 20 || at[2] > 14 - access::PrachRepetitions)
                return 2;
        }
        auto samples = access::short_prach(access::Cell, access::Preamble);
        if (live_prach) {
            FronthaulIq ru;
            const auto transported = ru.transfer(IqDirection::uplink, at[0], at[1], 0, at[2],
                                                   access::PrachRepetitions, 0, samples);
            std::copy(transported.begin(), transported.end(), samples.begin());
            std::printf("SCF_FH_IQ sfn=%u slot=%u direction=ul packets=%llu\n", at[0], at[1],
                        static_cast<unsigned long long>(ru.packets(IqDirection::uplink)));
        }
        const auto report = access::detect_preamble(access::Cell, samples);
        if (!report || report->index != access::Preamble)
            return 1;
        std::printf("SCF_PRACH_REPORT %u %u %u %u %u %u %u\n", access::Pci, access::Cell.index,
                    access::Cell.root, access::Cell.zcz, report->index, report->ta, report->power);
        return 0;
    }
    const bool msg3_report = mode == "--xsai-offline-msg3-report" && argc == 4;
    const bool msg3_grant = mode == "--xsai-offline-msg3-grant" && (argc == 9 || argc == 10);
    const bool data_grant = mode == "--xsai-offline-native-data" && argc == 11;
#ifdef AERIAL_SCF_NAS
    const bool setup_complete = mode == "--xsai-offline-native-setup" && argc == 11;
    const bool authentication_response = mode == "--xsai-offline-native-auth-response" && argc == 11;
    const bool security_complete = mode == "--xsai-offline-native-security-complete" && argc == 11;
    const bool as_security_complete = mode == "--xsai-offline-native-as-security-complete" && argc == 11;
    const bool capability_response = mode == "--xsai-offline-native-capability-response" && argc == 11;
    const bool registration_response = mode == "--xsai-offline-native-registration-response" && argc == 11;
    const bool session_request = mode == "--xsai-offline-native-session-request" && argc == 11;
    const bool reconfiguration_response = mode == "--xsai-offline-native-reconfiguration-response" && argc == 11;
#else
    const bool setup_complete = false, authentication_response = false, security_complete = false;
    const bool as_security_complete = false, capability_response = false, registration_response = false, session_request = false;
    const bool reconfiguration_response = false;
#endif
    const bool protected_srb1 = as_security_complete || capability_response || registration_response ||
                                session_request || reconfiguration_response;
    if (msg3_report || msg3_grant || data_grant || setup_complete || authentication_response || security_complete || protected_srb1) {
        std::array<unsigned, 6> params{6, 0x2345, 0, 41, 0, 0};
        if (msg3_grant || data_grant || setup_complete || authentication_response || security_complete || protected_srb1) {
            for (int i = 0; i < std::min(argc - 4, 6); ++i) {
                const std::string_view arg = argv[4 + i];
                const auto end = arg.data() + arg.size();
                const auto parsed = std::from_chars(arg.data(), end, params[i]);
                if (parsed.ec != std::errc{} || parsed.ptr != end)
                    return 2;
            }
        }
        const auto [slot, rnti, data_id, dmrs_id, scid, sfn] = params;
        if (sfn >= 1024 || slot >= 20 || !rnti || rnti > UINT16_MAX || data_id > 1023 || dmrs_id > UINT16_MAX || scid > 1)
            return 2;
        Buffers buffers{};
        if (buffers.payload.size() < 7 || !load_rx_assets(buffers, argv[2]))
            return 1;
        if (data_grant) {
            const std::string_view hex(argv[10]);
            if (hex.size() != buffers.payload.size() * 2)
                return 2;
            for (unsigned i = 0; i < buffers.payload.size(); ++i) {
                const auto start = hex.data() + 2 * i;
                unsigned byte;
                const auto parsed = std::from_chars(start, start + 2, byte, 16);
                if (parsed.ec != std::errc{} || parsed.ptr != start + 2)
                    return 2;
                buffers.payload[i] = byte;
            }
        } else
#ifdef AERIAL_SCF_NAS
        if (setup_complete) {
            const std::string_view hex(argv[10]);
            std::array<uint8_t, 225> msg4;
            if (hex.size() != 2 * msg4.size())
                return 2;
            for (unsigned i = 0; i < msg4.size(); ++i) {
                const auto start = hex.data() + 2 * i;
                unsigned byte;
                const auto parsed = std::from_chars(start, start + 2, byte, 16);
                if (parsed.ec != std::errc{} || parsed.ptr != start + 2)
                    return 2;
                msg4[i] = byte;
            }
            if (msg4[0] != 0x3e || msg4[7] != 0 || msg4[8] > msg4.size() - 9)
                return 1;
            unsigned transaction = 0;
            while (transaction < 4 && !xsai_check_setup(msg4.data() + 9, msg4[8], transaction))
                ++transaction;
            if (transaction == 4)
                return 1;
            // Initial registration for the same published synthetic subscriber
            // provisioned by the Open5GS lab. AS security starts later.
            constexpr uint8_t nas_request[]{0x7e, 0, 0x41, 0x71, 0, 13, 1, 0x99, 0xf9, 0x07,
                                            0xf0, 0xff, 0, 0, 0, 0, 0x02, 0x13, 0x09, 0x2e, 2, 0xa0, 0xa0};
            std::array<uint8_t, 128> rrc;
            const auto size = xsai_rrc_nas_encode(xsai_setup_complete, transaction, nas_request,
                                                   sizeof(nas_request), rrc.data(), rrc.size());
            registration::BearerTx srb;
            if (!size || !srb.enqueue(std::span(rrc).first(size)) || !srb.take(buffers.payload) || srb.pending())
                return 1;
            std::printf("SCF_SRB1_SETUP_COMPLETE txn=%u rrc_bytes=%zu\n", transaction, size);
        } else if (authentication_response || security_complete || protected_srb1) {
            const std::string_view hex(argv[10]);
            if (hex.size() % 2 || hex.size() < 6 || hex.size() > 128)
                return 2;
            std::vector<uint8_t> nas_response(hex.size() / 2);
            for (unsigned i = 0; i < nas_response.size(); ++i) {
                const auto start = hex.data() + 2 * i;
                unsigned byte;
                const auto parsed = std::from_chars(start, start + 2, byte, 16);
                if (parsed.ec != std::errc{} || parsed.ptr != start + 2)
                    return 2;
                nas_response[i] = byte;
            }
            if (!protected_srb1 && nas_response[0] != 0x7e)
                return 2;
            if (security_complete) {
                if (nas_response.size() < 10 || nas_response[1] != 4 || nas_response[9] != 0x5e)
                    return 2;
            } else if (!protected_srb1 && (nas_response.size() != 21 || nas_response[1] || nas_response[2] != 0x57)) {
                return 2;
            }
            std::array<uint8_t, 128> rrc;
            const unsigned srb_sn = reconfiguration_response ? 7 : session_request ? 6 : registration_response ? 5 : capability_response ? 4 :
                                    as_security_complete ? 3 : security_complete ? 2 : 1;
            registration::BearerTx srb(1, srb_sn);
            size_t size;
            if (protected_srb1) {
                if (!srb.enqueue_protected_srb(nas_response))
                    return 1;
                size = nas_response.size() - 6;
            } else {
                size = xsai_rrc_nas_encode(xsai_ul_information, 0, nas_response.data(),
                                           nas_response.size(), rrc.data(), rrc.size());
                if (!size || !srb.enqueue(std::span(rrc).first(size)))
                    return 1;
            }
            if (!srb.take(buffers.payload) || srb.pending())
                return 1;
            const unsigned used = unsigned(buffers.payload[1]) + 2;
            if (buffers.payload[0] != 1 || used + 5 > buffers.payload.size())
                return 1;
            // The previous downlink SRB1 SDU has been decoded. A separate
            // three-byte STATUS subPDU reports its next expected sequence.
            const uint8_t status[]{1, 3, 0, uint8_t(srb_sn), 0};
            std::copy(std::begin(status), std::end(status), buffers.payload.begin() + used);
            if (used + sizeof(status) < buffers.payload.size())
                buffers.payload[used + sizeof(status)] = 0x3f;
            std::printf("SCF_SRB1_%s rrc_bytes=%zu rlc_ack_sn=%u\n",
                        reconfiguration_response ? "RECONFIGURATION_RESPONSE" : session_request ? "SESSION_REQUEST" :
                        registration_response ? "REGISTRATION_RESPONSE" :
                        capability_response ? "CAPABILITY_RESPONSE" :
                        as_security_complete ? "AS_SECURITY_COMPLETE" :
                        security_complete ? "SECURITY_COMPLETE" : "AUTH_RESPONSE", size, srb_sn);
        } else
#endif
        {
            const uint8_t ue_identity[]{0x46, 0x52, 0x71, 0xc3, 0x20};
            if (xsai_setup_request(ue_identity, buffers.payload.data() + 1) != 6)
                return 1;
            buffers.payload[0] = 0x34;
            if (buffers.payload.size() > 7)
                buffers.payload[7] = 0x3f;
        }
        buffers.scrambling = {rnti, data_id, dmrs_id, scid};
        if (msg3_grant || data_grant || setup_complete || authentication_response || security_complete || protected_srb1) {
            const SlotId at{sfn, slot};
            const SimulatedRu ru;
            SimulatedUe ue(argv[2], argv[3]);
            buffers.iq = ru.uplink(at, ue.uplink(at, 0, buffers.payload, buffers.scrambling));
            std::printf("SCF_FH_IQ sfn=%u slot=%u direction=ul packets=%llu\n", sfn, slot,
                        static_cast<unsigned long long>(ru.iq_packets(IqDirection::uplink)));
        } else {
            transmit(buffers, 0, slot);
            synthesize_pusch_iq(buffers);
        }
        CpuPhy phy;
        phy.start(argv[2], argv[3]);
        const UlGrant grant{0, uint16_t(rnti), 0, 0, 1, uint16_t(data_id), uint16_t(dmrs_id), uint8_t(scid)};
        if (msg3_report) {
            auto wrong = grant;
            wrong.rnti = 1234;
            if (!phy.uplink({0, slot}, wrong, buffers.iq).crc)
                return 1;
        }
        const auto decoded = phy.uplink({sfn, slot}, grant, buffers.iq);
        if (decoded.crc || decoded.payload != buffers.payload)
            return 1;
        if (msg3_report)
            std::printf("SCF_PUSCH_DYNAMIC_RNTI_PASS rnti=%u wrong_crc=fail correct_crc=pass\n", rnti);
        std::printf("%s", msg3_report ? "SCF_MSG3_FIXTURE" : data_grant ? "SCF_DATA_UL_PHY_TB" :
                    reconfiguration_response ? "SCF_RECONFIGURATION_UL_PHY_TB" :
                    session_request ? "SCF_SESSION_UL_PHY_TB" :
                    registration_response ? "SCF_REGISTRATION_UL_PHY_TB" :
                    capability_response ? "SCF_CAPABILITY_UL_PHY_TB" :
                         as_security_complete ? "SCF_AS_SECURITY_UL_PHY_TB" :
                         security_complete ? "SCF_SECURITY_UL_PHY_TB" :
                         authentication_response ? "SCF_AUTH_PHY_TB" :
                         setup_complete ? "SCF_SRB1_PHY_TB" : "SCF_MSG3_PHY_TB");
        for (size_t i = 0; i < (msg3_report ? 7 : decoded.payload.size()); ++i)
            std::printf(" %02x", unsigned(decoded.payload[i]));
        std::puts("");
        return 0;
    }
#endif
    const bool standalone = mode == "--xsai-offline" && argc == 4;
    const bool du = mode == "--xsai-offline-du" && argc == 5;
    const bool peer = mode == "--xsai-offline-peer" && argc == 5;
    if (!standalone && !du && !peer) {
        std::fprintf(stderr, "Usage: %s --xsai-offline PUSCH_ASSETS PDSCH_TABLES\n", argv[0]);
        std::fprintf(stderr, "       %s {--xsai-offline-du|--xsai-offline-peer} PUSCH_ASSETS PDSCH_TABLES MAILBOX_DIR\n", argv[0]);
        return 2;
    }
    try {
        if (peer)
            return run_peer(argv[2], argv[3], argv[4]);
        Controller controller(argv[2], argv[3], du ? argv[4] : nullptr);
#ifdef AERIAL_SCF_ACCESS
        if (!controller.cold_access())
            return 1;
#endif
#ifdef AERIAL_SCF_CORE
#ifdef AERIAL_SCF_OAI
        if (!controller.oai_core())
            return 1;
#else
        if (!controller.real_core())
            return 1;
#endif
        std::puts("XSAI_SCF_OPEN5GS_RADIO_PASS");
        return 0;
#endif
#ifdef AERIAL_SCF_NAS
        if (!controller.nas_registration())
            return 1;
#endif
#ifdef AERIAL_SCF_IP
        if (!controller.ip_session())
            return 1;
        std::puts("XSAI_SCF_IP_SESSION_PASS registered=1 session=1 drb=1 gtpu_dl=1 gtpu_ul=1 ue_udp=1 dn_udp=1");
        return 0;
#endif
        for (unsigned frame = 1; frame <= fapi::LastFrame; ++frame)
            for (unsigned slot = 0; slot < fapi::SlotsPerFrame; ++slot)
                controller.tick({frame, slot});
        if (!controller.verify()) {
            std::fputs("Incomplete SCF FAPI CPU link regression\n", stderr);
            return 1;
        }
        std::puts("XSAI_SCF_FAPI_DCI_LINK_PASS dl=3 ul=2 dl_dci=4 ul_dci=3 bad_dci=2 no_ul_grant=1 no_ul_tb=1 slots=80 rejected_requests=5");
        std::puts("XSAI_SCF_PUCCH_HARQ_PASS ack=3 nack=1 retransmitted=1 released=1 slots=80");
#ifdef AERIAL_SCF_ACCESS
        std::puts("XSAI_SCF_COLD_ACCESS_DATA_PASS sib1=1 prach=1 rar=1 msg3=1 msg4=1 contention_rejected=1 first_dl=1 first_ul=1");
#endif
#ifdef AERIAL_SCF_NAS
        std::puts("XSAI_SCF_NAS_TO_DATA_PASS setup_complete=1 aka=1 nas_security=1 registration_complete=1 first_dl=1 first_ul=1");
#endif
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
