/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <ctype.h>
#include "ogs-core.h"
#include "ogs-crypt.h"
#include "ogs-nas-5gs.h"
#include "../cuphycontroller-scf/rrc_wire.h"

static size_t read_nas(enum xsai_nas_rrc_kind kind, const uint8_t *tb, size_t bytes, unsigned sn,
                       uint8_t *nas, size_t capacity)
{
    if (bytes < 12 || (tb[0] & 0xbf) != 1)
        return 0;
    unsigned mac = tb[0] & 0x40 ? 3 : 2;
    unsigned rlc = mac == 3 ? (tb[1] << 8) | tb[2] : tb[1];
    if (rlc <= 8 || mac + rlc > bytes || (tb[mac] & 0xbf) != 0x80 ||
        tb[mac + 1] != sn || tb[mac + 2] || tb[mac + 3] != sn)
        return 0;
    for (unsigned tid = 0; tid < 4; ++tid) {
        size_t size = xsai_rrc_nas_decode(kind, tid, tb + mac + 4, rlc - 8, nas, capacity);
        if (size)
            return size;
    }
    return 0;
}

struct security_context {
    uint8_t kamf[OGS_SHA256_DIGEST_SIZE];
};
static const char serving_network[] = "5G:mnc070.mcc999.3gppnetwork.org";

static int respond(const uint8_t *nas, size_t size, struct security_context *context)
{
    if (size < 3 || nas[0] != OGS_NAS_EXTENDED_PROTOCOL_DISCRIMINATOR_5GMM ||
        nas[1] != 0 || nas[2] != OGS_NAS_5GS_AUTHENTICATION_REQUEST)
        return 1;

    ogs_pkbuf_t *request = ogs_pkbuf_alloc(NULL, size);
    if (!request)
        return 1;
    ogs_pkbuf_put_data(request, nas, size);
    ogs_nas_5gs_message_t message;
    int decoded = ogs_nas_5gmm_decode(&message, request);
    ogs_pkbuf_free(request);
    if (decoded != OGS_OK) {
        fprintf(stderr, "Open5GS could not decode a plain authentication request\n");
        return 1;
    }
    ogs_nas_5gs_authentication_request_t *auth = &message.gmm.authentication_request;
    const uint64_t fields = OGS_NAS_5GS_AUTHENTICATION_REQUEST_AUTHENTICATION_PARAMETER_RAND_PRESENT |
                            OGS_NAS_5GS_AUTHENTICATION_REQUEST_AUTHENTICATION_PARAMETER_AUTN_PRESENT;
    if ((auth->presencemask & fields) != fields || auth->authentication_parameter_autn.length != OGS_AUTN_LEN)
        return 1;

    /* Public lab subscription, freshly provisioned for every isolated run. */
    uint8_t key[16], opc[16], previous_sqn[6] = {0};
    ogs_ascii_to_hex("465b5ce8b199b49faa5f0a2ee238a6bc", 32, key, sizeof key);
    ogs_ascii_to_hex("e8ed289deba952e4283b54e88e6183ca", 32, opc, sizeof opc);
    uint8_t ik[16], ck[16], res[OGS_MAX_RES_LEN], auts[14];
    size_t res_len = 0;
    const int check = milenage_check(opc, key, previous_sqn, auth->authentication_parameter_rand.rand,
                                     auth->authentication_parameter_autn.autn, ik, ck, res, &res_len, auts);
    if (check != 0) {
        fprintf(stderr, "The fresh test subscription rejected AUTN (%d)\n", check);
        return 1;
    }

    char sn_name[sizeof(serving_network)];
    memcpy(sn_name, serving_network, sizeof(sn_name));
    if (context) {
        uint8_t kausf[OGS_SHA256_DIGEST_SIZE], kseaf[OGS_SHA256_DIGEST_SIZE];
        ogs_kdf_kausf(ck, ik, sn_name, auth->authentication_parameter_autn.autn, kausf);
        ogs_kdf_kseaf(sn_name, kausf, kseaf);
        ogs_kdf_kamf("imsi-999700000203190", auth->abba.value, auth->abba.length, kseaf, context->kamf);
        return 0;
    }
    ogs_nas_5gs_message_t response = {0};
    response.gmm.h.extended_protocol_discriminator = OGS_NAS_EXTENDED_PROTOCOL_DISCRIMINATOR_5GMM;
    response.gmm.h.message_type = OGS_NAS_5GS_AUTHENTICATION_RESPONSE;
    ogs_nas_5gs_authentication_response_t *reply = &response.gmm.authentication_response;
    reply->presencemask = OGS_NAS_5GS_AUTHENTICATION_RESPONSE_AUTHENTICATION_RESPONSE_PARAMETER_PRESENT;
    reply->authentication_response_parameter.length = 16;
    ogs_kdf_xres_star(ck, ik, sn_name, auth->authentication_parameter_rand.rand,
                      res, res_len, reply->authentication_response_parameter.res);
    ogs_pkbuf_t *encoded = ogs_nas_5gs_plain_encode(&response);
    if (!encoded)
        return 1;
    for (unsigned i = 0; i < encoded->len; ++i)
        printf("%02x", encoded->data[i]);
    puts("");
    ogs_pkbuf_free(encoded);
    return 0;
}

