/* SPDX-License-Identifier: Apache-2.0 */
#include "core-radio.hpp"
#include "access.hpp"
#include "rrc_wire.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace aerial::offline::core_radio {
namespace {
template<class T, size_t Extent>
void transfer(int fd, std::span<T, Extent> buffer, bool send)
{
    auto *position = reinterpret_cast<uint8_t *>(buffer.data());
    size_t remaining = buffer.size_bytes();
    while (remaining) {
        const auto size = send ? ::send(fd, position, remaining, MSG_NOSIGNAL) : ::read(fd, position, remaining);
        if (size < 0 && errno == EINTR)
            continue;
        if (size <= 0)
            throw std::runtime_error("Open5GS radio adapter socket is closed");
        position += size;
        remaining -= size;
    }
}

xsai_nas_rrc_kind kind(unsigned op)
{
    return op == UlSetup ? xsai_setup_complete : op == DlNas ? xsai_dl_information : xsai_ul_information;
}
}

bool uplink(unsigned op) { return op == UlSetup || op == UlNas || op == UlIp || op == UlReconfigured; }
bool data(unsigned op) { return op == UlIp || op == DlIp || op == DlProbe; }

nas::Bytes encode(unsigned op, std::span<const uint8_t> wire)
{
    if (data(op)) {
        nas::Bytes sdu{uint8_t(Qfi | (uplink(op) ? 0x80 : 0))};
        sdu.insert(sdu.end(), wire.begin(), wire.end());
        return sdu;
    }
    nas::Bytes out(MaxWire + 32);
    size_t count = 0;
    if (op == DlSession)
        count = xsai_rrc_reconfigure(wire.data(), wire.size(), SessionId, Qfi, out.data(), out.size());
    else if (op == UlReconfigured)
        count = xsai_rrc_reconfiguration_complete(out.data(), out.size());
    else
        count = xsai_rrc_nas_encode(kind(op), 2, wire.data(), wire.size(), out.data(), out.size());
    if (!count)
        throw std::runtime_error("Cannot encode core network RRC message");
    out.resize(count);
    return out;
}

nas::Bytes decode(unsigned op, std::span<const uint8_t> sdu)
{
    if (data(op)) {
        if (sdu.size() < 21 || sdu.front() != (Qfi | (uplink(op) ? 0x80 : 0)))
            return {};
        return {sdu.begin() + 1, sdu.end()};
    }
    if (op == UlReconfigured)
        return xsai_rrc_check_reconfiguration_complete(sdu.data(), sdu.size()) ? nas::Bytes{1} : nas::Bytes{};
    nas::Bytes wire(MaxWire);
    size_t count = 0;
    if (op == DlSession) {
        unsigned session = 0, qfi = 0;
        count = xsai_rrc_read_reconfigure(sdu.data(), sdu.size(), &session, &qfi, wire.data(), wire.size());
        if (session != SessionId || qfi != Qfi)
            return {};
    } else {
        count = xsai_rrc_nas_decode(kind(op), 2, sdu.data(), sdu.size(), wire.data(), wire.size());
    }
    wire.resize(count);
    return wire;
}

Peer::~Peer()
{
    if (socket_ >= 0)
        close(socket_);
#ifdef AERIAL_SCF_OAI
    if (mac_socket_ >= 0)
        close(mac_socket_);
#endif
}

Command Peer::next()
{
    if (socket_ < 0) {
        const char *path = std::getenv("AERIAL_CORE_SOCKET");
        sockaddr_un address{};
        if (!path || std::strlen(path) >= sizeof(address.sun_path))
            throw std::runtime_error("Set AERIAL_CORE_SOCKET to the local Open5GS radio adapter");
        address.sun_family = AF_UNIX;
        std::strcpy(address.sun_path, path);
        socket_ = socket(AF_UNIX, SOCK_STREAM, 0);
        if (socket_ < 0 || connect(socket_, reinterpret_cast<sockaddr *>(&address), sizeof(address)) < 0)
            throw std::runtime_error("Cannot connect to local Open5GS radio adapter");
    }
    std::array<uint32_t, 2> request{};
    transfer(socket_, std::span(request), false);
    const auto [op, size] = request;
    if (op < UlSetup || op > DlProbe || size > MaxWire || (size == 0) != (op == Finish))
        throw std::runtime_error("Invalid Open5GS radio adapter message");
    op_ = op;
    wire_.resize(size);
    transfer(socket_, std::span(wire_), false);
    unsigned grants = 0;
    if (uplink(op)) {
        const auto sdu = encode(op, wire_);
        auto &bearer = data(op) ? drb_tx_ : srb_tx_;
        if (!bearer.enqueue(sdu))
            throw std::runtime_error("Core network UL bearer already has pending data");
        const auto bytes = sdu.size() + (data(op) ? 2 : 6);
        grants = bytes <= 20 ? 1 : 1 + (bytes - 20 + 17) / 18;
    }
    return {op, size, grants};
}

bool Peer::grant(const SimulatedRu &ru, SlotId at, const std::vector<uint32_t> &grid)
{
    return registration::receive_grant(ru, at, grid)
        && grants_.emplace(at.index() + registration::K2, true).second;
}

