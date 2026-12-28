/* SPDX-License-Identifier: Apache-2.0 */
#include "rrc_wire.h"
#include "NR_BCCH-BCH-Message.h"
#include "NR_BCCH-DL-SCH-Message.h"
#include "NR_CellGroupConfig.h"
#include "NR_DL-CCCH-Message.h"
#include "NR_MIB.h"
#include "NR_MCC.h"
#include "NR_NR-MultiBandInfo.h"
#include "NR_PLMN-Identity.h"
#include "NR_PLMN-IdentityInfo.h"
#include "NR_PUSCH-ConfigCommon.h"
#include "NR_PUSCH-TimeDomainResourceAllocation.h"
#include "NR_PUSCH-TimeDomainResourceAllocationList.h"
#include "NR_RACH-ConfigCommon.h"
#include "NR_RRCSetup.h"
#include "NR_RRCSetup-IEs.h"
#include "NR_RRCSetupRequest.h"
#include "NR_SCS-SpecificCarrier.h"
#include "NR_SIB1.h"
#include "NR_SRB-ToAddMod.h"
#include "NR_SRB-ToAddModList.h"
#include "NR_SetupRelease.h"
#include "NR_ServingCellConfigCommonSIB.h"
#include "NR_TDD-UL-DL-ConfigCommon.h"
#include "NR_UL-CCCH-Message.h"
#include "NR_UplinkConfigCommonSIB.h"
#include "uper_decoder.h"
#include "uper_encoder.h"

#ifdef AERIAL_SCF_NAS
#include "NR_DL-DCCH-Message.h"
#include "NR_DLInformationTransfer.h"
#include "NR_DLInformationTransfer-IEs.h"
#include "NR_RRCSetupComplete.h"
#include "NR_RRCSetupComplete-IEs.h"
#include "NR_SecurityModeCommand.h"
#include "NR_SecurityModeCommand-IEs.h"
#include "NR_SecurityModeComplete.h"
#include "NR_SecurityModeComplete-IEs.h"
#include "NR_BandNR.h"
#include "NR_UE-NR-Capability.h"
#include "NR_UE-CapabilityRAT-Container.h"
#include "NR_UE-CapabilityRAT-ContainerList.h"
#include "NR_UE-CapabilityRAT-Request.h"
#include "NR_UECapabilityEnquiry.h"
#include "NR_UECapabilityEnquiry-IEs.h"
#include "NR_UECapabilityInformation.h"
#include "NR_UECapabilityInformation-IEs.h"
#include "NR_UL-DCCH-Message.h"
#include "NR_ULInformationTransfer.h"
#include "NR_ULInformationTransfer-IEs.h"
#endif

#ifdef AERIAL_SCF_IP
#include "NR_DRB-ToAddMod.h"
#include "NR_DRB-ToAddModList.h"
#include "NR_RRCReconfiguration.h"
#include "NR_RRCReconfigurationComplete.h"
#endif

static size_t encode(asn_TYPE_descriptor_t *type, const void *value, uint8_t *out, size_t cap)
{
    asn_enc_rval_t packed = uper_encode_to_buffer(type, NULL, value, out, cap);
    return packed.encoded > 0 ? (packed.encoded + 7) / 8 : 0;
}

bool xsai_mib_encode(unsigned frame, uint8_t out[3])
{
    uint8_t high = (frame >> 4) << 2, spare = 0;
    NR_MIB_t mib = {0};
    mib.systemFrameNumber = (BIT_STRING_t){&high, 1, 2};
    mib.subCarrierSpacingCommon = NR_MIB__subCarrierSpacingCommon_scs30or120;
    mib.dmrs_TypeA_Position = NR_MIB__dmrs_TypeA_Position_pos2;
    mib.cellBarred = NR_MIB__cellBarred_notBarred;
    mib.spare = (BIT_STRING_t){&spare, 1, 7};
    NR_BCCH_BCH_Message_t message = {0};
    message.message.present = NR_BCCH_BCH_MessageType_PR_mib;
    message.message.choice.mib = &mib;
    return encode(&asn_DEF_NR_BCCH_BCH_Message, &message, out, 3) == 3;
}

bool xsai_mib_decode(const uint8_t mib[3], unsigned *frame_msb)
{
    NR_BCCH_BCH_Message_t *message = NULL;
    const asn_dec_rval_t status = uper_decode_complete(NULL, &asn_DEF_NR_BCCH_BCH_Message, (void **)&message, mib, 3);
    const NR_MIB_t *m = message && message->message.present == NR_BCCH_BCH_MessageType_PR_mib
        ? message->message.choice.mib : NULL;
    const bool valid = status.code == RC_OK && m && m->cellBarred == NR_MIB__cellBarred_notBarred
        && m->subCarrierSpacingCommon == NR_MIB__subCarrierSpacingCommon_scs30or120 && m->systemFrameNumber.size == 1;
    if (valid)
        *frame_msb = m->systemFrameNumber.buf[0] >> 2;
    ASN_STRUCT_FREE(asn_DEF_NR_BCCH_BCH_Message, message);
    return valid;
}

