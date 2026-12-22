/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * USB Power Delivery over the HUSB311 TCPCI message registers. See UsbPd.h.
 * The protocol layer follows stock tcpc_husb311.c (husb311_transmit,
 * husb311_get_message) and pd_core.c; the policy engine follows stock
 * pd_policy_engine_src.c, _snk.c, _prs.c, _drs.c, _vcs.c, pd_dpm_core.c
 * and pd_dpm_pdo_select.c with the T70 dpm_caps.
 */
#include "UsbPd.h"

/* TCPCI registers and ALERT bits (stock tcpci_core.h, TCPC_V10_REG_*). */
#define PD_REG_ALERT          0x10U
#define PD_REG_RX_COUNT       0x30U
#define PD_REG_RX_DATA        0x34U
#define PD_REG_TRANSMIT       0x50U
#define PD_REG_TX_COUNT       0x51U
#define PD_ALERT_RX           0x0004U
#define PD_ALERT_HARD_RESET   0x0008U
#define PD_ALERT_TX_FAILED    0x0010U
#define PD_ALERT_TX_DISCARD   0x0020U
#define PD_ALERT_TX_SUCCESS   0x0040U
#define PD_ALERT_RX_OVERFLOW  0x0400U
#define PD_ALERT_TX_ALL       (PD_ALERT_TX_FAILED | PD_ALERT_TX_DISCARD | PD_ALERT_TX_SUCCESS)
#define PD_TX_HARD_RESET      5U
#define PD_TX_BIST_MODE2      7U

/* Message types. */
enum { CtrlGoodCrc = 1, CtrlGotoMin, CtrlAccept, CtrlReject, CtrlPing, CtrlPsRdy,
       CtrlGetSourceCap, CtrlGetSinkCap, CtrlDrSwap, CtrlPrSwap, CtrlVconnSwap, CtrlWait,
       CtrlSoftReset, CtrlDataReset, CtrlDataResetComplete, CtrlNotSupported,
       CtrlGetSourceCapExt, CtrlGetStatus, CtrlFrSwap, CtrlGetPpsStatus, CtrlGetCountryCodes };
enum { DataSourceCap = 1, DataRequest, DataBist, DataSinkCap, DataBatteryStatus, DataAlert,
       DataGetCountryInfo, DataVendor = 15 };
enum { ExtSourceCapExt = 1, ExtStatus, ExtGetBatteryCap, ExtGetBatteryStatus, ExtBatteryCap,
       ExtGetManufacturerInfo, ExtManufacturerInfo, ExtCountryCodes = 14 };

#define HDR_TYPE(h)   ((uint8_t)((h) & 0x1FU))
#define HDR_REV(h)    ((uint8_t)(((h) >> 6) & 3U))
#define HDR_ID(h)     ((uint8_t)(((h) >> 9) & 7U))
#define HDR_COUNT(h)  ((uint8_t)(((h) >> 12) & 7U))
#define HDR_EXT(h)    ((uint8_t)(((h) >> 15) & 1U))

/* Structured VDMs. */
#define VDM_SID            0xFF00U
#define VDM_STRUCTURED     (1U << 15)
#define VDM_DISCOVER_ID    1U
#define VDM_DISCOVER_SVIDS 2U
#define VDM_ATTENTION      6U
#define VDM_REQ            0U
#define VDM_ACK            1U
#define VDM_NAK            2U
#define VDM_BUSY           3U
#define VDM_TYPE(v)        (((v) >> 6) & 3U)
#define VDM_CMD(v)         ((v) & 0x1FU)
#define ID_MODAL           (1U << 26)

/* RDO flags from the stock dpm_caps: USB communications, no USB suspend. */
#define RDO_NO_SUSPEND    (1U << 24)
#define RDO_COMM_CAP      (1U << 25)
#define RDO_CAP_MISMATCH  (1U << 26)

/* Stock pd,source-cap-ext (Source_Capabilities_Extended data block). */
static const uint8_t StockSourceCapExt[24] = {
  0xCF, 0x29, 0x11, 0x17, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x02
};
static const char StockManufacturer[] = "HynetekTCPC";
static const char StockBattery[] = "bat1";

static int
Due(const USB_PD *Pd, uint32_t At)
{
  return (int32_t)(Pd->Now - At) >= 0;
}

static int
Source(const USB_PD *Pd)
{
  return Pd->PowerRole == USB_PD_ROLE_SOURCE;
}

static void
Note(USB_PD *Pd, uint32_t Reason, uint32_t Detail)
{
  Pd->LastError = ((uint32_t)Pd->State << 24) | (Reason << 16) | (Detail & 0xFFFFU);
}

static void
Enter(USB_PD *Pd, USB_PD_STATE State)
{
  Pd->State = State;
  Pd->Entered = 0U;
  Pd->Step = 0U;
}

static void
EnterReady(USB_PD *Pd)
{
  Enter(Pd, Source(Pd) ? UsbPdSrcReady : UsbPdSnkReady);
}

static void
Record(USB_PD *Pd, uint32_t Out, uint8_t Frame, uint16_t Header)
{
  Pd->History[Pd->HistoryCount++ % USB_PD_HISTORY] =
    (Out << 31) | ((uint32_t)(Frame & 7U) << 28) | (uint32_t)Header;
}

/* Before a Hard Reset is recorded: keep why it came, unless it follows
 * another Hard Reset with no message between them. */
static void
NoteHardReset(USB_PD *Pd, uint32_t Received)
{
  unsigned I, Count;

  if (Pd->HistoryCount != 0U &&
      ((Pd->History[(Pd->HistoryCount - 1U) % USB_PD_HISTORY] >> 28) & 7U) ==
        USB_PD_FRAME_HARD_RESET) {
    return;
  }
  Pd->HardResetAt = ((uint32_t)Pd->State << 24) | (Received << 16) | 0x8000U |
                    (Pd->HardResetCount & 0xFFU);
  Pd->HardResetError = Pd->LastError;
  Count = Pd->HistoryCount < USB_PD_HISTORY ? Pd->HistoryCount : USB_PD_HISTORY;
  for (I = 0U; I < USB_PD_HISTORY; ++I) {
    Pd->HardResetHistory[I] =
      I < Count ? Pd->History[(Pd->HistoryCount - Count + I) % USB_PD_HISTORY] : 0U;
  }
}

static void
ResetProtocol(USB_PD *Pd)
{
  unsigned I;

  for (I = 0U; I < 3U; ++I) {
    Pd->TxId[I] = 0U;
    Pd->RxId[I] = 0xFFU;
  }
  Pd->TxPending = 0U;
  Pd->TxResult = 0U;
}

static int
WriteAlert(USB_PD *Pd, uint16_t Bits)
{
  uint8_t Bytes[2];

  if (Bits == 0U) {
    return 0;
  }
  Bytes[0] = (uint8_t)Bits;
  Bytes[1] = (uint8_t)(Bits >> 8);
  if (Pd->Io.WriteTcpc(Pd->Io.Context, PD_REG_ALERT, 2U, Bytes)) {
    Pd->IoErrors++;
    return 1;
  }
  return 0;
}

/* Start a transmission; its result comes with a later alert. */
static int
Send(USB_PD *Pd, uint8_t Sop, uint8_t Type, const uint32_t *Objects, uint8_t Count,
     uint8_t Extended)
{
  uint8_t Buffer[3 + 4 * USB_PD_MAX_OBJECTS], Transmit;
  uint16_t H;
  unsigned I;

  H = (uint16_t)(Type | ((uint16_t)Pd->Revision << 6) | ((uint16_t)Pd->TxId[Sop] << 9) |
                 ((uint16_t)Count << 12) | ((uint16_t)Extended << 15));
  if (Sop == 0U) {
    H |= (uint16_t)(((uint16_t)Pd->DataRole << 5) | ((uint16_t)Pd->PowerRole << 8));
  }
  Buffer[0] = (uint8_t)(2U + 4U * Count);
  Buffer[1] = (uint8_t)H;
  Buffer[2] = (uint8_t)(H >> 8);
  for (I = 0U; I < Count; ++I) {
    Buffer[3 + 4 * I] = (uint8_t)Objects[I];
    Buffer[4 + 4 * I] = (uint8_t)(Objects[I] >> 8);
    Buffer[5 + 4 * I] = (uint8_t)(Objects[I] >> 16);
    Buffer[6 + 4 * I] = (uint8_t)(Objects[I] >> 24);
  }
  Transmit = (uint8_t)(((Pd->Revision >= 2U ? USB_PD30_RETRY_COUNT : USB_PD_RETRY_COUNT) << 4) | Sop);
  Pd->TxSop = Sop;
  Pd->TxSentAt = Pd->Now;
  Pd->TxPending = 1U;
  Pd->TxResult = 0U;
  if (Pd->Io.WriteTcpc(Pd->Io.Context, PD_REG_TX_COUNT, (uint8_t)(3U + 4U * Count), Buffer) ||
      Pd->Io.WriteTcpc(Pd->Io.Context, PD_REG_TRANSMIT, 1U, &Transmit)) {
    Pd->IoErrors++;
    Note(Pd, UsbPdErrIo, Type);
    Pd->TxPending = 0U;
    Pd->TxResult = 2U;
    return 1;
  }
  Record(Pd, 1U, Sop, H);
  return 0;
}

static int
SendControl(USB_PD *Pd, uint8_t Type)
{
  return Send(Pd, 0U, Type, 0, 0U, 0U);
}

static void
SendNotSupported(USB_PD *Pd)
{
  (void)SendControl(Pd, Pd->Revision >= 2U ? CtrlNotSupported : CtrlReject);
}

/* A one-chunk extended message: the extended header, then the data. */
static void
SendExtended(USB_PD *Pd, uint8_t Type, const uint8_t *Data, uint8_t Size)
{
  uint32_t Objects[USB_PD_MAX_OBJECTS];
  uint8_t Bytes[4 * USB_PD_MAX_OBJECTS];
  unsigned I, Count;

  for (I = 0U; I < sizeof(Bytes); ++I) {
    Bytes[I] = 0U;
  }
  if (Size > 26U) {
    Size = 26U;
  }
  Bytes[0] = Size;
  Bytes[1] = 0x80U;  /* chunked, chunk 0 */
  for (I = 0U; I < Size; ++I) {
    Bytes[2 + I] = Data[I];
  }
  Count = (2U + Size + 3U) / 4U;
  for (I = 0U; I < Count; ++I) {
    Objects[I] = (uint32_t)Bytes[4 * I] | ((uint32_t)Bytes[4 * I + 1] << 8) |
                 ((uint32_t)Bytes[4 * I + 2] << 16) | ((uint32_t)Bytes[4 * I + 3] << 24);
  }
  (void)Send(Pd, 0U, Type, Objects, (uint8_t)Count, 1U);
}

static void
SendHardReset(USB_PD *Pd)
{
  uint8_t Transmit = PD_TX_HARD_RESET;

  NoteHardReset(Pd, 0U);
  Pd->HardResetsSent++;
  Record(Pd, 1U, USB_PD_FRAME_HARD_RESET, 0U);
  ResetProtocol(Pd);
  Pd->TxSop = 0xFFU;
  Pd->TxSentAt = Pd->Now;
  Pd->TxPending = 1U;
  if (Pd->Io.WriteTcpc(Pd->Io.Context, PD_REG_TRANSMIT, 1U, &Transmit)) {
    Pd->IoErrors++;
    Pd->TxPending = 0U;
  }
}

