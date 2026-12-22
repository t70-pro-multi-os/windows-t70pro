/* SPDX-License-Identifier: GPL-2.0-only */
/* Modem exception flow; see MdException.h. */
#include "MdException.h"
#include "CcifHif.h"
#include <string.h>

#define HEADER_BYTES 16U
#define CORES 8U
#define CORE_BYTES 12U
#define BRIEF 104U /* ex_overview_t.ex_info */
#define CONTENT 112U

static uint32_t Load32(const uint8_t *P) {
  return (uint32_t)P[0] | ((uint32_t)P[1] << 8) | ((uint32_t)P[2] << 16) | ((uint32_t)P[3] << 24);
}

/* The modem's strings end at a NUL or at their field; keep printable ASCII. */
static void CopyText(char *To, uint32_t Capacity, const uint8_t *From, uint32_t Bytes) {
  uint32_t Length = 0;
  while (Length < Bytes && Length + 1U < Capacity && From[Length] >= 0x20 && From[Length] < 0x7F) {
    To[Length] = (char)From[Length];
    Length++;
  }
  To[Length] = 0;
}

void MtkMdExceptionParse(const uint8_t *Record, uint32_t Bytes, MTK_MD_EE_INFO *Info) {
  memset(Info, 0, sizeof(*Info));
  Info->Class = MTK_MD_EE_CLASS_INVALID;
  if (!Record || Bytes < MTK_MD_EE_OVERVIEW_BYTES || (Load32(Record) & 0xFFFF0000U) != 0xAB000000U ||
      Load32(Record + 4) > CORES)
    return;
  for (uint32_t Core = 0; Core < Load32(Record + 4); Core++) {
    const uint8_t *Name = Record + 8 + Core * CORE_BYTES;
    if (Name[CORE_BYTES - 1]) {
      CopyText(Info->Core, sizeof(Info->Core), Name, CORE_BYTES - 1);
      break;
    }
  }
  Info->Type = Record[BRIEF] | ((uint32_t)Record[BRIEF + 1] << 8);
  Info->Class = Record[BRIEF + 3];
  const uint8_t *Content = Record + CONTENT;
  if (Info->Class == MTK_MD_EE_CLASS_ASSERT) { /* ex_assert_v3 */
    CopyText(Info->File, sizeof(Info->File), Content, 256);
    Info->Line = Load32(Content + 256);
    for (uint32_t Index = 0; Index < 3U; Index++) Info->Para[Index] = Load32(Content + 260 + Index * 4U);
    Info->Lr = Load32(Content + 272);
  } else if (Info->Class == MTK_MD_EE_CLASS_FATAL || Info->Class == MTK_MD_EE_CLASS_CUSTOM) {
    /* ex_fatal_v3 */
    for (uint32_t Index = 0; Index < 3U; Index++) Info->Code[Index] = Load32(Content + Index * 4U);
    if (Content[12] != 0xCC) CopyText(Info->Task, sizeof(Info->Task), Content + 12, 8);
    if (Content[21] == 1U)
      CopyText(Info->File, sizeof(Info->File), Content + 52, MTK_MD_EE_OVERVIEW_BYTES - CONTENT - 52U);
    Info->Status = Load32(Content + 28);
    Info->Sp = Load32(Content + 32);
    Info->Pc = Load32(Content + 36);
    Info->Lr = Load32(Content + 40);
    Info->Address = Load32(Content + 44);
    Info->Cause = Load32(Content + 48);
  } else {
    Info->Class = MTK_MD_EE_CLASS_INVALID;
  }
}

int MtkMdExceptionMessage(MTK_MD_EXCEPTION *E, const uint8_t *Packet, uint32_t Bytes) {
  if (!E->Reason || Bytes < HEADER_BYTES) return 0; /* md_state != EXCEPTION */
  const uint32_t Check = Load32(Packet + 12);
  switch (Load32(Packet + 4)) {
  case MTK_MD_EX:
    if (Check != MTK_MD_EX_CHK_ID) return 0;
    E->Flags |= MTK_MD_EE_FLOW_START | MTK_MD_EE_MSG_GET;
    return 1;
  case MTK_MD_EX_REC_OK:
    if (Check != MTK_MD_EX_REC_OK_CHK_ID) return 0;
    E->Flags |= MTK_MD_EE_FLOW_START | MTK_MD_EE_OK_MSG_GET;
    E->RecordBytes = Bytes - HEADER_BYTES;
    if (E->RecordBytes > sizeof(E->Record)) E->RecordBytes = sizeof(E->Record);
    memcpy(E->Record, Packet + HEADER_BYTES, E->RecordBytes);
    return 0;
  case MTK_MD_EX_PASS:
    E->Flags |= MTK_MD_EE_PASS_MSG_GET;
    return 0;
  case MTK_MD_DRV_VER_ERROR:
    E->Flags |= MTK_MD_EE_VERSION_ERROR;
    return 0;
  default:
    return 0;
  }
}