static size_t read_tb(uint8_t *tb, size_t capacity)
{
    char line[800];
    if (!fgets(line, sizeof(line), stdin) || !strchr(line, '\n'))
        return 0;
    size_t count = 0;
    char *cursor = line;
    while (*cursor && *cursor != '\n') {
        if (*cursor == ' ') {
            ++cursor;
            continue;
        }
        if (count == capacity || !isxdigit((unsigned char)cursor[0]) || !isxdigit((unsigned char)cursor[1]))
            return 0;
        const char pair[] = {cursor[0], cursor[1], 0};
        tb[count++] = (uint8_t)strtoul(pair, NULL, 16);
        cursor += 2;
    }
    return count;
}

static bool security_header(const uint8_t *nas, size_t size)
{
    return size >= 10 && nas[0] == 0x7e && nas[1] == 3 && !nas[6] &&
           nas[7] == 0x7e && !nas[8] && nas[9] == 0x5d;
}

static int respond_security(struct security_context *context, const uint8_t *secured, size_t size,
                            uint8_t *registration, size_t registration_size)
{
    if (!security_header(secured, size) || registration_size < 3 ||
        registration[0] != 0x7e || registration[1] || registration[2] != 0x41)
        return 1;

    ogs_pkbuf_t *message = ogs_pkbuf_alloc(NULL, size);
    if (!message)
        return 1;
    ogs_pkbuf_put_data(message, secured + 7, size - 7);
    ogs_nas_5gs_message_t parsed = {0};
    int ret = ogs_nas_5gmm_decode(&parsed, message);
    ogs_pkbuf_free(message);
    if (ret != OGS_OK)
        return 1;
    const ogs_nas_security_algorithms_t algorithms = parsed.gmm.security_mode_command.selected_nas_security_algorithms;
    const uint8_t integrity = algorithms.type_of_integrity_protection_algorithm;
    const uint8_t cipher = algorithms.type_of_ciphering_algorithm;
    if (integrity != 2 || cipher != 0)
        return 1;

    /* The lab uses 3GPP access and a new NAS context with COUNT=0. */
    const uint8_t access_type = 1;
    uint8_t knas_int[OGS_KEY_LEN], received_mac[4];
    ogs_kdf_nas_5gs(OGS_KDF_NAS_INT_ALG, integrity, context->kamf, knas_int);
    message = ogs_pkbuf_alloc(NULL, size + 16);
    if (!message)
        return 1;
    ogs_pkbuf_reserve(message, 16);
    ogs_pkbuf_put_data(message, secured + 6, size - 6);
    ogs_nas_mac_calculate(integrity, knas_int, 0, access_type,
                          OGS_NAS_SECURITY_DOWNLINK_DIRECTION, message, received_mac);
    ogs_pkbuf_free(message);
    unsigned diff = 0;
    for (size_t i = 0; i < sizeof(received_mac); ++i)
        diff |= received_mac[i] ^ secured[2 + i];
    if (diff)
        return 1;

    ogs_nas_5gs_message_t response = {0};
    response.gmm.h.extended_protocol_discriminator = OGS_NAS_EXTENDED_PROTOCOL_DISCRIMINATOR_5GMM;
    response.gmm.h.message_type = OGS_NAS_5GS_SECURITY_MODE_COMPLETE;
    ogs_nas_5gs_security_mode_complete_t *reply = &response.gmm.security_mode_complete;
    reply->presencemask = OGS_NAS_5GS_SECURITY_MODE_COMPLETE_NAS_MESSAGE_CONTAINER_PRESENT;
    reply->nas_message_container.length = registration_size;
    reply->nas_message_container.buffer = registration;
    message = ogs_nas_5gs_plain_encode(&response);
    if (!message)
        return 1;
    *(uint8_t *)ogs_pkbuf_push(message, 1) = 0;  /* Initial uplink sequence number. */
    uint8_t mac[4];
    ogs_nas_mac_calculate(integrity, knas_int, 0, access_type,
                          OGS_NAS_SECURITY_UPLINK_DIRECTION, message, mac);
    uint8_t header[] = {0x7e, 4, mac[0], mac[1], mac[2], mac[3]};
    memcpy(ogs_pkbuf_push(message, sizeof(header)), header, sizeof(header));
    for (unsigned i = 0; i < message->len; ++i)
        printf("%02x", message->data[i]);
    puts("");
    ogs_pkbuf_free(message);
    return 0;
}