static void
SetRx(USB_PD *Pd, uint8_t Rx, int Force)
{
  if (!Force && (Rx == Pd->RxNow)) {
    return;
  }
  if (Pd->Io.SetRx(Pd->Io.Context, Rx)) {
    Pd->IoErrors++;
    Note(Pd, UsbPdErrPort, 5U);
    return;
  }
  Pd->RxNow = Rx;
}

/* RECEIVE_DETECT for the roles now: stock PD_RX_CAP_PE_READY_DFP takes
 * SOP' too while this port powers the cable. */
static void
UpdateRx(USB_PD *Pd, int Force)
{
  SetRx(Pd, (Pd->VconnOn && (Pd->DataRole == USB_PD_ROLE_DFP)) ? USB_PD_RX_SOP_CABLE : USB_PD_RX_SOP,
        Force);
}

static int
SetRoles(USB_PD *Pd)
{
  if (Pd->Io.SetRoles(Pd->Io.Context, Pd->PowerRole, Pd->DataRole)) {
    Pd->IoErrors++;
    Note(Pd, UsbPdErrPort, 1U);
    return 1;
  }
  return 0;
}

static void
SinkInput(USB_PD *Pd, uint32_t Mv, uint32_t Ma)
{
  if (Pd->Io.SinkInput) {
    Pd->Io.SinkInput(Pd->Io.Context, Mv, Ma);
  }
}

static int
VbusIs(USB_PD *Pd, int Level)
{
  return Pd->Io.Vbus(Pd->Io.Context) == Level;
}

/* vSafe0V, or VBUS merely no longer valid at the stock PD_TIMER_VSAFE0V_TOUT. */
static int
VbusSafe0V(USB_PD *Pd, uint32_t Timeout)
{
  int Level = Pd->Io.Vbus(Pd->Io.Context);

  return (Level == USB_PD_VBUS_SAFE0V) ||
         ((Level != USB_PD_VBUS_PRESENT) && Due(Pd, Timeout));
}

/* Alerts: a received Hard Reset, the transmit result, one received
 * message. Only the PD bits are cleared; the Type-C core keeps the rest. */
static int
Poll(USB_PD *Pd, int *HardReset)
{
  uint8_t Bytes[4 + 4 * USB_PD_MAX_OBJECTS];
  uint16_t Alert, Clear;
  unsigned I, Count;

  *HardReset = 0;
  Pd->RxValid = 0U;
  if (Pd->Io.ReadTcpc(Pd->Io.Context, PD_REG_ALERT, 2U, Bytes)) {
    Pd->IoErrors++;
    return 1;
  }
  Alert = (uint16_t)(Bytes[0] | ((uint16_t)Bytes[1] << 8));
  Clear = (uint16_t)(Alert & PD_ALERT_TX_ALL);
  if (Alert & PD_ALERT_HARD_RESET) {
    *HardReset = 1;
    NoteHardReset(Pd, 1U);
    Pd->HardResetsReceived++;
    Record(Pd, 0U, USB_PD_FRAME_HARD_RESET, 0U);
    ResetProtocol(Pd);
    return WriteAlert(Pd, (uint16_t)(Clear | (Alert & (PD_ALERT_HARD_RESET | PD_ALERT_RX |
                                                       PD_ALERT_RX_OVERFLOW))));
  }
  if (Pd->TxPending && (Alert & PD_ALERT_TX_ALL)) {
    Pd->TxPending = 0U;
    if (Alert & PD_ALERT_TX_SUCCESS) {
      Pd->TxResult = 1U;
      if (Pd->TxSop < 3U) {
        Pd->TxId[Pd->TxSop] = (uint8_t)((Pd->TxId[Pd->TxSop] + 1U) & 7U);
      }
    } else if (Alert & PD_ALERT_TX_DISCARD) {
      Pd->TxResult = 3U;
      Pd->TxDiscarded++;
    } else {
      Pd->TxResult = 2U;
      Pd->TxFailed++;
    }
  }
  if (Alert & PD_ALERT_RX) {
    if (Pd->Io.ReadTcpc(Pd->Io.Context, PD_REG_RX_COUNT, 4U, Bytes)) {
      Pd->IoErrors++;
      (void)WriteAlert(Pd, Clear);
      return 1;
    }
    Count = Bytes[0];
    if ((Count >= 3U) && (Count <= 3U + 4U * USB_PD_MAX_OBJECTS) && (((Count - 3U) % 4U) == 0U) &&
        (Bytes[1] <= 2U) &&
        (HDR_COUNT(Bytes[2] | ((uint16_t)Bytes[3] << 8)) == (Count - 3U) / 4U)) {
      Pd->RxSop = Bytes[1];
      Pd->RxHeader = (uint16_t)(Bytes[2] | ((uint16_t)Bytes[3] << 8));
      Pd->RxCount = (uint8_t)((Count - 3U) / 4U);
      if ((Pd->RxCount > 0U) &&
          Pd->Io.ReadTcpc(Pd->Io.Context, PD_REG_RX_DATA, (uint8_t)(4U * Pd->RxCount), Bytes + 4)) {
        Pd->IoErrors++;
        (void)WriteAlert(Pd, Clear);
        return 1;
      }
      for (I = 0U; I < Pd->RxCount; ++I) {
        Pd->Rx[I] = (uint32_t)Bytes[4 + 4 * I] | ((uint32_t)Bytes[5 + 4 * I] << 8) |
                    ((uint32_t)Bytes[6 + 4 * I] << 16) | ((uint32_t)Bytes[7 + 4 * I] << 24);
      }
      Pd->RxValid = 1U;
    } else {
      Pd->ProtocolErrors++;
    }
    /* husb311_get_message and the HUSB311 RX buffer description: clear
     * RX_STATUS and RX_OVERFLOW together once the frame was consumed.
     * An overflow can latch between the ALERT read and the buffer read. */
    Clear |= PD_ALERT_RX | PD_ALERT_RX_OVERFLOW;
  }
  if (WriteAlert(Pd, Clear)) {
    Pd->RxValid = 0U;
    return 1;
  }
  if (Pd->TxPending && Pd->RxValid) {
    /* A message that came in while ours waited discards ours. */
    Pd->TxPending = 0U;
    Pd->TxResult = 3U;
    Pd->TxDiscarded++;
  } else if (Pd->TxPending && ((int32_t)(Pd->Now - Pd->TxSentAt) >= (int32_t)USB_PD_T_TX_RESULT)) {
    Pd->TxPending = 0U;
    Pd->TxResult = 2U;
    Pd->TxFailed++;
  }
  if (!Pd->RxValid) {
    return 0;
  }
  Record(Pd, 0U, Pd->RxSop, Pd->RxHeader);
  /* MessageID: a repeat is dropped (its GoodCRC went out); Soft_Reset
   * starts the counters again. */
  if ((HDR_COUNT(Pd->RxHeader) == 0U) && !HDR_EXT(Pd->RxHeader) &&
      (HDR_TYPE(Pd->RxHeader) == CtrlSoftReset)) {
    ResetProtocol(Pd);
  } else if (Pd->RxId[Pd->RxSop] == HDR_ID(Pd->RxHeader)) {
    Pd->RxValid = 0U;
    return 0;
  }
  Pd->RxId[Pd->RxSop] = HDR_ID(Pd->RxHeader);
  if (Pd->RxSop == 0U) {
    Pd->Connected = 1U;
    /* Stock REV30_SYNC_SPEC_REV: the lower of the two revisions. */
    if ((HDR_REV(Pd->RxHeader) >= 1U) && (HDR_REV(Pd->RxHeader) < Pd->Revision)) {
      Pd->Revision = HDR_REV(Pd->RxHeader);
    }
  }
  return 0;
}

static int
IsControl(const USB_PD *Pd, uint8_t Type)
{
  return Pd->RxValid && (Pd->RxSop == 0U) && !HDR_EXT(Pd->RxHeader) &&
         (HDR_COUNT(Pd->RxHeader) == 0U) && (HDR_TYPE(Pd->RxHeader) == Type);
}

static int
IsData(const USB_PD *Pd, uint8_t Type)
{
  return Pd->RxValid && (Pd->RxSop == 0U) && !HDR_EXT(Pd->RxHeader) &&
         (HDR_COUNT(Pd->RxHeader) > 0U) && (HDR_TYPE(Pd->RxHeader) == Type);
}

static int
IsSop(const USB_PD *Pd)
{
  return Pd->RxValid && (Pd->RxSop == 0U);
}

static uint32_t
VdmHeader(const USB_PD *Pd, uint32_t Svid, uint32_t Type, uint32_t Command)
{
  return (Svid << 16) | VDM_STRUCTURED | ((Pd->Revision >= 2U ? 1U : 0U) << 13) |
         (Type << 6) | Command;
}

static uint32_t
SourcePdo(const USB_PD *Pd)
{
  uint32_t Pdo = USB_PD_STOCK_SOURCE_PDO;

  if (!(Pd->Caps & USB_PD_CAN_PR_SWAP)) Pdo &= ~(1U << 29); /* dual-role power */
  if (!(Pd->Caps & (USB_PD_CAN_DR_TO_DFP | USB_PD_CAN_DR_TO_UFP))) {
    Pdo &= ~(1U << 25); /* dual-role data */
  }
  return Pdo;
}

static uint32_t
SenderResponse(const USB_PD *Pd)
{
  return USB_PD_T_SENDER_RESPONSE + (Pd->Revision >= 2U ? USB_PD_T_PD30_RESPONSE : 0U);
}

static void
SendSourceCaps(USB_PD *Pd)
{
  uint32_t Pdo = SourcePdo(Pd);

  (void)Send(Pd, 0U, DataSourceCap, &Pdo, 1U, 0U);
}

static void
SendSinkCaps(USB_PD *Pd)
{
  uint32_t Pdos[2] = {USB_PD_STOCK_SINK_PDO0, USB_PD_STOCK_SINK_PDO1};

  (void)Send(Pd, 0U, DataSinkCap, Pdos, 2U, 0U);
}

/* Source PDO fields as stock dpm_extract_pdo_info reads them: 0 fixed,
 * 1 battery, 2 variable, -1 augmented (no PPS request). */
static int
PdoInfo(uint32_t Pdo, uint32_t *VMin, uint32_t *VMax, uint32_t *Ma, uint32_t *Uw)
{
  switch (Pdo >> 30) {
    case 0U:
      *VMin = *VMax = ((Pdo >> 10) & 0x3FFU) * 50U;
      *Ma = (Pdo & 0x3FFU) * 10U;
      *Uw = *Ma * *VMax;
      return 0;
    case 1U:
      *VMax = ((Pdo >> 20) & 0x3FFU) * 50U;
      *VMin = ((Pdo >> 10) & 0x3FFU) * 50U;
      *Uw = (Pdo & 0x3FFU) * 250U * 1000U;
      *Ma = (*VMin != 0U) ? *Uw / *VMin : 0U;
      return 1;
    case 2U:
      *VMax = ((Pdo >> 20) & 0x3FFU) * 50U;
      *VMin = ((Pdo >> 10) & 0x3FFU) * 50U;
      *Ma = (Pdo & 0x3FFU) * 10U;
      *Uw = *Ma * *VMax;
      return 2;
    default:
      return -1;
  }
}

