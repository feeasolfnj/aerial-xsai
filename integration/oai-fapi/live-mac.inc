/* SPDX-License-Identifier: Apache-2.0 */
#include "live-wire.h"

#include <sys/socket.h>
#include <sys/un.h>
#include "NR_PDSCH-TimeDomainResourceAllocation.h"
#include "NR_PDSCH-TimeDomainResourceAllocationList.h"
#include "NR_PDSCH-ConfigCommon.h"
#include "NR_PDSCH-Config.h"
#include "NR_PUCCH-Config.h"
#include "NR_PUCCH-Resource.h"
#include "openair2/LAYER2/nr_rlc/nr_rlc_oai_api.h"

extern uint32_t target_dl_mcs, target_dl_bw, target_dl_Nl;
static uint8_t live_sdu[XSAI_MAC_SDU_MAX];
static unsigned live_bytes, live_lcid;
static bool live_mode;
static struct xsai_mac_ul_sdu live_ul;

mac_rlc_status_resp_t __real_nr_mac_rlc_status_ind(uint16_t ue, frame_t frame, logical_chan_id_t lcid);
tbs_size_t __real_nr_mac_rlc_data_req(module_id_t mac, uint16_t ue, bool gnb, logical_chan_id_t lcid,
                                      tb_size_t capacity, char *pdu);
mac_rlc_status_resp_t __wrap_nr_mac_rlc_status_ind(uint16_t ue, frame_t frame, logical_chan_id_t lcid);
tbs_size_t __wrap_nr_mac_rlc_data_req(module_id_t mac, uint16_t ue, bool gnb, logical_chan_id_t lcid,
                                      tb_size_t capacity, char *pdu);

mac_rlc_status_resp_t __wrap_nr_mac_rlc_status_ind(uint16_t ue, frame_t frame, logical_chan_id_t lcid)
{
  if (!live_mode)
    return __real_nr_mac_rlc_status_ind(ue, frame, lcid);
  return (mac_rlc_status_resp_t){.bytes_in_buffer = ue == REPLAY_RNTI && lcid == live_lcid ? live_bytes : 0};
}

tbs_size_t __wrap_nr_mac_rlc_data_req(module_id_t mac, uint16_t ue, bool gnb, logical_chan_id_t lcid,
                                     tb_size_t capacity, char *pdu)
{
  if (!live_mode)
    return __real_nr_mac_rlc_data_req(mac, ue, gnb, lcid, capacity, pdu);
  if (ue != REPLAY_RNTI || lcid != live_lcid || !live_bytes)
    return 0;
  AssertFatal(live_bytes <= capacity, "Live bearer SDU exceeds scheduled PDSCH\n");
  const unsigned length = live_bytes;
  memcpy(pdu, live_sdu, length);
  live_bytes = 0;
  return length;
}

void __real_nr_mac_rlc_data_ind(module_id_t mac, uint16_t ue, bool gnb, logical_chan_id_t lcid,
                                char *pdu, tb_size_t length);
void __wrap_nr_mac_rlc_data_ind(module_id_t mac, uint16_t ue, bool gnb, logical_chan_id_t lcid,
                                char *pdu, tb_size_t length);
void __wrap_nr_mac_rlc_data_ind(module_id_t mac, uint16_t ue, bool gnb, logical_chan_id_t lcid,
                                char *pdu, tb_size_t length)
{
  if (!live_mode) {
    __real_nr_mac_rlc_data_ind(mac, ue, gnb, lcid, pdu, length);
    return;
  }
  AssertFatal(mac == 0 && ue == REPLAY_RNTI && gnb && (lcid == 1 || lcid == 4)
                  && !live_ul.length && length && length <= sizeof(live_ul.bytes),
              "Unexpected uplink RLC indication from OAI MAC\n");
  live_ul.lcid = lcid;
  live_ul.length = length;
  memcpy(live_ul.bytes, pdu, length);
}

static void live_cell(NR_ServingCellConfigCommon_t *scc)
{
  NR_PDSCH_TimeDomainResourceAllocationList_t *list =
      scc->downlinkConfigCommon->initialDownlinkBWP->pdsch_ConfigCommon->choice.setup->pdsch_TimeDomainAllocationList;
  AssertFatal(list && list->list.count, "Missing PDSCH TDA\n");
  NR_PDSCH_TimeDomainResourceAllocation_t *tda = list->list.array[0];
  tda->mappingType = NR_PDSCH_TimeDomainResourceAllocation__mappingType_typeA;
  tda->startSymbolAndLength = 14 * (14 - 13 + 1) + (13 - 1); /* 1..13 */
}

