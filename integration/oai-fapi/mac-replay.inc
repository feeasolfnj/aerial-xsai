/* SPDX-License-Identifier: Apache-2.0
 * Included by an isolated build of OAI nr_ulsim after its normal headers.
 * The real OAI scheduler and receive callback remain in their original objects.
 */
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include "NR_DMRS-UplinkConfig.h"
#include "NR_PUSCH-Config.h"
#include "NR_PUSCH-TimeDomainResourceAllocation.h"
#include "NR_PUSCH-TimeDomainResourceAllocationList.h"

extern char **environ;
extern uint32_t target_ul_mcs, target_ul_bw, target_ul_Nl;
extern uint64_t ulsch_slot_bitmap, dlsch_slot_bitmap;

enum { REPLAY_RNTI = 1234, REPLAY_RB = 4, REPLAY_MCS = 2, REPLAY_TB_BYTES = 24, REPLAY_K2 = 6, REPLAY_SLOTS = 20 };

static void replay_cell(NR_ServingCellConfigCommon_t *scc)
{
  *scc->physCellId = 41;
  NR_TDD_UL_DL_Pattern_t *pattern = &scc->tdd_UL_DL_ConfigurationCommon->pattern1;
  pattern->dl_UL_TransmissionPeriodicity = NR_TDD_UL_DL_Pattern__dl_UL_TransmissionPeriodicity_ms10;
  pattern->nrofDownlinkSlots = 5;
  pattern->nrofUplinkSlots = 15;
  pattern->nrofDownlinkSymbols = 0;
  pattern->nrofUplinkSymbols = 0;
  NR_PUSCH_TimeDomainResourceAllocationList_t *list =
      scc->uplinkConfigCommon->initialUplinkBWP->pusch_ConfigCommon->choice.setup->pusch_TimeDomainAllocationList;
  AssertFatal(list && list->list.count > 0, "Replay requires a common UL TDA\n");
  NR_PUSCH_TimeDomainResourceAllocation_t *tda = list->list.array[0];
  if (tda->k2 == NULL)
    tda->k2 = calloc_or_fail(1, sizeof(*tda->k2));
  *tda->k2 = REPLAY_K2;
  tda->mappingType = NR_PUSCH_TimeDomainResourceAllocation__mappingType_typeA;
  tda->startSymbolAndLength = 14 * (14 - 12 + 1) + (13 - 2); /* start 2, length 12 */
}

static void replay_ue(NR_CellGroupConfig_t *group)
{
  NR_BWP_Uplink_t *bwp = group->spCellConfig->spCellConfigDedicated->uplinkConfig->uplinkBWP_ToAddModList->list.array[0];
  NR_PUSCH_Config_t *pusch = bwp->bwp_Dedicated->pusch_Config->choice.setup;
  if (pusch->dataScramblingIdentityPUSCH == NULL)
    pusch->dataScramblingIdentityPUSCH = calloc_or_fail(1, sizeof(*pusch->dataScramblingIdentityPUSCH));
  *pusch->dataScramblingIdentityPUSCH = 0;
  if (pusch->dmrs_UplinkForPUSCH_MappingTypeA == NULL) {
    pusch->dmrs_UplinkForPUSCH_MappingTypeA = calloc_or_fail(1, sizeof(*pusch->dmrs_UplinkForPUSCH_MappingTypeA));
    pusch->dmrs_UplinkForPUSCH_MappingTypeA->present = NR_SetupRelease_DMRS_UplinkConfig_PR_setup;
    pusch->dmrs_UplinkForPUSCH_MappingTypeA->choice.setup =
        calloc_or_fail(1, sizeof(*pusch->dmrs_UplinkForPUSCH_MappingTypeA->choice.setup));
  }
  NR_DMRS_UplinkConfig_t *dmrs = pusch->dmrs_UplinkForPUSCH_MappingTypeA->choice.setup;
  AssertFatal(dmrs != NULL, "Replay requires a mapping-type-A DMRS setup\n");
  if (dmrs->transformPrecodingDisabled == NULL)
    dmrs->transformPrecodingDisabled = calloc_or_fail(1, sizeof(*dmrs->transformPrecodingDisabled));
  if (dmrs->dmrs_AdditionalPosition == NULL)
    dmrs->dmrs_AdditionalPosition = calloc_or_fail(1, sizeof(*dmrs->dmrs_AdditionalPosition));
  *dmrs->dmrs_AdditionalPosition = NR_DMRS_UplinkConfig__dmrs_AdditionalPosition_pos0;
}