uint32_t
UsbPdSelectSource(const USB_PD_SINK_LIMITS *Limits, const uint32_t *Pdos, uint8_t Count,
                  uint32_t *MilliVolts, uint32_t *MilliAmps)
{
  static const uint32_t SinkPdos[2] = {USB_PD_STOCK_SINK_PDO0, USB_PD_STOCK_SINK_PDO1};
  int64_t MaxUw = -1;
  uint32_t Pos = 0U, OperMa = 0U, MaxMa = 0U, Mv = 0U, Mismatch = 0U, Battery = 0U;
  uint32_t OperMw = 0U, MaxMw = 0U, VMin, VMax, Ma, Uw;
  unsigned S, I;

  if ((Count == 0U) || (Count > USB_PD_MAX_OBJECTS)) {
    return 0U;
  }
  /* Stock dpm_build_request_info_pdo: for each sink PDO the source PDO
   * dpm_select_pdo_from_max_power picks, if it beats the best so far. */
  for (S = 0U; S < 2U; ++S) {
    uint32_t SinkMv = ((SinkPdos[S] >> 10) & 0x3FFU) * 50U, SinkMa = (SinkPdos[S] & 0x3FFU) * 10U;
    int64_t Best = MaxUw;
    uint32_t CurMv = 0U, Found = 0U;
    int Kind;

    if ((SinkMv < Limits->MinMilliVolts) || (SinkMv > Limits->MaxMilliVolts)) {
      continue;
    }
    if (SinkMa > Limits->MaxMilliAmps) {
      SinkMa = Limits->MaxMilliAmps;
    }
    if ((uint64_t)SinkMa * SinkMv > (uint64_t)Limits->MaxMilliWatts * 1000U) {
      SinkMa = (uint32_t)((uint64_t)Limits->MaxMilliWatts * 1000U / SinkMv);
    }
    for (I = 0U; I < Count; ++I) {
      int64_t Power;
      int Take;

      Kind = PdoInfo(Pdos[I], &VMin, &VMax, &Ma, &Uw);
      /* dpm_is_valid_pdo_pair with IGNORE_MISMATCH_CURR. */
      if ((Kind < 0) || (SinkMv < VMax) || (SinkMv > VMin)) {
        continue;
      }
      Power = (Kind == 1) ? (int64_t)Uw : (int64_t)(Ma < SinkMa ? Ma : SinkMa) * VMax;
      Take = Power > Best;
      if (!Take && (Power == Best)) {
        Take = VMax < CurMv;  /* PREFER_LOW_VOLTAGE */
      }
      if (Take) {
        Best = Power;
        CurMv = VMax;
        Found = I + 1U;
      }
    }
    if (Found == 0U) {
      continue;
    }
    Kind = PdoInfo(Pdos[Found - 1U], &VMin, &VMax, &Ma, &Uw);
    Pos = Found;
    Mv = VMax;
    Mismatch = Ma < SinkMa;
    Battery = (Kind == 1);
    if (Battery) {
      OperMw = Uw / 1000U;
      MaxMw = (SinkMa * SinkMv) / 1000U;
      OperMa = (VMin != 0U) ? (OperMw * 1000U) / VMin : 0U;
      MaxUw = (int64_t)Uw;
    } else {
      OperMa = Ma < SinkMa ? Ma : SinkMa;
      MaxMa = SinkMa;
      MaxUw = (int64_t)VMax * OperMa;
    }
  }
  if (MaxUw <= 0) {
    /* Stock dpm_build_default_request_info: the first PDO at vSafe5V with
     * capability mismatch, within the allowed current. */
    if (PdoInfo(Pdos[0], &VMin, &VMax, &Ma, &Uw) != 0) {
      return 0U;
    }
    Pos = 1U;
    Battery = 0U;
    MaxMa = (Limits->MaxMilliAmps < 2000U) ? Limits->MaxMilliAmps : 2000U;
    OperMa = (Ma < MaxMa) ? Ma : MaxMa;
    Mismatch = 1U;
    Mv = 5000U;
  }
  if (MilliVolts) {
    *MilliVolts = Mv;
  }
  if (MilliAmps) {
    *MilliAmps = OperMa;
  }
  if (Battery) {
    return (Pos << 28) | RDO_NO_SUSPEND | RDO_COMM_CAP | (Mismatch ? RDO_CAP_MISMATCH : 0U) |
           (((OperMw / 250U) & 0x3FFU) << 10) | ((MaxMw / 250U) & 0x3FFU);
  }
  return (Pos << 28) | RDO_NO_SUSPEND | RDO_COMM_CAP | (Mismatch ? RDO_CAP_MISMATCH : 0U) |
         (((OperMa / 10U) & 0x3FFU) << 10) | ((MaxMa / 10U) & 0x3FFU);
}

static void
FailRoleSwap(USB_PD *Pd)
{
  if (Pd->SwapResult == UsbPdSwapPending) Pd->SwapResult = UsbPdSwapFailed;
}

static void
ErrorRecovery(USB_PD *Pd)
{
  FailRoleSwap(Pd);
  Pd->Recoveries++;
  Pd->Contract.Valid = 0U;
  Enter(Pd, UsbPdErrorRecovery);
  if (Pd->Io.ErrorRecovery) {
    Pd->Io.ErrorRecovery(Pd->Io.Context);
  }
}

/* Stock pd_process_timer_msg_no_response: a Hard Reset while the counter
 * is at most nHardResetCount; after that a source whose partner spoke PD
 * recovers the connection and otherwise the port stays Type-C. */
static void
StartHardReset(USB_PD *Pd)
{
  FailRoleSwap(Pd);
  Pd->Contract.Valid = 0U;
  Pd->Reply = UsbPdReplyNone;
  if (Pd->HardResetCount > USB_PD_HARD_RESET_COUNT) {
    Note(Pd, UsbPdErrNoResponse, Pd->HardResetCount);
    if (Source(Pd) && Pd->Connected) {
      ErrorRecovery(Pd);
    } else {
      Enter(Pd, Source(Pd) ? UsbPdSrcDisabled : UsbPdSnkDisabled);
    }
    return;
  }
  Pd->HardResetCount++;
  SendHardReset(Pd);
  Enter(Pd, Source(Pd) ? UsbPdSrcHardReset : UsbPdSnkToDefault);
}

static void
StartSoftReset(USB_PD *Pd, uint32_t Reason)
{
  FailRoleSwap(Pd);
  Note(Pd, Reason, Pd->RxValid ? Pd->RxHeader : 0U);
  Pd->RxValid = 0U;
  Enter(Pd, UsbPdSoftReset);
}

/* PD 3.0 collision avoidance before this port starts a message sequence. */
static int
MayStart(USB_PD *Pd)
{
  if (Pd->Revision < 2U) {
    return 1;
  }
  if (Source(Pd)) {
    if (!Pd->Io.SetSinkTx) {
      return 1;
    }
    if (Pd->SinkTx) {
      if (Pd->Io.SetSinkTx(Pd->Io.Context, 0)) {
        Pd->IoErrors++;
        return 0;
      }
      Pd->SinkTx = 0U;
      Pd->SinkTxAt = Pd->Now + USB_PD_T_SINK_TX;
      return 0;
    }
    return Due(Pd, Pd->SinkTxAt);
  }
  return Pd->Io.SinkTxOk && Pd->Io.SinkTxOk(Pd->Io.Context);
}

static int
CanDataRole(const USB_PD *Pd, uint8_t Role)
{
  return Role == USB_PD_ROLE_DFP ? (Pd->Caps & USB_PD_CAN_DR_TO_DFP) != 0 :
         Role == USB_PD_ROLE_UFP && (Pd->Caps & USB_PD_CAN_DR_TO_UFP) != 0;
}

static int
CanRoleSwap(const USB_PD *Pd, USB_PD_SWAP_KIND Kind, uint8_t Role)
{
  if (Kind == UsbPdPowerRoleSwap) {
    return Role <= USB_PD_ROLE_SOURCE && Role != Pd->PowerRole && (Pd->Caps & USB_PD_CAN_PR_SWAP);
  }
  return Kind == UsbPdDataRoleSwap && Role != Pd->DataRole && CanDataRole(Pd, Role);
}

int
UsbPdRequestRoleSwap(USB_PD *Pd, USB_PD_SWAP_KIND Kind, uint8_t Role, uint32_t NowMs)
{
  if (!Pd->Contract.Valid || !UsbPdActive(Pd) || !CanRoleSwap(Pd, Kind, Role) ||
      Pd->SwapResult == UsbPdSwapPending || Pd->Reply > UsbPdReplyMessage || UsbPdHoldsVbus(Pd) ||
      (Pd->Revision >= 2U && Source(Pd) && !Pd->Io.SetSinkTx)) return 0;

  Pd->SwapQueueDeadline = NowMs + USB_PD_T_ROLE_SWAP_QUEUE;
  Pd->SwapRole = Role;
  Pd->SwapKind = (uint8_t)Kind;
  Pd->SwapResult = UsbPdSwapPending;
  if (Kind == UsbPdPowerRoleSwap) Pd->PowerRoleFixed = 1U;
  else Pd->DataRoleFixed = 1U;
  return 1;
}

/* Stock pd_dpm_src_evaluate_request against the one stock source PDO. */
static int
RequestFits(uint32_t Rdo, uint32_t *OperMa)
{
  uint32_t Op = ((Rdo >> 10) & 0x3FFU) * 10U, Max = (Rdo & 0x3FFU) * 10U;
  uint32_t SrcMa = (USB_PD_STOCK_SOURCE_PDO & 0x3FFU) * 10U;

  if (((Rdo >> 28) & 7U) != 1U) {
    return 0;
  }
  if (SrcMa < Op) {
    return 0;
  }
  if (!(Rdo & RDO_CAP_MISMATCH) && (SrcMa < Max)) {
    return 0;
  }
  *OperMa = (Rdo & RDO_CAP_MISMATCH) ? Op : Max;
  return 1;
}

/* Structured VDM requests to this port: Discover Identity answered with the
 * stock ID VDOs, anything else NAKed (this port has no modes). */
static void
AnswerVdm(USB_PD *Pd)
{
  uint32_t H = Pd->Rx[0], Reply[4];

  if (!(H & VDM_STRUCTURED)) {
    if (Pd->Revision >= 2U) {
      SendNotSupported(Pd);
    }
    return;
  }
  if ((VDM_TYPE(H) != VDM_REQ) || (VDM_CMD(H) == VDM_ATTENTION)) {
    return;
  }
  if ((VDM_CMD(H) == VDM_DISCOVER_ID) && ((H >> 16) == VDM_SID)) {
    Reply[0] = VdmHeader(Pd, VDM_SID, VDM_ACK, VDM_DISCOVER_ID);
    Reply[1] = USB_PD_STOCK_ID_HEADER;
    Reply[2] = USB_PD_STOCK_CERT_STAT;
    Reply[3] = USB_PD_STOCK_PRODUCT;
    (void)Send(Pd, 0U, DataVendor, Reply, 4U, 0U);
    return;
  }
  Reply[0] = VdmHeader(Pd, H >> 16, VDM_NAK, VDM_CMD(H)) | (H & 0x700U);
  (void)Send(Pd, 0U, DataVendor, Reply, 1U, 0U);
}

