/* SPDX-License-Identifier: Apache-2.0 */
#include <nv_ipc.h>
#include <scf_5g_fapi.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <poll.h>
#include <spawn.h>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char **environ;

namespace {
static_assert(std::endian::native == std::endian::little);
using Bytes = std::vector<uint8_t>;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr size_t HeaderBytes = sizeof(scf_fapi_generic_header_body_t);
constexpr unsigned SlotsPerFrame = 20;

struct Message {
    uint16_t type;
    Bytes control;
    Bytes data;
};

struct PrachReport {
    unsigned pci, configuration, root, zcz, preamble, ta, power;
};

PrachReport read_prach_report(std::istream &input)
{
    std::string tag, extra;
    PrachReport report{};
    if (!(input >> tag >> report.pci >> report.configuration >> report.root >> report.zcz
          >> report.preamble >> report.ta >> report.power)
        || tag != "SCF_PRACH_REPORT" || (input >> extra) || report.pci > 1007
        || report.configuration > 255 || report.root > 137 || report.zcz > 15
        || report.preamble > 63 || report.ta > 3846)
        throw std::runtime_error("Invalid XSAI PRACH detection report");
    return report;
}

PrachReport read_prach_report(const char *filename)
{
    std::ifstream input(filename);
    return read_prach_report(input);
}

Bytes read_ul_bytes(std::istream &input, const std::string &marker, size_t expected)
{
    for (std::string line; std::getline(input, line);) {
        if (!line.starts_with(marker + " "))
            continue;
        std::istringstream report(line);
        std::string tag;
        report >> tag;
        Bytes pdu;
        for (size_t i = 0; i < expected; ++i) {
            unsigned value;
            if (!(report >> std::hex >> value) || value > UINT8_MAX)
                throw std::runtime_error("Invalid decoded PUSCH result byte");
            pdu.push_back(value);
        }
        if (report >> tag)
            throw std::runtime_error("PUSCH result length exceeds the grant");
        return pdu;
    }
    throw std::runtime_error("Missing decoded PUSCH result");
}

Bytes read_msg3(std::istream &input, const std::string &marker, size_t expected)
{
    auto pdu = read_ul_bytes(input, marker, expected);
    if (pdu.front() != 0x34)
        throw std::runtime_error("Expected one 48-bit UL-CCCH PDU");
    return pdu;
}

Bytes read_msg3_fixture(const char *filename)
{
    std::ifstream input(filename);
    return read_msg3(input, "SCF_MSG3_FIXTURE", 7);
}

std::string run_phy(const std::string &runner, const std::vector<unsigned> &fields,
                    std::initializer_list<std::string> texts = {})
{
    std::vector<std::string> arguments{"bash", runner};
    for (const auto value : fields)
        arguments.push_back(std::to_string(value));
    arguments.insert(arguments.end(), texts.begin(), texts.end());
    std::vector<char *> argv;
    for (auto &argument : arguments)
        argv.push_back(argument.data());
    argv.push_back(nullptr);

    int output[2];
    if (pipe2(output, O_CLOEXEC) < 0)
        throw std::runtime_error("Cannot create PHY runner output pipe");
    posix_spawn_file_actions_t actions;
    int status = posix_spawn_file_actions_init(&actions);
    pid_t pid = -1;
    if (!status) {
        status = posix_spawn_file_actions_adddup2(&actions, output[1], STDOUT_FILENO);
        if (!status)
            status = posix_spawn(&pid, "/bin/bash", &actions, nullptr, argv.data(), environ);
        posix_spawn_file_actions_destroy(&actions);
    }
    close(output[1]);
    if (status) {
        close(output[0]);
        throw std::runtime_error("Cannot launch PHY runner");
    }
    std::string log;
    bool overflow = false;
    char buffer[1024];
    ssize_t count;
    do {
        count = read(output[0], buffer, sizeof(buffer));
        if (count > 0) {
            if (!overflow && log.size() + size_t(count) <= 16384)
                log.append(buffer, count);
            else
                overflow = true;
        }
    } while (count > 0 || (count < 0 && errno == EINTR));
    close(output[0]);
    pid_t ended;
    do {
        ended = waitpid(pid, &status, 0);
    } while (ended < 0 && errno == EINTR);
    if (count < 0 || overflow || ended != pid || !WIFEXITED(status) || WEXITSTATUS(status))
        throw std::runtime_error("PHY runner failed");
    return log;
}

template<class T>
std::span<const uint8_t> bytes_of(const T &value)
{
    return {reinterpret_cast<const uint8_t *>(&value), sizeof(value)};
}

template<class T>
T field(std::span<const uint8_t> bytes, size_t offset)
{
    if (offset > bytes.size() || bytes.size() - offset < sizeof(T))
        throw std::runtime_error("Truncated native FAPI field");
    T value{};
    std::memcpy(&value, bytes.data() + offset, sizeof(T));
    return value;
}

template<class Request, class Visitor>
void visit_pdus(const Message &message, Visitor visit)
{
    const size_t api_header = sizeof(scf_fapi_header_t);
    const auto request = field<Request>(message.control, api_header);
    auto pdus = std::span(message.control).subspan(api_header + sizeof(Request));
    for (unsigned i = 0; i < request.num_pdus; ++i) {
        const auto type = field<uint16_t>(pdus, 0);
        const auto size = field<uint16_t>(pdus, 2);
        if (size < 4 || size > pdus.size())
            throw std::runtime_error("Invalid native FAPI PDU size");
        visit(request.sfn, request.slot, type, pdus.subspan(4, size - 4));
        pdus = pdus.subspan(size);
    }
}

class Link {
public:
    Link(const char *prefix, const char *trace) : log_(trace, std::ios::binary)
    {
        if (!log_)
            throw std::runtime_error("Cannot open NVIPC capture");
        nv_ipc_config_t config{};
        config.ipc_transport = NV_IPC_TRANSPORT_SHM;
        if (set_nv_ipc_default_config(&config, NV_IPC_MODULE_PRIMARY) < 0)
            throw std::runtime_error("Cannot initialize NVIPC configuration");
        auto &shm = config.transport_config.shm;
        if (!*prefix || std::strlen(prefix) >= sizeof(shm.prefix))
            throw std::runtime_error("Invalid NVIPC prefix");
        std::strcpy(shm.prefix, prefix);
        shm.cuda_device_id = -1;
        shm.mempool_size[NV_IPC_MEMPOOL_CPU_MSG] = {32768, 128};
        shm.mempool_size[NV_IPC_MEMPOOL_CPU_DATA] = {65536, 128};
        ipc_.reset(create_nv_ipc_interface(&config));
        if (!ipc_)
            throw std::runtime_error("Cannot create NVIPC PHY endpoint");
    }

    void send(unsigned type, std::span<const uint8_t> body, std::span<const uint8_t> data = {})
    {
        Bytes control(HeaderBytes + body.size());
        scf_fapi_generic_header_body_t header{};
        header.hdr.message_count = 1;
        header.body_hdr.type_id = type;
        header.body_hdr.length = body.size();
        std::memcpy(control.data(), &header, HeaderBytes);
        if (!body.empty())
            std::memcpy(control.data() + HeaderBytes, body.data(), body.size());
        nv_ipc_msg_t message{};
        message.msg_id = type;
        message.msg_len = control.size();
        message.data_len = data.size();
        message.data_pool = NV_IPC_MEMPOOL_CPU_DATA;
        if (ipc_->tx_allocate(ipc_.get(), &message, 0) < 0)
            throw std::runtime_error("Cannot allocate NVIPC TX message");
        std::memcpy(message.msg_buf, control.data(), control.size());
        if (!data.empty())
            std::memcpy(message.data_buf, data.data(), data.size());
        if (ipc_->tx_send_msg(ipc_.get(), &message) < 0) {
            ipc_->tx_release(ipc_.get(), &message);
            throw std::runtime_error("Cannot submit NVIPC TX message");
        }
        ipc_->notify(ipc_.get(), 1);
        record(1, control, data);
    }

    std::vector<Message> receive(std::chrono::milliseconds timeout)
    {
        pollfd ready{ipc_->get_fd(ipc_.get()), POLLIN, 0};
        if (ready.fd < 0)
            throw std::runtime_error("NVIPC receive descriptor unavailable");
        int rc;
        do {
            rc = poll(&ready, 1, timeout.count());
        } while (rc < 0 && errno == EINTR);
        if (rc < 0 || (rc && !(ready.revents & POLLIN)))
            throw std::runtime_error("NVIPC receive notification failed");
        if (rc)
            ipc_->get_value(ipc_.get());
        std::vector<Message> result;
        nv_ipc_msg_t raw{};
        while (!ipc_->rx_recv_msg(ipc_.get(), &raw)) {
            if (raw.msg_len < int(HeaderBytes) || raw.data_len < 0) {
                ipc_->rx_release(ipc_.get(), &raw);
                throw std::runtime_error("Invalid NVIPC control or data length");
            }
            Message message{};
            const auto *control = static_cast<const uint8_t *>(raw.msg_buf);
            const auto *data = static_cast<const uint8_t *>(raw.data_buf);
            message.control.assign(control, control + raw.msg_len);
            if (raw.data_len)
                message.data.assign(data, data + raw.data_len);
            ipc_->rx_release(ipc_.get(), &raw);
            scf_fapi_generic_header_body_t header{};
            std::memcpy(&header, message.control.data(), HeaderBytes);
            if (header.hdr.message_count != 1)
                throw std::runtime_error("Expected one FAPI message per NVIPC entry");
            message.type = header.body_hdr.type_id;
            record(0, message.control, message.data);
            result.push_back(std::move(message));
        }
        return result;
    }

private:
    struct Destroy {
        void operator()(nv_ipc_t *ipc) const { ipc->ipc_destroy(ipc); }
    };
    void record(uint8_t direction, std::span<const uint8_t> control, std::span<const uint8_t> data)
    {
        const std::array<uint32_t, 2> sizes{uint32_t(control.size()), uint32_t(data.size())};
        log_.put(direction);
        log_.write(reinterpret_cast<const char *>(sizes.data()), sizeof(sizes));
        log_.write(reinterpret_cast<const char *>(control.data()), control.size());
        if (!data.empty())
            log_.write(reinterpret_cast<const char *>(data.data()), data.size());
        if (!log_)
            throw std::runtime_error("Unable to save NVIPC packet");
    }
    std::unique_ptr<nv_ipc_t, Destroy> ipc_;
    std::ofstream log_;
};

void start(Link &link)
{
    bool configured = false;
    const auto deadline = Clock::now() + 30s;
    while (Clock::now() < deadline) {
        for (const auto &request : link.receive(100ms)) {
            if (request.type == SCF_FAPI_CONFIG_REQUEST && !configured && request.control.size() > HeaderBytes) {
                const std::array<uint8_t, sizeof(scf_fapi_config_response_body_t)> response{};
                link.send(SCF_FAPI_CONFIG_RESPONSE, response);
                configured = true;
                std::printf("SCF_NATIVE_CONFIG_REQUEST bytes=%zu\n", request.control.size());
            } else if (request.type == SCF_FAPI_START_REQUEST && configured) {
                std::puts("SCF_NATIVE_START_REQUEST");
                return;
            } else {
                throw std::runtime_error("Unexpected FAPI message during native OAI startup");
            }
        }
    }
    throw std::runtime_error("Timed out waiting for CONFIG.request or START.request");
}

struct ColdAccess {
    ColdAccess(PrachReport detected, Bytes fixture, std::string runner, std::string ack, std::string pdsch,
               std::string prach, std::string srb1, std::string connected, std::string connected_uci, std::string auth, std::string security, std::string security_ul, std::string access_security, std::string access_security_ul, std::string capability, std::string capability_ul,
               std::string registration, std::string registration_ul,
               std::string configuration, std::string session,
               std::string reconfiguration, std::string reconfiguration_ul, std::string data_runner_path,
               std::string data_downlink)
        : report(detected), msg3_fixture(std::move(fixture)), phy_runner(std::move(runner)),
          ack_runner(std::move(ack)), pdsch_runner(std::move(pdsch)), prach_runner(std::move(prach)),
          srb1_runner(std::move(srb1)), connected_runner(std::move(connected)), connected_uci_runner(std::move(connected_uci)), auth_runner(std::move(auth)), security_runner(std::move(security)), security_ul_runner(std::move(security_ul)), access_security_runner(std::move(access_security)), access_security_ul_runner(std::move(access_security_ul)), capability_runner(std::move(capability)),
          capability_ul_runner(std::move(capability_ul)), registration_runner(std::move(registration)),
          registration_ul_runner(std::move(registration_ul)), configuration_runner(std::move(configuration)),
          session_runner(std::move(session)), reconfiguration_runner(std::move(reconfiguration)),
          reconfiguration_ul_runner(std::move(reconfiguration_ul)), data_runner(std::move(data_runner_path)),
          data_dl_runner(std::move(data_downlink)) {}