std::optional<registration::UlIq> Peer::uplink_iq(SimulatedUe &ue, const SimulatedRu &ru, SlotId at)
{
#ifdef AERIAL_SCF_OAI
    auto scheduled = scheduled_grants_.extract(at.index());
    if (scheduled.empty())
        return std::nullopt;
    const unsigned rv = scheduled.mapped().rv;
#else
    if (!grants_.erase(at.index()))
        return std::nullopt;
    constexpr unsigned rv = 0;
#endif
    UlPayload tb;
    auto &bearer = data(op_) ? drb_tx_ : srb_tx_;
    if (!bearer.take(tb))
        return std::nullopt;
    return ru.uplink(at, ue.uplink(at, rv, tb));
}

bool Peer::downlink_iq(SimulatedUe &ue, const SimulatedRu &ru, SlotId at, const std::vector<uint32_t> &grid)
{
    const auto tb = registration::receive_downlink(ue, ru, at, grid);
    auto &bearer = data(op_) ? drb_rx_ : srb_rx_;
    const auto sdu = tb ? bearer.receive(*tb) : std::nullopt;
    return sdu && reply(decode(op_, *sdu));
}

bool Peer::reply(std::span<const uint8_t> wire)
{
    if (wire.size() != wire_.size() || (wire.empty() && op_ != Finish))
        return false;
    std::array<uint32_t, 1> length{uint32_t(wire.size())};
    transfer(socket_, std::span(length), true);
    nas::Bytes bytes(wire.begin(), wire.end());
    transfer(socket_, std::span(bytes), true);
    return true;
}

#ifdef AERIAL_SCF_OAI
namespace {
int connect_mac()
{
    sockaddr_un address{};
    const char *path = std::getenv("XSAI_OAI_SOCKET");
    if (!path || std::strlen(path) >= sizeof(address.sun_path))
        throw std::runtime_error("Set XSAI_OAI_SOCKET to the OAI MAC process");
    address.sun_family = AF_UNIX;
    std::strcpy(address.sun_path, path);
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0)
        throw std::runtime_error("Cannot connect to OAI MAC");
    return fd;
}
}

fapi::Batch Peer::mac_tick(const fapi::Packet &slot)
{
    const auto at = fapi::read_slot(slot);
    if (!at)
        throw std::runtime_error("OAI bridge rejected invalid SCF SLOT.indication");
    if (mac_socket_ < 0)
        mac_socket_ = connect_mac();
    xsai_mac_request request{XSAI_MAC_TICK, at->frame, at->slot, 0, 0};
    transfer(mac_socket_, std::span(&request, 1), true);
    xsai_mac_slot result{};
    transfer(mac_socket_, std::span(&result, 1), false);
    DlPayload payload{};
    if (result.has_dl)
        transfer(mac_socket_, std::span(payload), false);
    return fapi::from_oai(*at, result, payload);
}

bool Peer::mac_command(const xsai_mac_request &request, std::span<const uint8_t> bytes, xsai_mac_ul_sdu *ul)
{
    if (mac_socket_ < 0)
        mac_socket_ = connect_mac();
    auto copy = request;
    transfer(mac_socket_, std::span(&copy, 1), true);
    nas::Bytes data(bytes.begin(), bytes.end());
    transfer(mac_socket_, std::span(data), true);
    uint32_t ack = 0;
    transfer(mac_socket_, std::span(&ack, 1), false);
    if (ack == 1 && ul)
        transfer(mac_socket_, std::span(ul, 1), false);
    return ack == 1;
}

bool Peer::scheduled_grant(const SimulatedRu &ru, SlotId at, const std::vector<uint32_t> &grid)
{
    const auto grant = dci::receive(at, dci::UlCce, access::TcRnti, ru.downlink(at, grid)).grant;
    return grant && !grant->downlink && scheduled_grants_.emplace(at.index() + grant->k, *grant).second;
}

unsigned Peer::scheduled_downlink(SimulatedUe &ue, const SimulatedRu &ru, SlotId at, const std::vector<uint32_t> &grid)
{
    const auto iq = ru.downlink(at, grid);
    const auto grant = dci::receive(at, dci::DlCce, access::TcRnti, iq).grant;
    if (!grant || !grant->downlink)
        throw std::runtime_error("UE could not recover OAI downlink DCI");
    const pdsch::Config cfg{at.slot, grant->symbol_start, dci::DlDmrs, access::Pci, 0,
                            access::TcRnti, access::Pci, 1.f, 1.f, false, grant->rv};
    const auto tb = ue.downlink(cfg, iq);
    if (!feedback_.emplace(at.index() + grant->k1, tb.crc ? harq::Feedback::nack : harq::Feedback::ack).second)
        throw std::runtime_error("Overlapping OAI PUCCH feedback");
    if (tb.crc)
        return 0;
    auto &bearer = data(op_) ? drb_rx_ : srb_rx_;
    const auto sdu = bearer.receive(tb.payload);
    delivered_ = sdu ? decode(op_, *sdu) : nas::Bytes{};
    if (delivered_.size() != wire_.size())
        throw std::runtime_error("OAI PDSCH recovered the wrong bearer SDU");
    return 1;
}

std::optional<registration::UlIq> Peer::scheduled_feedback(const SimulatedRu &ru, SlotId at)
{
    auto feedback = feedback_.extract(at.index());
    if (feedback.empty())
        return std::nullopt;
    return ru.uplink(at, harq::transmit(at, feedback.mapped()));
}

bool Peer::release_downlink()
{
    const bool sent = reply(delivered_);
    delivered_.clear();
    return sent;
}
#endif
}