/* PD 3.0 extended requests stock answers from its own data. */
static void
AnswerExtended(USB_PD *Pd)
{
  uint8_t Data[26], Ref = (uint8_t)(Pd->Rx[0] >> 16);
  unsigned I;

  for (I = 0U; I < sizeof(Data); ++I) {
    Data[I] = 0U;
  }
  switch (HDR_TYPE(Pd->RxHeader)) {
    case ExtGetBatteryCap:
      Data[0] = (uint8_t)USB_PD_STOCK_MFR_VID;
      Data[1] = (uint8_t)(USB_PD_STOCK_MFR_VID >> 8);
      Data[2] = (uint8_t)USB_PD_STOCK_MFR_PID;
      Data[3] = (uint8_t)(USB_PD_STOCK_MFR_PID >> 8);
      Data[4] = (uint8_t)USB_PD_STOCK_BATTERY_DESIGN_CAP;
      Data[5] = (uint8_t)(USB_PD_STOCK_BATTERY_DESIGN_CAP >> 8);
      Data[6] = 0xFFU;  /* last full charge capacity unknown */
      Data[7] = 0xFFU;
      Data[8] = (Ref != 0U) ? 1U : 0U;  /* invalid battery reference */
      SendExtended(Pd, ExtBatteryCap, Data, 9U);
      return;
    case ExtGetBatteryStatus: {
      /* Capacity unknown; present, or an invalid reference. */
      uint32_t Bsdo = 0xFFFF0000U | ((Ref != 0U) ? 0x0100U : 0x0200U);

      (void)Send(Pd, 0U, DataBatteryStatus, &Bsdo, 1U, 0U);
      return;
    }
    case ExtGetManufacturerInfo: {
      const char *Text = (Ref == 1U) ? StockBattery : StockManufacturer;

      Data[0] = (uint8_t)USB_PD_STOCK_MFR_VID;
      Data[1] = (uint8_t)(USB_PD_STOCK_MFR_VID >> 8);
      Data[2] = (uint8_t)USB_PD_STOCK_MFR_PID;
      Data[3] = (uint8_t)(USB_PD_STOCK_MFR_PID >> 8);
      for (I = 0U; (Text[I] != '\0') && (I < 22U); ++I) {
        Data[4 + I] = (uint8_t)Text[I];
      }
      SendExtended(Pd, ExtManufacturerInfo, Data, (uint8_t)(4U + I));
      return;
    }
    default:
      SendNotSupported(Pd);
      return;
  }
}

/* A message in Ready. Requests that start a new state keep the message for
 * it; everything else is answered here and dropped. */
static void
ReadyMessage(USB_PD *Pd)
{
  uint8_t Type = HDR_TYPE(Pd->RxHeader), Ok;

  if (Pd->RxSop != 0U) {
    Pd->RxValid = 0U;  /* a cable answers only requests */
    return;
  }
  if (HDR_EXT(Pd->RxHeader)) {
    AnswerExtended(Pd);
    Pd->RxValid = 0U;
    return;
  }
  if (HDR_COUNT(Pd->RxHeader) == 0U) {
    Pd->RxValid = 0U;
    switch (Type) {
      case CtrlPing:
      case CtrlGoodCrc:
      case CtrlNotSupported:
        return;
      case CtrlGetSourceCap:
        if (Source(Pd)) {
          Pd->CapsCount = 0U;
          Enter(Pd, UsbPdSrcSendCaps);
        } else {
          SendSourceCaps(Pd);  /* dual-role power */
        }
        return;
      case CtrlGetSinkCap:
        if (Pd->Io.SinkInput) SendSinkCaps(Pd);
        else SendNotSupported(Pd);
        return;
      case CtrlDrSwap:
        Ok = (uint8_t)(Pd->SwapResult != UsbPdSwapPending && !Pd->DataRoleFixed &&
                       CanDataRole(Pd, Pd->DataRole ^ 1U));
        if ((SendControl(Pd, Ok ? CtrlAccept : CtrlReject) == 0) && Ok) {
          Pd->Reply = UsbPdReplyDrSwap;
        }
        return;
      case CtrlPrSwap:
        Ok = (uint8_t)(Pd->SwapResult != UsbPdSwapPending && !Pd->PowerRoleFixed &&
                       Pd->Contract.Valid && (Pd->Caps & USB_PD_CAN_PR_SWAP));
        if ((SendControl(Pd, Ok ? CtrlAccept : CtrlReject) == 0) && Ok) {
          Pd->Reply = UsbPdReplyPrSwap;
        }
        return;
      case CtrlVconnSwap:
        Ok = (uint8_t)(Pd->VconnOn ? (Pd->Caps & USB_PD_CAN_VCONN_OFF) : (Pd->Caps & USB_PD_CAN_VCONN_ON));
        if ((SendControl(Pd, Ok ? CtrlAccept : CtrlReject) == 0) && Ok) {
          Pd->Reply = UsbPdReplyVconnSwap;
        }
        return;
      case CtrlSoftReset:
        if (SendControl(Pd, CtrlAccept) == 0) {
          Pd->Reply = UsbPdReplySoftReset;
        }
        return;
      case CtrlGetSourceCapExt:
        if (Pd->Revision >= 2U) {
          SendExtended(Pd, ExtSourceCapExt, StockSourceCapExt, sizeof(StockSourceCapExt));
        } else {
          SendNotSupported(Pd);
        }
        return;
      case CtrlGetStatus:
        if (Pd->Revision >= 2U) {
          uint8_t Status[6] = {0, 0, 0, 0, 0, 0};

          if (!Source(Pd) && Pd->Contract.Valid) {
            Status[1] = 0x02U;  /* external power */
          }
          SendExtended(Pd, ExtStatus, Status, sizeof(Status));
        } else {
          SendNotSupported(Pd);
        }
        return;
      case CtrlGetCountryCodes:
        if (Pd->Revision >= 2U) {
          uint8_t Codes[2] = {0, 0};  /* stock pd,country_nr 0 */

          SendExtended(Pd, ExtCountryCodes, Codes, sizeof(Codes));
        } else {
          SendNotSupported(Pd);
        }
        return;
      case CtrlGotoMin:
        if (!Source(Pd)) {
          Enter(Pd, UsbPdSnkTransition);  /* stock SNK_GOTOMIN */
          return;
        }
        StartSoftReset(Pd, UsbPdErrUnexpected);
        return;
      case CtrlAccept:
      case CtrlReject:
      case CtrlWait:
      case CtrlPsRdy:
        StartSoftReset(Pd, UsbPdErrUnexpected);
        return;
      default:
        SendNotSupported(Pd);
        return;
    }
  }
  switch (Type) {
    case DataSourceCap:
      if (Source(Pd)) {
        StartSoftReset(Pd, UsbPdErrUnexpected);
        return;
      }
      Enter(Pd, UsbPdSnkWaitCaps);  /* takes the message */
      return;
    case DataRequest:
      if (!Source(Pd)) {
        StartSoftReset(Pd, UsbPdErrUnexpected);
        return;
      }
      Enter(Pd, UsbPdSrcWaitRequest);  /* takes the message */
      return;
    case DataBist:
      Pd->RxValid = 0U;
      /* Only at vSafe5V: carrier mode 2 (the TCPC times it), or test data
       * until a Hard Reset or detach. */
      if (!Pd->Contract.Valid || (Pd->Contract.MilliVolts == 5000U)) {
        if ((Pd->Rx[0] >> 28) == 5U) {
          uint8_t Transmit = PD_TX_BIST_MODE2;

          if (Pd->Io.WriteTcpc(Pd->Io.Context, PD_REG_TRANSMIT, 1U, &Transmit)) {
            Pd->IoErrors++;
          }
        } else if ((Pd->Rx[0] >> 28) == 8U) {
          Enter(Pd, UsbPdBistTestData);
        }
      }
      return;
    case DataVendor:
      AnswerVdm(Pd);
      Pd->RxValid = 0U;
      return;
    case DataSinkCap:
    case DataBatteryStatus:
    case DataAlert:
      Pd->RxValid = 0U;
      return;
    default:
      SendNotSupported(Pd);
      Pd->RxValid = 0U;
      return;
  }
}

static int
ChangeDataRole(USB_PD *Pd)
{
  Pd->DataRole ^= 1U;
  if (SetRoles(Pd)) {
    Pd->DataRole ^= 1U;
    ErrorRecovery(Pd);
    return 0;
  }
  Pd->Swaps++;
  UpdateRx(Pd, 0);
  /* Stock DFP_FLOW_DELAY_DRSWAP, then discovery as the new DFP. */
  Pd->IdentityDone = Pd->SvidsDone = 0U;
  Pd->Svids = 0U;
  Pd->DiscoverCount = 0U;
  Pd->DiscoverAt = Pd->Now + USB_PD_T_DFP_FLOW_DELAY;
  return 1;
}

static void
BeginPowerSwap(USB_PD *Pd)
{
  Pd->Contract.Valid = 0U;
  Pd->PowerSwapDeadline = Pd->Now + USB_PD_T_PS_SOURCE_OFF + USB_PD_T_PS_SOURCE_ON + USB_PD_T_TX_RESULT;
  Enter(Pd, Source(Pd) ? UsbPdPrsSrcOff : UsbPdPrsSnkWaitOff);
}

static void
CompletePowerSwap(USB_PD *Pd)
{
  Pd->Swaps++;
  Pd->SourceCount = 0U;
  Pd->RetryRequest = 0U;
  if (Pd->SwapResult == UsbPdSwapPending && Pd->SwapKind == UsbPdPowerRoleSwap)
    Pd->SwapResult = UsbPdSwapSucceeded;
  Enter(Pd, Source(Pd) ? UsbPdSrcStartup : UsbPdSnkStartup);
}

/* A reply sent from Ready got its GoodCRC, or failed or was discarded: a Soft
 * Reset (stock pd_process_tx_failed_discard), and a Hard Reset for the Accept
 * of a Soft_Reset (PE_STATE_RECV_SOFT_RESET). */
static void
FinishReply(USB_PD *Pd)
{
  uint8_t Reply = Pd->Reply;

  Pd->Reply = UsbPdReplyNone;
  if (Pd->TxResult != 1U) {
    if (Reply == UsbPdReplySoftReset) {
      StartHardReset(Pd);
    } else {
      StartSoftReset(Pd, UsbPdErrTxFailed);
    }
    return;
  }
  switch (Reply) {
    case UsbPdReplyDrSwap:
      (void)ChangeDataRole(Pd);
      return;
    case UsbPdReplyPrSwap:
      BeginPowerSwap(Pd);
      return;
    case UsbPdReplyVconnSwap:
      Pd->Swaps++;
      Enter(Pd, UsbPdVconnSwap);
      return;
    case UsbPdReplySoftReset:
      Pd->SoftResets++;
      Pd->CapsCount = 0U;
      Enter(Pd, Source(Pd) ? UsbPdSrcSendCaps : UsbPdSnkWaitCaps);
      return;
    default:
      return;
  }
}