    enum class DownlinkProfile { msg4, authentication, security, access_security, capability, registration,
                                 configuration, reconfiguration_head, reconfiguration_tail, data };
    enum class UplinkPhase { authentication, security, access_security, capability, registration, session, reconfiguration, data };
    static constexpr std::array<unsigned, 9> DownlinkRbs{48, 19, 12, 7, 8, 20, 18, 48, 6};
    static constexpr std::array<unsigned, 9> DownlinkBytes{225, 66, 42, 24, 28, 72, 63, 169, 21};

    static const char *uplink_phase_name(UplinkPhase phase)
    {
        switch (phase) {
        case UplinkPhase::authentication: return "AUTH";
        case UplinkPhase::security: return "SECURITY";
        case UplinkPhase::access_security: return "AS_SECURITY";
        case UplinkPhase::capability: return "CAPABILITY";
        case UplinkPhase::registration: return "REGISTRATION";
        case UplinkPhase::session: return "SESSION";
        case UplinkPhase::reconfiguration: return "RECONFIGURATION";
        case UplinkPhase::data: return "DATA";
        }
        throw std::logic_error("Invalid SRB1 uplink phase");
    }

    struct DownlinkGrant {
        std::array<unsigned, 3> key; // SFN, slot, PDU index
        unsigned tb_bytes, bwp_start, rb_start, data_id, dmrs_id, scid, rb_size, mcs, dmrs_mask, symbols;
    };

    bool handle_msg3() const { return !msg3_fixture.empty() || !phy_runner.empty(); }

    DownlinkGrant bootstrap_grant(unsigned sfn, unsigned slot, const scf_fapi_pdsch_pdu_t &dl,
                                  std::span<const uint8_t> data, bool sib1)
    {
        if (!sib1)
            return downlink_grant(sfn, slot, dl, data, DownlinkProfile::capability);
        const auto cw = field<scf_fapi_pdsch_codeword_t>(data, sizeof(dl));
        const auto phy = field<scf_fapi_pdsch_pdu_end_t>(data, sizeof(dl) + sizeof(cw));
        if (dl.num_codewords != 1 || cw.tb_size != 129 || cw.mcs_index != 5 || cw.mcs_table ||
            cw.qam_mod_order != 2 || cw.rv_index || phy.rb_size != 16 || phy.start_sym_index != 2 ||
            phy.num_symbols != 10 || phy.dl_dmrs_sym_pos != 0x0244 || phy.num_of_layers != 1 ||
            phy.dmrs_config_type || phy.num_dmrs_cdm_grps_no_data != 2 || phy.dmrs_ports != 1)
            throw std::runtime_error("Unexpected SIB1 PDSCH allocation");
        return {{sfn, slot, dl.pdu_index}, cw.tb_size, dl.bwp.bwp_start, phy.rb_start,
                phy.data_scrambling_id, phy.dl_dmrs_scrambling_id, phy.sc_id,
                phy.rb_size, cw.mcs_index, phy.dl_dmrs_sym_pos, phy.num_symbols};
    }

    void decode_bootstrap(const DownlinkGrant &grant, unsigned rnti, std::span<const uint8_t> tx, bool sib1)
    {
        const auto body = encode_hex(tx);
        const auto result = run_phy(bootstrap_runner, {grant.key[0], grant.key[1], rnti, grant.bwp_start,
                                    grant.rb_start, grant.data_id, grant.dmrs_id, grant.scid},
                                    {body, sib1 ? "sib1" : "rar"});
        std::istringstream decoded(result);
        std::string tag, tb, extra;
        unsigned decision;
        if (!(decoded >> tag >> decision) || tag != "SCF_CONNECTED_DL_UE_HARQ" || decision ||
            !(decoded >> tag >> tb) || tag != "SCF_CONNECTED_DL_PHY_TB" || tb != body || (decoded >> extra))
            throw std::runtime_error("Simulated UE could not decode the native bootstrap PDSCH");
        std::printf("SCF_NATIVE_%s_PHY_RX sfn=%u slot=%u rnti=%u tb_bytes=%u\n",
                    sib1 ? "SIB1" : "RAR", grant.key[0], grant.key[1], rnti, grant.tb_bytes);
    }

    void check_rar(const Message &message)
    {
        const auto header = field<scf_fapi_tx_data_req_t>(message.control, sizeof(scf_fapi_header_t));
        if (!rar_index || header.sfn != rar_sfn || header.slot != rar_slot || header.num_pdus != 1)
            return;
        const auto pdu = field<scf_fapi_tx_data_pdu_info_t>(
            message.control, sizeof(scf_fapi_header_t) + sizeof(header));
        if (pdu.pdu_index != *rar_index || pdu.pdu_len > message.data.size())
            throw std::runtime_error("RAR TX_DATA does not match the OAI PDSCH");
        if (rar_iq_grant)
            decode_bootstrap(*rar_iq_grant, ra_rnti, std::span(message.data).first(pdu.pdu_len), false);
        for (size_t offset = 0; offset < pdu.pdu_len;) {
            const auto subheader = message.data[offset++];
            if (subheader & 0x40) {
                if (pdu.pdu_len - offset < 7)
                    throw std::runtime_error("Truncated RAR subPDU");
                if ((subheader & 63) == report.preamble) {
                    tc_rnti = (unsigned(message.data[offset + 5]) << 8) | message.data[offset + 6];
                    std::printf("SCF_NATIVE_RAR_PAYLOAD sfn=%u slot=%u rapid=%u tc_rnti=%u\n",
                                header.sfn, header.slot, report.preamble, tc_rnti);
                    return;
                }
                offset += 7;
            }
            if (!(subheader & 0x80))
                break;
        }
        throw std::runtime_error("OAI RAR does not contain the requested preamble");
    }

    void submit_msg3(Link &link, uint16_t sfn, uint16_t slot, const scf_fapi_pusch_pdu_t &grant,
                     const scf_fapi_pusch_data_t &data)
    {
        if (data.tb_size < 7 || data.tb_size > 65536)
            throw std::runtime_error("Msg3 TB cannot carry the CCCH fixture");
        Bytes tb;
        if (phy_runner.empty()) {
            tb.resize(data.tb_size);
            std::ranges::copy(msg3_fixture, tb.begin());
            if (msg3_fixture.size() < tb.size())
                tb[msg3_fixture.size()] = 0x3f; // UL-SCH padding LCID
        } else {
            if (data.rv_index != 0 || grant.frequency_hopping || grant.dmrs_config_type != 0
                || grant.resource_alloc != 1 || grant.num_of_layers != 1 || grant.dmrs_ports != 1
                || grant.num_dmrs_cdm_groups_no_data != 2 || grant.bwp.bwp_start || grant.rb_start
                || grant.transform_precoding != 1 || grant.mcs_table != 0 || grant.qam_mod_order != 2
                || grant.bwp.scs != 1 || grant.bwp.cyclic_prefix)
                throw std::runtime_error("Native Msg3 grant is outside the CPU PHY profile");
            const auto output = run_phy(phy_runner, {sfn, slot, tc_rnti, grant.rb_size, grant.mcs_index,
                                        grant.start_symbol_index, grant.num_of_symbols, grant.ul_dmrs_sym_pos,
                                        data.tb_size, grant.data_scrambling_id, grant.ul_dmrs_scrambling_id, grant.scid});
            std::istringstream decoded(output);
            tb = read_msg3(decoded, "SCF_MSG3_PHY_TB", data.tb_size);
        }
        std::copy_n(tb.begin() + 1, msg3_identity.size(), msg3_identity.begin());
        send_ul_tb(link, sfn, slot, grant, data, tb);
        std::printf("SCF_NATIVE_MSG3_%s_RX sfn=%u slot=%u tc_rnti=%u tb_bytes=%u\n",
                    phy_runner.empty() ? "FIXTURE" : "PHY", sfn, slot, tc_rnti, data.tb_size);
    }

    void send_ul_tb(Link &link, uint16_t sfn, uint16_t slot, const scf_fapi_pusch_pdu_t &grant,
                    const scf_fapi_pusch_data_t &data, const Bytes &tb)
    {
        struct CrcBody {
            uint16_t sfn, slot, count;
            scf_fapi_crc_info_t crc;
            scf_fapi_crc_end_info_t measurement;
        } __attribute__((packed));
        struct DataBody {
            uint16_t sfn, slot, count;
            scf_fapi_rx_data_pdu_t data;
        } __attribute__((packed));
        const CrcBody crc{sfn, slot, 1, {grant.handle, grant.rnti, data.harq_process_id, 0, 0},
                          {UINT8_MAX, uint16_t(report.ta), UINT16_MAX}};
        const DataBody rx{sfn, slot, 1, {grant.handle, grant.rnti, data.harq_process_id, data.tb_size,
                                        UINT8_MAX, uint16_t(report.ta), UINT16_MAX}};
        link.send(SCF_FAPI_CRC_INDICATION, bytes_of(crc));
        link.send(SCF_FAPI_RX_DATA_INDICATION, bytes_of(rx), tb);
    }

