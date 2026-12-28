/* SPDX-License-Identifier: Apache-2.0 */
#include <limits.h>
#include "nr_fapi_p7.h"

enum { PUSCH_UCI_PARTS = 3, PUSCH_UCI_MAX_BITS = 1056, PUSCH_UCI_BYTES = PUSCH_UCI_MAX_BITS / 8 + 1 };

struct replay_pusch_uci_part {
  uint16_t bits;
  uint8_t crc;
  uint8_t payload[PUSCH_UCI_BYTES];
};

struct replay_pusch_uci {
  uint16_t slot;
  uint16_t rnti;
  uint32_t handle;
  struct replay_pusch_uci_part parts[PUSCH_UCI_PARTS];
};

static uint8_t read_uci_byte(FILE *file)
{
  const int value = fgetc(file);
  AssertFatal(value != EOF, "Truncated PUSCH UCI result\n");
  return value;
}

static uint16_t read_uci_u16(FILE *file)
{
  const uint16_t low = read_uci_byte(file);
  return low | ((uint16_t)read_uci_byte(file) << 8);
}

static struct replay_pusch_uci read_pusch_uci(const char *path)
{
  struct replay_pusch_uci result = {0};
  FILE *file = fopen(path, "rb");
  AssertFatal(file != NULL, "Cannot open PUSCH UCI result %s\n", path);
  result.slot = read_uci_u16(file);
  result.rnti = read_uci_u16(file);
  AssertFatal(result.slot < REPLAY_SLOTS && result.rnti == REPLAY_RNTI, "Unexpected PUSCH UCI slot or UE\n");
  result.handle = 0x12340000u | result.slot;
  for (unsigned i = 0; i < PUSCH_UCI_PARTS; ++i) {
    struct replay_pusch_uci_part *part = &result.parts[i];
    part->bits = read_uci_u16(file);
    const uint8_t status = read_uci_byte(file);
    const uint8_t polar_crc = read_uci_byte(file);
    AssertFatal(part->bits <= PUSCH_UCI_MAX_BITS, "PUSCH UCI length exceeds the receiving profile\n");
    if (!part->bits)
      continue;

    switch (status) {
      case 1:
      case 2:
        AssertFatal(part->bits > 11 && polar_crc == status - 1, "cuPHY UCI CRC and status disagree\n");
        part->crc = status - 1;
        break;
      case 3:
        part->crc = 1;
        break;
      case 4:
      case 5:
        AssertFatal(part->bits <= 11 && polar_crc == UINT8_MAX, "Unexpected CRC on short PUSCH UCI\n");
        part->crc = 2;
        break;
      default:
        AssertFatal(false, "Unsupported cuPHY UCI status %u\n", status);
    }

    const unsigned bytes = (part->bits + 7u) / 8u;
    AssertFatal(fread(part->payload, 1, bytes, file) == bytes, "Truncated PUSCH UCI payload\n");
    if (part->crc == 1)
      memset(part->payload, 0, bytes);
    else if (part->bits % 8)
      part->payload[bytes - 1] &= (1u << (part->bits % 8)) - 1;
  }
  AssertFatal(fgetc(file) == EOF && !ferror(file), "Trailing or unreadable PUSCH UCI result bytes\n");
  fclose(file);
  return result;
}