static uint8_t observed_payload[REPLAY_TB_BYTES];
static unsigned observed_calls;
static bool observed_data;

void __real_nr_rx_sdu(module_id_t module, int cc, frame_t frame, slot_t slot, rnti_t rnti,
                      uint8_t *payload, uint32_t length, int8_t harq,
                      uint16_t ta, uint8_t cqi, uint16_t rssi);

void __wrap_nr_rx_sdu(module_id_t module, int cc, frame_t frame, slot_t slot, rnti_t rnti,
                      uint8_t *payload, uint32_t length, int8_t harq,
                      uint16_t ta, uint8_t cqi, uint16_t rssi)
{
  AssertFatal(length == REPLAY_TB_BYTES, "MAC callback returned unexpected TB length %u\n", length);
  ++observed_calls;
  observed_data = payload != NULL;
  if (observed_data)
    memcpy(observed_payload, payload, length);
  printf("OAI_NR_RX_SDU sfn=%u slot=%u rnti=%u harq=%d payload_forwarded=%u bytes=%u\n",
         frame, slot, rnti, harq, observed_data, length);
  __real_nr_rx_sdu(module, cc, frame, slot, rnti, payload, length, harq, ta, cqi, rssi);
}

static void read_replay_file(const char *path, void *data, size_t len)
{
  FILE *file = fopen(path, "rb");
  AssertFatal(file != NULL, "Cannot open replay file %s\n", path);
  AssertFatal(fread(data, 1, len, file) == len && fgetc(file) == EOF && !ferror(file),
              "Unexpected size or read error in %s\n", path);
  fclose(file);
}

static void run_xsai(const char *runner, const char *capture, unsigned slot,
                     char result_path[], uint8_t result[REPLAY_TB_BYTES + 1])
{
  char slot_text[16];
  snprintf(slot_text, sizeof(slot_text), "%u", slot);
  char *const argv[] = {"bash", (char *)runner, (char *)capture, slot_text, result_path, NULL};
  pid_t pid;
  int rc = posix_spawnp(&pid, "bash", NULL, NULL, argv, environ);
  AssertFatal(rc == 0, "Cannot start the XSAI replay runner: %s\n", strerror(rc));
  int status;
  do {
    rc = waitpid(pid, &status, 0);
  } while (rc < 0 && errno == EINTR);
  AssertFatal(rc == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0, "XSAI runner failed\n");
  read_replay_file(result_path, result, REPLAY_TB_BYTES + 1);
  AssertFatal(result[0] <= 1, "Invalid XSAI CRC status: %u\n", result[0]);
}