    static void validate_srb1_grant(const scf_fapi_pusch_pdu_t &grant, const scf_fapi_pusch_data_t &data)
    {
        if (data.rv_index || grant.frequency_hopping || grant.dmrs_config_type
            || grant.resource_alloc != 1 || grant.num_of_layers != 1 || grant.dmrs_ports != 1
            || grant.num_dmrs_cdm_groups_no_data != 2 || grant.bwp.bwp_start || grant.rb_start
            || grant.transform_precoding != 1 || grant.mcs_table != 0 || grant.qam_mod_order != 2
            || grant.bwp.scs != 1 || grant.bwp.cyclic_prefix || !data.new_data_indicator)
            throw std::runtime_error("Native SRB1 PUSCH grant is outside the configured PHY profile");
    }

    void submit_srb1(Link &link, uint16_t sfn, uint16_t slot, const scf_fapi_pusch_pdu_t &grant,
                     const scf_fapi_pusch_data_t &data)
    {
        validate_srb1_grant(grant, data);
        if (msg4_decoded.empty())
            throw std::runtime_error("Missing decoded Msg4 for initial SRB1");
        const auto output = run_phy(srb1_runner, {sfn, slot, tc_rnti, grant.rb_size, grant.mcs_index,
                                   grant.start_symbol_index, grant.num_of_symbols, grant.ul_dmrs_sym_pos,
                                   data.tb_size, grant.data_scrambling_id, grant.ul_dmrs_scrambling_id, grant.scid},
                                   {msg4_decoded});
        std::istringstream decoded(output);
        const auto tb = read_ul_bytes(decoded, "SCF_SRB1_PHY_TB", data.tb_size);
        if (tb.size() < 7 || (tb[0] & 0xbf) != 1)
            throw std::runtime_error("Expected SRB1 in the first native scheduled transport block");
        send_ul_tb(link, sfn, slot, grant, data, tb);
        sent_srb1 = true;
        std::printf("SCF_NATIVE_SRB1_PHY_RX sfn=%u slot=%u rnti=%u rb=%u mcs=%u tb_bytes=%u\n",
                    sfn, slot, tc_rnti, grant.rb_size, grant.mcs_index, data.tb_size);
    }

    void submit_dedicated_uplink(Link &link, uint16_t sfn, uint16_t slot, const scf_fapi_pusch_pdu_t &grant,
                                 const scf_fapi_pusch_data_t &data, UplinkPhase phase)
    {
        validate_srb1_grant(grant, data);
        const bool security = phase == UplinkPhase::security;
        const bool access = phase == UplinkPhase::access_security;
        const bool capability = phase == UplinkPhase::capability;
        const bool registration = phase == UplinkPhase::registration;
        const bool session = phase == UplinkPhase::session;
        const bool reconfiguration = phase == UplinkPhase::reconfiguration;
        const bool user_data = phase == UplinkPhase::data;
        const auto &runner = user_data ? data_runner : reconfiguration ? reconfiguration_ul_runner : session ? session_runner : registration ? registration_ul_runner : capability ? capability_ul_runner : access ? access_security_ul_runner :
                             security ? security_ul_runner : auth_runner;
        if (runner.empty())
            return;
        std::vector<unsigned> params{sfn, slot, tc_rnti, grant.rb_size, grant.mcs_index, grant.start_symbol_index,
                                     grant.num_of_symbols, grant.ul_dmrs_sym_pos, data.tb_size, grant.data_scrambling_id,
                                     grant.ul_dmrs_scrambling_id, grant.scid};
        if (user_data)
            params.push_back(data_ul_count);
        const auto output = run_phy(runner, params);
        std::istringstream decoded(output);
        const auto tb = read_ul_bytes(decoded, user_data ? "SCF_DATA_UL_PHY_TB" : reconfiguration ? "SCF_RECONFIGURATION_UL_PHY_TB" :
                                      session ? "SCF_SESSION_UL_PHY_TB" : registration ? "SCF_REGISTRATION_UL_PHY_TB" :
                                      capability ? "SCF_CAPABILITY_UL_PHY_TB" :
                                      access ? "SCF_AS_SECURITY_UL_PHY_TB" : security ?
                                      "SCF_SECURITY_UL_PHY_TB" : "SCF_AUTH_PHY_TB", data.tb_size);
        if (tb.size() < 7 || (tb[0] & 0xbf) != (user_data ? 4 : 1))
            throw std::runtime_error("Unexpected logical channel in the decoded dedicated uplink");
        send_ul_tb(link, sfn, slot, grant, data, tb);
        switch (phase) {
        case UplinkPhase::authentication: authentication_received = true; break;
        case UplinkPhase::security: security_ul_received = true; break;
        case UplinkPhase::access_security: access_security_ul_received = true; break;
        case UplinkPhase::capability: capability_ul_received = true; break;
        case UplinkPhase::registration: registration_ul_received = true; break;
        case UplinkPhase::session: session_ul_received = true; break;
        case UplinkPhase::reconfiguration: reconfiguration_ul_received = true; break;
        case UplinkPhase::data: ++data_ul_count; data_sr_sent = false; break;
        }
        std::printf("SCF_NATIVE_%s%s_PHY_RX sfn=%u slot=%u rnti=%u tb_bytes=%u\n",
                    uplink_phase_name(phase), phase == UplinkPhase::authentication ? "" : "_UL",
                    sfn, slot, tc_rnti, data.tb_size);
    }

    DownlinkGrant downlink_grant(unsigned sfn, unsigned slot, const scf_fapi_pdsch_pdu_t &dl,
                                 std::span<const uint8_t> data, DownlinkProfile profile)
    {
        if (dl.num_codewords != 1 || dl.pdu_bitmap || dl.bwp.scs != 1 || dl.bwp.cyclic_prefix)
            throw std::runtime_error("Unsupported native PDSCH codeword allocation");
        const auto cw = field<scf_fapi_pdsch_codeword_t>(data, sizeof(dl));
        const auto pdu = field<scf_fapi_pdsch_pdu_end_t>(data, sizeof(dl) + sizeof(cw));
        const bool user_data = profile == DownlinkProfile::data;
        const unsigned rb = user_data ? pdu.rb_size : DownlinkRbs[unsigned(profile)];
        const unsigned tb_bytes = user_data ? cw.tb_size : DownlinkBytes[unsigned(profile)];
        const unsigned mcs = user_data ? cw.mcs_index : profile == DownlinkProfile::msg4 ? 1 : 0;
        const bool supported_dmrs = pdu.dl_dmrs_sym_pos == 0x0884 || (user_data && pdu.dl_dmrs_sym_pos == 0x0804);
        if (cw.qam_mod_order != 2 || cw.mcs_index != mcs || cw.mcs_table || cw.rv_index || cw.tb_size != tb_bytes
            || pdu.num_of_layers != 1 || pdu.transmission_scheme || pdu.ref_point
            || pdu.dmrs_config_type || !supported_dmrs
            || pdu.num_dmrs_cdm_grps_no_data != 2 || pdu.dmrs_ports != 1
            || pdu.resource_alloc != 1 || pdu.vrb_to_prb_mapping || pdu.rb_size != rb
            || unsigned(pdu.rb_start) + pdu.rb_size > dl.bwp.bwp_size
            || pdu.start_sym_index != 1 || (pdu.num_symbols != 13 && (!user_data || pdu.num_symbols != 12)))
            throw std::runtime_error("Native PDSCH allocation does not match the selected offline profile");
        return {{sfn, slot, dl.pdu_index}, cw.tb_size, dl.bwp.bwp_start,
                pdu.rb_start, pdu.data_scrambling_id, pdu.dl_dmrs_scrambling_id, pdu.sc_id,
                pdu.rb_size, cw.mcs_index, pdu.dl_dmrs_sym_pos, pdu.num_symbols};
    }

    void capture_downlink_tx(const Message &message, size_t tb_bytes)
    {
        const auto header = field<scf_fapi_tx_data_req_t>(message.control, sizeof(scf_fapi_header_t));
        size_t offset = sizeof(scf_fapi_header_t) + sizeof(header);
        for (unsigned index = 0; index < header.num_pdus; ++index) {
            const auto pdu = field<scf_fapi_tx_data_pdu_info_t>(message.control, offset);
            offset += sizeof(pdu);
            const auto tag = field<uint16_t>(message.control, offset);
            const auto length = field<uint16_t>(message.control, offset + 2);
            const auto data_offset = field<uint32_t>(message.control, offset + 4);
            offset += 8;
            if (pdu.num_tlv != 1 || tag != 2 || length != pdu.pdu_len ||
                data_offset > message.data.size() || length > message.data.size() - data_offset)
                throw std::runtime_error("Invalid NVIPC TX_DATA payload offset");
            if (!tb_bytes || length == tb_bytes) {
                const auto begin = message.data.begin() + data_offset;
                downlink_tx.emplace(std::array<unsigned, 3>{header.sfn, header.slot, pdu.pdu_index}, Bytes(begin, begin + length));
            }
        }
    }

    static std::string encode_hex(std::span<const uint8_t> bytes)
    {
        constexpr std::string_view digits = "0123456789abcdef";
        std::string hex;
        hex.reserve(2 * bytes.size());
        for (const auto byte : bytes) {
            hex.push_back(digits[byte >> 4]);
            hex.push_back(digits[byte & 15]);
        }
        return hex;
    }

    void decode_msg4()
    {
        if (!msg4_grant || msg4_feedback)
            return;
        const auto &grant = *msg4_grant;
        const auto tx = downlink_tx.find(grant.key);
        if (tx == downlink_tx.end())
            return;
        if (tx->second.size() != grant.tb_bytes)
            throw std::runtime_error("Native Msg4 PDSCH and TX_DATA lengths differ");
        const auto output = run_phy(pdsch_runner, {grant.key[0], grant.key[1], tc_rnti, grant.bwp_start,
                                   grant.rb_start, grant.data_id, grant.dmrs_id, grant.scid},
                                   {encode_hex(tx->second), encode_hex(msg3_identity)});
        std::istringstream decoded(output);
        std::string tag, extra;
        unsigned value;
        if (!(decoded >> tag >> value) || tag != "SCF_MSG4_UE_HARQ" || value > 2)
            throw std::runtime_error("Invalid Msg4 UE PHY feedback decision");
        if (!srb1_runner.empty()) {
            if (!(decoded >> tag >> msg4_decoded) || tag != "SCF_MSG4_PHY_TB" ||
                msg4_decoded.size() != grant.tb_bytes * 2 || msg4_decoded != encode_hex(tx->second))
                throw std::runtime_error("Native Msg4 serial result does not match the transmitted transport block");
        }
        if (decoded >> extra)
            throw std::runtime_error("Unexpected native Msg4 PHY output");
        msg4_feedback = value;
        std::printf("SCF_NATIVE_MSG4_PHY_DECISION sfn=%u slot=%u tc_rnti=%u feedback=%u\n",
                    grant.key[0], grant.key[1], tc_rnti, value);
    }