size_t xsai_sib1_encode(const struct xsai_rach_config *cfg, uint8_t *out, size_t cap)
{
    long zero = 0, one = 1, band = 78;
#ifdef AERIAL_SCF_CORE
    long nine = 9, seven = 7;
    uint8_t tac[] = {0, 0, 1}, cell_id[] = {0, 0, 0x40, 0, 0x10}, ssb = 0x80;
    NR_MCC_t mcc = {.list = {.array = (long *[]){&nine, &nine, &nine}, .count = 3, .size = 3}};
    NR_PLMN_Identity_t plmn = {.mcc = &mcc,
        .mnc = {.list = {.array = (long *[]){&seven, &zero}, .count = 2, .size = 2}}};
#else
    uint8_t tac[] = {0, 0, 1}, cell_id[] = {0, 0, 0, 2, 0x90}, ssb = 0x80;
    NR_MCC_t mcc = {.list = {.array = (long *[]){&zero, &zero, &one}, .count = 3, .size = 3}};
    NR_PLMN_Identity_t plmn = {.mcc = &mcc,
        .mnc = {.list = {.array = (long *[]){&zero, &one}, .count = 2, .size = 2}}};
#endif
    NR_PLMN_IdentityInfo_t identity = {0};
    identity.plmn_IdentityList.list.array = (NR_PLMN_Identity_t *[]){&plmn};
    identity.plmn_IdentityList.list.count = identity.plmn_IdentityList.list.size = 1;
    NR_TrackingAreaCode_t tracking = {tac, sizeof(tac), 0};
    identity.trackingAreaCode = &tracking;
    identity.cellIdentity = (BIT_STRING_t){cell_id, sizeof(cell_id), 4};
    identity.cellReservedForOperatorUse = NR_PLMN_IdentityInfo__cellReservedForOperatorUse_notReserved;

    NR_RACH_ConfigCommon_t rach = {0};
    rach.rach_ConfigGeneric.prach_ConfigurationIndex = cfg->index;
    rach.rach_ConfigGeneric.msg1_FrequencyStart = cfg->frequency;
    rach.rach_ConfigGeneric.zeroCorrelationZoneConfig = cfg->zcz;
    rach.rach_ConfigGeneric.preambleReceivedTargetPower = -100;
    rach.rach_ConfigGeneric.preambleTransMax = NR_RACH_ConfigGeneric__preambleTransMax_n7;
    rach.rach_ConfigGeneric.powerRampingStep = NR_RACH_ConfigGeneric__powerRampingStep_dB2;
    rach.rach_ConfigGeneric.ra_ResponseWindow = NR_RACH_ConfigGeneric__ra_ResponseWindow_sl20;
    rach.prach_RootSequenceIndex.present = NR_RACH_ConfigCommon__prach_RootSequenceIndex_PR_l139;
    rach.prach_RootSequenceIndex.choice.l139 = cfg->root;
    rach.msg1_SubcarrierSpacing = &one;
    NR_SetupRelease_RACH_ConfigCommon_t rach_setup = {
        .present = NR_SetupRelease_RACH_ConfigCommon_PR_setup, .choice.setup = &rach};
    NR_UplinkConfigCommonSIB_t ul = {0};
    NR_SCS_SpecificCarrier_t carrier = {.subcarrierSpacing = 1, .carrierBandwidth = 106};
    ul.frequencyInfoUL.scs_SpecificCarrierList.list.array = (NR_SCS_SpecificCarrier_t *[]){&carrier};
    ul.frequencyInfoUL.scs_SpecificCarrierList.list.count = ul.frequencyInfoUL.scs_SpecificCarrierList.list.size = 1;
    ul.initialUplinkBWP.genericParameters.locationAndBandwidth = 275 * (106 - 1);
    ul.initialUplinkBWP.genericParameters.subcarrierSpacing = 1;
    ul.initialUplinkBWP.rach_ConfigCommon = &rach_setup;
    long k2 = cfg->msg3_k2;
    NR_PUSCH_TimeDomainResourceAllocation_t tda = {.k2 = &k2, .startSymbolAndLength = 53};
    NR_PUSCH_TimeDomainResourceAllocationList_t tdas = {
        .list = {.array = (NR_PUSCH_TimeDomainResourceAllocation_t *[]){&tda}, .count = 1, .size = 1}};
    NR_PUSCH_ConfigCommon_t pusch = {.pusch_TimeDomainAllocationList = &tdas};
    NR_SetupRelease_PUSCH_ConfigCommon_t pusch_setup = {
        .present = NR_SetupRelease_PUSCH_ConfigCommon_PR_setup, .choice.setup = &pusch};
    ul.initialUplinkBWP.pusch_ConfigCommon = &pusch_setup;
    ul.timeAlignmentTimerCommon = NR_TimeAlignmentTimer_infinity;
    NR_ServingCellConfigCommonSIB_t cell = {0};
    NR_NR_MultiBandInfo_t multiband = {.freqBandIndicatorNR = &band};
    cell.downlinkConfigCommon.frequencyInfoDL.frequencyBandList.list.array = (NR_NR_MultiBandInfo_t *[]){&multiband};
    cell.downlinkConfigCommon.frequencyInfoDL.frequencyBandList.list.count =
        cell.downlinkConfigCommon.frequencyInfoDL.frequencyBandList.list.size = 1;
    cell.downlinkConfigCommon.frequencyInfoDL.scs_SpecificCarrierList.list.array = (NR_SCS_SpecificCarrier_t *[]){&carrier};
    cell.downlinkConfigCommon.frequencyInfoDL.scs_SpecificCarrierList.list.count =
        cell.downlinkConfigCommon.frequencyInfoDL.scs_SpecificCarrierList.list.size = 1;
    cell.downlinkConfigCommon.initialDownlinkBWP.genericParameters = ul.initialUplinkBWP.genericParameters;
    cell.downlinkConfigCommon.pcch_Config.defaultPagingCycle = NR_PagingCycle_rf128;
    cell.downlinkConfigCommon.pcch_Config.nAndPagingFrameOffset.present = NR_PCCH_Config__nAndPagingFrameOffset_PR_oneT;
    cell.uplinkConfigCommon = &ul;
    cell.ssb_PositionsInBurst.inOneGroup = (BIT_STRING_t){&ssb, 1, 0};
    cell.ssb_PeriodicityServingCell = NR_ServingCellConfigCommonSIB__ssb_PeriodicityServingCell_ms20;
    NR_TDD_UL_DL_ConfigCommon_t tdd = {0};
    tdd.referenceSubcarrierSpacing = 1;
    tdd.pattern1.dl_UL_TransmissionPeriodicity = NR_TDD_UL_DL_Pattern__dl_UL_TransmissionPeriodicity_ms10;
    tdd.pattern1.nrofDownlinkSlots = cfg->downlink_slots;
    tdd.pattern1.nrofUplinkSlots = cfg->uplink_slots;
    cell.tdd_UL_DL_ConfigurationCommon = &tdd;

    NR_SIB1_t sib = {.servingCellConfigCommon = &cell};
    sib.cellAccessRelatedInfo.plmn_IdentityInfoList.list.array = (NR_PLMN_IdentityInfo_t *[]){&identity};
    sib.cellAccessRelatedInfo.plmn_IdentityInfoList.list.count =
        sib.cellAccessRelatedInfo.plmn_IdentityInfoList.list.size = 1;
    struct NR_BCCH_DL_SCH_MessageType__c1 choice = {
        .present = NR_BCCH_DL_SCH_MessageType__c1_PR_systemInformationBlockType1,
        .choice.systemInformationBlockType1 = &sib};
    NR_BCCH_DL_SCH_Message_t message = {0};
    message.message.present = NR_BCCH_DL_SCH_MessageType_PR_c1;
    message.message.choice.c1 = &choice;
    return encode(&asn_DEF_NR_BCCH_DL_SCH_Message, &message, out, cap);
}

