/* SPDX-License-Identifier: Apache-2.0 */
#include "NR_CSI-MeasConfig.h"
#include "nr_fapi_p7.h"

static int xsai_pucch_mac_replay(NR_IF_Module_t *interface, const char *filename)
{
  uint8_t wire[1024];
  FILE *file = fopen(filename, "rb");
  AssertFatal(file != NULL, "Cannot open P7 UCI input %s\n", filename);
  const size_t size = fread(wire, 1, sizeof(wire), file);
  AssertFatal(size > 0 && size < sizeof(wire) && !ferror(file), "P7 UCI input must fit in the replay buffer\n");
  fclose(file);

  nfapi_nr_uci_indication_t msg = {0};
  uint8_t *position = wire;
  AssertFatal(unpack_nr_uci_indication(&position, wire + size, &msg, NULL) && position == wire + size
                  && msg.num_ucis == 1 && msg.uci_list[0].pdu_type == NFAPI_NR_UCI_FORMAT_2_3_4_PDU_TYPE,
              "Malformed or unsupported UCI.indication\n");
  nfapi_nr_uci_pucch_pdu_format_2_3_4_t *pdu = &msg.uci_list[0].pucch_pdu_format_2_3_4;
  AssertFatal((pdu->pduBitmap & 2) && pdu->rnti == REPLAY_RNTI && pdu->harq.harq_bit_len > 0
                  && pdu->harq.harq_bit_len <= 8,
              "HARQ replay needs 1–8 decoded bits for the configured UE\n");

  gNB_MAC_INST *mac = RC.nrmac[0];
  NR_UE_info_t *ue = find_nr_UE(&mac->UE_info, REPLAY_RNTI);
  AssertFatal(ue && interface->NR_UL_indication, "OAI MAC/UE/interface not initialized\n");
  // This regression isolates HARQ consumption. The MAC needs a configured CSI
  // object before it handles wide-format UCI, even when CSI isn't reported.
  NR_CSI_MeasConfig_t csi = {0};
  NR_CSI_MeasConfig_t *previous_csi = ue->sc_info.csi_MeasConfig;
  if (!previous_csi)
    ue->sc_info.csi_MeasConfig = &csi;
  free(pdu->sr.sr_payload);
  free(pdu->csi_part1.csi_part1_payload);
  pdu->sr.sr_payload = NULL;
  pdu->csi_part1.csi_part1_payload = NULL;
  pdu->pduBitmap = 2;

  NR_UE_sched_ctrl_t *control = &ue->UE_sched_ctrl;
  mac->dl_bler.harq_round_max = 4;
  ulsch_slot_bitmap = dlsch_slot_bitmap = 0;
  AssertFatal(control->feedback_dl_harq.head < 0 && control->retrans_dl_harq.head < 0,
              "HARQ replay needs empty feedback and retransmission queues\n");
  const unsigned count = pdu->harq.harq_bit_len;
  int ids[8];
  unsigned ndi[8];
  unsigned acked = 0, retried = 0;
  for (unsigned i = 0; i < count; ++i) {
    ids[i] = control->available_dl_harq.head;
    AssertFatal(ids[i] >= 0, "Not enough free OAI DL HARQ processes\n");
    remove_front_nr_list(&control->available_dl_harq);
    add_tail_nr_list(&control->feedback_dl_harq, ids[i]);
    NR_UE_harq_t *process = &control->harq_processes[ids[i]];
    process->round = 0;
    process->is_waiting = true;
    process->feedback_frame = msg.sfn;
    process->feedback_slot = msg.slot;
    ndi[i] = process->ndi;
  }
  const uint8_t crc = pdu->harq.harq_crc;
  const uint8_t bits = pdu->harq.harq_payload[0];
  NR_UL_IND_t report = {.module_id = 0, .CC_id = 0, .frame = msg.sfn, .slot = msg.slot};
  report.uci_ind = msg;
  interface->NR_UL_indication(&report);
  AssertFatal(control->feedback_dl_harq.head < 0 && report.uci_ind.num_ucis == 0,
              "MAC did not consume PUCCH feedback\n");

  int retry = control->retrans_dl_harq.head;
  for (unsigned i = 0; i < count; ++i) {
    const NR_UE_harq_t *process = &control->harq_processes[ids[i]];
    AssertFatal(!process->is_waiting && process->feedback_slot == UINT16_MAX, "HARQ process still waiting\n");
    if (crc != 1 && ((bits >> i) & 1)) {
      AssertFatal(process->round == 0 && process->ndi == (ndi[i] ^ 1), "OAI did not acknowledge the PUCCH bit\n");
      ++acked;
    } else {
      AssertFatal(retry == ids[i] && process->round == 1 && process->ndi == ndi[i],
                  "OAI did not queue the failed PUCCH bit for retransmission\n");
      retry = control->retrans_dl_harq.next[retry];
      ++retried;
    }
  }
  AssertFatal(retry < 0, "Unexpected extra retransmission in OAI HARQ queue\n");
  printf("XSAI_OAI_PUCCH_MAC_PASS sfn=%u slot=%u crc=%u harq_bits=%u acked=%u retried=%u\n",
         msg.sfn, msg.slot, crc, count, acked, retried);
  ue->sc_info.csi_MeasConfig = previous_csi;
  free(msg.uci_list);
  return 0;
}