    void decode_dedicated(const DownlinkGrant &grant, std::span<const uint8_t> wire,
                          const std::string &runner, DownlinkProfile profile)
    {
        const auto &key = grant.key;
        const auto expected = encode_hex(wire);
        constexpr std::array<const char *, 9> modes{"", "--dedicated", "--security", "--access-security", "--capability",
                                                      "--registration", "--configuration", "--reconfiguration-head", "--reconfiguration-tail"};
        constexpr std::array<const char *, 10> labels{"", "CONNECTED", "SECURITY", "AS_SECURITY", "CAPABILITY",
                                                       "REGISTRATION", "CONFIGURATION", "RECONFIGURATION", "RECONFIGURATION", "DATA"};
        std::vector<unsigned> params{key[0], key[1], tc_rnti, grant.bwp_start, grant.rb_start, grant.data_id,
                                     grant.dmrs_id, grant.scid};
        const bool user_data = profile == DownlinkProfile::data;
        if (user_data)
            params.insert(params.end(), {grant.rb_size, grant.mcs, grant.tb_bytes, grant.dmrs_mask, grant.symbols});
        const auto output = user_data ? run_phy(runner, params, {expected})
                                      : run_phy(runner, params, {expected, modes[unsigned(profile)]});
        std::istringstream decoded(output);
        std::string tag, tb, extra;
        unsigned decision;
        if (!(decoded >> tag >> decision) || tag != "SCF_CONNECTED_DL_UE_HARQ" || decision != 0
            || !(decoded >> tag >> tb) || tag != "SCF_CONNECTED_DL_PHY_TB" || tb != expected
            || (decoded >> extra))
            throw std::runtime_error("Connected UE PDSCH did not decode the scheduled downlink TB");
        std::printf("SCF_NATIVE_%s_DL_PHY_RX sfn=%u slot=%u rnti=%u tb_bytes=%u\n",
                    labels[unsigned(profile)], key[0], key[1], tc_rnti, grant.tb_bytes);
    }

    void decode_connected_downlink()
    {
        for (const auto &[key, grant] : connected_grants) {
            const auto tx = downlink_tx.find(key);
            if (tx == downlink_tx.end())
                continue;
            decode_dedicated(grant, tx->second, connected_runner, DownlinkProfile::authentication);
            ++connected_decoded;
            downlink_tx.erase(tx);
        }
    }

    void decode_one_downlink(const std::optional<DownlinkGrant> &grant, bool &done, const std::string &runner,
                             DownlinkProfile profile)
    {
        if (done || !grant)
            return;
        const auto tx = downlink_tx.find(grant->key);
        if (tx == downlink_tx.end())
            return;
        decode_dedicated(*grant, tx->second, runner, profile);
        done = true;
        downlink_tx.erase(tx);
    }

    void decode_feedback_downlink(unsigned frame, unsigned slot)
    {
        const std::array<const std::string *, 10> runners{
            &pdsch_runner, &connected_runner, &security_runner, &access_security_runner,
            &capability_runner, &registration_runner, &configuration_runner, &reconfiguration_runner,
            &reconfiguration_runner, &data_dl_runner};
        constexpr unsigned cycle = 1024 * SlotsPerFrame;
        const unsigned current = frame * SlotsPerFrame + slot;
        const auto expired = [current](const auto &key) {
            const unsigned scheduled = key[0] * SlotsPerFrame + key[1];
            const unsigned age = (current + cycle - scheduled) % cycle;
            return age >= SlotsPerFrame && age < cycle / 2;
        };
        // DL_TTI and TX_DATA can arrive in different receive windows.
        for (auto pending = feedback_grants.begin(); pending != feedback_grants.end();) {
            const auto &[grant, profile] = *pending;
            const auto tx = downlink_tx.find(grant.key);
            if (tx == downlink_tx.end()) {
                if (expired(grant.key))
                    pending = feedback_grants.erase(pending);
                else
                    ++pending;
                continue;
            }
            decode_dedicated(grant, tx->second, *runners[unsigned(profile)], profile);
            if (profile == DownlinkProfile::reconfiguration_tail || profile == DownlinkProfile::reconfiguration_head) {
                const auto &tb = tx->second;
                const unsigned mac = (tb[0] & 0x40) ? 3 : 2;
                if (tb.size() < mac + 3 || (tb[0] & 0xbf) != 1 || !(tb[mac] & 0x80) || tb[mac + 1] != 6)
                    throw std::runtime_error("Unexpected RRC reconfiguration SRB1 segment");
                const unsigned segment = (tb[mac] >> 4) & 3;
                reconfiguration_decoded |= segment == 0 || segment == 2;
            }
            if (profile == DownlinkProfile::data)
                observe_data_reply(tx->second);
            downlink_tx.erase(tx);
            pending = feedback_grants.erase(pending);
        }
        std::erase_if(downlink_tx, [&expired](const auto &entry) { return expired(entry.first); });
    }

    void observe_data_reply(std::span<const uint8_t> tb)
    {
        while (!tb.empty()) {
            const unsigned lcid = tb.front() & 63;
            if (lcid == 63)
                return;
            if (lcid == 61 && tb.size() >= 2) {
                tb = tb.subspan(2);
                continue;
            }
            const unsigned mac = (tb.front() & 64) ? 3 : 2;
            if (tb.size() < mac)
                return;
            const unsigned length = mac == 3 ? (unsigned(tb[1]) << 8) | tb[2] : tb[1];
            if (length > tb.size() - mac)
                return;
            const auto pdu = tb.subspan(mac, length);
            tb = tb.subspan(mac + length);
            if (lcid != 4 || pdu.size() != 40 || (pdu[0] & 0xbc) != 0x80 || !(pdu[3] & 0x80))
                continue;
            const auto ip = pdu.subspan(6);
            constexpr std::array<uint8_t, 4> peer{198, 51, 100, 7};
            if (ip[0] != 0x45 || !std::equal(peer.begin(), peer.end(), ip.begin() + 12))
                continue;
            if (ip[9] == 1 && ip[20] == 0 && ip[24] == 0x27 && ip[25] == 1)
                data_replies |= 1;
            constexpr std::string_view udp_reply{"NET-OK"};
            if (ip[9] == 17 && std::equal(udp_reply.begin(), udp_reply.end(), ip.begin() + 28))
                data_replies |= 2;
        }
    }

    void report_connected_uci(Link &link, uint16_t sfn, uint16_t slot, const scf_fapi_pucch_pdu_t &pucch)
    {
        if (pucch.format_type != 2 || pucch.bwp.scs != 1 || pucch.bwp.cyclic_prefix || pucch.freq_hop_flag
            || pucch.num_of_symbols != 1 || pucch.prb_size < 1 || pucch.prb_size > 16
            || pucch.bit_len_harq < 1 || pucch.bit_len_harq > 4 || pucch.sr_flag > 1 || pucch.bit_len_csi_part_2)
            throw std::runtime_error("Unsupported connected Format 2 PUCCH allocation");
        const auto result = run_phy(connected_uci_runner, {sfn, slot, pucch.rnti,
                                    unsigned(pucch.bwp.bwp_start) + pucch.prb_start, pucch.prb_size,
                                    pucch.start_symbol_index, pucch.dmrs_scrambling_id, pucch.data_scrambling_id,
                                    pucch.bit_len_harq, pucch.sr_flag, pucch.bit_len_csi_part_1}, {"f2"});
        std::istringstream decoded(result);
        std::string tag, extra;
        unsigned bits;
        if (!(decoded >> tag >> bits) || tag != "SCF_NATIVE_FORMAT2_HARQ" || bits >= (1u << pucch.bit_len_harq) || (decoded >> extra))
            throw std::runtime_error("Invalid Format 2 HARQ decoder output");
        struct UciBody {
            uint16_t sfn, slot, count;
            scf_fapi_uci_pdu_t pdu;
            scf_fapi_pucch_format_hdr pucch;
        } __attribute__((packed));
        const uint16_t size = sizeof(UciBody) - 3 * sizeof(uint16_t) + sizeof(scf_fapi_harq_format_2_3_4_info_t) + 1
                            + (pucch.sr_flag ? sizeof(scf_fapi_sr_format_2_3_4_info_t) + 1 : 0);
        const UciBody ack{sfn, slot, 1, {UCI_IND_PDU_TYPE_PUCCH_FORMAT_2_3_4, size},
                          {uint8_t(2 | pucch.sr_flag), pucch.handle, pucch.rnti, 0, UINT8_MAX, UINT16_MAX, UINT16_MAX}};
        const auto header = bytes_of(ack);
        Bytes wire(header.begin(), header.end());
        if (pucch.sr_flag) {
            const scf_fapi_sr_format_2_3_4_info_t sr{1};
            const auto sr_bytes = bytes_of(sr);
            wire.insert(wire.end(), sr_bytes.begin(), sr_bytes.end());
            wire.push_back(0);
        }
        const scf_fapi_harq_format_2_3_4_info_t harq{0, pucch.bit_len_harq};
        const auto harq_bytes = bytes_of(harq);
        wire.insert(wire.end(), harq_bytes.begin(), harq_bytes.end());
        wire.push_back(bits);
        link.send(SCF_FAPI_UCI_INDICATION, wire);
        std::printf("SCF_NATIVE_CONNECTED_UCI_SENT sfn=%u slot=%u rnti=%u harq_payload=%u\n",
                    sfn, slot, tc_rnti, bits);
    }