static void
ReadyStep(USB_PD *Pd)
{
  if (!Pd->Entered) {
    Pd->Entered = 1U;
    Pd->Reply = UsbPdReplyNone;
    /* Stock pe_src_ready_entry (pd_notify_pe_src_explicit_contract): Rp
     * 3.0 A once a contract is in place, whatever the revision; for PD 3.0
     * that is SinkTxOk. */
    if (Source(Pd) && Pd->Io.SetSinkTx && !Pd->SinkTx) {
      if (Pd->Io.SetSinkTx(Pd->Io.Context, 1)) {
        Pd->IoErrors++;
      } else {
        Pd->SinkTx = 1U;
      }
    }
  }
  if (Pd->Reply != UsbPdReplyNone) {
    if (Pd->TxPending) {
      return;
    }
    FinishReply(Pd);
    if ((Pd->State != UsbPdSrcReady) && (Pd->State != UsbPdSnkReady)) {
      return;
    }
  }
  if (Pd->RxValid) {
    /* Stock stays in Ready whatever became of a structured VDM answer
     * (pd_process_evt_vdm.c pd_process_hw_msg) or of Country_Codes
     * (PE_STATE_WAIT_TX_SUCCESS_OR_FAILED). */
    int Wait = !(IsData(Pd, DataVendor) && (Pd->Rx[0] & VDM_STRUCTURED)) &&
               !IsControl(Pd, CtrlGetCountryCodes);

    ReadyMessage(Pd);
    if (Wait && Pd->TxPending && (Pd->Reply == UsbPdReplyNone)) {
      Pd->Reply = UsbPdReplyMessage;
    }
    return;
  }
  if (Pd->TxPending) {
    return;
  }
  if (Pd->SwapResult == UsbPdSwapPending) {
    if (!Pd->Contract.Valid || !CanRoleSwap(Pd, (USB_PD_SWAP_KIND)Pd->SwapKind, Pd->SwapRole)) {
      FailRoleSwap(Pd);
      EnterReady(Pd);
    } else if (MayStart(Pd)) {
      Enter(Pd, UsbPdSendRoleSwap);
    }
    return;
  }
  if (!Source(Pd) && Pd->RetryRequest && Due(Pd, Pd->RetryAt) && MayStart(Pd)) {
    Pd->RetryRequest = 0U;
    Enter(Pd, UsbPdSnkSelectCap);
    return;
  }
  /* The DFP in a contract discovers the partner once (stock
   * ATTEMPT_DISCOVER_ID and _SVID). */
  if ((Pd->DataRole == USB_PD_ROLE_DFP) && Pd->Contract.Valid && Due(Pd, Pd->DiscoverAt)) {
    if (!Pd->IdentityDone) {
      if (MayStart(Pd)) {
        Enter(Pd, UsbPdDiscoverId);
      }
    } else if ((Pd->PartnerId[0] & ID_MODAL) && !Pd->SvidsDone) {
      if (MayStart(Pd)) {
        Enter(Pd, UsbPdDiscoverSvids);
      }
    }
  }
}

static void
SendRoleSwapStep(USB_PD *Pd)
{
  uint8_t Message = Pd->SwapKind == UsbPdPowerRoleSwap ? CtrlPrSwap : CtrlDrSwap;

  if (!Pd->Entered) {
    Pd->Entered = 1U;
    if (SendControl(Pd, Message) != 0) {
      FailRoleSwap(Pd);
      EnterReady(Pd);
    }
    return;
  }
  if (Pd->TxPending) return;
  if (Pd->TxResult != 1U) {
    StartSoftReset(Pd, UsbPdErrTxFailed);
    return;
  }
  if (!Pd->Step) {
    Pd->Step = 1U;
    Pd->Deadline = Pd->Now + SenderResponse(Pd);
  }
  if (IsControl(Pd, CtrlAccept)) {
    Pd->RxValid = 0U;
    if (!CanRoleSwap(Pd, (USB_PD_SWAP_KIND)Pd->SwapKind, Pd->SwapRole)) {
      Note(Pd, UsbPdErrPort, Message);
      ErrorRecovery(Pd);
      return;
    }
    if (Pd->SwapKind == UsbPdPowerRoleSwap) {
      BeginPowerSwap(Pd);
      return;
    }
    if (!ChangeDataRole(Pd)) return;
    Pd->SwapResult = UsbPdSwapSucceeded;
  } else if (IsControl(Pd, CtrlWait) || IsControl(Pd, CtrlReject) ||
             IsControl(Pd, CtrlNotSupported)) {
    Pd->RxValid = 0U;
    FailRoleSwap(Pd);
  } else if (IsSop(Pd)) {
    StartSoftReset(Pd, UsbPdErrUnexpected);
    return;
  } else if (Due(Pd, Pd->Deadline)) {
    Note(Pd, UsbPdErrTimeout, Message);
    FailRoleSwap(Pd);
  } else {
    return;
  }
  EnterReady(Pd);
}

static void
DiscoverStep(USB_PD *Pd)
{
  uint8_t Command = (Pd->State == UsbPdDiscoverId) ? VDM_DISCOVER_ID : VDM_DISCOVER_SVIDS;
  uint8_t Limit = (Pd->Revision >= 2U) ? USB_PD30_DISCOVER_ID_COUNT : USB_PD_DISCOVER_ID_COUNT;
  uint32_t Request;
  unsigned I, J;

  if (!Pd->Entered) {
    Pd->Entered = 1U;
    Request = VdmHeader(Pd, VDM_SID, VDM_REQ, Command);
    Pd->Step = Send(Pd, 0U, DataVendor, &Request, 1U, 0U) ? 3U : 1U;
    if (Pd->Step == 1U) {
      return;
    }
  }
  if (Pd->Step == 1U) {
    if (Pd->TxPending) {
      return;
    }
    if (Pd->TxResult == 3U) {
      /* The partner spoke first: answer it, try again later. */
      Pd->DiscoverAt = Pd->Now + USB_PD_T_DISCOVER_ID;
      EnterReady(Pd);
      return;
    }
    if (Pd->TxResult == 1U) {
      Pd->Step = 2U;
      Pd->Deadline = Pd->Now + USB_PD_T_VDM_RESPONSE;
    } else {
      Pd->Step = 3U;
    }
  }
  if (Pd->Step == 2U) {
    if (IsData(Pd, DataVendor) && (Pd->Rx[0] & VDM_STRUCTURED) && (VDM_CMD(Pd->Rx[0]) == Command) &&
        (VDM_TYPE(Pd->Rx[0]) != VDM_REQ)) {
      uint32_t Type = VDM_TYPE(Pd->Rx[0]);

      Pd->RxValid = 0U;
      if (Type == VDM_ACK) {
        if (Command == VDM_DISCOVER_ID) {
          for (I = 0U; I < 3U; ++I) {
            Pd->PartnerId[I] = (I + 1U < Pd->RxCount) ? Pd->Rx[I + 1U] : 0U;
          }
          Pd->IdentityDone = 1U;
          Pd->DiscoverCount = 0U;
          Pd->DiscoverAt = Pd->Now;
        } else {
          for (I = 1U; I < Pd->RxCount; ++I) {
            uint16_t Ids[2] = {(uint16_t)(Pd->Rx[I] >> 16), (uint16_t)Pd->Rx[I]};

            for (J = 0U; J < 2U; ++J) {
              if ((Ids[J] != 0U) && (Pd->Svids < USB_PD_MAX_SVIDS)) {
                Pd->Svid[Pd->Svids++] = Ids[J];
              }
            }
          }
          Pd->SvidsDone = 1U;
        }
        EnterReady(Pd);
        return;
      }
      if (Type == VDM_NAK) {
        if (Command == VDM_DISCOVER_ID) {
          Pd->IdentityDone = 1U;
        } else {
          Pd->SvidsDone = 1U;
        }
        EnterReady(Pd);
        return;
      }
      Pd->Step = 3U;  /* BUSY */
    } else if (IsSop(Pd)) {
      /* Another message ends the sequence; Ready answers it. */
      Pd->Step = 3U;
    } else if (Due(Pd, Pd->Deadline)) {
      Pd->Step = 3U;
    } else {
      return;
    }
  }
  /* Stock DPM_SVDM_RETRY: tDiscoverIdentity, then give up. */
  if (++Pd->DiscoverCount >= Limit) {
    Pd->DiscoverCount = 0U;
    if (Command == VDM_DISCOVER_ID) {
      Pd->IdentityDone = 1U;
    } else {
      Pd->SvidsDone = 1U;
    }
  }
  Pd->DiscoverAt = Pd->Now + USB_PD_T_DISCOVER_ID;
  EnterReady(Pd);
}

static void
SetContract(USB_PD *Pd, uint32_t Pdo, uint32_t Rdo, uint32_t Mv, uint32_t Ma)
{
  Pd->Contract.Valid = 1U;
  Pd->Contract.Position = (uint8_t)((Rdo >> 28) & 7U);
  Pd->Contract.PowerRole = Pd->PowerRole;
  Pd->Contract.Revision = Pd->Revision;
  Pd->Contract.Pdo = Pdo;
  Pd->Contract.Rdo = Rdo;
  Pd->Contract.MilliVolts = Mv;
  Pd->Contract.MilliAmps = Ma;
  Pd->Contracts++;
  Pd->HardResetCount = 0U;
  if (Pd->DataRole == USB_PD_ROLE_DFP && !Pd->IdentityDone) {
    Pd->DiscoverAt = Pd->Now + USB_PD_T_DFP_FLOW_DELAY;
  }
}