enum protected_rrc_reply {
    reply_as_security, reply_capability, reply_registration, extract_registration, reply_session, reply_reconfiguration
};

static ogs_pkbuf_t *session_request(void)
{
    const uint8_t session = 1;
    ogs_nas_5gs_message_t gsm = {0};
    gsm.gsm.h.extended_protocol_discriminator = OGS_NAS_EXTENDED_PROTOCOL_DISCRIMINATOR_5GSM;
    gsm.gsm.h.pdu_session_identity = session;
    gsm.gsm.h.procedure_transaction_identity = 1;
    gsm.gsm.h.message_type = OGS_NAS_5GS_PDU_SESSION_ESTABLISHMENT_REQUEST;
    ogs_nas_5gs_pdu_session_establishment_request_t *request = &gsm.gsm.pdu_session_establishment_request;
    request->integrity_protection_maximum_data_rate.ul = 0xff;
    request->integrity_protection_maximum_data_rate.dl = 0xff;
    request->presencemask = OGS_NAS_5GS_PDU_SESSION_ESTABLISHMENT_REQUEST_PDU_SESSION_TYPE_PRESENT |
                            OGS_NAS_5GS_PDU_SESSION_ESTABLISHMENT_REQUEST_SSC_MODE_PRESENT;
    request->pdu_session_type.value = 1;  /* IPv4. */
    request->ssc_mode.value = OGS_NAS_SSC_MODE_1;
    ogs_pkbuf_t *payload = ogs_nas_5gs_plain_encode(&gsm);
    if (!payload)
        return NULL;

    ogs_nas_5gs_message_t gmm = {0};
    gmm.gmm.h.extended_protocol_discriminator = OGS_NAS_EXTENDED_PROTOCOL_DISCRIMINATOR_5GMM;
    gmm.gmm.h.message_type = OGS_NAS_5GS_UL_NAS_TRANSPORT;
    ogs_nas_5gs_ul_nas_transport_t *transport = &gmm.gmm.ul_nas_transport;
    transport->payload_container_type.value = OGS_NAS_PAYLOAD_CONTAINER_N1_SM_INFORMATION;
    transport->payload_container.length = payload->len;
    transport->payload_container.buffer = payload->data;
    transport->presencemask = OGS_NAS_5GS_UL_NAS_TRANSPORT_PDU_SESSION_ID_PRESENT |
                              OGS_NAS_5GS_UL_NAS_TRANSPORT_REQUEST_TYPE_PRESENT |
                              OGS_NAS_5GS_UL_NAS_TRANSPORT_DNN_PRESENT;
    transport->pdu_session_id = session;
    transport->request_type.value = OGS_NAS_5GS_REQUEST_TYPE_INITIAL;
    const char dnn[] = "internet";
    transport->dnn.length = sizeof(dnn) - 1;
    memcpy(transport->dnn.value, dnn, sizeof(dnn));
    ogs_pkbuf_t *encoded = ogs_nas_5gs_plain_encode(&gmm);
    ogs_pkbuf_free(payload);
    return encoded;
}