    void report_connected_format0(Link &link, uint16_t sfn, uint16_t slot, const scf_fapi_pucch_pdu_t &pucch)
    {
        if (pucch.format_type || pucch.bwp.scs != 1 || pucch.bwp.cyclic_prefix || pucch.freq_hop_flag
            || pucch.group_hop_flag || pucch.seq_hop_flag || pucch.num_of_symbols != 1 || pucch.prb_size != 1
            || pucch.bit_len_harq < 1 || pucch.bit_len_harq > 2 || pucch.bit_len_csi_part_1 || pucch.bit_len_csi_part_2)
            throw std::runtime_error("Unsupported connected Format 0 HARQ allocation");
        const auto result = run_phy(connected_uci_runner, {sfn, slot, pucch.rnti,
                                    unsigned(pucch.bwp.bwp_start) + pucch.prb_start, pucch.prb_size,
                                    pucch.start_symbol_index, pucch.hopping_id, pucch.initial_cyclic_shift,
                                    pucch.bit_len_harq, pucch.sr_flag}, {"f0"});
        std::istringstream decoded(result);
        std::string tag, extra;
        unsigned bits;
        if (!(decoded >> tag >> bits) || tag != "SCF_NATIVE_FORMAT0_HARQ" ||
            bits >= (1u << pucch.bit_len_harq) || (decoded >> extra))
            throw std::runtime_error("Invalid Format 0 HARQ decoder output");
        struct UciBody {
            uint16_t sfn, slot, count;
            scf_fapi_uci_pdu_t pdu;
            scf_fapi_pucch_format_hdr pucch;
            scf_fapi_harq_info_t harq;
        } __attribute__((packed));
        const uint16_t size = sizeof(UciBody) - 3 * sizeof(uint16_t) + pucch.bit_len_harq;
        const UciBody ack{sfn, slot, 1, {UCI_IND_PDU_TYPE_PUCCH_FORMAT_0_1, size},
                          {2, pucch.handle, pucch.rnti, 0, UINT8_MAX, UINT16_MAX, UINT16_MAX},
                          {uint8_t(pucch.bit_len_harq), 0}};
        const auto header = bytes_of(ack);
        Bytes wire(header.begin(), header.end());
        for (unsigned bit = 0; bit < pucch.bit_len_harq; ++bit)
            wire.push_back(1 - ((bits >> bit) & 1));
        link.send(SCF_FAPI_UCI_INDICATION, wire);
        std::printf("SCF_NATIVE_CONTINUOUS_FORMAT0_HARQ sfn=%u slot=%u rnti=%u bits=%u payload=%u\n",
                    sfn, slot, tc_rnti, pucch.bit_len_harq, bits);
    }

    void request_nas_uplink(Link &link, uint16_t sfn, uint16_t slot, const scf_fapi_pucch_pdu_t &pucch,
                            UplinkPhase phase)
    {
        if (pucch.format_type || pucch.bwp.scs != 1 || pucch.bwp.cyclic_prefix || pucch.freq_hop_flag
            || pucch.group_hop_flag || pucch.seq_hop_flag || pucch.num_of_symbols != 1 || pucch.prb_size != 1
            || pucch.sr_flag != 1 || pucch.bit_len_harq || pucch.bit_len_csi_part_1 || pucch.bit_len_csi_part_2)
            throw std::runtime_error("Unsupported native format 0 scheduling request");
        const auto result = run_phy(connected_uci_runner, {sfn, slot, pucch.rnti,
                                    unsigned(pucch.bwp.bwp_start) + pucch.prb_start, pucch.prb_size,
                                    pucch.start_symbol_index, pucch.hopping_id, pucch.initial_cyclic_shift}, {"sr"});
        std::istringstream decoded(result);
        std::string tag, extra;
        unsigned sr, cqi;
        if (!(decoded >> tag >> sr >> cqi) || tag != "SCF_NATIVE_FORMAT0_SR" || sr != 1
            || cqi < 148 || cqi > 254 || (decoded >> extra))
            throw std::runtime_error("Invalid Format 0 scheduling request decoder output");
        struct UciBody {
            uint16_t sfn, slot, count;
            scf_fapi_uci_pdu_t pdu;
            scf_fapi_pucch_format_hdr pucch;
            scf_fapi_sr_format_0_1_info_t sr;
        } __attribute__((packed));
        constexpr uint16_t size = sizeof(UciBody) - 3 * sizeof(uint16_t);
        const UciBody indication{sfn, slot, 1, {UCI_IND_PDU_TYPE_PUCCH_FORMAT_0_1, size},
                                 {1, pucch.handle, pucch.rnti, 0, uint8_t(cqi), UINT16_MAX, UINT16_MAX},
                                 {uint8_t(sr), 0}};
        link.send(SCF_FAPI_UCI_INDICATION, bytes_of(indication));
        switch (phase) {
        case UplinkPhase::authentication: auth_sr_sent = true; break;
        case UplinkPhase::security: security_sr_sent = true; break;
        case UplinkPhase::access_security: access_security_sr_sent = true; break;
        case UplinkPhase::capability: capability_sr_sent = true; break;
        case UplinkPhase::registration: registration_sr_sent = true; break;
        case UplinkPhase::session: session_sr_sent = true; break;
        case UplinkPhase::reconfiguration: reconfiguration_sr_sent = true; break;
        case UplinkPhase::data: data_sr_sent = true; break;
        }
        std::printf("SCF_NATIVE_%s_SR_SENT sfn=%u slot=%u rnti=%u cqi=%u\n",
                    uplink_phase_name(phase), sfn, slot, tc_rnti, cqi);
    }

    void acknowledge(Link &link, uint16_t sfn, uint16_t slot, const scf_fapi_pucch_pdu_t &pucch,
                     unsigned decision)
    {
        unsigned bit = decision;
        if (!ack_runner.empty()) {
            if (pucch.format_type || pucch.bwp.scs != 1 || pucch.bwp.cyclic_prefix || pucch.prb_size != 1
                || pucch.seq_hop_flag || pucch.sr_flag || pucch.bit_len_csi_part_1 || pucch.bit_len_csi_part_2
                || pucch.multi_slot_tx_indicator)
                throw std::runtime_error("Unsupported native HARQ PUCCH allocation");
            const auto result = run_phy(ack_runner, {sfn, slot, pucch.bwp.bwp_start, pucch.bwp.bwp_size,
                                        pucch.prb_start, pucch.second_hop_prb, pucch.start_symbol_index,
                                        pucch.num_of_symbols, pucch.freq_hop_flag, pucch.group_hop_flag,
                                        pucch.hopping_id, pucch.initial_cyclic_shift, decision});
            std::istringstream decoded(result);
            std::string tag, extra;
            if (!(decoded >> tag >> bit) || tag != "SCF_PUCCH_PHY_HARQ" || bit != decision || (decoded >> extra))
                throw std::runtime_error("Native PUCCH detector disagrees with the UE decision");
        }
        struct UciBody {
            uint16_t sfn, slot, count;
            scf_fapi_uci_pdu_t pdu;
            scf_fapi_pucch_format_hdr pucch;
            scf_fapi_harq_info_t feedback;
            uint8_t value;
        } __attribute__((packed));
        constexpr uint16_t size = sizeof(UciBody) - 3 * sizeof(uint16_t);
        const UciBody ack{sfn, slot, 1, {UCI_IND_PDU_TYPE_PUCCH_FORMAT_0_1, size},
                          {2, pucch.handle, pucch.rnti, pucch.format_type, UINT8_MAX, UINT16_MAX, UINT16_MAX},
                          {1, uint8_t(bit == 2)}, uint8_t(bit)};
        link.send(SCF_FAPI_UCI_INDICATION, bytes_of(ack));
    }

    void acknowledge_msg4(Link &link, uint16_t sfn, uint16_t slot, const scf_fapi_pucch_pdu_t &pucch)
    {
        if (!pdsch_runner.empty() && !msg4_feedback)
            throw std::runtime_error("Missing Msg4 UE PHY feedback at the OAI PUCCH opportunity");
        const unsigned decision = msg4_feedback.value_or(0);
        if (decision)
            throw std::runtime_error("Simulated UE did not acknowledge the native Msg4");
        acknowledge(link, sfn, slot, pucch, decision);
        ack_time = unsigned(sfn) * SlotsPerFrame + slot;
        std::printf("SCF_NATIVE_MSG4_%s_ACK sfn=%u slot=%u tc_rnti=%u\n",
                    ack_runner.empty() ? "FIXTURE" : "PHY", sfn, slot, tc_rnti);
    }

