/* SPDX-License-Identifier: Apache-2.0
 * Included in the isolated OAI scheduler build so PUSCH uses the existing HARQ queues.
 */
extern void xsai_pusch_uci_delivered(module_id_t, frame_t, slot_t, const nfapi_nr_uci_pusch_pdu_t *);

void xsai_handle_nr_uci_pusch(module_id_t mod, frame_t frame, slot_t slot, const nfapi_nr_uci_pusch_pdu_t *pdu)
{
  gNB_MAC_INST *mac = RC.nrmac[mod];
  NR_SCHED_LOCK(&mac->sched_lock);
  NR_UE_info_t *ue = find_nr_UE(&mac->UE_info, pdu->rnti);
  if (ue) {
    if (pdu->pduBitmap & 2) {
      NR_UE_sched_ctrl_t *control = &ue->UE_sched_ctrl;
      const int max_round = mac->dl_bler.harq_round_max;
      for (unsigned i = 0; i < pdu->harq.harq_bit_len; ++i) {
        NR_UE_harq_t *process = find_harq(frame, slot, ue, max_round);
        if (!process) {
          LOG_E(NR_MAC, "No DL HARQ process for PUSCH UCI from UE %04x at %u.%u\n", ue->rnti, frame, slot);
          break;
        }
        const bool crc_valid = pdu->harq.harq_crc == 0 || pdu->harq.harq_crc == 2;
        const bool ack = (pdu->harq.harq_payload[i / 8] >> (i % 8)) & 1;
        const int pid = control->feedback_dl_harq.head;
        remove_front_nr_list(&control->feedback_dl_harq);
        handle_dl_harq(ue, pid, crc_valid && ack, max_round);
      }
    }
    xsai_pusch_uci_delivered(mod, frame, slot, pdu);
  } else {
    LOG_E(NR_MAC, "Unknown UE %04x for PUSCH UCI\n", pdu->rnti);
  }
  NR_SCHED_UNLOCK(&mac->sched_lock);
  free(pdu->harq.harq_payload);
  free(pdu->csi_part1.csi_part1_payload);
  free(pdu->csi_part2.csi_part2_payload);
}
