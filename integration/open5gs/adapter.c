/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "test-app.h"
#include "test-common.h"

#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>

enum radio_op { UL_SETUP = 1, UL_NAS, DL_NAS, UL_IP, DL_IP, FINISH, DL_SESSION, UL_RECONFIGURED, DL_PROBE };
enum { LAB_LIMIT = 768, DATA_PORT = 51002, UE_PORT = 51001, PDU_SESSION_ID = 5 };
static const char *const peer_host = "198.51.100.7";
static const uint8_t query[6] = {'X', 'S', 'A', 'I', 'U', 'P'};
static const uint8_t answer[6] = {'N', 'E', 'T', '-', 'O', 'K'};
static int radio_fd = -1;

static void exact_io(int fd, void *buf, size_t size, bool tx)
{
    uint8_t *p = buf;
    while (size) {
        ssize_t n = tx ? send(fd, p, size, MSG_NOSIGNAL) : read(fd, p, size);
        if (n < 0 && errno == EINTR)
            continue;
        ogs_assert(n > 0);
        p += n;
        size -= n;
    }
}

static int listen_radio(const char *path)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    ogs_assert(strlen(path) < sizeof(addr.sun_path));
    memcpy(addr.sun_path, path, strlen(path) + 1);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    ogs_assert(fd >= 0);
    ogs_assert(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    ogs_assert(listen(fd, 1) == 0);
    return fd;
}

static void radio(enum radio_op op, void *pdu, size_t bytes)
{
    uint8_t expected[LAB_LIMIT];
    uint32_t request[] = {op, bytes}, response = 0;
    ogs_assert(bytes <= sizeof(expected));
    if (bytes)
        memcpy(expected, pdu, bytes);
    exact_io(radio_fd, request, sizeof(request), true);
    exact_io(radio_fd, pdu, bytes, true);
    exact_io(radio_fd, &response, sizeof(response), false);
    ogs_assert(response == bytes);
    exact_io(radio_fd, pdu, bytes, false);
    ogs_assert(!bytes || memcmp(pdu, expected, bytes) == 0);
    printf("OPEN5GS_RADIO op=%u bytes=%zu matched=1\n", op, bytes);
}

void __real_testngap_send_to_nas(test_ue_t *ue, NGAP_NAS_PDU_t *nas);
void __wrap_testngap_send_to_nas(test_ue_t *ue, NGAP_NAS_PDU_t *nas);

void __wrap_testngap_send_to_nas(test_ue_t *ue, NGAP_NAS_PDU_t *nas)
{
    const enum radio_op op = ue->ngap_procedure_code == NGAP_ProcedureCode_id_PDUSessionResourceSetup
        ? DL_SESSION : DL_NAS;
    radio(op, nas->buf, nas->size);
    __real_testngap_send_to_nas(ue, nas);
}

static void ngap_send(ogs_socknode_t *gnb, ogs_pkbuf_t *pdu)
{
    ogs_assert(pdu);
    ogs_assert(testgnb_ngap_send(gnb, pdu) == OGS_OK);
}

static void ngap_receive(ogs_socknode_t *gnb, test_ue_t *ue, long procedure)
{
    ogs_pkbuf_t *pdu = testgnb_ngap_read(gnb);
    ogs_assert(pdu && pdu->len);
    testngap_recv(ue, pdu);
    ogs_assert(ue->ngap_procedure_code == procedure);
}

static void nas_uplink(ogs_socknode_t *gnb, test_ue_t *ue, ogs_pkbuf_t *pdu, bool initial)
{
    ogs_assert(pdu && pdu->len);
    radio(initial ? UL_SETUP : UL_NAS, pdu->data, pdu->len);
    if (initial)
        ngap_send(gnb, testngap_build_initial_ue_message(ue, pdu, NGAP_RRCEstablishmentCause_mo_Signalling, false, true));
    else
        ngap_send(gnb, testngap_build_uplink_nas_transport(ue, pdu));
}

static void put16(uint8_t *p, unsigned value)
{
    p[0] = value >> 8;
    p[1] = value;
}

static unsigned get16(const uint8_t *p)
{
    return (unsigned)p[0] << 8 | p[1];
}

static unsigned checksum(const uint8_t *p, size_t n, unsigned sum)
{
    for (; n > 1; p += 2, n -= 2)
        sum += get16(p);
    if (n)
        sum += (unsigned)p[0] << 8;
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return ~sum & 0xffff;
}

static void build_ip(uint8_t packet[34], uint32_t source, uint32_t dest, bool udp)
{
    memset(packet, 0, 34);
    packet[0] = 0x45;
    put16(packet + 2, 34);
    put16(packet + 4, udp ? 2 : 1);
    packet[8] = 64;
    packet[9] = udp ? 17 : 1;
    memcpy(packet + 12, &source, 4);
    memcpy(packet + 16, &dest, 4);
    put16(packet + 10, checksum(packet, 20, 0));
    if (udp) {
        put16(packet + 20, UE_PORT);
        put16(packet + 22, DATA_PORT);
        put16(packet + 24, 14);
        memcpy(packet + 28, query, sizeof(query));
        unsigned sum = checksum(packet + 20, 14, 17 + 14 + (checksum(packet + 12, 8, 0) ^ 0xffff));
        put16(packet + 26, sum ? sum : 0xffff);
    } else {
        packet[20] = 8;
        put16(packet + 24, 0x2701);
        put16(packet + 26, 1);
        memcpy(packet + 28, query, sizeof(query));
        put16(packet + 22, checksum(packet + 20, 14, 0));
    }
}