    void on_slot(Link &link, unsigned frame, unsigned slot, const std::vector<Message> &messages)
    {
        std::optional<scf_fapi_prach_pdu_t> occasion;
        struct FeedbackOccasion {
            uint16_t frame, slot;
            scf_fapi_pucch_pdu_t pdu;
        };
        std::optional<FeedbackOccasion> feedback_occasion, dedicated_feedback, continuous_feedback, auth_sr, security_sr,
                                        access_security_sr, capability_sr, registration_sr, session_sr, reconfiguration_sr, data_sr;
        for (const auto &message : messages) {
            if (message.type == SCF_FAPI_DL_TTI_REQUEST)
                visit_pdus<scf_fapi_dl_tti_req_t>(message, [this](auto sfn, auto at, auto type, auto data) {
                    if (type == DL_TTI_PDU_TYPE_SSB && !have_ssb) {
                        if (!verify_ssb_iq) {
                            have_ssb = true;
                        } else if (!at) {
                            const auto ssb = field<scf_fapi_ssb_pdu_t>(data, 0);
                            if (!ssb.ssb_block_index && ssb.phys_cell_id == report.pci && ssb.bch_payload_flag == 1) {
                                const unsigned mib = ssb.mib_pdu.agg & 0xffffff;
                                const auto output = run_phy(prach_runner, {sfn, at, mib, ssb.ssb_subcarrier_offset, ssb.phys_cell_id}, {"--ssb"});
                                std::istringstream decoded(output);
                                std::string marker, extra;
                                unsigned pci, received_mib;
                                if (!(decoded >> marker >> pci >> received_mib) || marker != "SCF_NATIVE_SSB_RESULT" ||
                                    pci != report.pci || received_mib != mib || (decoded >> extra))
                                    throw std::runtime_error("Simulated UE did not acquire the native OAI MIB from IQ");
                                have_ssb = true;
                                std::printf("SCF_NATIVE_SSB_PHY_RX sfn=%u slot=%u pci=%u\n", sfn, at, pci);
                            }
                        }
                    }
                    if (type != DL_TTI_PDU_TYPE_PDSCH)
                        return;
                    const auto dl = field<scf_fapi_pdsch_pdu_t>(data, 0);
                    if (dl.rnti == 0xffff && !have_sib1) {
                        if (bootstrap_runner.empty())
                            have_sib1 = true;
                        else if (!sib1_iq_grant)
                            sib1_iq_grant = bootstrap_grant(sfn, at, dl, data, true);
                    }
                    if (ra_rnti && dl.rnti == ra_rnti && !rar_index) {
                        rar_index = dl.pdu_index;
                        rar_sfn = sfn;
                        rar_slot = at;
                        if (!bootstrap_runner.empty())
                            rar_iq_grant = bootstrap_grant(sfn, at, dl, data, false);
                        std::printf("SCF_NATIVE_RAR_SCHEDULED sfn=%u slot=%u ra_rnti=%u\n", sfn, at, ra_rnti);
                    }
                    if (have_msg3_grant && dl.rnti == tc_rnti && !have_msg4) {
                        have_msg4 = true;
                        if (!pdsch_runner.empty())
                            msg4_grant = downlink_grant(sfn, at, dl, data, DownlinkProfile::msg4);
                        std::printf("SCF_NATIVE_MSG4_SCHEDULED sfn=%u slot=%u tc_rnti=%u\n", sfn, at, tc_rnti);
                    } else if (sent_srb1 && !connected_runner.empty() && dl.rnti == tc_rnti && !connected_uci_observed) {
                        const auto grant = downlink_grant(sfn, at, dl, data, DownlinkProfile::authentication);
                        connected_grants.emplace(grant.key, grant);
                    } else if (authentication_received && !security_runner.empty() &&
                               dl.rnti == tc_rnti && !security_grant) {
                        security_grant = downlink_grant(sfn, at, dl, data, DownlinkProfile::security);
                    } else if (security_ul_received && !access_security_runner.empty() &&
                               dl.rnti == tc_rnti && !access_security_grant) {
                        access_security_grant = downlink_grant(sfn, at, dl, data, DownlinkProfile::access_security);
                    } else if (access_security_ul_received && !capability_runner.empty() && dl.rnti == tc_rnti &&
                               !capability_grant && field<scf_fapi_pdsch_codeword_t>(data, sizeof(dl)).tb_size == 28) {
                        capability_grant = downlink_grant(sfn, at, dl, data, DownlinkProfile::capability);
                    } else if (capability_ul_received && !registration_runner.empty() && dl.rnti == tc_rnti &&
                               !registration_grant && field<scf_fapi_pdsch_codeword_t>(data, sizeof(dl)).tb_size == 72) {
                        registration_grant = downlink_grant(sfn, at, dl, data, DownlinkProfile::registration);
                    } else if (registration_ul_received && !configuration_runner.empty() && dl.rnti == tc_rnti &&
                               !configuration_grant && field<scf_fapi_pdsch_codeword_t>(data, sizeof(dl)).tb_size == 63) {
                        configuration_grant = downlink_grant(sfn, at, dl, data, DownlinkProfile::configuration);
                    }
                    if (continuous_harq && connected_uci_observed && dl.rnti == tc_rnti) {
                        const auto cw = field<scf_fapi_pdsch_codeword_t>(data, sizeof(dl));
                        const auto pdu = field<scf_fapi_pdsch_pdu_end_t>(data, sizeof(dl) + sizeof(cw));
                        if (reconfiguration_ul_received && !data_dl_runner.empty() && pdu.dl_dmrs_sym_pos == 0x0804 && !cw.rv_index) {
                            const auto profile = DownlinkProfile::data;
                            feedback_grants.emplace_back(downlink_grant(sfn, at, dl, data, profile), profile);
                            return;
                        }
                        const auto found = std::find(DownlinkBytes.begin() + 1, DownlinkBytes.end(), cw.tb_size);
                        if (found != DownlinkBytes.end() && !cw.rv_index) {
                            const auto profile = DownlinkProfile(found - DownlinkBytes.begin());
                            if (profile != DownlinkProfile::reconfiguration_head && profile != DownlinkProfile::reconfiguration_tail)
                                feedback_grants.emplace_back(downlink_grant(sfn, at, dl, data, profile), profile);
                            else if (session_ul_received && !reconfiguration_runner.empty())
                                feedback_grants.emplace_back(downlink_grant(sfn, at, dl, data, profile), profile);
                        }
                    }
                });
            if (message.type == SCF_FAPI_TX_DATA_REQUEST) {
                if (sib1_iq_grant && !have_sib1)
                    capture_downlink_tx(message, sib1_iq_grant->tb_bytes);
                if (rar_index && !tc_rnti)
                    check_rar(message);
                else if (!pdsch_runner.empty() && have_msg3_grant && !msg4_feedback)
                    capture_downlink_tx(message, 225);
                else if (sent_srb1 && !connected_runner.empty() && !connected_uci_observed)
                    capture_downlink_tx(message, 66);
                else if (continuous_harq && connected_uci_observed)
                    capture_downlink_tx(message, 0);
                else if (authentication_received && !security_runner.empty() && !security_decoded)
                    capture_downlink_tx(message, 42);
                else if (security_ul_received && !access_security_runner.empty() && !access_security_decoded)
                    capture_downlink_tx(message, 24);
                else if (access_security_ul_received && !capability_runner.empty() && !capability_decoded)
                    capture_downlink_tx(message, 28);
                else if (capability_ul_received && !registration_runner.empty() && !registration_decoded)
                    capture_downlink_tx(message, 72);
                else if (registration_ul_received && !configuration_runner.empty() && !configuration_decoded)
                    capture_downlink_tx(message, 63);
            }
            if (message.type != SCF_FAPI_UL_TTI_REQUEST)
                continue;
            visit_pdus<scf_fapi_ul_tti_req_t>(message, [&](auto sfn, auto at, auto type, auto data) {
                if (!ra_rnti && sfn == frame && at == slot && type == UL_TTI_PDU_TYPE_PRACH) {
                    // The fixed PRACH fields precede the variable beamforming section.
                    const auto pci = field<uint16_t>(data, 0);
                    if (pci == report.pci) {
                        scf_fapi_prach_pdu_t pdu{};
                        pdu.phys_cell_id = pci;
                        pdu.prach_start_symbol = field<uint8_t>(data, 5);
                        occasion = pdu;
                    }
                }
                if (tc_rnti && type == UL_TTI_PDU_TYPE_PUSCH && !have_msg3_grant) {
                    const auto grant = field<scf_fapi_pusch_pdu_t>(data, 0);
                    if (grant.rnti != tc_rnti || !(grant.pdu_bitmap & 1))
                        throw std::runtime_error("Msg3 grant does not match the RAR temporary RNTI");
                    const auto codeword = field<scf_fapi_pusch_data_t>(data, sizeof(grant));
                    have_msg3_grant = true;
                    std::printf("SCF_NATIVE_MSG3_GRANT sfn=%u slot=%u tc_rnti=%u rb=%u+%u mcs=%u symbols=%u+%u tb_bytes=%u\n",
                                sfn, at, tc_rnti, grant.rb_start, grant.rb_size, grant.mcs_index,
                                grant.start_symbol_index, grant.num_of_symbols, codeword.tb_size);
                    if (handle_msg3())
                        submit_msg3(link, sfn, at, grant, codeword);
                }
                else if (ack_time && !sent_srb1 && !srb1_runner.empty() && type == UL_TTI_PDU_TYPE_PUSCH) {
                    const auto grant = field<scf_fapi_pusch_pdu_t>(data, 0);
                    if (grant.rnti == tc_rnti && (grant.pdu_bitmap & 1))
                        submit_srb1(link, sfn, at, grant, field<scf_fapi_pusch_data_t>(data, sizeof(grant)));
                }
                else if (((auth_sr_sent && !auth_grant_observed) || (security_sr_sent && !security_ul_grant) ||
                           (access_security_sr_sent && !access_security_ul_grant) || (capability_sr_sent && !capability_ul_received) ||
                           (registration_sr_sent && !registration_ul_received) ||
                           (session_sr_sent && !session_ul_received) ||
                           (reconfiguration_sr_sent && !reconfiguration_ul_received) || data_sr_sent)
                         && type == UL_TTI_PDU_TYPE_PUSCH) {
                    const auto grant = field<scf_fapi_pusch_pdu_t>(data, 0);
                    if (grant.rnti == tc_rnti && (grant.pdu_bitmap & 1)) {
                        const auto tb = field<scf_fapi_pusch_data_t>(data, sizeof(grant));
                        const auto phase = reconfiguration_ul_received ? UplinkPhase::data :
                                           session_ul_received ? UplinkPhase::reconfiguration :
                                           registration_ul_received ? UplinkPhase::session :
                                           capability_ul_received ? UplinkPhase::registration :
                                           access_security_ul_grant ? UplinkPhase::capability :
                                           security_ul_grant ? UplinkPhase::access_security :
                                           auth_grant_observed ? UplinkPhase::security : UplinkPhase::authentication;
                        switch (phase) {
                        case UplinkPhase::authentication: auth_grant_observed = true; break;
                        case UplinkPhase::security: security_ul_grant = true; break;
                        case UplinkPhase::access_security: access_security_ul_grant = true; break;
                        case UplinkPhase::capability:
                        case UplinkPhase::registration:
                        case UplinkPhase::session:
                        case UplinkPhase::reconfiguration:
                        case UplinkPhase::data: break;
                        }
                        std::printf("SCF_NATIVE_%s_UL_GRANT sfn=%u slot=%u rnti=%u rb=%u+%u mcs=%u "
                                    "first=%u symbols=%u mask=0x%04x tb_bytes=%u\n", uplink_phase_name(phase),
                                    sfn, at, tc_rnti, grant.rb_start, grant.rb_size, grant.mcs_index,
                                    grant.start_symbol_index, grant.num_of_symbols, grant.ul_dmrs_sym_pos, tb.tb_size);
                        submit_dedicated_uplink(link, sfn, at, grant, tb, phase);
                    }
                }
                if (type == UL_TTI_PDU_TYPE_PUCCH && have_msg4) {
                    const auto pucch = field<scf_fapi_pucch_pdu_t>(data, 0);
                    if (pucch.rnti != tc_rnti)
                        return;
                    if (!pucch.bit_len_harq) {
                        if (auth_ul_requested && connected_uci_observed && !auth_sr_sent && pucch.format_type == 0 && pucch.sr_flag)
                            auth_sr = FeedbackOccasion{sfn, at, pucch};
                        else if (!security_ul_runner.empty() && security_decoded && !security_sr_sent &&
                                 pucch.format_type == 0 && pucch.sr_flag)
                            security_sr = FeedbackOccasion{sfn, at, pucch};
                        else if (!access_security_ul_runner.empty() && access_security_decoded &&
                                 !access_security_sr_sent && pucch.format_type == 0 && pucch.sr_flag)
                            access_security_sr = FeedbackOccasion{sfn, at, pucch};
                        else if (!capability_ul_runner.empty() && capability_decoded && !capability_sr_sent &&
                                 pucch.format_type == 0 && pucch.sr_flag)
                            capability_sr = FeedbackOccasion{sfn, at, pucch};
                        else if (!registration_ul_runner.empty() && registration_decoded && !registration_sr_sent &&
                                 pucch.format_type == 0 && pucch.sr_flag)
                            registration_sr = FeedbackOccasion{sfn, at, pucch};
                        else if (!session_runner.empty() && configuration_decoded && !session_sr_sent &&
                                 pucch.format_type == 0 && pucch.sr_flag)
                            session_sr = FeedbackOccasion{sfn, at, pucch};
                        else if (!reconfiguration_ul_runner.empty() && reconfiguration_decoded && !reconfiguration_sr_sent &&
                                 pucch.format_type == 0 && pucch.sr_flag)
                            reconfiguration_sr = FeedbackOccasion{sfn, at, pucch};
                        else if (!data_runner.empty() && reconfiguration_ul_received && data_ul_count < 2 && !data_sr_sent &&
                                 pucch.format_type == 0 && pucch.sr_flag)
                            data_sr = FeedbackOccasion{sfn, at, pucch};
                        return;
                    }
                    if (handle_msg3() && !ack_time && pucch.format_type <= 1 && pucch.bit_len_harq == 1)
                        feedback_occasion = FeedbackOccasion{sfn, at, pucch};
                    else if (!connected_grants.empty() && !connected_uci_observed)
                        dedicated_feedback = FeedbackOccasion{sfn, at, pucch};
                    else if (continuous_harq && connected_uci_observed)
                        continuous_feedback = FeedbackOccasion{sfn, at, pucch};
                }
            });
        }
        if (sib1_iq_grant && !have_sib1) {
            auto tx = downlink_tx.find(sib1_iq_grant->key);
            if (tx != downlink_tx.end()) {
                decode_bootstrap(*sib1_iq_grant, 0xffff, tx->second, true);
                downlink_tx.erase(tx);
                have_sib1 = true;
            }
        }
        if (!pdsch_runner.empty())
            decode_msg4();
        if (feedback_occasion)
            acknowledge_msg4(link, feedback_occasion->frame, feedback_occasion->slot, feedback_occasion->pdu);
        if (!connected_runner.empty())
            decode_connected_downlink();
        if (dedicated_feedback && connected_decoded) {
            const auto &item = *dedicated_feedback;
            const auto &pdu = item.pdu;
            connected_uci_observed = true;
            std::printf("SCF_NATIVE_CONNECTED_UCI_GRANT sfn=%u slot=%u rnti=%u format=%u harq=%u sr=%u csi=%u "
                        "decoded_pdsch=%u\n", item.frame, item.slot, tc_rnti, pdu.format_type,
                        pdu.bit_len_harq, pdu.sr_flag, pdu.bit_len_csi_part_1, connected_decoded);
            if (!connected_uci_runner.empty())
                report_connected_uci(link, item.frame, item.slot, pdu);
        }
        if (!security_runner.empty())
            decode_one_downlink(security_grant, security_decoded, security_runner, DownlinkProfile::security);
        if (!access_security_runner.empty())
            decode_one_downlink(access_security_grant, access_security_decoded, access_security_runner,
                                DownlinkProfile::access_security);
        if (!capability_runner.empty())
            decode_one_downlink(capability_grant, capability_decoded, capability_runner, DownlinkProfile::capability);
        if (!registration_runner.empty())
            decode_one_downlink(registration_grant, registration_decoded, registration_runner, DownlinkProfile::registration);
        if (!configuration_runner.empty())
            decode_one_downlink(configuration_grant, configuration_decoded, configuration_runner, DownlinkProfile::configuration);
        if (continuous_harq && connected_uci_observed)
            decode_feedback_downlink(frame, slot);
        if (continuous_feedback) {
            const auto &[sfn, slot, pucch] = *continuous_feedback;
            if (pucch.format_type == 2)
                report_connected_uci(link, sfn, slot, pucch);
            else
                report_connected_format0(link, sfn, slot, pucch);
            data_finished = data_ul_count == 2 && data_replies == 3;
        }
        if (data_sr)
            request_nas_uplink(link, data_sr->frame, data_sr->slot, data_sr->pdu, UplinkPhase::data);
        if (reconfiguration_sr)
            request_nas_uplink(link, reconfiguration_sr->frame, reconfiguration_sr->slot, reconfiguration_sr->pdu,
                               UplinkPhase::reconfiguration);
        if (session_sr)
            request_nas_uplink(link, session_sr->frame, session_sr->slot, session_sr->pdu, UplinkPhase::session);
        if (registration_sr)
            request_nas_uplink(link, registration_sr->frame, registration_sr->slot, registration_sr->pdu, UplinkPhase::registration);
        if (capability_sr)
            request_nas_uplink(link, capability_sr->frame, capability_sr->slot, capability_sr->pdu, UplinkPhase::capability);
        if (auth_sr)
            request_nas_uplink(link, auth_sr->frame, auth_sr->slot, auth_sr->pdu, UplinkPhase::authentication);
        if (security_sr)
            request_nas_uplink(link, security_sr->frame, security_sr->slot, security_sr->pdu, UplinkPhase::security);
        if (access_security_sr)
            request_nas_uplink(link, access_security_sr->frame, access_security_sr->slot, access_security_sr->pdu,
                               UplinkPhase::access_security);
        if (!ra_rnti && have_ssb && have_sib1 && occasion) {
            struct Body {
                uint16_t sfn;
                uint16_t slot;
                uint8_t num_pdus;
                scf_fapi_prach_ind_pdu_t pdu;
                scf_fapi_prach_preamble_info_t preamble;
            } __attribute__((packed));
            const auto symbol = occasion->prach_start_symbol;
            if (!prach_runner.empty()) {
                const auto output = run_phy(prach_runner, {frame, slot, symbol});
                std::istringstream decoded(output);
                const auto live = read_prach_report(decoded);
                if (live.pci != report.pci || live.configuration != report.configuration || live.root != report.root
                    || live.zcz != report.zcz || live.preamble != report.preamble)
                    throw std::runtime_error("Live PRACH IQ report disagrees with the simulated UE and cell configuration");
                report = live;
                std::printf("SCF_NATIVE_PRACH_PHY sfn=%u slot=%u symbol=%u preamble=%u ta=%u\n",
                            frame, slot, symbol, report.preamble, report.ta);
            }
            const Body rach{uint16_t(frame), uint16_t(slot), 1,
                            {uint16_t(report.pci), symbol, uint8_t(slot), 0, UINT8_MAX, UINT8_MAX, 1},
                            {uint8_t(report.preamble), uint16_t(report.ta), report.power}};
            link.send(SCF_FAPI_RACH_INDICATION, {reinterpret_cast<const uint8_t *>(&rach), sizeof(rach)});
            ra_rnti = 1 + symbol + 14 * slot;
            std::printf("SCF_NATIVE_RACH_INDICATION sfn=%u slot=%u preamble=%u ta=%u ra_rnti=%u\n",
                        frame, slot, report.preamble, report.ta, ra_rnti);
        }
    }

