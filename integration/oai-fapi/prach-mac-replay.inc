/* SPDX-License-Identifier: Apache-2.0 */

struct observed_rach {
  frame_t frame;
  int slot;
  uint16_t preamble;
  uint8_t frequency, symbol;
  int16_t timing_advance;
  uint32_t power;
};

static bool observe_rach;
static struct observed_rach rach_calls[8];
static unsigned rach_count;

void __real_nr_initiate_ra_proc(module_id_t module, int cc, frame_t frame, int slot, uint16_t preamble,
                                uint8_t frequency, uint8_t symbol, int16_t timing_advance, uint32_t power);

void __wrap_nr_initiate_ra_proc(module_id_t module, int cc, frame_t frame, int slot, uint16_t preamble,
                                uint8_t frequency, uint8_t symbol, int16_t timing_advance, uint32_t power)
{
  if (!observe_rach) {
    __real_nr_initiate_ra_proc(module, cc, frame, slot, preamble, frequency, symbol, timing_advance, power);
    return;
  }
  AssertFatal(module == 0 && cc == 0 && rach_count < sizeof(rach_calls) / sizeof(*rach_calls),
              "Unexpected RACH callback module, carrier or count\n");
  rach_calls[rach_count++] = (struct observed_rach){frame, slot, preamble, frequency, symbol, timing_advance, power};
}

static int xsai_prach_mac_replay(NR_IF_Module_t *interface, const char *filename)
{
  uint8_t wire[1024];
  FILE *file = fopen(filename, "rb");
  AssertFatal(file != NULL, "Cannot open P7 RACH input %s\n", filename);
  const size_t size = fread(wire, 1, sizeof(wire), file);
  AssertFatal(size > 0 && size < sizeof(wire) && !ferror(file), "P7 RACH input must fit in the replay buffer\n");
  fclose(file);

  enum { header_bytes = 5, pdu_bytes = 15, count_offset = 7 };
  AssertFatal(size >= header_bytes && wire[4] <= sizeof(rach_calls) / sizeof(*rach_calls)
                  && size == header_bytes + wire[4] * pdu_bytes,
              "Invalid P7 RACH replay message size\n");
  for (unsigned i = 0; i < wire[4]; ++i)
    AssertFatal(wire[header_bytes + i * pdu_bytes + count_offset] == 1, "P7 RACH replay expects one preamble per PDU\n");

  nfapi_nr_rach_indication_t msg = {0};
  uint8_t *position = wire;
  AssertFatal(unpack_nr_rach_indication(&position, wire + size, &msg, NULL) && position == wire + size
                  && msg.number_of_pdus <= sizeof(rach_calls) / sizeof(*rach_calls),
              "Bad P7 RACH replay fixture\n");
  AssertFatal(interface && interface->NR_UL_indication, "OAI receive interface not initialized\n");
  for (unsigned i = 0; i < msg.number_of_pdus; ++i)
    AssertFatal(msg.pdu_list[i].num_preamble == 1, "OAI RACH replay expects exactly one preamble per PDU\n");

  NR_UL_IND_t report = {.module_id = 0, .CC_id = 0, .frame = msg.sfn, .slot = msg.slot};
  report.rach_ind = msg;
  ulsch_slot_bitmap = dlsch_slot_bitmap = 0;
  rach_count = 0;
  observe_rach = true;
  interface->NR_UL_indication(&report);
  observe_rach = false;
  AssertFatal(rach_count == msg.number_of_pdus, "Lost or spurious RACH callbacks\n");
  for (unsigned i = 0; i < rach_count; ++i) {
    const nfapi_nr_prach_indication_pdu_t *p = &msg.pdu_list[i];
    const nfapi_nr_prach_indication_preamble_t *pre = &p->preamble_list[0];
    const struct observed_rach *observed = &rach_calls[i];
    AssertFatal(observed->frame == msg.sfn && observed->slot == msg.slot && observed->preamble == pre->preamble_index
                    && observed->frequency == p->freq_index && observed->symbol == p->symbol_index
                    && observed->timing_advance == pre->timing_advance && observed->power == pre->preamble_pwr,
                "RACH callback values do not match the P7 message\n");
    printf("XSAI_OAI_PRACH_RA_INPUT preamble=%u frequency=%u symbol=%u ta=%d power=%u\n",
           observed->preamble, observed->frequency, observed->symbol, observed->timing_advance, observed->power);
  }
  printf("XSAI_OAI_PRACH_MAC_INGRESS_PASS sfn=%u slot=%u callbacks=%u\n", msg.sfn, msg.slot, rach_count);
  free(msg.pdu_list);
  return 0;
}