static int xsai_fapi_replay(NR_IF_Module_t *interface, unsigned frame, unsigned slot)
{
  setvbuf(stdout, NULL, _IOLBF, 0);
  const char *runner = getenv("XSAI_FAPI_RUNNER");
  const char *capture = getenv("XSAI_FAPI_CAPTURE");
  char *result_path = getenv("XSAI_FAPI_RESULT");
  const char *expected_crc = getenv("XSAI_FAPI_EXPECT_CRC");
  AssertFatal(runner && capture && result_path && expected_crc
                  && (strcmp(expected_crc, "0") == 0 || strcmp(expected_crc, "1") == 0),
              "Provide runner, capture, result path and expected CRC (0 or 1)\n");
  struct stat info;
  AssertFatal(stat(result_path, &info) != 0 && errno == ENOENT, "Use a new replay result path: %s\n", result_path);

  char path[4096];
  uint32_t captured_slot;
  int n = snprintf(path, sizeof(path), "%s/slot.bin", capture);
  AssertFatal(n > 0 && n < sizeof(path), "Capture path too long\n");
  read_replay_file(path, &captured_slot, sizeof(captured_slot));
  AssertFatal(slot == captured_slot && slot >= REPLAY_K2 && slot < REPLAY_SLOTS, "Grant and IQ slots must match\n");

  gNB_MAC_INST *mac = RC.nrmac[0];
  NR_UE_info_t *ue = find_nr_UE(&mac->UE_info, REPLAY_RNTI);
  AssertFatal(ue != NULL && interface->NR_UL_indication != NULL, "OAI MAC/UE/interface not initialized\n");
  NR_UE_sched_ctrl_t *control = &ue->UE_sched_ctrl;
  mac->ul_bler.harq_round_max = 4;
  // This fixture uses 0_0 scheduling and two DMRS CDM groups without data.
  ue->current_UL_BWP.dci_format = NR_UL_DCI_FORMAT_0_0;
  NR_SearchSpace_t *space = control->search_space;
  AssertFatal(space != NULL && space->nrofCandidates != NULL, "Missing UE PDCCH search space\n");
  space->nrofCandidates->aggregationLevel1 = NR_SearchSpace__nrofCandidates__aggregationLevel1_n4;
  // Align dedicated and common C-RNTI allocation when the OAI build sets up a dedicated list.
  const NR_PUSCH_Config_t *pusch = ue->current_UL_BWP.pusch_Config;
  NR_PUSCH_TimeDomainResourceAllocationList_t *dedicated =
      pusch->pusch_TimeDomainAllocationList ? pusch->pusch_TimeDomainAllocationList->choice.setup : NULL;
  if (dedicated && dedicated->list.count) {
    NR_PUSCH_TimeDomainResourceAllocation_t *tda = dedicated->list.array[0];
    if (tda->k2 == NULL)
      tda->k2 = calloc_or_fail(1, sizeof(*tda->k2));
    *tda->k2 = REPLAY_K2;
    tda->mappingType = NR_PUSCH_TimeDomainResourceAllocation__mappingType_typeA;
    tda->startSymbolAndLength = 14 * (14 - 12 + 1) + (13 - 2);
  }
  target_ul_mcs = REPLAY_MCS;
  target_ul_bw = REPLAY_RB;
  target_ul_Nl = 1;
  ulsch_slot_bitmap = UINT64_C(1) << slot;
  dlsch_slot_bitmap = 0;
  NR_Sched_Rsp_t *response = calloc_or_fail(1, sizeof(*response));
  for (unsigned tick = 0; tick <= slot; ++tick) {
    gNB_dlsch_ulsch_scheduler(0, frame, tick, response);
    if (tick == slot - REPLAY_K2) {
      printf("OAI_MAC_GRANT sfn=%u slot=%u ul_dci=%u future_ul_slot=%u\n",
             frame, tick, response->UL_dci_req.numPdus, slot);
      AssertFatal(response->UL_dci_req.numPdus == 1, "OAI did not generate the UL DCI grant\n");
    }
  }

  const nfapi_nr_ul_tti_request_t *request = &response->UL_tti_req;
  AssertFatal(request->SFN == frame && request->Slot == slot && request->n_pdus == 1
                  && request->pdus_list[0].pdu_type == NFAPI_NR_UL_CONFIG_PUSCH_PDU_TYPE,
              "OAI did not emit a single PUSCH UL_TTI.request (sfn=%u slot=%u pdus=%u)\n",
              request->SFN, request->Slot, request->n_pdus);
  const nfapi_nr_pusch_pdu_t *pdu = &request->pdus_list[0].pusch_pdu;
  const unsigned harq = pdu->pusch_data.harq_process_id;
  printf("FAPI_UL_TTI_REQUEST sfn=%u slot=%u rnti=%u harq=%u rb_start=%u bwp_start=%u rb=%u mcs=%u table=%u "
         "qm=%u rate=%u layers=%u scs=%u cp=%u start_symbol=%u symbols=%u dmrs_mask=0x%x dmrs_type=%u cdm=%u "
         "dmrs_ports=0x%x data_id=%u dmrs_id=%u scid=%u tp=%u hop=%u rv=%u new_data=%u tbs=%u\n",
         request->SFN, request->Slot, pdu->rnti, harq, pdu->rb_start, pdu->bwp_start, pdu->rb_size,
         pdu->mcs_index, pdu->mcs_table, pdu->qam_mod_order, pdu->target_code_rate, pdu->nrOfLayers,
         pdu->subcarrier_spacing, pdu->cyclic_prefix, pdu->start_symbol_index, pdu->nr_of_symbols,
         pdu->ul_dmrs_symb_pos, pdu->dmrs_config_type, pdu->num_dmrs_cdm_grps_no_data, pdu->dmrs_ports,
         pdu->data_scrambling_id, pdu->ul_dmrs_scrambling_id, pdu->scid, pdu->transform_precoding,
         pdu->frequency_hopping, pdu->pusch_data.rv_index, pdu->pusch_data.new_data_indicator, pdu->pusch_data.tb_size);
  AssertFatal(pdu->pdu_bit_map == PUSCH_PDU_BITMAP_PUSCH_DATA && pdu->rnti == REPLAY_RNTI
                  && pdu->rb_start + pdu->bwp_start == 0 && pdu->rb_size == REPLAY_RB && pdu->mcs_index == REPLAY_MCS
                  && pdu->mcs_table == 0 && pdu->qam_mod_order == 2 && pdu->target_code_rate == 1930 && pdu->nrOfLayers == 1
                  && pdu->subcarrier_spacing == 1 && pdu->cyclic_prefix == 0 && pdu->start_symbol_index == 2
                  && pdu->nr_of_symbols == 12 && pdu->ul_dmrs_symb_pos == 4 && pdu->dmrs_config_type == 0
                  && pdu->num_dmrs_cdm_grps_no_data == 2 && pdu->dmrs_ports == 1 && pdu->data_scrambling_id == 0
                  && pdu->ul_dmrs_scrambling_id == 41 && pdu->scid == 0 && pdu->transform_precoding == 1
                  && pdu->frequency_hopping == 0 && pdu->pusch_data.rv_index == 0 && pdu->pusch_data.new_data_indicator == 1
                  && pdu->pusch_data.tb_size == REPLAY_TB_BYTES,
              "Scheduler grant does not match the recorded IQ PHY profile\n");
  AssertFatal(control->feedback_ul_harq.head == harq && control->ul_harq_processes[harq].is_waiting,
              "OAI scheduler did not mark this HARQ process as awaiting feedback\n");
  const uint64_t before = ue->mac_stats.ul.total_bytes;
  const uint8_t old_ndi = control->ul_harq_processes[harq].ndi;

  uint8_t result[REPLAY_TB_BYTES + 1];
  run_xsai(runner, capture, request->Slot, result_path, result);
  const bool failed = result[0] == 1;
  AssertFatal(failed == (expected_crc[0] == '1'), "Unexpected CRC status from the recorded IQ\n");
  NR_UL_IND_t indication = {.module_id = 0, .CC_id = 0, .frame = request->SFN, .slot = request->Slot};
  indication.crc_pdu_list[0] = (nfapi_nr_crc_t){.handle = pdu->handle, .rnti = pdu->rnti, .harq_id = harq,
                                              .tb_crc_status = failed, .ul_cqi = 0xff, .timing_advance = 0xffff};
  indication.rx_pdu_list[0] = (nfapi_nr_rx_data_pdu_t){.handle = pdu->handle, .rnti = pdu->rnti, .harq_id = harq,
                                                      .pdu_length = pdu->pusch_data.tb_size, .pdu = result + 1,
                                                      .ul_cqi = 0xff, .timing_advance = 0xffff};
  indication.crc_ind = (nfapi_nr_crc_indication_t){.header.message_id = NFAPI_NR_PHY_MSG_TYPE_CRC_INDICATION,
                                                  .sfn = request->SFN, .slot = request->Slot,
                                                  .number_crcs = 1, .crc_list = indication.crc_pdu_list};
  indication.rx_ind = (nfapi_nr_rx_data_indication_t){.header.message_id = NFAPI_NR_PHY_MSG_TYPE_RX_DATA_INDICATION,
                                                     .sfn = request->SFN, .slot = request->Slot,
                                                     .number_of_pdus = 1, .pdu_list = indication.rx_pdu_list};
  printf("FAPI_CRC_INDICATION status=%u\nFAPI_RX_DATA_INDICATION bytes=%u payload_present=1\n",
         failed, pdu->pusch_data.tb_size);
  interface->NR_UL_indication(&indication);

  AssertFatal(observed_calls == 1 && observed_data == !failed && !control->ul_harq_processes[harq].is_waiting,
              "OAI did not consume the expected data/CRC indication\n");
  if (!failed) {
    uint8_t reference[REPLAY_TB_BYTES];
    n = snprintf(path, sizeof(path), "%s/payload.bin", capture);
    AssertFatal(n > 0 && n < sizeof(path), "Capture path too long\n");
    read_replay_file(path, reference, sizeof(reference));
    AssertFatal(memcmp(observed_payload, reference, sizeof(reference)) == 0
                    && ue->mac_stats.ul.total_bytes - before == sizeof(reference)
                    && control->ul_harq_processes[harq].ndi == (old_ndi ^ 1)
                    && control->feedback_ul_harq.head == -1,
                "OAI MAC did not accept and acknowledge the exact recorded TB\n");
    printf("OAI_MAC_ACCEPTED tb_bytes=%zu bit_errors=0 harq_acked=%u\n", sizeof(reference), harq);
  } else {
    AssertFatal(control->retrans_ul_harq.head == harq && control->ul_harq_processes[harq].round == 1,
                "OAI MAC did not queue the failed HARQ for retransmission\n");
    printf("OAI_MAC_REJECTED payload_forwarded=0 harq_retransmission=%u\n", harq);
  }
  free(response);
  puts("OAI_XSAI_FAPI_REPLAY_PASS");
  return 0;
}