    PrachReport report;
    Bytes msg3_fixture;
    const bool continuous_harq = std::getenv("XSAI_NATIVE_CONTINUOUS_HARQ") != nullptr;
    const bool verify_ssb_iq = std::getenv("XSAI_NATIVE_SSB_IQ") != nullptr;
    const std::string bootstrap_runner = std::getenv("XSAI_NATIVE_BOOTSTRAP_DL_RUNNER") ?
                                         std::getenv("XSAI_NATIVE_BOOTSTRAP_DL_RUNNER") : "";
    std::vector<std::pair<DownlinkGrant, DownlinkProfile>> feedback_grants;
    std::string phy_runner, ack_runner, pdsch_runner, prach_runner, srb1_runner, connected_runner, connected_uci_runner, auth_runner, security_runner, security_ul_runner, access_security_runner, access_security_ul_runner, capability_runner, capability_ul_runner, registration_runner, registration_ul_runner,
                configuration_runner, session_runner, reconfiguration_runner, reconfiguration_ul_runner,
                data_runner, data_dl_runner, msg4_decoded;
    std::array<uint8_t, 6> msg3_identity{};
    std::optional<DownlinkGrant> msg4_grant, security_grant, access_security_grant, capability_grant, registration_grant, configuration_grant;
    std::map<std::array<unsigned, 3>, DownlinkGrant> connected_grants;
    std::map<std::array<unsigned, 3>, Bytes> downlink_tx;
    std::optional<unsigned> msg4_feedback;
    unsigned connected_decoded = 0;
    bool connected_uci_observed = false, auth_sr_sent = false, auth_grant_observed = false;
    bool auth_ul_requested = false, authentication_received = false, security_decoded = false;
    bool security_sr_sent = false, security_ul_grant = false, security_ul_received = false;
    bool access_security_decoded = false, access_security_sr_sent = false, access_security_ul_grant = false;
    bool access_security_ul_received = false, capability_decoded = false, capability_sr_sent = false, capability_ul_received = false;
    bool registration_decoded = false, registration_sr_sent = false, registration_ul_received = false;
    bool configuration_decoded = false, session_sr_sent = false, session_ul_received = false;
    bool reconfiguration_decoded = false, reconfiguration_sr_sent = false, reconfiguration_ul_received = false;
    unsigned data_ul_count = 0, data_replies = 0;
    bool data_sr_sent = false, data_finished = false;
    unsigned ra_rnti = 0, tc_rnti = 0, rar_sfn = 0, rar_slot = 0;
    std::optional<unsigned> rar_index, ack_time;
    std::optional<DownlinkGrant> sib1_iq_grant, rar_iq_grant;
    bool have_ssb = false, have_sib1 = false, have_msg3_grant = false, have_msg4 = false, sent_srb1 = false;
};

std::map<unsigned, unsigned> tick(Link &link, unsigned count, unsigned hold, std::optional<ColdAccess> &access)
{
    std::map<unsigned, unsigned> counts;
    unsigned processed = 0;
    for (unsigned index = 1; index <= count; ++index) {
        const std::array<uint16_t, 2> at{uint16_t(index / SlotsPerFrame % 1024), uint16_t(index % SlotsPerFrame)};
        link.send(SCF_FAPI_SLOT_INDICATION, {reinterpret_cast<const uint8_t *>(at.data()), sizeof(at)});
        // Native OAI only sends SLOT.response when there are scheduled PDUs in the slot.
        const auto until = Clock::now() + 3ms;
        std::vector<Message> slot_messages;
        while (Clock::now() < until) {
            for (auto &message : link.receive(1ms)) {
                ++counts[message.type];
                if (access)
                    slot_messages.push_back(std::move(message));
            }
        }
        ++processed;
        if (access) {
            access->on_slot(link, at[0], at[1], slot_messages);
            if (access->data_finished || (!access->handle_msg3() && access->have_msg3_grant)
                || (access->ack_time && index >= *access->ack_time + hold))
                break;
        }
    }
    std::printf("SCF_NATIVE_TICKS count=%u\n", processed);
    return counts;
}
}