static void live_ue(NR_CellGroupConfig_t *group)
{
  NR_ServingCellConfig_t *cell = group->spCellConfig->spCellConfigDedicated;
  NR_BWP_Downlink_t *dl = cell->downlinkBWP_ToAddModList->list.array[0];
  NR_PDSCH_Config_t *pdsch = dl->bwp_Dedicated->pdsch_Config->choice.setup;
  if (pdsch->pdsch_TimeDomainAllocationList && pdsch->pdsch_TimeDomainAllocationList->choice.setup) {
    NR_PDSCH_TimeDomainResourceAllocation_t *tda = pdsch->pdsch_TimeDomainAllocationList->choice.setup->list.array[0];
    tda->mappingType = NR_PDSCH_TimeDomainResourceAllocation__mappingType_typeA;
    tda->startSymbolAndLength = 40;
  }
  NR_DMRS_DownlinkConfig_t *dmrs = pdsch->dmrs_DownlinkForPDSCH_MappingTypeA->choice.setup;
  free(dmrs->dmrs_AdditionalPosition);
  dmrs->dmrs_AdditionalPosition = NULL; /* ASN.1 default pos2 */
  NR_DMRS_UplinkConfig_t *ul_dmrs = cell->uplinkConfig->uplinkBWP_ToAddModList->list.array[0]->
      bwp_Dedicated->pusch_Config->choice.setup->dmrs_UplinkForPUSCH_MappingTypeA->choice.setup;
  *ul_dmrs->dmrs_AdditionalPosition = NR_DMRS_UplinkConfig__dmrs_AdditionalPosition_pos0;

  NR_BWP_Uplink_t *ul = cell->uplinkConfig->uplinkBWP_ToAddModList->list.array[0];
  NR_PUCCH_Config_t *pucch = ul->bwp_Dedicated->pucch_Config->choice.setup;
  AssertFatal(pucch && pucch->resourceToAddModList, "Missing PUCCH resources\n");
  for (int i = 0; i < pucch->resourceToAddModList->list.count; ++i) {
    NR_PUCCH_Resource_t *r = pucch->resourceToAddModList->list.array[i];
    if (r->format.present == NR_PUCCH_Resource__format_PR_format0) {
      r->startingPRB = 0;
      r->format.choice.format0->initialCyclicShift = 3;
      r->format.choice.format0->nrofSymbols = 1;
      r->format.choice.format0->startingSymbolIndex = 13;
    }
  }
}

static bool live_io(int fd, void *data, size_t size, bool sending)
{
  uint8_t *p = data;
  while (size) {
    const ssize_t n = sending ? send(fd, p, size, MSG_NOSIGNAL) : read(fd, p, size);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return false;
    p += n;
    size -= n;
  }
  return true;
}

static void live_feedback(NR_IF_Module_t *interface, NR_UE_sched_ctrl_t *c, const struct xsai_mac_request *req)
{
  const int pid = c->feedback_dl_harq.head;
  AssertFatal(pid >= 0 && req->value <= 1, "Unexpected HARQ feedback\n");
  NR_UE_harq_t *p = &c->harq_processes[pid];
  AssertFatal(p->feedback_frame == req->frame && p->feedback_slot == req->slot, "Incorrect HARQ feedback slot\n");
  const unsigned ndi = p->ndi, round = p->round;
  NR_UL_IND_t in = {.module_id = 0, .CC_id = 0, .frame = req->frame, .slot = req->slot};
  nfapi_nr_uci_t item = {.pdu_type = NFAPI_NR_UCI_FORMAT_0_1_PDU_TYPE};
  nfapi_nr_uci_pucch_pdu_format_0_1_t *uci = &item.pucch_pdu_format_0_1;
  uci->pduBitmap = 2;
  uci->rnti = REPLAY_RNTI;
  uci->harq.num_harq = 1;
  uci->harq.harq_list[0].harq_value = req->value;
  in.uci_ind = (nfapi_nr_uci_indication_t){.sfn = req->frame, .slot = req->slot, .num_ucis = 1, .uci_list = &item};
  interface->NR_UL_indication(&in);
  const bool ack = req->value == 0;
  bool available = false;
  for (int i = c->available_dl_harq.head; i >= 0; i = c->available_dl_harq.next[i])
    available |= i == pid;
  AssertFatal(available == ack && !p->is_waiting && p->round == (ack ? 0 : round + 1)
                  && p->ndi == (ack ? (ndi ^ 1) : ndi)
                  && (ack || c->retrans_dl_harq.head == pid), "OAI MAC HARQ transition failed\n");
  printf("OAI_LIVE_HARQ frame=%u slot=%u pid=%d feedback=%s previous_round=%u round=%u ndi=%u released=%u\n",
         req->frame, req->slot, pid, ack ? "ACK" : "NACK", round, p->round, p->ndi, ack);
}