static size_t protected_nas_reply(struct security_context *context, const uint8_t *rrc, size_t size,
                                  uint8_t *out, size_t capacity, enum protected_rrc_reply reply)
{
    uint8_t nas[256];
    size_t nas_size = 0;
    for (unsigned transaction = 0; transaction < 4 && !nas_size; ++transaction)
        nas_size = xsai_rrc_nas_decode(xsai_dl_information, transaction, rrc, size, nas, sizeof(nas));
    const bool session = reply == reply_session;
    const uint8_t count = session ? 2 : 1;
    const uint8_t expected = session ? OGS_NAS_5GS_CONFIGURATION_UPDATE_COMMAND : OGS_NAS_5GS_REGISTRATION_ACCEPT;
    const uint8_t integrity = 2, access_type = 1;
    if (nas_size < 11 || nas[0] != 0x7e || nas[1] != 2 || nas[6] != count ||
        nas[7] != 0x7e || nas[8] || nas[9] != expected)
        return 0;
    uint8_t key[OGS_KEY_LEN], mac[4];
    ogs_kdf_nas_5gs(OGS_KDF_NAS_INT_ALG, integrity, context->kamf, key);
    ogs_pkbuf_t *message = ogs_pkbuf_alloc(NULL, nas_size + 16);
    if (!message)
        return 0;
    ogs_pkbuf_reserve(message, 16);
    ogs_pkbuf_put_data(message, nas + 6, nas_size - 6);
    ogs_nas_mac_calculate(integrity, key, count, access_type, OGS_NAS_SECURITY_DOWNLINK_DIRECTION, message, mac);
    ogs_pkbuf_free(message);
    if (memcmp(mac, nas + 2, sizeof(mac)))
        return 0;
    if (reply == extract_registration) {
        for (size_t i = 0; i < nas_size; ++i)
            printf("%02x", nas[i]);
        puts("");
        return nas_size;
    }

    if (session) {
        message = ogs_pkbuf_alloc(NULL, nas_size - 7);
        if (!message)
            return 0;
        ogs_pkbuf_put_data(message, nas + 7, nas_size - 7);
        ogs_nas_5gs_message_t config = {0};
        const int decoded = ogs_nas_5gmm_decode(&config, message);
        ogs_pkbuf_free(message);
        const ogs_nas_5gs_configuration_update_command_t *command = &config.gmm.configuration_update_command;
        if (decoded != OGS_OK || (command->presencemask & OGS_NAS_5GS_CONFIGURATION_UPDATE_COMMAND_CONFIGURATION_UPDATE_INDICATION_PRESENT &&
            (command->configuration_update_indication.acknowledgement_requested ||
             command->configuration_update_indication.registration_requested)))
            return 0;
        message = session_request();
    } else {
        ogs_nas_5gs_message_t response = {0};
        response.gmm.h.extended_protocol_discriminator = OGS_NAS_EXTENDED_PROTOCOL_DISCRIMINATOR_5GMM;
        response.gmm.h.message_type = OGS_NAS_5GS_REGISTRATION_COMPLETE;
        message = ogs_nas_5gs_plain_encode(&response);
    }
    if (!message)
        return 0;
    *(uint8_t *)ogs_pkbuf_push(message, 1) = count;
    ogs_nas_mac_calculate(integrity, key, count, access_type, OGS_NAS_SECURITY_UPLINK_DIRECTION, message, mac);
    const uint8_t header[] = {0x7e, 2, mac[0], mac[1], mac[2], mac[3]};
    memcpy(ogs_pkbuf_push(message, sizeof(header)), header, sizeof(header));
    const size_t encoded = xsai_rrc_nas_encode(xsai_ul_information, 0, message->data, message->len, out, capacity);
    ogs_pkbuf_free(message);
    return encoded;
}