static void verify_ip(const uint8_t *ip, size_t n, uint32_t ue, uint32_t dn, bool udp)
{
    ogs_assert(n == 34 && ip[0] == 0x45 && get16(ip + 2) == n && ip[9] == (udp ? 17 : 1));
    ogs_assert(!memcmp(ip + 12, &dn, 4) && !memcmp(ip + 16, &ue, 4) && checksum(ip, 20, 0) == 0);
    if (udp) {
        ogs_assert(get16(ip + 20) == DATA_PORT && get16(ip + 22) == UE_PORT && get16(ip + 24) == 14);
        ogs_assert(checksum(ip + 20, 14, 17 + 14 + (checksum(ip + 12, 8, 0) ^ 0xffff)) == 0);
        ogs_assert(memcmp(ip + 28, answer, sizeof(answer)) == 0);
    } else {
        ogs_assert(ip[20] == 0 && ip[21] == 0 && get16(ip + 24) == 0x2701 && get16(ip + 26) == 1);
        ogs_assert(checksum(ip + 20, 14, 0) == 0 && memcmp(ip + 28, query, sizeof(query)) == 0);
    }
}

static void exchange_ip(ogs_socknode_t *gtpu, test_bearer_t *flow, uint32_t dn, bool udp, uint8_t *probe)
{
    test_sess_t *sess = flow->sess;
    uint8_t packet[34];
    build_ip(packet, sess->ue_ip.addr, dn, udp);
    radio(UL_IP, packet, sizeof(packet));
    ogs_pkbuf_t *tx = ogs_pkbuf_alloc(NULL, OGS_MAX_SDU_LEN);
    ogs_assert(tx);
    ogs_pkbuf_reserve(tx, OGS_GTPV1U_HEADER_LEN + 32);
    ogs_pkbuf_put_data(tx, packet, sizeof(packet));
    ogs_gtp2_header_desc_t header = {.type = OGS_GTPU_MSGTYPE_GPDU, .teid = sess->upf_n3_teid,
        .qos_flow_identifier = flow->qfi, .pdu_type = OGS_GTP2_EXTENSION_HEADER_PDU_TYPE_UL_PDU_SESSION_INFORMATION};
    ogs_assert(test_gtpu_send(gtpu, flow, &header, tx) == OGS_OK);
    ogs_pkbuf_t *rx = test_gtpu_read(gtpu);
    ogs_assert(rx && rx->len > 16);
    ogs_assert(rx->data[1] == OGS_GTPU_MSGTYPE_GPDU);
    uint32_t teid;
    memcpy(&teid, rx->data + 4, sizeof(teid));
    ogs_assert(ntohl(teid) == sess->gnb_n3_teid);
    int offset = ogs_gtpu_parse_header(NULL, rx);
    ogs_assert(offset >= 8 && rx->len > offset);
    radio(DL_IP, rx->data + offset, rx->len - offset);
    verify_ip(rx->data + offset, rx->len - offset, sess->ue_ip.addr, dn, udp);
    if (probe) {
        ogs_assert(rx->len - offset == sizeof(packet));
        memcpy(probe, rx->data + offset, sizeof(packet));
    }
    ogs_pkbuf_free(rx);
    printf("%s host=%s uplink=1 downlink=1 payload=verified\n",
           udp ? "OPEN5GS_UDP_PASS" : "OPEN5GS_ICMP_PASS", peer_host);
}