static void
SourceStep(USB_PD *Pd)
{
  uint32_t OperMa, Request;

  switch (Pd->State) {
    case UsbPdSrcStartup:
      if (!Pd->Entered) {
        Pd->Entered = 1U;
        Pd->Contract.Valid = 0U;
        Pd->CapsCount = 0U;
        ResetProtocol(Pd);
        UpdateRx(Pd, 1);
        /* Stock SRC_STARTUP_DISCOVER_ID with attempt_discover_cable: the
         * VCONN source asks the cable first, once VCONN is stable. */
        Pd->Deadline = Pd->Now + ((Pd->VconnOn && !Pd->CableDone) ? USB_PD_T_VCONN_STABLE
                                                                  : USB_PD_T_SOURCE_START);
      }
      if (!Due(Pd, Pd->Deadline)) {
        return;
      }
      Enter(Pd, (Pd->VconnOn && !Pd->CableDone) ? UsbPdSrcDiscoverCable : UsbPdSrcSendCaps);
      return;
    case UsbPdSrcDiscoverCable:
      if (!Pd->Entered) {
        Pd->Entered = 1U;
        Pd->DiscoverCount = 0U;
        Pd->Deadline = Pd->Now;
      }
      if (Pd->Step == 0U) {
        if (!Due(Pd, Pd->Deadline)) {
          return;
        }
        Request = VdmHeader(Pd, VDM_SID, VDM_REQ, VDM_DISCOVER_ID);
        Pd->Step = Send(Pd, 1U, DataVendor, &Request, 1U, 0U) ? 3U : 1U;
        if (Pd->Step == 1U) {
          return;
        }
      }
      if (Pd->Step == 1U) {
        if (Pd->TxPending) {
          return;
        }
        if (Pd->TxResult == 1U) {
          Pd->Step = 2U;
          Pd->Deadline = Pd->Now + USB_PD_T_VDM_RESPONSE;
        } else {
          Pd->Step = 3U;
        }
      }
      if (Pd->Step == 2U) {
        if (Pd->RxValid && (Pd->RxSop == 1U) && (HDR_TYPE(Pd->RxHeader) == DataVendor) &&
            (HDR_COUNT(Pd->RxHeader) > 0U) && !HDR_EXT(Pd->RxHeader) &&
            (VDM_CMD(Pd->Rx[0]) == VDM_DISCOVER_ID) && (VDM_TYPE(Pd->Rx[0]) != VDM_REQ)) {
          unsigned I;

          if (VDM_TYPE(Pd->Rx[0]) == VDM_ACK) {
            for (I = 0U; I < 3U; ++I) {
              Pd->CableId[I] = (I + 1U < Pd->RxCount) ? Pd->Rx[I + 1U] : 0U;
            }
          }
          Pd->RxValid = 0U;
          Pd->CableDone = 1U;
          Enter(Pd, UsbPdSrcSendCaps);
          return;
        }
        if (!Due(Pd, Pd->Deadline)) {
          return;
        }
      }
      if (++Pd->DiscoverCount >= ((Pd->Revision >= 2U) ? USB_PD30_DISCOVER_ID_COUNT
                                                       : USB_PD_DISCOVER_ID_COUNT)) {
        Pd->CableDone = 1U;
        Enter(Pd, UsbPdSrcSendCaps);
        return;
      }
      Pd->Step = 0U;
      Pd->Deadline = Pd->Now + USB_PD_T_DISCOVER_ID;
      return;
    case UsbPdSrcSendCaps:
      if (!Pd->Entered) {
        Pd->Entered = 1U;
        Pd->Deadline = Pd->Now;
      }
      if (Pd->Step == 0U) {
        if (!Due(Pd, Pd->Deadline)) {
          return;
        }
        Pd->CapsSent++;
        SendSourceCaps(Pd);
        Pd->Step = 1U;
        return;
      }
      if (Pd->TxPending) {
        return;
      }
      if (Pd->TxResult == 1U) {
        /* A PD sink is there: its Request within tSenderResponse. */
        Pd->Connected = 1U;
        Pd->CapsCount = 0U;
        Pd->HardResetCount = 0U;
        Enter(Pd, UsbPdSrcWaitRequest);
        return;
      }
      if (IsSop(Pd)) {
        /* Something other than a GoodCRC came back: stock pe_src_send_caps
         * soft-resets on an unexpected message. */
        StartSoftReset(Pd, UsbPdErrUnexpected);
        return;
      }
      if (Pd->Connected && Pd->Contract.Valid) {
        /* Stock pd_process_hw_msg_tx_failed: with an explicit contract a
         * failed Source_Capabilities is a soft reset, not discovery. */
        StartSoftReset(Pd, UsbPdErrTxFailed);
        return;
      }
      /* Stock pe_src_discovery: nCapsCount tries tSourceCapability apart;
       * after a Hard Reset, the NoResponseTimer decides. */
      if ((Pd->HardResetCount > 0U) && Due(Pd, Pd->NoResponseAt)) {
        StartHardReset(Pd);
        return;
      }
      if (++Pd->CapsCount > USB_PD_CAPS_COUNT) {
        Enter(Pd, UsbPdSrcDisabled);
        return;
      }
      Pd->Step = 0U;
      Pd->Deadline = Pd->Now + USB_PD_T_SOURCE_CAP;
      return;
    case UsbPdSrcWaitRequest:
      if (!Pd->Entered) {
        Pd->Entered = 1U;
        Pd->Deadline = Pd->Now + SenderResponse(Pd);
      }
      if (Pd->Step == 1U) {
        /* Accept or Reject on its way. */
        if (Pd->TxPending) {
          return;
        }
        if (Pd->TxResult != 1U) {
          StartSoftReset(Pd, UsbPdErrTxFailed);
          return;
        }
        if (Pd->Request != 0U) {
          Enter(Pd, UsbPdSrcTransition);
        } else {
          EnterReady(Pd);
        }
        return;
      }
      if (IsData(Pd, DataRequest)) {
        uint32_t Rdo = Pd->Rx[0];

        Pd->RxValid = 0U;
        if (RequestFits(Rdo, &OperMa)) {
          Pd->Request = Rdo;
          Pd->RequestMv = 5000U;
          Pd->RequestMa = OperMa;
          (void)SendControl(Pd, CtrlAccept);
        } else {
          Pd->Request = 0U;
          Note(Pd, UsbPdErrRequest, (uint16_t)(Rdo >> 16));
          (void)SendControl(Pd, CtrlReject);
        }
        Pd->Step = 1U;
        return;
      }
      if (IsSop(Pd)) {
        StartSoftReset(Pd, UsbPdErrUnexpected);
        return;
      }
      if (Due(Pd, Pd->Deadline)) {
        Note(Pd, UsbPdErrTimeout, 0U);
        StartHardReset(Pd);
      }
      return;
    case UsbPdSrcTransition:
      if (!Pd->Entered) {
        Pd->Entered = 1U;
        Pd->Deadline = Pd->Now + USB_PD_T_SRC_TRANSITION;
      }
      if (IsSop(Pd)) {
        /* Nothing may interrupt a power transition. */
        StartHardReset(Pd);
        return;
      }
      if (Pd->Step == 0U) {
        if (!Due(Pd, Pd->Deadline)) {
          return;
        }
        (void)SendControl(Pd, CtrlPsRdy);
        Pd->Step = 1U;
        return;
      }
      if (Pd->TxPending) {
        return;
      }
      if (Pd->TxResult != 1U) {
        StartSoftReset(Pd, UsbPdErrTxFailed);
        return;
      }
      SetContract(Pd, SourcePdo(Pd), Pd->Request, Pd->RequestMv, Pd->RequestMa);
      EnterReady(Pd);
      return;
    case UsbPdSrcReady:
      ReadyStep(Pd);
      return;
    case UsbPdSrcDisabled:
      /* Only a Hard Reset leaves this state, and nothing else is received
       * (stock PD_RX_CAP_PE_DISABLE). */
      SetRx(Pd, USB_PD_RX_HARD_RESET, 0);
      Pd->RxValid = 0U;
      return;
    case UsbPdSrcHardReset:
      if (!Pd->Entered) {
        Pd->Entered = 1U;
        Note(Pd, UsbPdErrHardReset, Pd->HardResetCount);
        Pd->Deadline = Pd->Now + USB_PD_T_PS_HARD_RESET;
      }
      Pd->RxValid = 0U;
      if (Due(Pd, Pd->Deadline)) {
        Enter(Pd, UsbPdSrcToDefault);
      }
      return;
    case UsbPdSrcToDefault:
      /* Stock pe_src_transition_to_default: VBUS to vSafe0V, VCONN off, the
       * data role back to DFP; tSrcRecover; VCONN and VBUS on again. */
      Pd->RxValid = 0U;
      if (!Pd->Entered) {
        Pd->Entered = 1U;
        Pd->Contract.Valid = 0U;
        Pd->SinkTx = 0U;
        if (Pd->Io.SourceVbus(Pd->Io.Context, 0)) {
          Pd->IoErrors++;
          Note(Pd, UsbPdErrPort, 2U);
          ErrorRecovery(Pd);
          return;
        }
        if (Pd->VconnOn) {
          if (Pd->Io.Vconn(Pd->Io.Context, 0)) {
            Pd->IoErrors++;
          }
          Pd->VconnOn = 0U;
        }
        if (Pd->DataRole != USB_PD_ROLE_DFP) {
          Pd->DataRole = USB_PD_ROLE_DFP;
          SetRoles(Pd);
        }
        Pd->Deadline = Pd->Now + USB_PD_T_SAFE0V;
      }
      if (Pd->Step == 0U) {
        if (!VbusSafe0V(Pd, Pd->Deadline)) {
          if (Due(Pd, Pd->Deadline)) {
            Note(Pd, UsbPdErrTimeout, 0x50U);
            ErrorRecovery(Pd);
          }
          return;
        }
        Pd->Step = 1U;
        Pd->Deadline = Pd->Now + USB_PD_T_SRC_RECOVER;
      }
      if (!Due(Pd, Pd->Deadline)) {
        return;
      }
      if (Pd->VconnDefault) {
        if (Pd->Io.Vconn(Pd->Io.Context, 1)) {
          Pd->IoErrors++;
          Note(Pd, UsbPdErrPort, 3U);
          ErrorRecovery(Pd);
          return;
        }
        Pd->VconnOn = 1U;
      }
      if (Pd->Io.SourceVbus(Pd->Io.Context, 1)) {
        Pd->IoErrors++;
        Note(Pd, UsbPdErrPort, 4U);
        ErrorRecovery(Pd);
        return;
      }
      Pd->NoResponseAt = Pd->Now + USB_PD_T_NO_RESPONSE;
      Enter(Pd, UsbPdSrcStartup);
      return;
    default:
      return;
  }
}