static size_t reconfiguration_complete(struct security_context *context, const uint8_t *rrc, size_t size,
                                       uint8_t *out, size_t capacity)
{
    unsigned transaction, session;
    uint8_t nas[256], key[OGS_KEY_LEN], mac[4];
    const size_t length = xsai_rrc_native_reconfiguration(rrc, size, &transaction, &session, nas, sizeof(nas));
    const uint8_t count = 3, integrity = 2, access_type = 1;
    if (length < 16 || session != 1 || nas[0] != 0x7e || nas[1] != 2 || nas[6] != count ||
        nas[7] != 0x7e || nas[8] || nas[9] != OGS_NAS_5GS_DL_NAS_TRANSPORT)
        return 0;
    ogs_kdf_nas_5gs(OGS_KDF_NAS_INT_ALG, integrity, context->kamf, key);
    ogs_pkbuf_t *message = ogs_pkbuf_alloc(NULL, length + 16);
    if (!message)
        return 0;
    ogs_pkbuf_reserve(message, 16);
    ogs_pkbuf_put_data(message, nas + 6, length - 6);
    ogs_nas_mac_calculate(integrity, key, count, access_type, OGS_NAS_SECURITY_DOWNLINK_DIRECTION, message, mac);
    if (memcmp(mac, nas + 2, sizeof(mac))) {
        ogs_pkbuf_free(message);
        return 0;
    }
    ogs_pkbuf_pull(message, 1);
    ogs_nas_5gs_message_t gmm = {0}, gsm = {0};
    int decoded = ogs_nas_5gmm_decode(&gmm, message);
    const ogs_nas_5gs_dl_nas_transport_t *transport = &gmm.gmm.dl_nas_transport;
    if (decoded != OGS_OK || transport->payload_container_type.value != OGS_NAS_PAYLOAD_CONTAINER_N1_SM_INFORMATION ||
        transport->payload_container.length < 4 || !transport->payload_container.buffer) {
        ogs_pkbuf_free(message);
        return 0;
    }
    ogs_pkbuf_t *payload = ogs_pkbuf_alloc(NULL, transport->payload_container.length);
    if (!payload) {
        ogs_pkbuf_free(message);
        return 0;
    }
    ogs_pkbuf_put_data(payload, transport->payload_container.buffer, transport->payload_container.length);
    decoded = ogs_nas_5gsm_decode(&gsm, payload);
    ogs_pkbuf_free(payload);
    ogs_pkbuf_free(message);
    if (decoded != OGS_OK || gsm.gsm.h.pdu_session_identity != session || gsm.gsm.h.procedure_transaction_identity != 1 ||
        gsm.gsm.h.message_type != OGS_NAS_5GS_PDU_SESSION_ESTABLISHMENT_ACCEPT ||
        !(gsm.gsm.pdu_session_establishment_accept.presencemask & OGS_NAS_5GS_PDU_SESSION_ESTABLISHMENT_ACCEPT_PDU_ADDRESS_PRESENT))
        return 0;
    return xsai_rrc_reconfiguration_complete_for(transaction, out, capacity);
}

static int protected_rrc(struct security_context *context, const uint8_t *tb, size_t size,
                         enum protected_rrc_reply reply)
{
    const uint8_t downlink_sn = reply == reply_as_security ? 2 : reply == reply_capability ? 3 :
                                reply == reply_session ? 5 : reply == reply_reconfiguration ? 6 : 4;
    const uint8_t uplink_sn = downlink_sn + 1;
    const uint8_t *pdcp = tb;
    size_t pdcp_size = size;
    if (reply != reply_reconfiguration) {
        if (size < 14 || (tb[0] & 0xbf) != 1)
            return 1;
        unsigned mac = tb[0] & 0x40 ? 3 : 2;
        unsigned rlc = mac == 3 ? (tb[1] << 8) | tb[2] : tb[1];
        if (rlc <= 8 || mac + rlc > size || (tb[mac] & 0xbf) != 0x80 || tb[mac + 1] != downlink_sn)
            return 1;
        pdcp = tb + mac + 2;
        pdcp_size = rlc - 2;
    }
    if (pdcp_size <= 6 || pdcp[0] || pdcp[1] != downlink_sn)
        return 1;
    unsigned transaction = 0, cipher = 0, integrity = 2;
    if (reply == reply_as_security && (!xsai_rrc_as_security(pdcp + 2, pdcp_size - 6, &transaction, &cipher, &integrity) ||
        cipher != 0 || integrity != 2))
        return 1;
    const uint8_t rrc_integrity_distinguisher = 4;
    const uint8_t access_type_3gpp = 1;
    uint8_t kgnb[OGS_SHA256_DIGEST_SIZE], krrc_int[OGS_KEY_LEN], mac_i[4];
    ogs_kdf_kgnb_and_kn3iwf(context->kamf, 0, access_type_3gpp, kgnb);
    ogs_kdf_nas_5gs(rrc_integrity_distinguisher, integrity, kgnb, krrc_int);
    ogs_pkbuf_t *message = ogs_pkbuf_alloc(NULL, pdcp_size + 8);
    if (!message)
        return 1;
    ogs_pkbuf_reserve(message, 8);
    ogs_pkbuf_put_data(message, pdcp, pdcp_size - 4);
    /* The OAI SRB1 path passes radio bearer number 1 as NIA bearer 0. */
    ogs_nas_mac_calculate(integrity, krrc_int, downlink_sn, 0, OGS_NAS_SECURITY_DOWNLINK_DIRECTION, message, mac_i);
    ogs_pkbuf_free(message);
    unsigned diff = 0;
    for (size_t i = 0; i < sizeof(mac_i); ++i)
        diff |= mac_i[i] ^ pdcp[pdcp_size - 4 + i];
    if (diff)
        return 1;

