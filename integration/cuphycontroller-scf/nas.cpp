/* SPDX-License-Identifier: Apache-2.0 */
#include "nas.hpp"

#include <nettle/aes.h>
#include <nettle/cmac.h>
#include <nettle/ctr.h>
#include <nettle/hmac.h>
#include <nettle/memops.h>

#include <algorithm>
#include <stdexcept>
#include <string_view>

namespace aerial::offline::nas {
namespace {
using View = std::span<const uint8_t>;
using Digest = std::array<uint8_t, 32>;
constexpr uint8_t Epd = 0x7e, RegistrationRequest = 0x41, RegistrationAccept = 0x42, RegistrationComplete = 0x43;
constexpr uint8_t AuthenticationRequest = 0x56, AuthenticationResponse = 0x57, SecurityModeCommand = 0x5d, SecurityModeComplete = 0x5e;
constexpr uint8_t ProtectedCiphered = 2, NewIntegrity = 3, NewCiphered = 4;
constexpr std::string_view Snn = "5G:mnc001.mcc001.3gppnetwork.org", Supi = "001010123456789";
// 3GPP TS 35.208 test set 1. This simulated USIM and AUSF use a single
// published challenge vector, so no subscriber secrets or Milenage code are needed.
constexpr Key Rand{0x23,0x55,0x3c,0xbe,0x96,0x37,0xa8,0x9d,0x21,0x8a,0xe6,0x4d,0xae,0x47,0xbf,0x35};
constexpr Key Autn{0x55,0xf3,0x28,0xb4,0x35,0x77,0xb9,0xb9,0x4a,0x9f,0xfa,0xc3,0x54,0xdf,0xaf,0xb3};
constexpr Key Ck{0xb4,0x0b,0xa9,0xa3,0xc5,0x8b,0x2a,0x05,0xbb,0xf0,0xd9,0x87,0xb2,0x1b,0xf8,0xcb};
constexpr Key Ik{0xf7,0x69,0xbc,0xd7,0x51,0x04,0x46,0x04,0x12,0x76,0x72,0x71,0x1c,0x6d,0x34,0x41};
constexpr std::array<uint8_t, 8> Res{0xa5,0x42,0x11,0xd5,0xe3,0xba,0x50,0xbf};
constexpr std::array<uint8_t, 2> Abba{0, 0};
constexpr std::array<uint8_t, 2> Capability{0xa0, 0xa0}; // Algorithms 0 and 2.
constexpr std::array<uint8_t, 1> EncType{1}, IntType{2}, Algorithm{2};

View ascii(std::string_view text) { return {reinterpret_cast<const uint8_t *>(text.data()), text.size()}; }

void append(Bytes &message, View field)
{
    message.reserve(message.size() + field.size());
    for (const auto byte : field)
        message.push_back(byte);
}

Digest kdf(View key, uint8_t fc, std::initializer_list<View> parameters)
{
    Bytes input{fc};
    for (auto p : parameters) {
        append(input, p);
        input.push_back(p.size() >> 8);
        input.push_back(p.size());
    }
    Digest digest;
    hmac_sha256_ctx ctx;
    hmac_sha256_set_key(&ctx, key.size(), key.data());
    hmac_sha256_update(&ctx, input.size(), input.data());
    hmac_sha256_digest(&ctx, digest.size(), digest.data());
    return digest;
}

Key low128(const Digest &digest)
{
    Key out;
    std::copy_n(digest.begin() + 16, out.size(), out.begin());
    return out;
}

Digest aka_key()
{
    Digest key;
    std::copy(Ck.begin(), Ck.end(), key.begin());
    std::copy(Ik.begin(), Ik.end(), key.begin() + Ck.size());
    return key;
}

Key res_star() { return low128(kdf(aka_key(), 0x6b, {ascii(Snn), Rand, Res})); }

Context context()
{
    const auto kausf = kdf(aka_key(), 0x6a, {ascii(Snn), View(Autn).first(6)});
    const auto kseaf = kdf(kausf, 0x6c, {ascii(Snn)});
    const auto kamf = kdf(kseaf, 0x6d, {ascii(Supi), Abba});
    return {low128(kdf(kamf, 0x69, {EncType, Algorithm})), low128(kdf(kamf, 0x69, {IntType, Algorithm}))};
}

std::array<uint8_t, 16> security_iv(unsigned count, bool downlink)
{
    // The NAS connection identifier for 3GPP access is one. Direction is one for downlink.
    return {uint8_t(count >> 24), uint8_t(count >> 16), uint8_t(count >> 8), uint8_t(count),
            uint8_t(0x08 | (downlink ? 4 : 0))};
}

void encrypt_aes128(const void *ctx, size_t length, uint8_t *output, const uint8_t *input)
{
    aes128_encrypt(static_cast<const aes128_ctx *>(ctx), length, output, input);
}

Bytes nea2(const Key &key, unsigned count, bool downlink, View input)
{
    auto iv = security_iv(count, downlink);
    aes128_ctx ctx;
    aes128_set_encrypt_key(&ctx, key.data());
    Bytes output(input.size());
    ctr_crypt(&ctx, encrypt_aes128, iv.size(), iv.data(), input.size(), output.data(), input.data());
    return output;
}

std::array<uint8_t, 4> nia2(const Key &key, unsigned count, bool downlink, View input)
{
    const auto iv = security_iv(count, downlink);
    cmac_aes128_ctx ctx;
    std::array<uint8_t, 4> tag;
    cmac_aes128_set_key(&ctx, key.data());
    cmac_aes128_update(&ctx, 8, iv.data());
    cmac_aes128_update(&ctx, input.size(), input.data());
    cmac_aes128_digest(&ctx, tag.size(), tag.data());
    return tag;
}

Bytes protect(Context &ctx, uint8_t header, bool downlink, View plain)
{
    Bytes pdu{Epd, header, 0, 0, 0, 0, uint8_t(ctx.tx)};
    if (header == NewIntegrity)
        append(pdu, plain);
    else
        append(pdu, nea2(ctx.enc, ctx.tx, downlink, plain));
    const auto tag = nia2(ctx.integ, ctx.tx, downlink, View(pdu).subspan(6));
    std::copy(tag.begin(), tag.end(), pdu.begin() + 2);
    ++ctx.tx;
    return pdu;
}

std::optional<Bytes> verify(const Context &ctx, uint8_t header, bool downlink, View pdu)
{
    if (pdu.size() < 10 || pdu[0] != Epd || pdu[1] != header || pdu[6] != uint8_t(ctx.rx))
        return std::nullopt;
    const auto tag = nia2(ctx.integ, ctx.rx, downlink, pdu.subspan(6));
    if (!memeql_sec(tag.data(), pdu.data() + 2, tag.size()))
        return std::nullopt;
    if (header == NewIntegrity)
        return Bytes(pdu.begin() + 7, pdu.end());
    return nea2(ctx.enc, ctx.rx, downlink, pdu.subspan(7));
}

Bytes registration_request()
{
    // Initial registration, no prior security context, IMSI-based SUCI
    // with the null concealment scheme for the synthetic test subscription.
    Bytes pdu{Epd, 0, RegistrationRequest, 0x71, 0, 13, 0x01, 0, 0xf1, 0x10, 0xf0, 0xff, 0, 0,
              0x10, 0x32, 0x54, 0x76, 0x98, 0x2e, uint8_t(Capability.size())};
    append(pdu, Capability);
    return pdu;
}

Bytes authentication_request()
{
    Bytes pdu{Epd, 0, AuthenticationRequest, 0, 2, 0, 0, 0x21};
    append(pdu, Rand);
    pdu.insert(pdu.end(), {0x20, 16});
    append(pdu, Autn);
    return pdu;
}

Bytes authentication_response()
{
    Bytes pdu{Epd, 0, AuthenticationResponse, 0x2d, 16};
    append(pdu, res_star());
    return pdu;
}

Bytes security_command()
{
    return {Epd, 0, SecurityModeCommand, 0x22, 0, uint8_t(Capability.size()), Capability[0], Capability[1], 0x36, 1, 2};
}

Bytes security_complete()
{
    const auto initial = registration_request();
    Bytes pdu{Epd, 0, SecurityModeComplete, 0x71, 0, uint8_t(initial.size())};
    append(pdu, initial);
    return pdu;
}

Bytes registration_accept()
{
    // Registered on 3GPP access, with a newly assigned 5G-GUTI.
    return {Epd, 0, RegistrationAccept, 1, 1, 0x77, 0, 11, 0xf2, 0, 0xf1, 0x10, 1, 0, 1, 0, 0, 0, 1};
}

constexpr std::array<uint8_t, 3> Complete{Epd, 0, RegistrationComplete};
bool matches(View got, View expected) { return std::ranges::equal(got, expected); }
}

Bytes Ue::start()
{
    if (step_)
        throw std::logic_error("NAS registration already started");
    step_ = 1;
    return registration_request();
}

std::optional<Bytes> Ue::receive(View pdu)
{
    if (step_ == 1 && matches(pdu, authentication_request())) {
        context_ = context();
        step_ = 2;
        return authentication_response();
    }
    if (step_ == 2) {
        const auto decoded = verify(context_, NewIntegrity, true, pdu);
        if (decoded && matches(*decoded, security_command())) {
            ++context_.rx;
            step_ = 3;
            return protect(context_, NewCiphered, false, security_complete());
        }
    }
    if (step_ == 3) {
        const auto decoded = verify(context_, ProtectedCiphered, true, pdu);
        if (decoded && matches(*decoded, registration_accept())) {
            ++context_.rx;
            step_ = 4;
            return protect(context_, ProtectedCiphered, false, Complete);
        }
    }
    return std::nullopt;
}

std::optional<Bytes> Amf::receive(View pdu)
{
    if (step_ == 0 && matches(pdu, registration_request())) {
        context_ = context();
        step_ = 1;
        return authentication_request();
    }
    if (step_ == 1) {
        const auto expected = authentication_response();
        if (pdu.size() == expected.size() && memeql_sec(pdu.data(), expected.data(), expected.size())) {
            step_ = 2;
            return protect(context_, NewIntegrity, true, security_command());
        }
    }
    if (step_ == 2) {
        const auto decoded = verify(context_, NewCiphered, false, pdu);
        if (decoded && matches(*decoded, security_complete())) {
            ++context_.rx;
            step_ = 3;
            return protect(context_, ProtectedCiphered, true, registration_accept());
        }
    }
    if (step_ == 3) {
        const auto decoded = verify(context_, ProtectedCiphered, false, pdu);
        if (decoded && matches(*decoded, Complete)) {
            ++context_.rx;
            step_ = 4;
            return Bytes{};
        }
    }
    return std::nullopt;
}

bool negative_checks()
{
    Ue ue;
    Amf amf;
    const auto challenge = amf.receive(ue.start());
    if (!challenge)
        return false;
    auto bad_challenge = *challenge;
    bad_challenge.back() ^= 1;
    if (ue.receive(bad_challenge))
        return false;
    const auto response = ue.receive(*challenge);
    if (!response)
        return false;
    auto bad_res = *response;
    bad_res.back() ^= 1;
    if (amf.receive(bad_res))
        return false;
    const auto cmd = amf.receive(*response);
    if (!cmd)
        return false;
    auto bad_mac = *cmd;
    bad_mac[2] ^= 1;
    if (ue.receive(bad_mac))
        return false;
    const auto smc = ue.receive(*cmd);
    if (!smc || ue.receive(*cmd))
        return false;
    const auto accept = amf.receive(*smc);
    if (!accept)
        return false;
    const auto completion = ue.receive(*accept);
    if (!completion)
        return false;
    const auto done = amf.receive(*completion);
    return done && done->empty() && ue.registered() && amf.registered() && !amf.receive(*completion);
}

#ifdef AERIAL_SCF_IP
namespace {
Bytes transport(bool downlink, uint8_t session, View sm)
{
    Bytes pdu{Epd, 0, uint8_t(downlink ? 0x68 : 0x67), 1, 0, uint8_t(sm.size())};
    append(pdu, sm);
    pdu.insert(pdu.end(), {0x12, session});
    if (!downlink)
        pdu.push_back(0x81); // Initial request for the default DNN.
    return pdu;
}

Bytes session_request()
{
    constexpr std::array<uint8_t, 8> sm{0x2e, 1, 1, 0xc1, 0xff, 0xff, 0x91, 0xa1};
    return transport(false, 1, sm);
}

Bytes session_accept(const Session &session)
{
    Bytes sm{0x2e, session.id, 1, 0xc2, 0x11,
             0, 9, 1, 0, 6, 0x31, 0x31, 1, 1, 0xff, session.qfi,
             6, 1, 0, 100, 1, 0, 100,
             0x29, 5, 1};
    append(sm, session.address);
    return transport(true, session.id, sm);
}
}

Bytes Ue::request_session()
{
    if (!registered() || context_.tx != 2)
        throw std::logic_error("Unexpected PDU session request");
    return protect(context_, ProtectedCiphered, false, session_request());
}

std::optional<Session> Ue::accept_session(View pdu)
{
    if (!registered() || context_.tx != 3 || context_.rx != 2)
        return std::nullopt;
    const auto decoded = verify(context_, ProtectedCiphered, true, pdu);
    if (!decoded || decoded->size() != 38)
        return std::nullopt;
    Session session;
    session.id = (*decoded)[7];
    session.qfi = (*decoded)[21];
    std::copy_n(decoded->begin() + 32, 4, session.address.begin());
    if (session.id != 1 || !session.qfi || session.qfi > 63 || !matches(*decoded, session_accept(session)))
        return std::nullopt;
    ++context_.rx;
    return session;
}

std::optional<Bytes> Amf::establish_session(View pdu, const Session &session)
{
    if (!registered() || context_.rx != 2 || session.id != 1)
        return std::nullopt;
    const auto decoded = verify(context_, ProtectedCiphered, false, pdu);
    if (!decoded || !matches(*decoded, session_request()))
        return std::nullopt;
    ++context_.rx;
    return protect(context_, ProtectedCiphered, true, session_accept(session));
}
#endif
}