bool xsai_sib1_decode(const uint8_t *in, size_t len, struct xsai_rach_config *cfg)
{
    NR_BCCH_DL_SCH_Message_t *m = NULL;
    const asn_dec_rval_t status = uper_decode(NULL, &asn_DEF_NR_BCCH_DL_SCH_Message, (void **)&m, in, len, 0, 0);
    const NR_SIB1_t *sib = status.code == RC_OK && m && m->message.present == NR_BCCH_DL_SCH_MessageType_PR_c1
        && m->message.choice.c1->present == NR_BCCH_DL_SCH_MessageType__c1_PR_systemInformationBlockType1
        ? m->message.choice.c1->choice.systemInformationBlockType1 : NULL;
    const NR_ServingCellConfigCommonSIB_t *cell = sib ? sib->servingCellConfigCommon : NULL;
    const NR_SetupRelease_RACH_ConfigCommon_t *s = cell && cell->uplinkConfigCommon
        ? cell->uplinkConfigCommon->initialUplinkBWP.rach_ConfigCommon : NULL;
    const NR_RACH_ConfigCommon_t *r = s && s->present == NR_SetupRelease_RACH_ConfigCommon_PR_setup
        ? s->choice.setup : NULL;
    const NR_SetupRelease_PUSCH_ConfigCommon_t *pc = r ? cell->uplinkConfigCommon->initialUplinkBWP.pusch_ConfigCommon : NULL;
    const NR_PUSCH_TimeDomainResourceAllocationList_t *tdas = pc && pc->present == NR_SetupRelease_PUSCH_ConfigCommon_PR_setup
        ? pc->choice.setup->pusch_TimeDomainAllocationList : NULL;
    const NR_PUSCH_TimeDomainResourceAllocation_t *tda = tdas && tdas->list.count == 1 ? tdas->list.array[0] : NULL;
    bool ok = r && cell->tdd_UL_DL_ConfigurationCommon && r->msg1_SubcarrierSpacing
        && *r->msg1_SubcarrierSpacing == 1 && !r->restrictedSetConfig
        && r->prach_RootSequenceIndex.present == NR_RACH_ConfigCommon__prach_RootSequenceIndex_PR_l139
        && tda && tda->k2 && tda->mappingType == 0 && tda->startSymbolAndLength == 53;
#ifdef AERIAL_SCF_CORE
    const uint8_t tac[] = {0, 0, 1}, expected_cell[] = {0, 0, 0x40, 0, 0x10};
    const NR_PLMN_IdentityInfo_t *identity = sib && sib->cellAccessRelatedInfo.plmn_IdentityInfoList.list.count == 1
        ? sib->cellAccessRelatedInfo.plmn_IdentityInfoList.list.array[0] : NULL;
    const NR_PLMN_Identity_t *plmn = identity && identity->plmn_IdentityList.list.count == 1
        ? identity->plmn_IdentityList.list.array[0] : NULL;
    ok = ok && plmn && plmn->mcc && plmn->mcc->list.count == 3 && plmn->mnc.list.count == 2
        && *plmn->mcc->list.array[0] == 9 && *plmn->mcc->list.array[1] == 9 && *plmn->mcc->list.array[2] == 9
        && *plmn->mnc.list.array[0] == 7 && *plmn->mnc.list.array[1] == 0
        && identity->trackingAreaCode && identity->trackingAreaCode->size == sizeof(tac)
        && !memcmp(identity->trackingAreaCode->buf, tac, sizeof(tac))
        && identity->cellIdentity.size == sizeof(expected_cell) && identity->cellIdentity.bits_unused == 4
        && !memcmp(identity->cellIdentity.buf, expected_cell, sizeof(expected_cell));
#endif
    if (ok) {
        const NR_RACH_ConfigGeneric_t *g = &r->rach_ConfigGeneric;
        const NR_TDD_UL_DL_Pattern_t *p = &cell->tdd_UL_DL_ConfigurationCommon->pattern1;
        *cfg = (struct xsai_rach_config){g->prach_ConfigurationIndex, r->prach_RootSequenceIndex.choice.l139,
                                       g->zeroCorrelationZoneConfig, g->msg1_FrequencyStart,
                                       p->nrofDownlinkSlots, p->nrofUplinkSlots, *tda->k2};
    }
    ASN_STRUCT_FREE(asn_DEF_NR_BCCH_DL_SCH_Message, m);
    return ok;
}