    uint8_t result[64] = {0, uplink_sn};
    size_t rrc;
    switch (reply) {
    case reply_as_security:
        rrc = xsai_rrc_as_security_complete(transaction, result + 2, sizeof(result) - 6);
        break;
    case reply_capability:
        rrc = xsai_rrc_nr_capability(pdcp + 2, pdcp_size - 6, 78, result + 2, sizeof(result) - 6);
        break;
    case reply_registration:
    case reply_session:
        rrc = protected_nas_reply(context, pdcp + 2, pdcp_size - 6, result + 2, sizeof(result) - 6, reply);
        break;
    case extract_registration:
        return !protected_nas_reply(context, pdcp + 2, pdcp_size - 6, NULL, 0, reply);
    case reply_reconfiguration:
        rrc = reconfiguration_complete(context, pdcp + 2, pdcp_size - 6, result + 2, sizeof(result) - 6);
        break;
    }
    if (!rrc)
        return 1;
    message = ogs_pkbuf_alloc(NULL, sizeof(result) + 8);
    if (!message)
        return 1;
    ogs_pkbuf_reserve(message, 8);
    ogs_pkbuf_put_data(message, result, rrc + 2);
    ogs_nas_mac_calculate(integrity, krrc_int, uplink_sn, 0, OGS_NAS_SECURITY_UPLINK_DIRECTION, message, result+rrc+2);
    ogs_pkbuf_free(message);
    for (size_t i = 0; i < rrc + 6; ++i)
        printf("%02x", result[i]);
    puts("");
    return 0;
}

int main(int argc, char **argv)
{
    const bool extract_security = argc == 2 && !strcmp(argv[1], "--extract-security");
    const bool complete_security = argc == 2 && !strcmp(argv[1], "--security-response");
    const bool complete_as = argc == 2 && !strcmp(argv[1], "--as-security-response");
    const bool capability = argc == 2 && !strcmp(argv[1], "--capability-response");
    const bool complete_registration = argc == 2 && !strcmp(argv[1], "--registration-response");
    const bool read_registration = argc == 2 && !strcmp(argv[1], "--extract-registration");
    const bool request_session = argc == 2 && !strcmp(argv[1], "--session-request");
    const bool complete_reconfiguration = argc == 2 && !strcmp(argv[1], "--reconfiguration-response");
    const bool protected_reply = complete_as || capability || complete_registration || read_registration ||
                                 request_session || complete_reconfiguration;
    if (argc != 1 && !extract_security && !complete_security && !protected_reply)
        return 2;
    uint8_t tb[384], nas[256], secured[256], registration[256];
    size_t bytes = read_tb(tb, sizeof(tb));
    const size_t size = read_nas(xsai_dl_information, tb, bytes, extract_security ? 1 : 0, nas, sizeof(nas));
    if (!size) {
        fprintf(stderr, "Expected a complete SRB1 DLInformationTransfer\n");
        return 1;
    }

    if (extract_security) {
        if (!security_header(nas, size))
            return 1;
        for (size_t i = 0; i < size; ++i)
            printf("%02x", nas[i]);
        puts("");
        return 0;
    }
    size_t secured_size = 0, registration_size = 0;
    if (complete_security) {
        bytes = read_tb(tb, sizeof(tb));
        secured_size = read_nas(xsai_dl_information, tb, bytes, 1, secured, sizeof(secured));
        bytes = read_tb(tb, sizeof(tb));
        registration_size = read_nas(xsai_setup_complete, tb, bytes, 0, registration, sizeof(registration));
        if (!secured_size || !registration_size)
            return 1;
    }

    if (protected_reply) {
        bytes = read_tb(tb, sizeof(tb));
        if (!bytes)
            return 1;
    }
    ogs_core_initialize();
    ogs_log_set_mask_level(NULL, OGS_LOG_ERROR);
    ogs_log_install_domain(&__ogs_nas_domain, "nas", OGS_LOG_ERROR);
    ogs_pkbuf_config_t config;
    ogs_pkbuf_default_init(&config);
    ogs_pkbuf_default_create(&config);
    struct security_context context;
    int status = respond(nas, size, complete_security || protected_reply ? &context : NULL);
    if (!status && complete_security)
        status = respond_security(&context, secured, secured_size, registration, registration_size);
    if (!status && protected_reply)
        status = protected_rrc(&context, tb, bytes, complete_reconfiguration ? reply_reconfiguration :
                               request_session ? reply_session : read_registration ? extract_registration :
                               complete_registration ? reply_registration :
                               capability ? reply_capability : reply_as_security);
    ogs_pkbuf_default_destroy();
    ogs_core_terminate();
    return status;
}