static nfapi_nr_uci_indication_t roundtrip_pusch_uci(uint16_t sfn, struct replay_pusch_uci *input)
{
  nfapi_nr_uci_t pdu = {.pdu_type = NFAPI_NR_UCI_PUSCH_PDU_TYPE, .pdu_size = 16};
  nfapi_nr_uci_pusch_pdu_t *body = &pdu.pusch_pdu;
  body->handle = input->handle;
  body->rnti = input->rnti;
  body->ul_cqi = 0xff;
  body->timing_advance = 0xffff;
  body->rssi = 0xffff;
  for (unsigned i = 0; i < PUSCH_UCI_PARTS; ++i) {
    const unsigned bits = input->parts[i].bits;
    if (bits) {
      body->pduBitmap |= 2u << i;
      // The pinned OAI codec reads floor(bits / 8) + 1 bytes including zero padding.
      pdu.pdu_size += 3 + bits / 8 + 1;
    }
  }
  AssertFatal(body->pduBitmap, "Cannot send an empty PUSCH UCI indication\n");
  struct replay_pusch_uci_part *part = input->parts;
  body->harq = (nfapi_nr_harq_pdu_2_3_4_t){part[0].crc, part[0].bits, part[0].payload};
  body->csi_part1 = (nfapi_nr_csi_part1_pdu_t){part[1].crc, part[1].bits, part[1].payload};
  body->csi_part2 = (nfapi_nr_csi_part2_pdu_t){part[2].crc, part[2].bits, part[2].payload};
  nfapi_nr_uci_indication_t indication = {.sfn = sfn, .slot = input->slot, .num_ucis = 1, .uci_list = &pdu};
  indication.header.message_id = NFAPI_NR_PHY_MSG_TYPE_UCI_INDICATION;
  uint8_t wire[6 + 16 + PUSCH_UCI_PARTS * (3 + PUSCH_UCI_BYTES)];
  uint8_t *pos = wire;
  uint8_t *end = wire + 6 + pdu.pdu_size;
  AssertFatal(pack_nr_uci_indication(&indication, &pos, end, NULL) && pos == end, "OAI P7 PUSCH UCI pack failed\n");
  const char *path = getenv("XSAI_FAPI_PUSCH_WIRE_OUT");
  if (path) {
    FILE *file = fopen(path, "wb");
    AssertFatal(file && fwrite(wire, 1, pos - wire, file) == (size_t)(pos - wire) && fclose(file) == 0,
                "Cannot save PUSCH UCI P7 body\n");
  }

  nfapi_nr_uci_indication_t decoded = {0};
  pos = wire;
  AssertFatal(unpack_nr_uci_indication(&pos, end, &decoded, NULL) && pos == end && decoded.num_ucis == 1
                  && decoded.uci_list[0].pdu_type == NFAPI_NR_UCI_PUSCH_PDU_TYPE,
              "OAI P7 PUSCH UCI unpack failed\n");
  decoded.header.message_id = NFAPI_NR_PHY_MSG_TYPE_UCI_INDICATION;
  return decoded;
}

static struct replay_pusch_uci expected_pusch_uci;
static unsigned pusch_uci_mac_calls;

void xsai_pusch_uci_delivered(module_id_t mod, frame_t frame, slot_t slot, const nfapi_nr_uci_pusch_pdu_t *pdu)
{
  static const char *labels[] = {"HARQ-ACK", "CSI1", "CSI2"};
  const struct replay_pusch_uci *expected = &expected_pusch_uci;
  AssertFatal(mod == 0 && frame == 1 && slot == expected->slot && pdu->rnti == expected->rnti
                  && pdu->handle == expected->handle,
              "Unexpected PUSCH UCI recipient or handle\n");
  const uint16_t lengths[] = {pdu->harq.harq_bit_len, pdu->csi_part1.csi_part1_bit_len, pdu->csi_part2.csi_part2_bit_len};
  const uint8_t crcs[] = {pdu->harq.harq_crc, pdu->csi_part1.csi_part1_crc, pdu->csi_part2.csi_part2_crc};
  const uint8_t *payloads[] = {pdu->harq.harq_payload, pdu->csi_part1.csi_part1_payload, pdu->csi_part2.csi_part2_payload};
  ++pusch_uci_mac_calls;
  for (unsigned i = 0; i < PUSCH_UCI_PARTS; ++i) {
    const struct replay_pusch_uci_part *part = &expected->parts[i];
    AssertFatal(lengths[i] == part->bits && !!(pdu->pduBitmap & (2u << i)) == !!part->bits,
                "Unexpected PUSCH %s length or presence\n", labels[i]);
    if (!part->bits)
      continue;
    AssertFatal(crcs[i] == part->crc && payloads[i]
                    && memcmp(payloads[i], part->payload, part->bits / 8 + 1) == 0,
                "PUSCH %s payload or CRC changed at the MAC receive handler\n", labels[i]);
    printf("XSAI_OAI_PUSCH_UCI_MAC_RX sfn=%u slot=%u part=%s bits=%u crc=%u payload=",
           frame, slot, labels[i], lengths[i], crcs[i]);
    for (unsigned j = 0; j < (lengths[i] + 7u) / 8u; ++j)
      printf("%02x", payloads[i][j]);
    puts("");
  }
}