size_t xsai_setup_request(const uint8_t identity[5], uint8_t out[6])
{
    uint8_t payload[5], spare = 0;
    for (unsigned i = 0; i < 5; ++i)
        payload[i] = identity[i];
    payload[4] &= 0xfe;
    NR_RRCSetupRequest_t r = {0};
    r.rrcSetupRequest.ue_Identity.present = NR_InitialUE_Identity_PR_randomValue;
    r.rrcSetupRequest.ue_Identity.choice.randomValue = (BIT_STRING_t){payload, 5, 1};
    r.rrcSetupRequest.establishmentCause = NR_EstablishmentCause_mo_Signalling;
    r.rrcSetupRequest.spare = (BIT_STRING_t){&spare, 1, 7};
    struct NR_UL_CCCH_MessageType__c1 choice = {.present = NR_UL_CCCH_MessageType__c1_PR_rrcSetupRequest,
                                                .choice.rrcSetupRequest = &r};
    NR_UL_CCCH_Message_t m = {0};
    m.message.present = NR_UL_CCCH_MessageType_PR_c1;
    m.message.choice.c1 = &choice;
    return encode(&asn_DEF_NR_UL_CCCH_Message, &m, out, 6);
}

bool xsai_check_setup_request(const uint8_t in[6])
{
    NR_UL_CCCH_Message_t *m = NULL;
    const asn_dec_rval_t status = uper_decode_complete(NULL, &asn_DEF_NR_UL_CCCH_Message, (void **)&m, in, 6);
    const bool ok = status.code == RC_OK && m && m->message.present == NR_UL_CCCH_MessageType_PR_c1
        && m->message.choice.c1->present == NR_UL_CCCH_MessageType__c1_PR_rrcSetupRequest
        && m->message.choice.c1->choice.rrcSetupRequest->rrcSetupRequest.ue_Identity.present == NR_InitialUE_Identity_PR_randomValue;
    ASN_STRUCT_FREE(asn_DEF_NR_UL_CCCH_Message, m);
    return ok;
}

size_t xsai_setup(unsigned id, uint8_t *out, size_t cap)
{
    NR_CellGroupConfig_t master = {0};
    uint8_t raw[32] = {0};
    const size_t len = encode(&asn_DEF_NR_CellGroupConfig, &master, raw, sizeof(raw));
    if (!len)
        return 0;
    NR_SRB_ToAddMod_t bearer = {.srb_Identity = 1};
    NR_SRB_ToAddModList_t bearers = {.list = {.array = (NR_SRB_ToAddMod_t *[]){&bearer}, .count = 1, .size = 1}};
    NR_RRCSetup_IEs_t ie = {0};
    ie.radioBearerConfig.srb_ToAddModList = &bearers;
    ie.masterCellGroup = (OCTET_STRING_t){raw, len};
    NR_RRCSetup_t msg = {.rrc_TransactionIdentifier = id};
    msg.criticalExtensions.present = NR_RRCSetup__criticalExtensions_PR_rrcSetup;
    msg.criticalExtensions.choice.rrcSetup = &ie;
    struct NR_DL_CCCH_MessageType__c1 choice = {.present = NR_DL_CCCH_MessageType__c1_PR_rrcSetup,
                                                .choice.rrcSetup = &msg};
    NR_DL_CCCH_Message_t m = {0};
    m.message.present = NR_DL_CCCH_MessageType_PR_c1;
    m.message.choice.c1 = &choice;
    return encode(&asn_DEF_NR_DL_CCCH_Message, &m, out, cap);
}

bool xsai_check_setup(const uint8_t *in, size_t len, unsigned id)
{
    NR_DL_CCCH_Message_t *m = NULL;
    const asn_dec_rval_t status = uper_decode_complete(NULL, &asn_DEF_NR_DL_CCCH_Message, (void **)&m, in, len);
    const NR_RRCSetup_t *r = status.code == RC_OK && m && m->message.present == NR_DL_CCCH_MessageType_PR_c1
        && m->message.choice.c1->present == NR_DL_CCCH_MessageType__c1_PR_rrcSetup
        ? m->message.choice.c1->choice.rrcSetup : NULL;
    const NR_RRCSetup_IEs_t *ie = r && r->rrc_TransactionIdentifier == id
        && r->criticalExtensions.present == NR_RRCSetup__criticalExtensions_PR_rrcSetup
        ? r->criticalExtensions.choice.rrcSetup : NULL;
    const NR_SRB_ToAddModList_t *srb = ie ? ie->radioBearerConfig.srb_ToAddModList : NULL;
    NR_CellGroupConfig_t *master = NULL;
    bool ok = srb && srb->list.count == 1 && srb->list.array[0]->srb_Identity == 1;
    if (ok)
        ok = uper_decode_complete(NULL, &asn_DEF_NR_CellGroupConfig, (void **)&master,
                                  ie->masterCellGroup.buf, ie->masterCellGroup.size).code == RC_OK
            && master && master->cellGroupId == 0;
    ASN_STRUCT_FREE(asn_DEF_NR_CellGroupConfig, master);
    ASN_STRUCT_FREE(asn_DEF_NR_DL_CCCH_Message, m);
    return ok;
}