int main(int argc, char **argv)
{
    if (argc < 4 || argc > 6) {
        std::fprintf(stderr, "Usage: %s PREFIX TRACE SLOT_COUNT [PRACH_REPORT [MSG3_FIXTURE]]\n", argv[0]);
        return 2;
    }
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    try {
        size_t end = 0;
        const std::string argument(argv[3]);
        const auto slots = std::stoul(argument, &end);
        if (!slots || slots > 20480 || end != argument.size())
            throw std::runtime_error("SLOT_COUNT must be between 1 and 20480");
        std::optional<ColdAccess> access;
        const char *runner = std::getenv("XSAI_NATIVE_MSG3_PHY_RUNNER");
        const char *ack = std::getenv("XSAI_NATIVE_MSG4_ACK_RUNNER");
        const char *pdsch = std::getenv("XSAI_NATIVE_MSG4_PDSCH_RUNNER");
        const char *prach = std::getenv("XSAI_NATIVE_PRACH_RUNNER");
        const char *srb1 = std::getenv("XSAI_NATIVE_SRB1_RUNNER");
        const char *connected = std::getenv("XSAI_NATIVE_CONNECTED_DL_RUNNER");
        const char *connected_uci = std::getenv("XSAI_NATIVE_CONNECTED_UCI_RUNNER");
        const char *auth_runner = std::getenv("XSAI_NATIVE_AUTH_PUSCH_RUNNER");
        const char *security = std::getenv("XSAI_NATIVE_SECURITY_DL_RUNNER");
        const char *security_ul = std::getenv("XSAI_NATIVE_SECURITY_UL_RUNNER");
        const char *access_security = std::getenv("XSAI_NATIVE_AS_SECURITY_RUNNER");
        const char *access_security_ul = std::getenv("XSAI_NATIVE_AS_SECURITY_UL_RUNNER");
        const char *capability = std::getenv("XSAI_NATIVE_CAPABILITY_DL_RUNNER");
        const char *capability_ul = std::getenv("XSAI_NATIVE_CAPABILITY_UL_RUNNER");
        const char *registration = std::getenv("XSAI_NATIVE_REGISTRATION_DL_RUNNER");
        const char *registration_ul = std::getenv("XSAI_NATIVE_REGISTRATION_UL_RUNNER");
        const char *configuration = std::getenv("XSAI_NATIVE_CONFIGURATION_DL_RUNNER");
        const char *session = std::getenv("XSAI_NATIVE_SESSION_UL_RUNNER");
        const char *reconfiguration = std::getenv("XSAI_NATIVE_RECONFIGURATION_DL_RUNNER");
        const char *reconfiguration_ul = std::getenv("XSAI_NATIVE_RECONFIGURATION_UL_RUNNER");
        const char *data_runner = std::getenv("XSAI_NATIVE_DATA_UL_RUNNER");
        const char *data_dl = std::getenv("XSAI_NATIVE_DATA_DL_RUNNER");
        unsigned hold = 8;
        if (const char *value = std::getenv("XSAI_NATIVE_POST_ACK_SLOTS")) {
            const std::string arg(value);
            const auto parsed = std::stoul(arg, &end);
            if (parsed < 8 || parsed > slots || end != arg.size())
                throw std::runtime_error("Invalid XSAI_NATIVE_POST_ACK_SLOTS");
            hold = unsigned(parsed);
        }
        if (runner && *runner && argc != 5)
            throw std::runtime_error("The PHY runner requires a PRACH report and excludes the Msg3 fixture");
        if (ack && *ack && (!runner || !*runner))
            throw std::runtime_error("The Msg4 ACK PHY runner requires the Msg3 PHY runner");
        if (pdsch && *pdsch && (!ack || !*ack))
            throw std::runtime_error("The Msg4 PDSCH PHY runner requires the Msg4 PUCCH runner");
        if (prach && *prach && argc < 5)
            throw std::runtime_error("The live PRACH runner requires the cell configuration report");
        if (srb1 && *srb1 && (!pdsch || !*pdsch))
            throw std::runtime_error("SRB1 requires a decoded Msg4 PDSCH");
        if (connected && *connected && (!srb1 || !*srb1))
            throw std::runtime_error("The connected downlink requires native SRB1");
        if (connected_uci && *connected_uci && (!connected || !*connected))
            throw std::runtime_error("Connected UCI requires in-line dedicated PDSCH");
        if (security && *security && (!auth_runner || !*auth_runner))
            throw std::runtime_error("Security Mode Command requires the live authentication response");
        if (security_ul && *security_ul && (!security || !*security))
            throw std::runtime_error("The secure uplink requires a decoded Security Mode Command");
        if (access_security && *access_security && (!security_ul || !*security_ul))
            throw std::runtime_error("Access security requires live NAS Security Mode Complete");
        if (access_security_ul && *access_security_ul && (!access_security || !*access_security))
            throw std::runtime_error("Access security response requires the actual RRC command");
        if ((capability && *capability && (!access_security_ul || !*access_security_ul)) ||
            (capability_ul && *capability_ul && (!capability || !*capability)))
            throw std::runtime_error("Live UE capability requires the matching security and capability runners");
        if ((registration && *registration && (!capability_ul || !*capability_ul)) ||
            (registration_ul && *registration_ul && (!registration || !*registration)))
            throw std::runtime_error("Live registration requires the matching capability and registration runners");
        if ((configuration && *configuration && (!registration_ul || !*registration_ul)) ||
            (session && *session && (!configuration || !*configuration)))
            throw std::runtime_error("Live PDU session request requires registration and configuration runners");
        if ((reconfiguration && *reconfiguration && (!session || !*session || !std::getenv("XSAI_NATIVE_CONTINUOUS_HARQ"))) ||
            (reconfiguration_ul && *reconfiguration_ul && (!reconfiguration || !*reconfiguration)))
            throw std::runtime_error("Live reconfiguration requires the session and continuous HARQ runners");
        if (((data_runner && *data_runner) || (data_dl && *data_dl)) && (!reconfiguration_ul || !*reconfiguration_ul))
            throw std::runtime_error("Native data requires RRC reconfiguration completion");
        if (argc >= 5)
            access.emplace(read_prach_report(argv[4]), argc == 6 ? read_msg3_fixture(argv[5]) : Bytes{},
                           runner ? runner : "", ack ? ack : "", pdsch ? pdsch : "", prach ? prach : "",
                           srb1 ? srb1 : "", connected ? connected : "", connected_uci ? connected_uci : "",
                           auth_runner ? auth_runner : "", security ? security : "", security_ul ? security_ul : "", access_security ? access_security : "",
                           access_security_ul ? access_security_ul : "", capability ? capability : "",
                           capability_ul ? capability_ul : "", registration ? registration : "",
                           registration_ul ? registration_ul : "", configuration ? configuration : "",
                           session ? session : "", reconfiguration ? reconfiguration : "",
                           reconfiguration_ul ? reconfiguration_ul : "", data_runner ? data_runner : "", data_dl ? data_dl : "");
        if (const char *auth = std::getenv("XSAI_NATIVE_REQUEST_AUTH_UL"); auth && std::string_view(auth) == "1") {
            if (!access || !connected_uci || !*connected_uci)
                throw std::runtime_error("The authentication scheduling request requires connected UCI");
            access->auth_ul_requested = true;
        }
        Link link(argv[1], argv[2]);
        std::puts("SCF_NATIVE_NVIPC_READY");
        start(link);
        const auto counts = tick(link, slots, hold, access);
        for (const auto &[type, number] : counts)
            std::printf("SCF_NATIVE_REQUEST type=0x%02x count=%u\n", type, number);
        if (!counts.contains(SCF_FAPI_UL_TTI_REQUEST) || !counts.contains(SCF_FAPI_DL_TTI_REQUEST)
            || !counts.contains(SCF_FAPI_TX_DATA_REQUEST) || !counts.contains(SCF_FAPI_SLOT_RESPONSE))
            throw std::runtime_error("Native OAI did not emit the expected cell scheduling requests");
        if (access && !access->have_msg3_grant)
            throw std::runtime_error("Native OAI did not schedule Msg2 and Msg3 after RACH.indication");
        if (access && access->handle_msg3() && !access->ack_time)
            throw std::runtime_error("Native OAI did not schedule Msg4 and its feedback opportunity");
        if (srb1 && *srb1 && (!access || !access->sent_srb1))
            throw std::runtime_error("Native OAI did not schedule the first SRB1 PUSCH");
        if (connected && *connected && (!access || !access->connected_uci_observed))
            throw std::runtime_error("Native OAI did not schedule UCI after the verified connected downlink");
        if (access && access->auth_ul_requested && !access->auth_grant_observed)
            throw std::runtime_error("Native OAI did not allocate PUSCH after the validated SR");
        if (security && *security && (!access || !access->security_decoded))
            throw std::runtime_error("Missing live downlink security message");
        if (security_ul && *security_ul && (!access || !access->security_ul_grant))
            throw std::runtime_error("No native uplink grant for Security Mode Complete");
        if (access_security && *access_security && (!access || !access->access_security_decoded))
            throw std::runtime_error("Missing native RRC SecurityModeCommand over PDSCH");
        if (access_security_ul && *access_security_ul && (!access || !access->access_security_ul_grant))
            throw std::runtime_error("No uplink grant for the protected RRC SecurityModeComplete");
        if ((capability && *capability && (!access || !access->capability_decoded)) ||
            (capability_ul && *capability_ul && (!access || !access->capability_ul_received)))
            throw std::runtime_error("Native OAI UE capability exchange did not reach the configured PHY milestone");
        if ((registration && *registration && (!access || !access->registration_decoded)) ||
            (registration_ul && *registration_ul && (!access || !access->registration_ul_received)))
            throw std::runtime_error("Native OAI registration did not reach the configured PHY milestone");
        if ((configuration && *configuration && (!access || !access->configuration_decoded)) ||
            (session && *session && (!access || !access->session_ul_received)))
            throw std::runtime_error("Native OAI PDU session request did not reach the configured PHY milestone");
        if ((reconfiguration && *reconfiguration && (!access || !access->reconfiguration_decoded)) ||
            (reconfiguration_ul && *reconfiguration_ul && (!access || !access->reconfiguration_ul_received)))
            throw std::runtime_error("Native OAI RRC reconfiguration did not reach the configured PHY milestone");
        if (data_runner && *data_runner && (!access || access->data_ul_count != 2))
            throw std::runtime_error("Native OAI did not receive both data transport blocks");
        if (data_dl && *data_dl && (!access || !access->data_finished))
            throw std::runtime_error("The UE did not decode and acknowledge both IP return flows");
        std::puts("SCF_NATIVE_OAI_NV_IPC_PASS");
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
