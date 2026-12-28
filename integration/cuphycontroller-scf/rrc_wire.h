/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
struct xsai_rach_config {
    unsigned index, root, zcz, frequency, downlink_slots, uplink_slots, msg3_k2;
};
bool xsai_mib_encode(unsigned frame, uint8_t out[3]);
bool xsai_mib_decode(const uint8_t mib[3], unsigned *frame_msb);
size_t xsai_sib1_encode(const struct xsai_rach_config *cfg, uint8_t *out, size_t cap);
bool xsai_sib1_decode(const uint8_t *in, size_t len, struct xsai_rach_config *cfg);
size_t xsai_setup_request(const uint8_t identity[5], uint8_t out[6]);
bool xsai_check_setup_request(const uint8_t in[6]);
size_t xsai_setup(unsigned id, uint8_t *out, size_t cap);
bool xsai_check_setup(const uint8_t *in, size_t len, unsigned id);
enum xsai_nas_rrc_kind { xsai_setup_complete, xsai_ul_information, xsai_dl_information };
bool xsai_rrc_as_security(const uint8_t *in, size_t length, unsigned *transaction,
                          unsigned *cipher, unsigned *integrity);
size_t xsai_rrc_as_security_complete(unsigned transaction, uint8_t *out, size_t cap);
size_t xsai_rrc_nr_capability(const uint8_t *query, size_t length, unsigned band, uint8_t *out, size_t cap);
size_t xsai_rrc_nas_encode(enum xsai_nas_rrc_kind kind, unsigned transaction, const uint8_t *nas,
                           size_t length, uint8_t *out, size_t cap);
size_t xsai_rrc_nas_decode(enum xsai_nas_rrc_kind kind, unsigned transaction, const uint8_t *in,
                           size_t length, uint8_t *nas, size_t cap);
#ifdef AERIAL_SCF_IP
size_t xsai_rrc_native_reconfiguration(const uint8_t *in, size_t length, unsigned *transaction,
                                       unsigned *session, uint8_t *nas, size_t cap);
size_t xsai_rrc_reconfiguration_complete_for(unsigned transaction, uint8_t *out, size_t cap);
size_t xsai_rrc_reconfigure(const uint8_t *nas, size_t length, unsigned session, unsigned qfi,
                            uint8_t *out, size_t cap);
size_t xsai_rrc_read_reconfigure(const uint8_t *in, size_t length, unsigned *session, unsigned *qfi,
                                 uint8_t *nas, size_t cap);
size_t xsai_rrc_reconfiguration_complete(uint8_t *out, size_t cap);
bool xsai_rrc_check_reconfiguration_complete(const uint8_t *in, size_t length);
#endif
#ifdef __cplusplus
}
#endif
