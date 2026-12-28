/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace aerial::offline::nas {
using Bytes = std::vector<uint8_t>;
using Key = std::array<uint8_t, 16>;

#ifdef AERIAL_SCF_IP
struct Session {
    uint8_t id = 1, qfi = 9;
    std::array<uint8_t, 4> address{10, 45, 0, 2};
};
#endif

struct Context {
    Key enc{}, integ{};
    unsigned tx = 0, rx = 0;
};

class Ue {
public:
    Bytes start();
    std::optional<Bytes> receive(std::span<const uint8_t> pdu);
    bool registered() const { return step_ == 4; }
#ifdef AERIAL_SCF_IP
    Bytes request_session();
    std::optional<Session> accept_session(std::span<const uint8_t> pdu);
#endif
private:
    unsigned step_ = 0;
    Context context_;
};

class Amf {
public:
    std::optional<Bytes> receive(std::span<const uint8_t> pdu);
    bool registered() const { return step_ == 4; }
#ifdef AERIAL_SCF_IP
    std::optional<Bytes> establish_session(std::span<const uint8_t> pdu, const Session &session);
#endif
private:
    unsigned step_ = 0;
    Context context_;
};

bool negative_checks();
}