static int xsai_live_mac(NR_IF_Module_t *interface, const char *path)
{
  setvbuf(stdout, NULL, _IOLBF, 0);
  live_mode = true;
  gNB_MAC_INST *mac = RC.nrmac[0];
  NR_UE_info_t *ue = find_nr_UE(&mac->UE_info, REPLAY_RNTI);
  AssertFatal(ue && interface->NR_UL_indication, "Missing OAI scheduler UE\n");
  NR_UE_sched_ctrl_t *ctrl = &ue->UE_sched_ctrl;
  while (seq_arr_size(&ctrl->lc_config))
    seq_arr_erase(&ctrl->lc_config, seq_arr_front(&ctrl->lc_config));
  nr_lc_config_t config = {.lcid = 1, .priority = 1};
  seq_arr_push_back(&ctrl->lc_config, &config, sizeof(config));
  nr_lc_config_t *bearer = seq_arr_at(&ctrl->lc_config, 0);
  live_lcid = bearer->lcid;
  ue->current_UL_BWP.dci_format = NR_UL_DCI_FORMAT_0_0;
  ue->current_DL_BWP.dci_format = NR_DL_DCI_FORMAT_1_1;
  NR_SearchSpace_t *ss = ctrl->search_space;
  ss->nrofCandidates->aggregationLevel1 = NR_SearchSpace__nrofCandidates__aggregationLevel1_n4;
  target_ul_mcs = 2;
  target_ul_bw = 4;
  target_ul_Nl = 1;
  target_dl_mcs = 14;
  target_dl_bw = 50;
  target_dl_Nl = 1;
  mac->dl_bler.harq_round_max = mac->ul_bler.harq_round_max = 4;

  struct sockaddr_un address = {.sun_family = AF_UNIX};
  AssertFatal(path && *path && strlen(path) < sizeof(address.sun_path), "Live MAC socket path too long\n");
  strcpy(address.sun_path, path);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  AssertFatal(fd >= 0 && bind(fd, (struct sockaddr *)&address, sizeof(address)) == 0 && listen(fd, 1) == 0,
              "Cannot listen on live MAC socket: %s\n", strerror(errno));
  int client = accept(fd, NULL, NULL);
  AssertFatal(client >= 0, "Cannot accept live MAC client\n");
  close(fd);
  NR_Sched_Rsp_t *rsp = calloc_or_fail(1, sizeof(*rsp));
  unsigned next = REPLAY_SLOTS, credit = 0, slots = 0;
  for (;;) {
    struct xsai_mac_request req;
    if (!live_io(client, &req, sizeof(req), false))
      return 1;
    if (req.op == XSAI_MAC_TICK) {
      AssertFatal(req.frame * REPLAY_SLOTS + req.slot == next++, "Nonconsecutive OAI SLOT.indication\n");
      ++slots;
      // The configured 20 ms SSB occupies the even frames in this cell.
      dlsch_slot_bitmap = ((live_bytes || ctrl->retrans_dl_harq.head >= 0) && (req.frame & 1) && req.slot == 3) ? 1u << 3 : 0;
      ulsch_slot_bitmap = credit && req.slot <= 3 ? 1u << (req.slot + REPLAY_K2) : 0;
      gNB_dlsch_ulsch_scheduler(0, req.frame, req.slot, rsp);
      struct xsai_mac_slot result = {0};
      uint8_t *tb = NULL;
      for (int i = 0; i < rsp->DL_req.dl_tti_request_body.nPDUs; ++i) {
        nfapi_nr_dl_tti_request_pdu_t *p = &rsp->DL_req.dl_tti_request_body.dl_tti_pdu_list[i];
        if (p->PDUType != NFAPI_NR_DL_TTI_PDSCH_PDU_TYPE)
          continue;
        nfapi_nr_dl_tti_pdsch_pdu_rel15_t *dl = &p->pdsch_pdu.pdsch_pdu_rel15;
        if (dl->rnti != REPLAY_RNTI)
          continue;
        const int pid = ctrl->feedback_dl_harq.head;
        AssertFatal(pid >= 0 && !result.has_dl, "Unexpected OAI DL PDU\n");
        const NR_UE_harq_t *harq = &ctrl->harq_processes[pid];
        printf("OAI_LIVE_DL frame=%u slot=%u pid=%d tbs=%u rb=%u+%u sym=%u+%u dmrs=0x%x k1=%d rv=%u ndi=%u\n",
               req.frame, req.slot, pid, dl->TBSize[0], dl->rbStart, dl->rbSize, dl->StartSymbolIndex, dl->NrOfSymbols,
               dl->dlDmrsSymbPos, (int)harq->feedback_slot - (int)req.slot, dl->rvIndex[0], harq->ndi);
        AssertFatal(dl->TBSize[0] == XSAI_MAC_DL_BYTES && dl->rbStart == 0 && dl->rbSize == 50
                        && dl->StartSymbolIndex == 1 && dl->NrOfSymbols == 13 && dl->dlDmrsSymbPos == 0x884,
                    "OAI DL profile does not fit XSAI PHY\n");
        result.has_dl = 1; result.dl_harq = pid; result.dl_rv = dl->rvIndex[0]; result.dl_ndi = harq->ndi;
        result.dl_index = dl->pduIndex; result.dl_k1 = harq->feedback_slot - req.slot;
        for (int tx = 0; tx < rsp->TX_req.Number_of_PDUs; ++tx) {
          nfapi_nr_pdu_t *pdu = &rsp->TX_req.pdu_list[tx];
          if (pdu->PDU_index == dl->pduIndex)
            tb = (uint8_t *)pdu->TLVs[0].value.direct;
        }
        AssertFatal(tb, "OAI TX_DATA and DL_TTI disagree\n");
      }
      if (rsp->UL_dci_req.numPdus) {
        AssertFatal(credit && rsp->UL_dci_req.numPdus == 1, "Unexpected OAI UL_DCI\n");
        int pid = ctrl->feedback_ul_harq.head;
        for (; ctrl->feedback_ul_harq.next[pid] >= 0; pid = ctrl->feedback_ul_harq.next[pid]) {}
        NR_UE_ul_harq_t *harq = &ctrl->ul_harq_processes[pid];
        result.has_grant = 1; result.grant_harq = pid; result.grant_ndi = harq->ndi;
        result.grant_rv = nr_get_rv(harq->round % 4); result.grant_slot = req.slot + REPLAY_K2;
        --credit;
      }
      for (int i = 0; i < rsp->UL_tti_req.n_pdus; ++i) {
        nfapi_nr_ul_tti_request_number_of_pdus_t *p = &rsp->UL_tti_req.pdus_list[i];
        if (p->pdu_type == NFAPI_NR_UL_CONFIG_PUSCH_PDU_TYPE) {
          const nfapi_nr_pusch_pdu_t *ul = &p->pusch_pdu;
          AssertFatal(ul->pusch_data.tb_size == XSAI_MAC_UL_BYTES && ul->rb_start == 0 && ul->rb_size == 4
                          && ul->start_symbol_index == 2 && ul->nr_of_symbols == 12 && ul->ul_dmrs_symb_pos == 4,
                      "OAI UL profile does not fit XSAI PHY\n");
          result.has_ul = 1; result.ul_harq = ul->pusch_data.harq_process_id;
          result.ul_rv = ul->pusch_data.rv_index; result.ul_ndi = ul->pusch_data.new_data_indicator;
          result.ul_handle = ul->handle;
        } else if (p->pdu_type == NFAPI_NR_UL_CONFIG_PUCCH_PDU_TYPE) {
          const nfapi_nr_pucch_pdu_t *uc = &p->pucch_pdu;
          if (!uc->bit_len_harq)
            continue;
          printf("OAI_LIVE_PUCCH frame=%u slot=%u format=%u prb=%u sym=%u harqbits=%u\n",
                 req.frame, req.slot, uc->format_type, uc->prb_start, uc->start_symbol_index, uc->bit_len_harq);
          result.has_pucch = 1; result.pucch_handle = uc->handle;
          result.pucch_harq = ctrl->feedback_dl_harq.head;
        }
      }
      if (!live_io(client, &result, sizeof(result), true) || (tb && !live_io(client, tb, XSAI_MAC_DL_BYTES, true)))
        return 1;
      continue;
    }
    uint32_t ack = 1;
    if (req.op == XSAI_MAC_DL_SDU) {
      AssertFatal(!live_bytes && req.length && req.length <= sizeof(live_sdu) && (req.value == 1 || req.value == 4),
                  "Invalid queued RLC SDU\n");
      if (!live_io(client, live_sdu, req.length, false))
        return 1;
      live_bytes = req.length;
      live_lcid = bearer->lcid = req.value;
    } else if (req.op == XSAI_MAC_UL_CREDIT) {
      const unsigned count = req.value & 0xff, lcid = req.value >> 8;
      AssertFatal(!credit && count && count <= 48 && (lcid == 1 || lcid == 4), "Invalid UL scheduling window\n");
      credit = count;
      bearer->lcid = lcid;
    } else if (req.op == XSAI_MAC_UCI) {
      live_feedback(interface, ctrl, &req);
    } else if (req.op == XSAI_MAC_CRC) {
      uint8_t tb[XSAI_MAC_UL_BYTES];
      const unsigned pid = req.value;
      AssertFatal(req.length == sizeof(tb) && pid < 16, "Invalid UL CRC and RX_DATA\n");
      if (!live_io(client, tb, sizeof(tb), false))
        return 1;
      NR_UE_ul_harq_t *p = &ctrl->ul_harq_processes[pid];
      const unsigned ndi = p->ndi;
      AssertFatal(ctrl->feedback_ul_harq.head == pid && p->is_waiting, "OAI UL HARQ not waiting\n");
      NR_UL_IND_t in = {.module_id = 0, .CC_id = 0, .frame = req.frame, .slot = req.slot};
      in.crc_pdu_list[0] = (nfapi_nr_crc_t){.rnti = REPLAY_RNTI, .harq_id = pid, .ul_cqi = 0xff, .timing_advance = 0xffff};
      in.rx_pdu_list[0] = (nfapi_nr_rx_data_pdu_t){.rnti = REPLAY_RNTI, .harq_id = pid, .pdu_length = sizeof(tb),
                                                .pdu = tb, .ul_cqi = 0xff, .timing_advance = 0xffff};
      in.crc_ind = (nfapi_nr_crc_indication_t){.sfn = req.frame, .slot = req.slot,
                                             .number_crcs = 1, .crc_list = in.crc_pdu_list};
      in.rx_ind = (nfapi_nr_rx_data_indication_t){.sfn = req.frame, .slot = req.slot,
                                                .number_of_pdus = 1, .pdu_list = in.rx_pdu_list};
      memset(&live_ul, 0, sizeof(live_ul));
      interface->NR_UL_indication(&in);
      AssertFatal(!p->is_waiting && p->ndi == (ndi ^ 1) && live_ul.length,
                  "OAI did not accept CRC/RX_DATA or deliver an RLC PDU\n");
      printf("OAI_LIVE_UL frame=%u slot=%u pid=%u bytes=%zu lcid=%u rlc_bytes=%u released=1\n",
             req.frame, req.slot, pid, sizeof(tb), live_ul.lcid, live_ul.length);
      if (!live_io(client, &ack, sizeof(ack), true) || !live_io(client, &live_ul, sizeof(live_ul), true))
        return 1;
      continue;
    } else if (req.op == XSAI_MAC_FINISH) {
      ack = !live_bytes && !credit && ctrl->feedback_dl_harq.head < 0 && ctrl->retrans_dl_harq.head < 0;
      printf("OAI_LIVE_SLOT_COMPLETE slots=%u clean=%u\n", slots, ack);
      live_io(client, &ack, sizeof(ack), true);
      close(client);
      return ack ? 0 : 1;
    } else {
      return 1;
    }
    if (!live_io(client, &ack, sizeof(ack), true))
      return 1;
  }
}