#ifdef AERIAL_SCF_NAS
bool xsai_rrc_as_security(const uint8_t *in, size_t length, unsigned *transaction,
                          unsigned *cipher, unsigned *integrity)
{
    NR_DL_DCCH_Message_t *dl = NULL;
    const asn_dec_rval_t result = uper_decode_complete(NULL, &asn_DEF_NR_DL_DCCH_Message, (void **)&dl, in, length);
    bool found = false;
    if (result.code == RC_OK && dl && dl->message.present == NR_DL_DCCH_MessageType_PR_c1 &&
        dl->message.choice.c1->present == NR_DL_DCCH_MessageType__c1_PR_securityModeCommand) {
        const NR_SecurityModeCommand_t *msg = dl->message.choice.c1->choice.securityModeCommand;
        if (msg->criticalExtensions.present == NR_SecurityModeCommand__criticalExtensions_PR_securityModeCommand) {
            const NR_SecurityAlgorithmConfig_t *alg =
                &msg->criticalExtensions.choice.securityModeCommand->securityConfigSMC.securityAlgorithmConfig;
            if (alg->integrityProtAlgorithm) {
                *transaction = (unsigned)msg->rrc_TransactionIdentifier;
                *cipher = (unsigned)alg->cipheringAlgorithm;
                *integrity = (unsigned)*alg->integrityProtAlgorithm;
                found = true;
            }
        }
    }
    ASN_STRUCT_FREE(asn_DEF_NR_DL_DCCH_Message, dl);
    return found;
}

size_t xsai_rrc_as_security_complete(unsigned transaction, uint8_t *out, size_t cap)
{
    if (transaction >= 4)
        return 0;
    NR_SecurityModeComplete_IEs_t ies = {0};
    NR_SecurityModeComplete_t msg = {0};
    msg.rrc_TransactionIdentifier = transaction;
    msg.criticalExtensions.present = NR_SecurityModeComplete__criticalExtensions_PR_securityModeComplete;
    msg.criticalExtensions.choice.securityModeComplete = &ies;
    struct NR_UL_DCCH_MessageType__c1 c1 = {0};
    c1.present = NR_UL_DCCH_MessageType__c1_PR_securityModeComplete;
    c1.choice.securityModeComplete = &msg;
    NR_UL_DCCH_Message_t ul = {0};
    ul.message.present = NR_UL_DCCH_MessageType_PR_c1;
    ul.message.choice.c1 = &c1;
    return encode(&asn_DEF_NR_UL_DCCH_Message, &ul, out, cap);
}

size_t xsai_rrc_nr_capability(const uint8_t *query, size_t length, unsigned band, uint8_t *out, size_t cap)
{
    NR_DL_DCCH_Message_t *dl = NULL;
    const asn_dec_rval_t decoded = uper_decode_complete(NULL, &asn_DEF_NR_DL_DCCH_Message, (void **)&dl, query, length);
    bool nr_requested = false;
    unsigned transaction = 0;
    if (decoded.code == RC_OK && dl && dl->message.present == NR_DL_DCCH_MessageType_PR_c1 &&
        dl->message.choice.c1->present == NR_DL_DCCH_MessageType__c1_PR_ueCapabilityEnquiry) {
        const NR_UECapabilityEnquiry_t *enquiry = dl->message.choice.c1->choice.ueCapabilityEnquiry;
        if (enquiry->criticalExtensions.present == NR_UECapabilityEnquiry__criticalExtensions_PR_ueCapabilityEnquiry) {
            const NR_UECapabilityEnquiry_IEs_t *ies = enquiry->criticalExtensions.choice.ueCapabilityEnquiry;
            for (int i = 0; i < ies->ue_CapabilityRAT_RequestList.list.count; ++i)
                nr_requested |= ies->ue_CapabilityRAT_RequestList.list.array[i]->rat_Type == NR_RAT_Type_nr;
            transaction = (unsigned)enquiry->rrc_TransactionIdentifier;
        }
    }
    ASN_STRUCT_FREE(asn_DEF_NR_DL_DCCH_Message, dl);
    if (!nr_requested || band < 1 || band > 1024)
        return 0;

    NR_BandNR_t item = {.bandNR = band};
    NR_BandNR_t *bands[] = {&item};
    NR_UE_NR_Capability_t capability = {0};
    capability.rf_Parameters.supportedBandListNR.list.array = bands;
    capability.rf_Parameters.supportedBandListNR.list.count = 1;
    capability.rf_Parameters.supportedBandListNR.list.size = 1;
    uint8_t payload[64];
    const size_t bytes = encode(&asn_DEF_NR_UE_NR_Capability, &capability, payload, sizeof(payload));
    if (!bytes)
        return 0;
    NR_UE_CapabilityRAT_Container_t container = {
        .rat_Type = NR_RAT_Type_nr, .ue_CapabilityRAT_Container = {.buf = payload, .size = bytes}};
    NR_UE_CapabilityRAT_Container_t *containers[] = {&container};
    NR_UE_CapabilityRAT_ContainerList_t list = {.list = {.array = containers, .count = 1, .size = 1}};
    NR_UECapabilityInformation_IEs_t info = {.ue_CapabilityRAT_ContainerList = &list};
    NR_UECapabilityInformation_t response = {.rrc_TransactionIdentifier = transaction};
    response.criticalExtensions.present = NR_UECapabilityInformation__criticalExtensions_PR_ueCapabilityInformation;
    response.criticalExtensions.choice.ueCapabilityInformation = &info;
    struct NR_UL_DCCH_MessageType__c1 c1 = {.present = NR_UL_DCCH_MessageType__c1_PR_ueCapabilityInformation,
                                           .choice.ueCapabilityInformation = &response};
    NR_UL_DCCH_Message_t ul = {0};
    ul.message.present = NR_UL_DCCH_MessageType_PR_c1;
    ul.message.choice.c1 = &c1;
    return encode(&asn_DEF_NR_UL_DCCH_Message, &ul, out, cap);
}