static void
SinkStep(USB_PD *Pd)
{
  uint32_t Mv = 0U, Ma = 0U, Standby;

  switch (Pd->State) {
    case UsbPdSnkStartup:
      Pd->Entered = 1U;
      Pd->Contract.Valid = 0U;
      ResetProtocol(Pd);
      UpdateRx(Pd, 1);
      Enter(Pd, UsbPdSnkWaitCaps);
      return;
    case UsbPdSnkWaitCaps:
      if (!Pd->Entered) {
        Pd->Entered = 1U;
        Pd->Deadline = Pd->Now + USB_PD_T_SINK_WAIT_CAP;
      }
      if (IsData(Pd, DataSourceCap)) {
        unsigned I;

        Pd->SourceCount = Pd->RxCount;
        for (I = 0U; I < Pd->RxCount; ++I) {
          Pd->SourcePdos[I] = Pd->Rx[I];
        }
        Pd->RxValid = 0U;
        Pd->HardResetCount = 0U;
        Pd->SilentSource = 0U;
        Enter(Pd, UsbPdSnkSelectCap);
        return;
      }
      Pd->RxValid = 0U;  /* nothing else before the capabilities */
      if (Due(Pd, Pd->Deadline)) {
        Note(Pd, UsbPdErrTimeout, 0U);
        if (Pd->SilentSource && (Pd->HardResetCount == 0U)) {
          ErrorRecovery(Pd);
        } else {
          StartHardReset(Pd);
        }
      }
      return;
    case UsbPdSnkSelectCap:
      if (!Pd->Entered) {
        Pd->Entered = 1U;
        Pd->RetryRequest = 0U;
        Pd->Request = UsbPdSelectSource(&Pd->Limits, Pd->SourcePdos, Pd->SourceCount, &Mv, &Ma);
        if (Pd->Request == 0U) {
          Note(Pd, UsbPdErrRequest, 0U);
          StartHardReset(Pd);
          return;
        }
        /* Stock dpm_update_request: a mismatch the source already rejected
         * is asked again without the flag, at the operating current. */
        if (Pd->Request & RDO_CAP_MISMATCH) {
          Pd->CapMismatch |= 1U;
          if (Pd->CapMismatch == 3U) {
            Pd->CapMismatch = 0U;
            Pd->Request = (Pd->Request & ~(RDO_CAP_MISMATCH | 0x3FFU)) | ((Pd->Request >> 10) & 0x3FFU);
          }
        }
        Pd->RequestMv = Mv;
        Pd->RequestMa = Ma;
        (void)Send(Pd, 0U, DataRequest, &Pd->Request, 1U, 0U);
        Pd->Step = 1U;
        return;
      }
      if (Pd->Step == 1U) {
        if (Pd->TxPending) {
          return;
        }
        if (Pd->TxResult != 1U) {
          Pd->CapMismatch = 0U;
          StartSoftReset(Pd, UsbPdErrTxFailed);
          return;
        }
        Pd->Step = 2U;
        Pd->Deadline = Pd->Now + SenderResponse(Pd);
      }
      if (IsControl(Pd, CtrlAccept)) {
        Pd->RxValid = 0U;
        Pd->CapMismatch = 0U;
        Enter(Pd, UsbPdSnkTransition);
        return;
      }
      if (IsControl(Pd, CtrlReject) || IsControl(Pd, CtrlWait)) {
        int Wait = IsControl(Pd, CtrlWait);

        Pd->RxValid = 0U;
        Pd->CapMismatch = Wait ? 0U : (uint8_t)(Pd->CapMismatch | 2U);
        Note(Pd, UsbPdErrRequest, Wait ? CtrlWait : CtrlReject);
        if (!Pd->Contract.Valid) {
          Enter(Pd, UsbPdSnkWaitCaps);
          return;
        }
        if (Wait) {
          Pd->RetryRequest = 1U;
          Pd->RetryAt = Pd->Now + USB_PD_T_SINK_REQUEST;
        }
        EnterReady(Pd);
        return;
      }
      if (IsSop(Pd)) {
        Pd->CapMismatch = 0U;
        StartSoftReset(Pd, UsbPdErrUnexpected);
        return;
      }
      if (Due(Pd, Pd->Deadline)) {
        Pd->CapMismatch = 0U;
        Note(Pd, UsbPdErrTimeout, 1U);
        StartHardReset(Pd);
      }
      return;
    case UsbPdSnkTransition:
      if (!Pd->Entered) {
        Pd->Entered = 1U;
        Pd->Deadline = Pd->Now + USB_PD_T_PS_TRANSITION;
        /* Stock SNK_STANDBY_POWER: at most pSnkStdby while VBUS moves. */
        if (Pd->Contract.Valid && (Pd->Contract.MilliVolts != Pd->RequestMv) &&
            (Pd->Contract.MilliVolts != 0U)) {
          Standby = 2500000U / Pd->Contract.MilliVolts;
          SinkInput(Pd, Pd->Contract.MilliVolts,
                    Pd->Contract.MilliAmps < Standby ? Pd->Contract.MilliAmps : Standby);
        }
      }
      if (IsControl(Pd, CtrlPsRdy)) {
        uint32_t Pos = (Pd->Request >> 28) & 7U;

        Pd->RxValid = 0U;
        SetContract(Pd, ((Pos != 0U) && (Pos <= Pd->SourceCount)) ? Pd->SourcePdos[Pos - 1U] : 0U,
                    Pd->Request, Pd->RequestMv, Pd->RequestMa);
        SinkInput(Pd, Pd->RequestMv, Pd->RequestMa);
        EnterReady(Pd);
        return;
      }
      if (IsSop(Pd) || Due(Pd, Pd->Deadline)) {
        Note(Pd, IsSop(Pd) ? UsbPdErrUnexpected : UsbPdErrTimeout, 2U);
        Pd->RxValid = 0U;
        StartHardReset(Pd);
      }
      return;
    case UsbPdSnkReady:
      ReadyStep(Pd);
      return;
    case UsbPdSnkDisabled:
      /* Type-C current only until the source is unplugged: stock
       * pd_report_typec_only_charger turns reception off. */
      if (!Pd->Entered) {
        Pd->Entered = 1U;
        SinkInput(Pd, 0U, 0U);
      }
      SetRx(Pd, 0U, 0);
      Pd->RxValid = 0U;
      return;
    case UsbPdSnkToDefault:
      /* Stock pe_snk_transition_to_default with SNK_HRESET_KEEP_DRAW: the
       * default 500 mA, UFP, VCONN off, then VBUS through vSafe0V and back;
       * a source that does not cycle it gets the next Hard Reset. */
      Pd->RxValid = 0U;
      if (!Pd->Entered) {
        Pd->Entered = 1U;
        Pd->Contract.Valid = 0U;
        Note(Pd, UsbPdErrHardReset, Pd->HardResetCount);
        SinkInput(Pd, 5000U, 500U);
        if (Pd->VconnOn) {
          if (Pd->Io.Vconn(Pd->Io.Context, 0)) {
            Pd->IoErrors++;
          }
          Pd->VconnOn = 0U;
        }
        if (Pd->DataRole != USB_PD_ROLE_UFP) {
          Pd->DataRole = USB_PD_ROLE_UFP;
          SetRoles(Pd);
        }
        Pd->Deadline = Pd->Now + USB_PD_T_HARD_RESET_SAFE0V;
      }
      /* CONFIG_USB_PD_RETRY_HRESET: a source that keeps VBUS on or does not
       * bring it back gets the next Hard Reset (pd_process_timer_msg). */
      if ((Pd->Step == 0U) &&
          VbusSafe0V(Pd, Pd->Deadline - USB_PD_T_HARD_RESET_SAFE0V + USB_PD_T_SAFE0V)) {
        Pd->Step = 1U;
        Pd->Deadline = Pd->Now + USB_PD_T_HARD_RESET_SAFE5V;
      }
      if ((Pd->Step == 1U) && VbusIs(Pd, USB_PD_VBUS_PRESENT)) {
        Enter(Pd, UsbPdSnkStartup);
      } else if (Due(Pd, Pd->Deadline)) {
        Note(Pd, UsbPdErrTimeout, 3U + Pd->Step);
        StartHardReset(Pd);
      }
      return;
    default:
      return;
  }
}

static void
SwapStep(USB_PD *Pd)
{
  switch (Pd->State) {
    case UsbPdPrsSrcOff:
      /* Stock pe_prs_src_snk_*: tSrcTransition, VBUS off, Rd, PS_RDY, then
       * the new source's PS_RDY within tPSSourceOn. */
      if (!Pd->Entered) {
        Pd->Entered = 1U;
        Pd->Deadline = Pd->Now + USB_PD_T_SRC_TRANSITION;
      }
      if (Pd->Step == 0U) {
        if (!Due(Pd, Pd->Deadline)) {
          return;
        }
        if (Pd->Io.SourceVbus(Pd->Io.Context, 0)) {
          Pd->IoErrors++;
          ErrorRecovery(Pd);
          return;
        }
        Pd->Step = 1U;
        Pd->Deadline = Pd->Now + USB_PD_T_SAFE0V;
      }
      if (Pd->Step == 1U) {
        if (!VbusSafe0V(Pd, Pd->Deadline)) {
          if (Due(Pd, Pd->Deadline)) {
            Note(Pd, UsbPdErrTimeout, CtrlPrSwap);
            ErrorRecovery(Pd);
          }
          return;
        }
        if (Pd->Io.Present(Pd->Io.Context, USB_PD_ROLE_SINK)) {
          Pd->IoErrors++;
          ErrorRecovery(Pd);
          return;
        }
        Pd->PowerRole = USB_PD_ROLE_SINK;
        Pd->SinkTx = 0U;
        if (SetRoles(Pd)) {
          ErrorRecovery(Pd);
          return;
        }
        (void)SendControl(Pd, CtrlPsRdy);
        Pd->Step = 2U;
        return;
      }
      if (Pd->Step == 2U) {
        if (Pd->TxPending) {
          return;
        }
        if (Pd->TxResult != 1U) {
          Note(Pd, UsbPdErrTxFailed, CtrlPsRdy);
          ErrorRecovery(Pd);
          return;
        }
        Pd->Step = 3U;
        Pd->Deadline = Pd->Now + USB_PD_T_PS_SOURCE_ON;
      }
      if (IsControl(Pd, CtrlPsRdy)) Pd->Step = 4U;
      Pd->RxValid = 0U;
      if (Pd->Step == 4U && VbusIs(Pd, USB_PD_VBUS_PRESENT)) {
        CompletePowerSwap(Pd);
        return;
      }
      if (Due(Pd, Pd->Deadline)) {
        Note(Pd, UsbPdErrTimeout, 0x50U);
        ErrorRecovery(Pd);
      }
      return;
    case UsbPdPrsSnkWaitOff:
      /* Stock pe_prs_snk_src_*: stop drawing, the old source's PS_RDY within
       * tPSSourceOff, then Rp and VBUS. */
      if (!Pd->Entered) {
        Pd->Entered = 1U;
        SinkInput(Pd, 5000U, 0U);
        Pd->Deadline = Pd->Now + USB_PD_T_PS_SOURCE_OFF;
      }
      if (IsControl(Pd, CtrlPsRdy)) {
        Pd->RxValid = 0U;
        Enter(Pd, UsbPdPrsSnkOn);
        return;
      }
      Pd->RxValid = 0U;
      if (Due(Pd, Pd->Deadline)) {
        Note(Pd, UsbPdErrTimeout, 0x51U);
        ErrorRecovery(Pd);
      }
      return;
    case UsbPdPrsSnkOn: {
      int Status;
      Pd->RxValid = 0U;
      if (!Pd->Entered) {
        Pd->Entered = 1U;
        Pd->Deadline = Pd->Now + USB_PD_T_PS_SOURCE_ON;
      }
      if (Pd->Step < 3U && Due(Pd, Pd->Deadline)) {
        Note(Pd, UsbPdErrPort, 6U);
        ErrorRecovery(Pd);
        return;
      }
      if (Pd->Step == 0U) {
        if (!VbusIs(Pd, USB_PD_VBUS_SAFE0V)) return;
        if (Pd->Io.Present(Pd->Io.Context, USB_PD_ROLE_SOURCE)) {
          Pd->IoErrors++;
          ErrorRecovery(Pd);
          return;
        }
        Pd->Step = 1U;
      }
      if (Pd->Step == 1U) {
        Status = Pd->Io.SourceVbus(Pd->Io.Context, 1);
        if (Status == USB_PD_PORT_PENDING) return;
        if (Status != 0) {
          Pd->IoErrors++;
          ErrorRecovery(Pd);
          return;
        }
        Pd->Step = 2U;
      }
      if (Pd->Step == 2U) {
        if (!VbusIs(Pd, USB_PD_VBUS_PRESENT)) return;
        Pd->PowerRole = USB_PD_ROLE_SOURCE;
        if (SetRoles(Pd)) {
          ErrorRecovery(Pd);
          return;
        }
        SinkInput(Pd, 0U, 0U);
        (void)SendControl(Pd, CtrlPsRdy);
        Pd->Step = 3U;
        return;
      }
      if (Pd->TxPending) {
        return;
      }
      if (Pd->TxResult != 1U) {
        Note(Pd, UsbPdErrTxFailed, CtrlPsRdy);
        ErrorRecovery(Pd);
        return;
      }
      Pd->HardResetCount = 0U;
      Pd->Connected = 1U;
      CompletePowerSwap(Pd);
      return;
    }
    case UsbPdVconnSwap:
      /* Stock pe_vcs_*: the VCONN source waits for the partner's PS_RDY and
       * turns VCONN off; the other side turns VCONN on and sends PS_RDY. */
      if (!Pd->Entered) {
        Pd->Entered = 1U;
        if (!Pd->VconnOn) {
          Pd->RxValid = 0U;
          if (Pd->Io.Vconn(Pd->Io.Context, 1)) {
            Pd->IoErrors++;
            Note(Pd, UsbPdErrPort, 7U);
            StartHardReset(Pd);
            return;
          }
          Pd->VconnOn = 1U;
          UpdateRx(Pd, 0);
          /* Settle before PS_RDY, within the partner's tVCONNSourceOn window. */
          Pd->Deadline = Pd->Now + USB_PD_T_VCONN_STABLE;
          Pd->Step = 1U;
          return;
        }
        Pd->Deadline = Pd->Now + USB_PD_T_VCONN_ON;
      }
      if (Pd->Step == 0U) {
        if (IsControl(Pd, CtrlPsRdy)) {
          Pd->RxValid = 0U;
          if (Pd->Io.Vconn(Pd->Io.Context, 0)) {
            Pd->IoErrors++;
            ErrorRecovery(Pd);
            return;
          }
          Pd->VconnOn = 0U;
          UpdateRx(Pd, 0);
          EnterReady(Pd);
          return;
        }
        Pd->RxValid = 0U;
        if (Due(Pd, Pd->Deadline)) {
          Note(Pd, UsbPdErrTimeout, 0x52U);
          StartHardReset(Pd);
        }
        return;
      }
      if (Pd->Step == 1U) {
        if (!Due(Pd, Pd->Deadline)) {
          return;
        }
        (void)SendControl(Pd, CtrlPsRdy);
        Pd->Step = 2U;
        return;
      }
      if (Pd->TxPending) {
        return;
      }
      if (Pd->TxResult != 1U) {
        StartSoftReset(Pd, UsbPdErrTxFailed);
        return;
      }
      EnterReady(Pd);
      return;
    default:
      return;
  }
}