/* Runs until every Channel and Flag bit is in, the time is up (stock only
 * logs that) or the driver stops. */
static void WaitFor(MTK_MD_EXCEPTION *E, const MTK_MD_EXCEPTION_OPS *Ops, uint32_t Channel, uint32_t Flag,
                    uint32_t Milliseconds, uint32_t Step) {
  const uint64_t Start = Ops->NowMs(Ops->Context);
  for (;;) {
    E->Channels |= Ops->Service(Ops->Context);
    if (((E->Channels & Channel) == Channel && (E->Flags & Flag) == Flag) ||
        Ops->Stopping(Ops->Context) || Ops->NowMs(Ops->Context) - Start >= Milliseconds)
      return;
    Ops->Wait(Ops->Context, Step);
  }
}

void MtkMdExceptionRun(MTK_MD_EXCEPTION *E, const MTK_MD_EXCEPTION_OPS *Ops, MTK_MD_EE_REASON Reason,
                       uint32_t Channels, int WaitingForHs1) {
  memset(E, 0, sizeof(*E));
  E->Reason = Reason;
  if (Reason == MtkMdEeException) {
    /* fsm_md_exception_stage 0, md_cd_ee_handshake. */
    E->Flags = MTK_MD_EE_FLOW_START | MTK_MD_EE_SWINT_GET | (WaitingForHs1 ? MTK_MD_EE_DUMP_IN_GPD : 0U);
    E->Channels = Channels & ~(1U << MTK_CCIF_CH_D2H_EXCEPTION_INIT);
    Ops->Send(Ops->Context, MTK_CCIF_CH_H2D_EXCEPTION_ACK);
    WaitFor(E, Ops, 1U << MTK_CCIF_CH_D2H_EXCEPTION_INIT_DONE, 0, MTK_MD_EE_HANDSHAKE_MS, 10);
    WaitFor(E, Ops, 1U << MTK_CCIF_CH_D2H_EXCEPTION_CLEARQ_DONE, 0, MTK_MD_EE_HANDSHAKE_MS, 10);
    Ops->Send(Ops->Context, MTK_CCIF_CH_H2D_EXCEPTION_CLEARQ_ACK);
    WaitFor(E, Ops, 1U << MTK_CCIF_CH_D2H_EXCEPTION_ALLQ_RESET, 0, MTK_MD_EE_HANDSHAKE_MS, 10);
    Ops->ClearViolation(Ops->Context);
    WaitFor(E, Ops, 0, MTK_MD_EE_OK_MSG_GET, MTK_MD_EE_MESSAGE_MS, 20);
    WaitFor(E, Ops, 0, MTK_MD_EE_PASS_MSG_GET, MTK_MD_EE_MESSAGE_MS, 20);
  } else if (Reason == MtkMdEeWatchdog) {
    E->Flags = MTK_MD_EE_FLOW_START | MTK_MD_EE_WDT_GET;
  }
  /* md_ee_get_buf_ptr. The record travels in MD_EX_REC_OK when the modem had
   * no shared memory yet, or when its boot trace says so. Stock dumps the
   * shared region in every other case, handshake timeout and WDT included. */
  Ops->ReadSram(Ops->Context, E->Sram);
  const uint32_t Normal = MTK_MD_EE_SWINT_GET | MTK_MD_EE_MSG_GET | MTK_MD_EE_OK_MSG_GET;
  E->FromMessage = ((E->Flags & Normal) == Normal && (E->Flags & MTK_MD_EE_DUMP_IN_GPD)) ||
                   (Reason == MtkMdEeException && E->Sram[1] >= 0x200U && E->Sram[1] < 0x208U);
  if (!E->FromMessage)
    E->RecordBytes = Ops->ReadShared(Ops->Context, E->Record, MTK_MD_EE_OVERVIEW_BYTES);
}