size_t xsai_rrc_nas_encode(enum xsai_nas_rrc_kind kind, unsigned transaction, const uint8_t *nas,
                           size_t length, uint8_t *out, size_t cap)
{
    NR_DedicatedNAS_Message_t octets = {(uint8_t *)nas, length};
    if (kind == xsai_dl_information) {
        NR_DLInformationTransfer_IEs_t ie = {.dedicatedNAS_Message = &octets};
        NR_DLInformationTransfer_t message = {.rrc_TransactionIdentifier = transaction};
        message.criticalExtensions.present = NR_DLInformationTransfer__criticalExtensions_PR_dlInformationTransfer;
        message.criticalExtensions.choice.dlInformationTransfer = &ie;
        struct NR_DL_DCCH_MessageType__c1 c1 = {.present = NR_DL_DCCH_MessageType__c1_PR_dlInformationTransfer,
                                               .choice.dlInformationTransfer = &message};
        NR_DL_DCCH_Message_t rrc = {0};
        rrc.message.present = NR_DL_DCCH_MessageType_PR_c1;
        rrc.message.choice.c1 = &c1;
        return encode(&asn_DEF_NR_DL_DCCH_Message, &rrc, out, cap);
    }
    struct NR_UL_DCCH_MessageType__c1 c1 = {0};
    NR_UL_DCCH_Message_t rrc = {0};
    rrc.message.present = NR_UL_DCCH_MessageType_PR_c1;
    rrc.message.choice.c1 = &c1;
    if (kind == xsai_setup_complete) {
        NR_RRCSetupComplete_IEs_t ie = {.selectedPLMN_Identity = 1, .dedicatedNAS_Message = octets};
        NR_RRCSetupComplete_t message = {.rrc_TransactionIdentifier = transaction};
        message.criticalExtensions.present = NR_RRCSetupComplete__criticalExtensions_PR_rrcSetupComplete;
        message.criticalExtensions.choice.rrcSetupComplete = &ie;
        c1.present = NR_UL_DCCH_MessageType__c1_PR_rrcSetupComplete;
        c1.choice.rrcSetupComplete = &message;
        return encode(&asn_DEF_NR_UL_DCCH_Message, &rrc, out, cap);
    }
    NR_ULInformationTransfer_IEs_t ie = {.dedicatedNAS_Message = &octets};
    NR_ULInformationTransfer_t message = {0};
    message.criticalExtensions.present = NR_ULInformationTransfer__criticalExtensions_PR_ulInformationTransfer;
    message.criticalExtensions.choice.ulInformationTransfer = &ie;
    c1.present = NR_UL_DCCH_MessageType__c1_PR_ulInformationTransfer;
    c1.choice.ulInformationTransfer = &message;
    return encode(&asn_DEF_NR_UL_DCCH_Message, &rrc, out, cap);
}

static size_t copy_nas(const NR_DedicatedNAS_Message_t *pdu, uint8_t *nas, size_t cap)
{
    if (!pdu || !pdu->size || pdu->size > cap)
        return 0;
    memcpy(nas, pdu->buf, pdu->size);
    return pdu->size;
}

size_t xsai_rrc_nas_decode(enum xsai_nas_rrc_kind kind, unsigned transaction, const uint8_t *in,
                           size_t length, uint8_t *nas, size_t cap)
{
    const NR_DedicatedNAS_Message_t *pdu = NULL;
    if (kind == xsai_dl_information) {
        NR_DL_DCCH_Message_t *rrc = NULL;
        asn_dec_rval_t status = uper_decode_complete(NULL, &asn_DEF_NR_DL_DCCH_Message, (void **)&rrc, in, length);
        if (status.code == RC_OK && rrc && rrc->message.present == NR_DL_DCCH_MessageType_PR_c1
            && rrc->message.choice.c1->present == NR_DL_DCCH_MessageType__c1_PR_dlInformationTransfer) {
            const NR_DLInformationTransfer_t *m = rrc->message.choice.c1->choice.dlInformationTransfer;
            if (m->rrc_TransactionIdentifier == transaction
                && m->criticalExtensions.present == NR_DLInformationTransfer__criticalExtensions_PR_dlInformationTransfer)
                pdu = m->criticalExtensions.choice.dlInformationTransfer->dedicatedNAS_Message;
        }
        const size_t copied = copy_nas(pdu, nas, cap);
        ASN_STRUCT_FREE(asn_DEF_NR_DL_DCCH_Message, rrc);
        return copied;
    }
    NR_UL_DCCH_Message_t *rrc = NULL;
    asn_dec_rval_t status = uper_decode_complete(NULL, &asn_DEF_NR_UL_DCCH_Message, (void **)&rrc, in, length);
    if (status.code == RC_OK && rrc && rrc->message.present == NR_UL_DCCH_MessageType_PR_c1) {
        const struct NR_UL_DCCH_MessageType__c1 *c1 = rrc->message.choice.c1;
        if (kind == xsai_setup_complete && c1->present == NR_UL_DCCH_MessageType__c1_PR_rrcSetupComplete) {
            const NR_RRCSetupComplete_t *m = c1->choice.rrcSetupComplete;
            if (m->rrc_TransactionIdentifier == transaction
                && m->criticalExtensions.present == NR_RRCSetupComplete__criticalExtensions_PR_rrcSetupComplete
                && m->criticalExtensions.choice.rrcSetupComplete->selectedPLMN_Identity == 1)
                pdu = &m->criticalExtensions.choice.rrcSetupComplete->dedicatedNAS_Message;
        }
        if (kind == xsai_ul_information && c1->present == NR_UL_DCCH_MessageType__c1_PR_ulInformationTransfer) {
            const NR_ULInformationTransfer_t *m = c1->choice.ulInformationTransfer;
            if (m->criticalExtensions.present == NR_ULInformationTransfer__criticalExtensions_PR_ulInformationTransfer)
                pdu = m->criticalExtensions.choice.ulInformationTransfer->dedicatedNAS_Message;
        }
    }
    const size_t copied = copy_nas(pdu, nas, cap);
    ASN_STRUCT_FREE(asn_DEF_NR_UL_DCCH_Message, rrc);
    return copied;
}
#endif