static int xsai_pusch_mac_replay(NR_IF_Module_t *interface)
{
  struct replay_pusch_uci input = read_pusch_uci(getenv("XSAI_FAPI_PUSCH_RESULT"));
  const char *capture = getenv("XSAI_FAPI_PUSCH_EXPECT");
  char path[PATH_MAX];
  uint32_t schedule[9], payload[3];
  AssertFatal(capture != NULL, "Missing independent PUSCH UCI reference directory\n");
  AssertFatal(snprintf(path, sizeof(path), "%s/schedule.bin", capture) < sizeof(path), "PUSCH UCI reference path too long\n");
  read_replay_file(path, schedule, sizeof(schedule));
  AssertFatal(snprintf(path, sizeof(path), "%s/uci.bin", capture) < sizeof(path), "PUSCH UCI reference path too long\n");
  read_replay_file(path, payload, sizeof(payload));

  struct replay_pusch_uci *expected = &expected_pusch_uci;
  expected->slot = schedule[0];
  expected->rnti = REPLAY_RNTI;
  expected->handle = 0x12340000u | expected->slot;
  const unsigned lengths[] = {schedule[1], schedule[2], schedule[8] ? 0 : schedule[3]};
  AssertFatal(lengths[0] > 0 && lengths[0] <= 8 && lengths[1] <= 32 && lengths[2] <= 32,
              "PUSCH UCI replay expects at most eight HARQ-ACK and 32 CSI bits per part\n");
  for (unsigned i = 0; i < PUSCH_UCI_PARTS; ++i) {
    expected->parts[i].bits = lengths[i];
    expected->parts[i].crc = lengths[i] <= 11 ? 2 : (i == 1 && schedule[8] ? 1 : 0);
    if (expected->parts[i].crc != 1)
      for (unsigned b = 0; b < (lengths[i] + 7) / 8; ++b)
        expected->parts[i].payload[b] = payload[i] >> (8 * b);
  }

  enum { REPLAY_SFN = 1 };
  nfapi_nr_uci_indication_t msg = roundtrip_pusch_uci(REPLAY_SFN, &input);
  gNB_MAC_INST *mac = RC.nrmac[0];
  NR_UE_info_t *ue = find_nr_UE(&mac->UE_info, REPLAY_RNTI);
  AssertFatal(ue && interface->NR_UL_indication, "OAI MAC/UE/interface not initialized\n");
  NR_UE_sched_ctrl_t *control = &ue->UE_sched_ctrl;
  mac->dl_bler.harq_round_max = 4;
  ulsch_slot_bitmap = dlsch_slot_bitmap = 0;
  AssertFatal(control->feedback_dl_harq.head < 0 && control->retrans_dl_harq.head < 0,
              "PUSCH UCI replay needs empty feedback and retransmission queues\n");
  int ids[8];
  unsigned ndi[8];
  for (unsigned i = 0; i < lengths[0]; ++i) {
    ids[i] = control->available_dl_harq.head;
    AssertFatal(ids[i] >= 0, "Not enough free OAI DL HARQ processes\n");
    remove_front_nr_list(&control->available_dl_harq);
    add_tail_nr_list(&control->feedback_dl_harq, ids[i]);
    NR_UE_harq_t *process = &control->harq_processes[ids[i]];
    process->round = 0;
    process->is_waiting = true;
    process->feedback_frame = REPLAY_SFN;
    process->feedback_slot = expected->slot;
    ndi[i] = process->ndi;
  }

  NR_UL_IND_t report = {.module_id = 0, .CC_id = 0, .frame = msg.sfn, .slot = msg.slot, .uci_ind = msg};
  interface->NR_UL_indication(&report);
  AssertFatal(pusch_uci_mac_calls == 1 && report.uci_ind.num_ucis == 0 && control->feedback_dl_harq.head < 0,
              "OAI MAC did not consume the PUSCH UCI indication\n");
  unsigned acked = 0, retried = 0;
  int retry = control->retrans_dl_harq.head;
  for (unsigned i = 0; i < lengths[0]; ++i) {
    const NR_UE_harq_t *process = &control->harq_processes[ids[i]];
    AssertFatal(!process->is_waiting && process->feedback_slot == UINT16_MAX, "DL HARQ still waiting for PUSCH UCI\n");
    if ((payload[0] >> i) & 1u) {
      AssertFatal(process->round == 0 && process->ndi == (ndi[i] ^ 1), "OAI did not release the ACKed process\n");
      ++acked;
    } else {
      AssertFatal(retry == ids[i] && process->round == 1 && process->ndi == ndi[i],
                  "OAI did not queue the NACKed process for retransmission\n");
      retry = control->retrans_dl_harq.next[retry];
      ++retried;
    }
  }
  AssertFatal(retry < 0, "Unexpected retransmission in OAI DL HARQ queue\n");
  printf("XSAI_OAI_PUSCH_UCI_MAC_PASS slot=%u acked=%u retried=%u csi1_crc=%u csi2_bits=%u\n",
         expected->slot, acked, retried, expected->parts[1].crc, expected->parts[2].bits);
  free(msg.uci_list);
  return 0;
}