int main(int argc, const char *const argv[])
{
    ogs_assert(argc == 3);
    const char *conf[] = {argv[0], "-c", argv[1], NULL};
    setvbuf(stdout, NULL, _IOLBF, 0);
    ogs_assert(ogs_app_initialize(NULL, NULL, conf) == OGS_OK);
    test_5gc_init();
    ogs_assert(ogs_app_parse_local_conf("test") == OGS_OK);
    test_context_init();
    ogs_assert(test_context_parse_config() == OGS_OK);

    ogs_nas_5gs_mobile_identity_suci_t suci = {0};
    suci.h.supi_format = OGS_NAS_5GS_SUPI_FORMAT_IMSI;
    suci.h.type = OGS_NAS_5GS_MOBILE_IDENTITY_SUCI;
    suci.routing_indicator2 = suci.routing_indicator3 = suci.routing_indicator4 = 0xf;
    test_ue_t *ue = test_ue_add_by_suci(&suci, "0000203190");
    ogs_assert(ue);
    ue->nr_cgi.cell_id = 0x40001;
    ue->nas.registration.ksi = OGS_NAS_KSI_NO_KEY_IS_AVAILABLE;
    ue->nas.registration.follow_on_request = 1;
    ue->nas.registration.value = OGS_NAS_5GS_REGISTRATION_TYPE_INITIAL;
    /* Published Open5GS lab subscription, used only in the private database. */
    ue->k_string = "465b5ce8b199b49faa5f0a2ee238a6bc";
    ue->opc_string = "e8ed289deba952e4283b54e88e6183ca";
    ogs_assert(test_db_insert_ue(ue, test_db_new_simple(ue)) == OGS_OK);
    ogs_socknode_t *gnb = testngap_client(1, AF_INET);
    ogs_socknode_t *gtpu = test_gtpu_server(1, AF_INET);
    ogs_assert(gnb && gtpu);
    struct timeval read_timeout = {.tv_sec = 30};
    ogs_assert(setsockopt(gtpu->sock->fd, SOL_SOCKET, SO_RCVTIMEO, &read_timeout, sizeof(read_timeout)) == 0);
    ngap_send(gnb, testngap_build_ng_setup_request(0x4000, 22));
    ngap_receive(gnb, ue, NGAP_ProcedureCode_id_NGSetup);
    puts("OPEN5GS_NG_SETUP_PASS");
    int listener = listen_radio(argv[2]);
    radio_fd = accept(listener, NULL, NULL);
    ogs_assert(radio_fd >= 0);
    close(listener);

    nas_uplink(gnb, ue, testgmm_build_registration_request(ue, NULL, false, false), true);
    ngap_receive(gnb, ue, NGAP_ProcedureCode_id_DownlinkNASTransport);
    nas_uplink(gnb, ue, testgmm_build_authentication_response(ue), false);
    ngap_receive(gnb, ue, NGAP_ProcedureCode_id_DownlinkNASTransport);
    ue->registration_request_param.gmm_capability = 1;
    ue->registration_request_param.requested_nssai = 1;
    ogs_pkbuf_t *initial = testgmm_build_registration_request(ue, NULL, false, false);
    nas_uplink(gnb, ue, testgmm_build_security_mode_complete(ue, initial), false);
    ngap_receive(gnb, ue, NGAP_ProcedureCode_id_InitialContextSetup);
    ngap_send(gnb, testngap_build_initial_context_setup_response(ue, false));
    nas_uplink(gnb, ue, testgmm_build_registration_complete(ue), false);
    ngap_receive(gnb, ue, NGAP_ProcedureCode_id_DownlinkNASTransport);
    puts("OPEN5GS_REGISTRATION_PASS");

    test_sess_t *sess = test_sess_add_by_dnn_and_psi(ue, "internet", PDU_SESSION_ID);
    ogs_assert(sess);
    sess->ul_nas_transport_param.request_type = OGS_NAS_5GS_REQUEST_TYPE_INITIAL;
    sess->ul_nas_transport_param.dnn = 1;
    sess->pdu_session_establishment_param.ssc_mode = 1;
    ogs_pkbuf_t *gsm = testgsm_build_pdu_session_establishment_request(sess);
    nas_uplink(gnb, ue, testgmm_build_ul_nas_transport(sess, OGS_NAS_PAYLOAD_CONTAINER_N1_SM_INFORMATION, gsm), false);
    ngap_receive(gnb, ue, NGAP_ProcedureCode_id_PDUSessionResourceSetup);
    uint8_t receipt = 1;
    radio(UL_RECONFIGURED, &receipt, sizeof(receipt));
    ngap_send(gnb, testngap_sess_build_pdu_session_resource_setup_response(sess));
    test_bearer_t *flow = test_qos_flow_find_by_qfi(sess, 1);
    ogs_assert(flow && sess->ue_ip.ipv4 && sess->upf_n3_teid && sess->gnb_n3_teid);
    char addr[INET_ADDRSTRLEN];
    ogs_assert(inet_ntop(AF_INET, &sess->ue_ip.addr, addr, sizeof(addr)));
    printf("OPEN5GS_SESSION_PASS ue=%s psi=%u qfi=%u ul_teid=%u dl_teid=%u\n",
           addr, PDU_SESSION_ID, flow->qfi, sess->upf_n3_teid, sess->gnb_n3_teid);

    ogs_msleep(150);
    uint32_t dn;
    ogs_assert(inet_pton(AF_INET, peer_host, &dn) == 1);
    uint8_t probe[34];
    exchange_ip(gtpu, flow, dn, false, NULL);
    exchange_ip(gtpu, flow, dn, true, probe);
    if (getenv("XSAI_OAI_SOCKET")) {
        radio(DL_PROBE, probe, sizeof(probe));
        puts("OPEN5GS_DL_PROBE_DELIVERED");
    }
    radio(FINISH, NULL, 0);
    puts("XSAI_OPEN5GS_END_TO_END_PASS");
    close(radio_fd);
    testgnb_ngap_close(gnb);
    test_gtpu_close(gtpu);
    test_ue_remove(ue);
    test_5gc_final();
    ogs_app_terminate();
    return 0;
}