#ifdef AERIAL_SCF_IP
enum { reconfiguration_transaction = 3, data_radio_bearer = 1 };

size_t xsai_rrc_reconfigure(const uint8_t *nas, size_t length, unsigned session, unsigned qfi,
                            uint8_t *out, size_t cap)
{
    NR_QFI_t flow = qfi;
    struct NR_SDAP_Config__mappedQoS_FlowsToAdd flows = {
        .list = {.array = (NR_QFI_t *[]){&flow}, .count = 1, .size = 1}};
    NR_SDAP_Config_t sdap = {.pdu_Session = session,
        .sdap_HeaderDL = NR_SDAP_Config__sdap_HeaderDL_present,
        .sdap_HeaderUL = NR_SDAP_Config__sdap_HeaderUL_present,
        .defaultDRB = 1, .mappedQoS_FlowsToAdd = &flows};
    struct NR_DRB_ToAddMod__cnAssociation association = {
        .present = NR_DRB_ToAddMod__cnAssociation_PR_sdap_Config, .choice.sdap_Config = &sdap};
    long ul_sn = NR_PDCP_Config__drb__pdcp_SN_SizeUL_len12bits;
    long dl_sn = NR_PDCP_Config__drb__pdcp_SN_SizeDL_len12bits;
    struct NR_PDCP_Config__drb sizing = {.pdcp_SN_SizeUL = &ul_sn, .pdcp_SN_SizeDL = &dl_sn,
        .headerCompression.present = NR_PDCP_Config__drb__headerCompression_PR_notUsed};
    NR_PDCP_Config_t pdcp = {.drb = &sizing};
    NR_DRB_ToAddMod_t drb = {.cnAssociation = &association, .drb_Identity = data_radio_bearer, .pdcp_Config = &pdcp};
    NR_DRB_ToAddModList_t drbs = {.list = {.array = (NR_DRB_ToAddMod_t *[]){&drb}, .count = 1, .size = 1}};
    NR_RadioBearerConfig_t bearer = {.drb_ToAddModList = &drbs};
    NR_DedicatedNAS_Message_t octets = {(uint8_t *)nas, length};
    struct NR_RRCReconfiguration_v1530_IEs__dedicatedNAS_MessageList notices = {
        .list = {.array = (NR_DedicatedNAS_Message_t *[]){&octets}, .count = 1, .size = 1}};
    NR_RRCReconfiguration_v1530_IEs_t extension = {.dedicatedNAS_MessageList = &notices};
    NR_RRCReconfiguration_IEs_t ie = {.radioBearerConfig = &bearer, .nonCriticalExtension = &extension};
    NR_RRCReconfiguration_t rrc = {.rrc_TransactionIdentifier = reconfiguration_transaction,
        .criticalExtensions = {.present = NR_RRCReconfiguration__criticalExtensions_PR_rrcReconfiguration,
                               .choice.rrcReconfiguration = &ie}};
    struct NR_DL_DCCH_MessageType__c1 c1 = {.present = NR_DL_DCCH_MessageType__c1_PR_rrcReconfiguration,
                                          .choice.rrcReconfiguration = &rrc};
    NR_DL_DCCH_Message_t message = {.message = {.present = NR_DL_DCCH_MessageType_PR_c1, .choice.c1 = &c1}};
    return encode(&asn_DEF_NR_DL_DCCH_Message, &message, out, cap);
}

size_t xsai_rrc_read_reconfigure(const uint8_t *in, size_t length, unsigned *session, unsigned *qfi,
                                 uint8_t *nas, size_t cap)
{
    NR_DL_DCCH_Message_t *message = NULL;
    size_t copied = 0;
    const asn_dec_rval_t status = uper_decode_complete(NULL, &asn_DEF_NR_DL_DCCH_Message, (void **)&message, in, length);
    if (status.code == RC_OK && message && message->message.present == NR_DL_DCCH_MessageType_PR_c1
        && message->message.choice.c1->present == NR_DL_DCCH_MessageType__c1_PR_rrcReconfiguration) {
        const NR_RRCReconfiguration_t *rrc = message->message.choice.c1->choice.rrcReconfiguration;
        const NR_RRCReconfiguration_IEs_t *ie = rrc->rrc_TransactionIdentifier == reconfiguration_transaction
            && rrc->criticalExtensions.present == NR_RRCReconfiguration__criticalExtensions_PR_rrcReconfiguration
            ? rrc->criticalExtensions.choice.rrcReconfiguration : NULL;
        const NR_DRB_ToAddModList_t *drbs = ie && ie->radioBearerConfig ? ie->radioBearerConfig->drb_ToAddModList : NULL;
        const NR_DRB_ToAddMod_t *drb = drbs && drbs->list.count == 1 ? drbs->list.array[0] : NULL;
        const NR_SDAP_Config_t *sdap = drb && drb->drb_Identity == data_radio_bearer && drb->cnAssociation
            && drb->cnAssociation->present == NR_DRB_ToAddMod__cnAssociation_PR_sdap_Config
            ? drb->cnAssociation->choice.sdap_Config : NULL;
        const struct NR_RRCReconfiguration_v1530_IEs__dedicatedNAS_MessageList *notices =
            ie && ie->nonCriticalExtension ? ie->nonCriticalExtension->dedicatedNAS_MessageList : NULL;
        if (sdap && sdap->defaultDRB && sdap->sdap_HeaderUL == NR_SDAP_Config__sdap_HeaderUL_present
            && sdap->sdap_HeaderDL == NR_SDAP_Config__sdap_HeaderDL_present
            && sdap->mappedQoS_FlowsToAdd && sdap->mappedQoS_FlowsToAdd->list.count == 1
            && notices && notices->list.count == 1) {
            *session = sdap->pdu_Session;
            *qfi = *sdap->mappedQoS_FlowsToAdd->list.array[0];
            copied = copy_nas(notices->list.array[0], nas, cap);
        }
    }
    ASN_STRUCT_FREE(asn_DEF_NR_DL_DCCH_Message, message);
    return copied;
}