static void
SoftResetStep(USB_PD *Pd)
{
  if (!Pd->Entered) {
    Pd->Entered = 1U;
    Pd->SoftResets++;
    Pd->RxValid = 0U;
    ResetProtocol(Pd);
    (void)Send(Pd, 0U, CtrlSoftReset, 0, 0U, 0U);
    Pd->Step = 1U;
    return;
  }
  if (Pd->Step == 1U) {
    if (Pd->TxPending) {
      return;
    }
    if (Pd->TxResult != 1U) {
      StartHardReset(Pd);
      return;
    }
    Pd->Step = 2U;
    Pd->Deadline = Pd->Now + SenderResponse(Pd);
  }
  if (IsControl(Pd, CtrlAccept)) {
    Pd->RxValid = 0U;
    Pd->CapsCount = 0U;
    Enter(Pd, Source(Pd) ? UsbPdSrcSendCaps : UsbPdSnkWaitCaps);
    return;
  }
  Pd->RxValid = 0U;
  if (Due(Pd, Pd->Deadline)) {
    StartHardReset(Pd);
  }
}

void
UsbPdInitialize(USB_PD *Pd, const USB_PD_IO *Io)
{
  static const USB_PD_SINK_LIMITS Default = USB_PD_DEFAULT_SINK_LIMITS;
  uint8_t *Bytes = (uint8_t *)Pd;
  unsigned I;

  for (I = 0U; I < sizeof(*Pd); ++I) {
    Bytes[I] = 0U;
  }
  Pd->Io = *Io;
  Pd->Limits = Default;
  Pd->State = UsbPdOff;
}

void
UsbPdStart(USB_PD *Pd, uint8_t PowerRole, uint8_t VconnOn, uint32_t Caps, uint32_t NowMs)
{
  unsigned I;

  Pd->Now = NowMs;
  Pd->Caps = Caps;
  Pd->PowerRole = PowerRole ? USB_PD_ROLE_SOURCE : USB_PD_ROLE_SINK;
  Pd->DataRole = PowerRole ? USB_PD_ROLE_DFP : USB_PD_ROLE_UFP;
  Pd->VconnOn = Pd->VconnDefault = (VconnOn && PowerRole) ? 1U : 0U;
  Pd->Revision = 2U;
  Pd->Connected = 0U;
  Pd->Reply = UsbPdReplyNone;
  Pd->SwapResult = UsbPdSwapIdle;
  Pd->DataRoleFixed = Pd->PowerRoleFixed = 0U;
  Pd->HardResetCount = Pd->CapsCount = Pd->DiscoverCount = 0U;
  Pd->CableDone = Pd->IdentityDone = Pd->SvidsDone = 0U;
  Pd->Svids = 0U;
  Pd->RetryRequest = 0U;
  Pd->SinkTx = 0U;
  Pd->RxNow = 0U;
  Pd->CapMismatch = 0U;
  Pd->SilentSource = 0U;
  Pd->SourceCount = 0U;
  Pd->Request = Pd->RequestMv = Pd->RequestMa = 0U;
  Pd->Contract.Valid = 0U;
  Pd->DiscoverAt = Pd->RetryAt = Pd->SinkTxAt = NowMs;
  Pd->RxValid = 0U;
  for (I = 0U; I < 3U; ++I) {
    Pd->PartnerId[I] = Pd->CableId[I] = 0U;
  }
  for (I = 0U; I < USB_PD_MAX_SVIDS; ++I) {
    Pd->Svid[I] = 0U;
  }
  ResetProtocol(Pd);
  Pd->Starts++;
  SetRoles(Pd);
  Enter(Pd, PowerRole ? UsbPdSrcStartup : UsbPdSnkStartup);
}

void
UsbPdStop(USB_PD *Pd)
{
  FailRoleSwap(Pd);
  Pd->State = UsbPdOff;
  Pd->Entered = 0U;
  Pd->Step = 0U;
  Pd->Reply = UsbPdReplyNone;
  Pd->TxPending = 0U;
  Pd->RxValid = 0U;
  Pd->Contract.Valid = 0U;
  Pd->SinkTx = 0U;
}

void
UsbPdSetSinkLimits(USB_PD *Pd, const USB_PD_SINK_LIMITS *Limits)
{
  Pd->Limits = *Limits;
  /* A sink with capabilities asks again within the new limits. */
  if (UsbPdActive(Pd) && !Source(Pd) && (Pd->SourceCount != 0U)) {
    Pd->RetryRequest = 1U;
    Pd->RetryAt = Pd->Now;
  }
}

int
UsbPdPowerSwapInProgress(const USB_PD *Pd)
{
  return Pd->State >= UsbPdPrsSrcOff && Pd->State <= UsbPdPrsSnkOn;
}

int
UsbPdHoldsVbus(const USB_PD *Pd)
{
  switch (Pd->State) {
    case UsbPdSrcHardReset:
    case UsbPdSrcToDefault:
    case UsbPdSnkToDefault:
      return 1;
    default:
      return UsbPdPowerSwapInProgress(Pd);
  }
}

int
UsbPdActive(const USB_PD *Pd)
{
  return (Pd->State != UsbPdOff) && (Pd->State != UsbPdErrorRecovery);
}

int
UsbPdSinkHasData(const USB_PD *Pd)
{
  const uint32_t Mask = USB_PD_SOURCE_PDO_TYPE_MASK | USB_PD_SOURCE_USB_COMMUNICATIONS_CAPABLE;

  return !Source(Pd) && Pd->Contract.Valid && Pd->Contract.PowerRole == USB_PD_ROLE_SINK &&
         Pd->SourceCount && (Pd->SourcePdos[0] & Mask) == USB_PD_SOURCE_USB_COMMUNICATIONS_CAPABLE;
}

static int
TakesSoftReset(USB_PD_STATE State)
{
  switch (State) {
    case UsbPdSrcSendCaps:
    case UsbPdSrcWaitRequest:
    case UsbPdSrcReady:
    case UsbPdSnkWaitCaps:
    case UsbPdSnkSelectCap:
    case UsbPdSnkReady:
    case UsbPdSoftReset:
    case UsbPdDiscoverId:
    case UsbPdDiscoverSvids:
    case UsbPdSendRoleSwap:
    case UsbPdSrcDiscoverCable:
      return 1;
    default:
      return 0;
  }
}

uint32_t
UsbPdStep(USB_PD *Pd, uint32_t NowMs)
{
  USB_PD_STATE Before;
  int HardReset, Loops;

  Pd->Now = NowMs;
  if (!UsbPdActive(Pd)) {
    return USB_PD_POLL_IDLE_MS;
  }
  if (Poll(Pd, &HardReset)) {
    Note(Pd, UsbPdErrIo, 0U);
    if (UsbPdPowerSwapInProgress(Pd)) {
      if (Due(Pd, Pd->PowerSwapDeadline)) ErrorRecovery(Pd);
    } else if (Pd->SwapResult == UsbPdSwapPending && Due(Pd, Pd->SwapQueueDeadline)) {
      if (Pd->State == UsbPdSendRoleSwap) ErrorRecovery(Pd);
      else FailRoleSwap(Pd);
    }
    return USB_PD_POLL_BUSY_MS;
  }
  if (UsbPdPowerSwapInProgress(Pd) &&
      (HardReset || IsControl(Pd, CtrlSoftReset) || Due(Pd, Pd->PowerSwapDeadline))) {
    Note(Pd, UsbPdErrPort, CtrlPrSwap);
    ErrorRecovery(Pd);
    return USB_PD_POLL_IDLE_MS;
  }
  if (HardReset) {
    FailRoleSwap(Pd);
    Pd->Contract.Valid = 0U;
    Pd->Reply = UsbPdReplyNone;
    if (Source(Pd)) {
      Enter(Pd, UsbPdSrcHardReset);
    } else {
      Enter(Pd, UsbPdSnkToDefault);
    }
  } else if (IsControl(Pd, CtrlSoftReset) && TakesSoftReset(Pd->State)) {
    /* Soft_Reset from the partner: Ready accepts it, and whatever reply was
     * on its way is void. */
    FailRoleSwap(Pd);
    EnterReady(Pd);
    Pd->Entered = 1U;
    Pd->Reply = UsbPdReplyNone;
  }
  if (Pd->SwapResult == UsbPdSwapPending && Pd->State != UsbPdSendRoleSwap &&
      !UsbPdPowerSwapInProgress(Pd) && Due(Pd, Pd->SwapQueueDeadline)) {
    FailRoleSwap(Pd);
    if ((Pd->State == UsbPdSrcReady) && !Pd->TxPending && Pd->Reply == UsbPdReplyNone)
      Pd->Entered = 0U; /* restore SinkTxOk before the next AMS */
  }
  if (Pd->State == UsbPdBistTestData) {
    Pd->RxValid = 0U;
    return USB_PD_POLL_IDLE_MS;
  }
  /* A state that changes runs its entry in the same step. */
  for (Loops = 0; Loops < 6; ++Loops) {
    Before = Pd->State;
    if (Pd->State == UsbPdSoftReset) {
      SoftResetStep(Pd);
    } else if (Pd->State == UsbPdSendRoleSwap) {
      SendRoleSwapStep(Pd);
    } else if ((Pd->State == UsbPdDiscoverId) || (Pd->State == UsbPdDiscoverSvids)) {
      DiscoverStep(Pd);
    } else if ((Pd->State >= UsbPdPrsSrcOff) && (Pd->State <= UsbPdVconnSwap)) {
      SwapStep(Pd);
    } else if ((Pd->State >= UsbPdSrcStartup) && (Pd->State <= UsbPdSrcToDefault)) {
      SourceStep(Pd);
    } else if ((Pd->State >= UsbPdSnkStartup) && (Pd->State <= UsbPdSnkToDefault)) {
      SinkStep(Pd);
    }
    if (!UsbPdActive(Pd) || (Pd->State == UsbPdBistTestData) ||
        ((Pd->State == Before) && Pd->Entered && !Pd->RxValid)) {
      break;
    }
  }
  Pd->RxValid = 0U;
  if (!UsbPdActive(Pd)) {
    return USB_PD_POLL_IDLE_MS;
  }
  if (Pd->TxPending || (Pd->Reply != UsbPdReplyNone) ||
      Pd->SwapResult == UsbPdSwapPending ||
      ((Pd->State != UsbPdSrcReady) && (Pd->State != UsbPdSnkReady) &&
       (Pd->State != UsbPdSrcDisabled) && (Pd->State != UsbPdSnkDisabled))) {
    return USB_PD_POLL_BUSY_MS;
  }
  return USB_PD_POLL_IDLE_MS;
}