size_t xsai_rrc_native_reconfiguration(const uint8_t *in, size_t length, unsigned *transaction,
                                       unsigned *session, uint8_t *nas, size_t cap)
{
    NR_DL_DCCH_Message_t *message = NULL;
    size_t copied = 0;
    const asn_dec_rval_t status = uper_decode_complete(NULL, &asn_DEF_NR_DL_DCCH_Message, (void **)&message, in, length);
    if (status.code == RC_OK && message && message->message.present == NR_DL_DCCH_MessageType_PR_c1 &&
        message->message.choice.c1->present == NR_DL_DCCH_MessageType__c1_PR_rrcReconfiguration) {
        const NR_RRCReconfiguration_t *rrc = message->message.choice.c1->choice.rrcReconfiguration;
        const NR_RRCReconfiguration_IEs_t *ie =
            rrc->criticalExtensions.present == NR_RRCReconfiguration__criticalExtensions_PR_rrcReconfiguration
            ? rrc->criticalExtensions.choice.rrcReconfiguration : NULL;
        const NR_DRB_ToAddModList_t *drbs = ie && ie->radioBearerConfig ? ie->radioBearerConfig->drb_ToAddModList : NULL;
        const NR_DRB_ToAddMod_t *drb = drbs && drbs->list.count == 1 ? drbs->list.array[0] : NULL;
        const NR_SDAP_Config_t *sdap = drb && drb->drb_Identity == data_radio_bearer && drb->cnAssociation &&
            drb->cnAssociation->present == NR_DRB_ToAddMod__cnAssociation_PR_sdap_Config
            ? drb->cnAssociation->choice.sdap_Config : NULL;
        const struct NR_RRCReconfiguration_v1530_IEs__dedicatedNAS_MessageList *notices =
            ie && ie->nonCriticalExtension ? ie->nonCriticalExtension->dedicatedNAS_MessageList : NULL;
        if (sdap && sdap->defaultDRB && notices && notices->list.count == 1) {
            *transaction = rrc->rrc_TransactionIdentifier;
            *session = sdap->pdu_Session;
            copied = copy_nas(notices->list.array[0], nas, cap);
        }
    }
    ASN_STRUCT_FREE(asn_DEF_NR_DL_DCCH_Message, message);
    return copied;
}

size_t xsai_rrc_reconfiguration_complete_for(unsigned transaction, uint8_t *out, size_t cap)
{
    if (transaction >= 4)
        return 0;
    NR_RRCReconfigurationComplete_IEs_t ie = {0};
    NR_RRCReconfigurationComplete_t rrc = {.rrc_TransactionIdentifier = transaction,
        .criticalExtensions = {.present = NR_RRCReconfigurationComplete__criticalExtensions_PR_rrcReconfigurationComplete,
                               .choice.rrcReconfigurationComplete = &ie}};
    struct NR_UL_DCCH_MessageType__c1 c1 = {.present = NR_UL_DCCH_MessageType__c1_PR_rrcReconfigurationComplete,
                                          .choice.rrcReconfigurationComplete = &rrc};
    NR_UL_DCCH_Message_t message = {.message = {.present = NR_UL_DCCH_MessageType_PR_c1, .choice.c1 = &c1}};
    return encode(&asn_DEF_NR_UL_DCCH_Message, &message, out, cap);
}

size_t xsai_rrc_reconfiguration_complete(uint8_t *out, size_t cap)
{
    return xsai_rrc_reconfiguration_complete_for(reconfiguration_transaction, out, cap);
}

bool xsai_rrc_check_reconfiguration_complete(const uint8_t *in, size_t length)
{
    NR_UL_DCCH_Message_t *message = NULL;
    bool valid = false;
    const asn_dec_rval_t status = uper_decode_complete(NULL, &asn_DEF_NR_UL_DCCH_Message, (void **)&message, in, length);
    if (status.code == RC_OK && message && message->message.present == NR_UL_DCCH_MessageType_PR_c1
        && message->message.choice.c1->present == NR_UL_DCCH_MessageType__c1_PR_rrcReconfigurationComplete) {
        const NR_RRCReconfigurationComplete_t *rrc = message->message.choice.c1->choice.rrcReconfigurationComplete;
        valid = rrc->rrc_TransactionIdentifier == reconfiguration_transaction
            && rrc->criticalExtensions.present == NR_RRCReconfigurationComplete__criticalExtensions_PR_rrcReconfigurationComplete;
    }
    ASN_STRUCT_FREE(asn_DEF_NR_UL_DCCH_Message, message);
    return valid;
}
#endif
