/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Host test of the PD engine against a TCPCI model and a partner: an
 * alternate mode adapter and plain sinks with this port as source, chargers
 * with this port as sink, Hard Resets both ways, detach in the middle of a
 * negotiation, partners without PD, swaps and the PD 3.0 requests.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "UsbPd.h"

static unsigned Checks;

#define CHECK(Expression) do { \
  ++Checks; \
  if (!(Expression)) { \
    fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #Expression); \
    abort(); \
  } \
} while (0)

#define ALERT_RX       0x0004U
#define ALERT_HRST     0x0008U
#define ALERT_TX_FAIL  0x0010U
#define ALERT_TX_DISC  0x0020U
#define ALERT_TX_OK    0x0040U
#define ALERT_CC       0x0001U
#define ALERT_OVERFLOW 0x0400U

enum { Ctrl = 0, Data = 1 };
enum { PartnerSink, PartnerCharger };

typedef struct {
  uint32_t At;
  uint8_t Frame;          /* 0 SOP, 1 SOP', 5 Hard Reset */
  uint16_t Header;
  uint8_t Count;
  uint32_t Objects[7];
} MSG;

typedef struct {
  /* TCPC */
  uint16_t Alert;
  int RxFull;
  MSG Rx;
  uint8_t Tx[32];
  MSG Queue[32];
  unsigned Queued;
  uint32_t Now;
  unsigned Reads, Writes, FailReads;
  int FailRxData, OverflowDuringRead;
  int FailSetRoles;
  int Silent;             /* no transmit result at all */
  int DiscardNext;        /* the source starts a message first */
  /* Port */
  uint8_t RxDetect, PowerRole, DataRole, Presented;
  int Boost, Vconn, VconnCalls, PartnerVbus, ErrorRecoveries, SinkTxOk;
  int WaitForRd;
  int SetSinkTxCalls, SinkTxShown;
  uint32_t InputMv, InputMa, Inputs;
  uint32_t VbusOffAt, VconnOnAt, LastPsRdyAt;
  unsigned Events, PresentOrder, LastPsRdyOrder, PresentCalls;
  uint32_t PresentedAt;
  /* Partner */
  int Kind;
  uint8_t Rev;            /* header revision of the partner */
  int Ack, CableAck, Modal, Request, Respond, RejectNext, WaitNext;
  int VconnSwapOn;
  uint8_t NextId, CableId;
  int LastOurId;
  uint32_t Rdo, Caps[7], PsRdyDelay;
  unsigned CapsCount;
  unsigned Sent;          /* messages from the port */
  MSG Last, Log[64];
  unsigned Logged;
  unsigned CapsSeen, Accepts, PsRdys, Rejects, HardResets, SoftResets, Discovers, SvidsAsked, CableAsked;
  unsigned EnterModes, Bist;
} SIM;

static SIM S;

static uint16_t
PartnerHeader(uint8_t Type, uint8_t Count, int Extended)
{
  uint16_t H = (uint16_t)(Type | ((uint16_t)S.Rev << 6) | ((uint16_t)(S.NextId & 7U) << 9) |
                          ((uint16_t)Count << 12) | (Extended ? 0x8000U : 0U));

  if (S.Kind == PartnerCharger) {
    H |= (1U << 8) | (1U << 5);  /* source, DFP */
  }
  S.NextId = (uint8_t)((S.NextId + 1U) & 7U);
  return H;
}

static void
Queue(uint32_t Delay, uint8_t Type, uint8_t Count, const uint32_t *Objects)
{
  MSG *M = &S.Queue[S.Queued++];

  CHECK(S.Queued <= 32U);
  memset(M, 0, sizeof(*M));
  M->At = S.Now + Delay;
  M->Frame = 0U;
  M->Header = PartnerHeader(Type, Count, 0);
  M->Count = Count;
  if (Count) {
    memcpy(M->Objects, Objects, 4U * Count);
  }
}

static void
QueueExtended(uint32_t Delay, uint8_t Type, uint8_t Size, const uint8_t *Bytes)
{
  MSG *M = &S.Queue[S.Queued++];
  uint8_t Raw[28] = {0};

  memset(M, 0, sizeof(*M));
  Raw[0] = Size;
  Raw[1] = 0x80U;
  memcpy(Raw + 2, Bytes, Size);
  M->Count = (uint8_t)((2U + Size + 3U) / 4U);
  memcpy(M->Objects, Raw, 4U * M->Count);
  M->At = S.Now + Delay;
  M->Header = PartnerHeader(Type, M->Count, 1);
}

static void
QueueHardReset(uint32_t Delay)
{
  MSG *M = &S.Queue[S.Queued++];

  memset(M, 0, sizeof(*M));
  M->At = S.Now + Delay;
  M->Frame = 5U;
}

static void
Deliver(void)
{
  unsigned I;

  for (I = 0U; I < S.Queued; ++I) {
    if ((int32_t)(S.Now - S.Queue[I].At) < 0) {
      continue;
    }
    if ((S.RxDetect & (1U << S.Queue[I].Frame)) == 0U) {
      /* RECEIVE_DETECT is off for this frame: no GoodCRC, no alert. */
    } else if (S.Queue[I].Frame == 5U) {
      S.Alert |= ALERT_HRST;
      S.RxDetect = 0U;  /* the TCPC clears RECEIVE_DETECT */
      S.LastOurId = -1;
      S.NextId = 0U;
    } else if (!S.RxFull) {
      S.Rx = S.Queue[I];
      S.RxFull = 1;
      S.Alert |= ALERT_RX;
    } else {
      continue;
    }
    memmove(&S.Queue[I], &S.Queue[I + 1], (S.Queued - I - 1U) * sizeof(MSG));
    S.Queued--;
    I--;
  }
}

static int
Vbus(void)
{
  if (S.Boost || S.PartnerVbus) {
    return 1;
  }
  return ((int32_t)(S.Now - S.VbusOffAt) >= 20) ? 0 : 2;
}

/* The partner sees one of our messages (the TCPC got its GoodCRC). */
static void
PartnerReceives(const MSG *M)
{
  uint8_t Type = (uint8_t)(M->Header & 0x1FU), Count = (uint8_t)((M->Header >> 12) & 7U);
  uint32_t Reply[5];

  if (M->Frame == 1U) {
    if (S.CableAck) {
      MSG *C = &S.Queue[S.Queued++];

      memset(C, 0, sizeof(*C));
      C->At = S.Now + 2U;
      C->Frame = 1U;
      C->Count = 4U;
      C->Header = (uint16_t)(15U | (2U << 6) | ((uint16_t)S.CableId++ << 9) | (4U << 12) | (1U << 8));
      C->Objects[0] = 0xFF00A041U;
      C->Objects[1] = 0x18000000U;  /* passive cable */
      C->Objects[2] = 0U;
      C->Objects[3] = 0x12340000U;
    }
    return;
  }
  /* Message IDs from the port only move forward. */
  if (S.LastOurId >= 0 && Type != 13U) {
    CHECK(((M->Header >> 9) & 7U) == (uint8_t)((S.LastOurId + 1) & 7));
  }
  S.LastOurId = (M->Header >> 9) & 7U;
  S.Log[S.Logged++ % 64U] = *M;
  if (Count == 0U && !(M->Header & 0x8000U)) {
    switch (Type) {
      case 3: S.Accepts++; return;
      case 4: S.Rejects++; return;
      case 6:
        S.PsRdys++;
        S.LastPsRdyAt = M->At;
        S.LastPsRdyOrder = ++S.Events;
        if (S.Kind == PartnerSink && S.VconnSwapOn == 2) {
          S.VconnSwapOn = 0;
        }
        return;
      case 13:
        S.LastOurId = 0;
        S.NextId = 0U;
        S.SoftResets++;
        Queue(2U, 3U, 0U, 0);
        if (S.Kind == PartnerCharger && S.CapsCount) {
          Queue(20U, 1U, (uint8_t)S.CapsCount, S.Caps);
        }
        return;
      default:
        return;
    }
  }
  if (M->Header & 0x8000U) {
    return;
  }
  switch (Type) {
    case 1:  /* Source_Capabilities */
      S.CapsSeen++;
      if (S.Request) {
        Reply[0] = S.Rdo;
        Queue(5U, 2U, 1U, Reply);
      }
      return;
    case 2:  /* Request from the port as sink */
      S.Rdo = M->Objects[0];
      if (S.RejectNext) {
        S.RejectNext = 0;
        Queue(3U, 4U, 0U, 0);
      } else if (S.WaitNext) {
        S.WaitNext = 0;
        Queue(3U, 12U, 0U, 0);
      } else {
        Queue(3U, 3U, 0U, 0);
        Queue(S.PsRdyDelay ? S.PsRdyDelay : 40U, 6U, 0U, 0);
      }
      return;
    case 3:
      S.Bist++;
      return;
    case 15:
      if ((M->Objects[0] & 0x1FU) == 1U && ((M->Objects[0] >> 6) & 3U) == 0U) {
        S.Discovers++;
        if (!S.Respond) {
          return;
        }
        Reply[0] = 0xFF008041U | (S.Rev >= 2U ? (1U << 13) : 0U);
        Reply[1] = 0x680005ACU | (S.Modal ? (1U << 26) : 0U);
        Reply[2] = 0U;
        Reply[3] = 0x12AB0100U;
        Reply[4] = 0x00000011U;
        Queue(4U, 15U, 5U, Reply);
      } else if ((M->Objects[0] & 0x1FU) == 2U && ((M->Objects[0] >> 6) & 3U) == 0U) {
        S.SvidsAsked++;
        Reply[0] = 0xFF008042U | (S.Rev >= 2U ? (1U << 13) : 0U);
        Reply[1] = 0xFF010000U;
        Queue(4U, 15U, 2U, Reply);
      } else if ((M->Objects[0] & 0x1FU) == 4U) {
        S.EnterModes++;
      }
      return;
    default:
      return;
  }
}

static int
ReadTcpc(void *Context, uint8_t Register, uint8_t Length, uint8_t *Bytes)
{
  (void)Context;
  S.Reads++;
  if (S.FailReads) {
    S.FailReads--;
    return 1;
  }
  if (Register == 0x10U && Length == 2U) {
    Bytes[0] = (uint8_t)S.Alert;
    Bytes[1] = (uint8_t)(S.Alert >> 8);
    return 0;
  }
  if (Register == 0x30U && Length == 4U) {
    CHECK(S.RxFull);
    Bytes[0] = (uint8_t)(3U + 4U * S.Rx.Count);
    Bytes[1] = S.Rx.Frame;
    Bytes[2] = (uint8_t)S.Rx.Header;
    Bytes[3] = (uint8_t)(S.Rx.Header >> 8);
    return 0;
  }
  if (Register == 0x34U) {
    CHECK(S.RxFull && Length == 4U * S.Rx.Count);
    if (S.FailRxData) {
      S.FailRxData = 0;
      return 1;
    }
    if (S.OverflowDuringRead) S.Alert |= ALERT_OVERFLOW;
    memcpy(Bytes, S.Rx.Objects, Length);
    return 0;
  }
  CHECK(0);
  return 1;
}

static int
WriteTcpc(void *Context, uint8_t Register, uint8_t Length, const uint8_t *Bytes)
{
  MSG M;
  uint8_t Type;

  (void)Context;
  S.Writes++;
  if (Register == 0x10U) {
    uint16_t Clear = (uint16_t)(Bytes[0] | (Bytes[1] << 8));

    CHECK((Clear & ALERT_CC) == 0U);  /* the Type-C bits are not the engine's */
    if (Clear & ALERT_RX) {
      S.RxFull = 0;
    }
    S.Alert &= (uint16_t)~Clear;
    return 0;
  }
  if (Register == 0x51U) {
    CHECK(Length == Bytes[0] + 1U && Length <= 31U);
    memcpy(S.Tx, Bytes, Length);
    return 0;
  }
  CHECK(Register == 0x50U && Length == 1U);
  Type = Bytes[0] & 7U;
  if (Type == 5U) {
    S.HardResets++;
    S.Alert |= ALERT_TX_OK;
    S.Queued = 0U;
    S.NextId = 0U;
    S.LastOurId = -1;
    S.RxDetect = 0U;
    if (S.Kind == PartnerCharger && S.Ack) {
      /* The charger takes VBUS through vSafe0V and starts over. */
      S.PartnerVbus = 0;
      S.VbusOffAt = S.Now;
    }
    return 0;
  }
  if (Type == 7U) {
    S.Bist++;
    return 0;
  }
  CHECK(((Bytes[0] >> 4) & 3U) == (((S.Tx[1] >> 6) & 3U) >= 2U ? 2U : 3U));
  memset(&M, 0, sizeof(M));
  M.At = S.Now;
  M.Frame = Type;
  M.Header = (uint16_t)(S.Tx[1] | (S.Tx[2] << 8));
  M.Count = (uint8_t)((S.Tx[0] - 2U) / 4U);
  CHECK(M.Count == ((M.Header >> 12) & 7U));
  memcpy(M.Objects, S.Tx + 3, 4U * M.Count);
  S.Sent++;
  S.Last = M;
  if (Type == 1U) {
    S.CableAsked++;
  }
  if (S.Silent) {
    return 0;
  }
  if (S.DiscardNext) {
    S.DiscardNext = 0;
    S.Alert |= ALERT_TX_DISC;
    return 0;
  }
  if (S.RxFull || (Type == 0U && !S.Ack) || (Type == 1U && !S.CableAck)) {
    S.Alert |= S.RxFull ? ALERT_TX_DISC : ALERT_TX_FAIL;
    return 0;
  }
  S.Alert |= ALERT_TX_OK;
  PartnerReceives(&M);
  return 0;
}

static int SetRx(void *C, uint8_t Rx) { (void)C; S.RxDetect = Rx; return 0; }
static int SetRoles(void *C, uint8_t P, uint8_t D) {
  (void)C;
  if (S.FailSetRoles) return 1;
  S.PowerRole = P;
  S.DataRole = D;
  return 0;
}
static int
SourceVbus(void *C, int On)
{
  (void)C;
  if (On && S.WaitForRd) return USB_PD_PORT_PENDING;
  if (S.Boost && !On) {
    S.VbusOffAt = S.Now;
  }
  S.Boost = On;
  return 0;
}
static int
Vconn(void *C, int On)
{
  (void)C;
  S.Vconn = On;
  S.VconnCalls++;
  if (On) {
    S.VconnOnAt = S.Now;
  }
  return 0;
}
static int
Present(void *C, uint8_t Role)
{
  (void)C;
  S.Presented = Role;
  S.PresentCalls++;
  S.PresentedAt = S.Now;
  S.PresentOrder = ++S.Events;
  return 0;
}
static int VbusLevel(void *C) { (void)C; return Vbus(); }
static int SetSinkTx(void *C, int Ok) { (void)C; S.SetSinkTxCalls++; S.SinkTxShown = Ok; return 0; }
static int SinkTxOk(void *C) { (void)C; return S.SinkTxOk; }
static void SinkInput(void *C, uint32_t Mv, uint32_t Ma) { (void)C; S.InputMv = Mv; S.InputMa = Ma; S.Inputs++; }
static void ErrorRecovery(void *C) { (void)C; S.ErrorRecoveries++; }

static USB_PD Pd;

static void
Reset(int Kind, uint8_t Rev, int Collision)
{
  USB_PD_IO Io = {0, ReadTcpc, WriteTcpc, SetRx, SetRoles, SourceVbus, Vconn, Present, VbusLevel,
                  Collision ? SetSinkTx : 0, Collision ? SinkTxOk : 0, SinkInput, ErrorRecovery};

  memset(&S, 0, sizeof(S));
  S.Kind = Kind;
  S.Rev = Rev;
  S.Ack = 1;
  S.Respond = 1;
  S.Request = 1;
  S.LastOurId = -1;
  S.Rdo = 0x1300C832U;  /* position 1, 500 mA, USB communications, no suspend */
  S.Now = 1000U;
  S.VbusOffAt = 0U;
  UsbPdInitialize(&Pd, &Io);
}

/* Run the engine for Ms, returning the longest gap between two steps. */
static uint32_t
Run(uint32_t Ms)
{
  uint32_t End = S.Now + Ms, Longest = 0U, Delay;

  while ((int32_t)(S.Now - End) < 0) {
    Deliver();
    Delay = UsbPdStep(&Pd, S.Now);
    CHECK(Delay >= 1U && Delay <= USB_PD_POLL_IDLE_MS);
    if (Delay > Longest) {
      Longest = Delay;
    }
    S.Now += Delay;
  }
  return Longest;
}

static uint32_t
RunUntil(int (*Done)(void), uint32_t Limit)
{
  uint32_t Start = S.Now;

  while (!Done()) {
    CHECK((S.Now - Start) < Limit);
    Deliver();
    S.Now += UsbPdStep(&Pd, S.Now);
  }
  return S.Now - Start;
}

static unsigned WantContracts;

static int SrcReady(void) { return Pd.State == UsbPdSrcReady && Pd.Contract.Valid; }
static int ContractsReached(void)
{
  return Pd.Contracts >= WantContracts && Pd.Contract.Valid &&
         (Pd.State == UsbPdSrcReady || Pd.State == UsbPdSnkReady);
}

/* Run until the N-th contract since the start is in place. */
static void
RunToContract(unsigned N, uint32_t Limit)
{
  WantContracts = N;
  RunUntil(ContractsReached, Limit);
}
static int SnkReady(void) { return Pd.State == UsbPdSnkReady && Pd.Contract.Valid; }
static int Discovered(void) { return Pd.State == UsbPdSrcReady && Pd.IdentityDone && (!(Pd.PartnerId[0] & (1U << 26)) || Pd.SvidsDone); }

/* The port sent this exact header among the last messages. */
static int
Logged(uint16_t Header)
{
  unsigned I;

  for (I = 0U; I < 64U && I < S.Logged; ++I) {
    if (S.Log[I].Header == Header) {
      return 1;
    }
  }
  return 0;
}

static int
LoggedSourcePdo(uint32_t Pdo)
{
  unsigned I, Count = S.Logged < 64U ? S.Logged : 64U;

  for (I = 0U; I < Count; ++I) {
    if (((S.Log[I].Header & 0x1FU) == 1U) && (S.Log[I].Count == 1U) &&
        (S.Log[I].Objects[0] == Pdo)) {
      return 1;
    }
  }
  return 0;
}

static void
StartSource(int VconnOn, uint32_t Caps)
{
  S.Boost = 1;
  S.Vconn = VconnOn;
  UsbPdStart(&Pd, USB_PD_ROLE_SOURCE, (uint8_t)VconnOn, Caps, S.Now);
}

static void
StartSink(void)
{
  S.PartnerVbus = 1;
  UsbPdStart(&Pd, USB_PD_ROLE_SINK, 0U, 0U, S.Now);
}

static void
ChargerCaps(uint32_t Delay)
{
  Queue(Delay, 1U, (uint8_t)S.CapsCount, S.Caps);
}

/* An alternate mode adapter with PD: cable discovery on SOP', the
 * capabilities, the contract, then Discover Identity and SVIDs on SOP. */
static void
TestAmaSource(void)
{
  uint32_t Took;
  unsigned I;

  Reset(PartnerSink, 2U, 0);
  S.Modal = 1;
  StartSource(1, USB_PD_CAN_VCONN_OFF | USB_PD_CAN_VCONN_ON);
  CHECK(S.PowerRole == USB_PD_ROLE_SOURCE && S.DataRole == USB_PD_ROLE_DFP);
  Took = RunUntil(SrcReady, 1000U);
  CHECK(S.RxDetect == USB_PD_RX_SOP_CABLE);
  /* tVCONNStable, then two SOP' tries (PD 3.0) without an e-marker. */
  CHECK(S.CableAsked == USB_PD30_DISCOVER_ID_COUNT && Pd.CableDone && Pd.CableId[0] == 0U);
  CHECK(S.CapsSeen == 1U && S.Accepts == 1U && S.PsRdys == 1U);
  CHECK(Took < 250U);
  CHECK(Pd.Contract.MilliVolts == 5000U && Pd.Contract.MilliAmps == 500U &&
        Pd.Contract.Position == 1U && Pd.Contract.Pdo == 0x04019032U &&
        Pd.Contract.Revision == 2U && Pd.Contracts == 1U);
  /* A fixed 5 V / 500 mA host advertises no power or data role swaps. */
  for (I = 0U; I < 64U && I < S.Logged; ++I) {
    if ((S.Log[I].Header & 0x1FU) == 1U && S.Log[I].Count == 1U) {
      CHECK(S.Log[I].Objects[0] == 0x04019032U);
      CHECK(((S.Log[I].Header >> 6) & 3U) == 2U && (S.Log[I].Header & 0x120U) == 0x120U);
    }
  }
  RunUntil(Discovered, 500U);
  CHECK(S.Discovers == 1U && S.SvidsAsked == 1U);
  CHECK(Pd.PartnerId[0] == (0x680005ACU | (1U << 26)) && Pd.PartnerId[2] == 0x12AB0100U);
  CHECK(Pd.Svids == 1U && Pd.Svid[0] == 0xFF01U);
  Run(3000U);
  /* No mode entry, no further traffic, the idle poll in Ready. */
  CHECK(S.EnterModes == 0U && S.Discovers == 1U && Pd.HardResetsSent == 0U && Pd.SoftResets == 0U);
  CHECK(Run(100U) == USB_PD_POLL_IDLE_MS);
  CHECK(S.Vconn == 1 && S.Boost == 1 && S.ErrorRecoveries == 0);

  /* An e-marked cable answers on SOP'. */
  Reset(PartnerSink, 2U, 0);
  S.CableAck = 1;
  StartSource(1, 0U);
  RunUntil(SrcReady, 1000U);
  CHECK(S.CableAsked == 1U && Pd.CableId[0] == 0x18000000U && Pd.CableId[2] == 0x12340000U);
  RunUntil(Discovered, 500U);
  CHECK(S.SvidsAsked == 0U);  /* not modal */
}

/* A sink without PD: no GoodCRC for the capabilities, nCapsCount tries
 * tSourceCapability apart, then Type-C only without a Hard Reset. */
static void
TestNonPdSink(void)
{
  Reset(PartnerSink, 2U, 0);
  S.Ack = 0;
  StartSource(0, 0U);
  Run(USB_PD_CAPS_COUNT * (USB_PD_T_SOURCE_CAP + 10U) + 500U);
  CHECK(Pd.State == UsbPdSrcDisabled);
  CHECK(Pd.CapsSent == USB_PD_CAPS_COUNT + 1U && Pd.HardResetsSent == 0U);
  CHECK(S.CableAsked == 0U && S.RxDetect == USB_PD_RX_HARD_RESET);
  CHECK(S.Boost == 1 && S.ErrorRecoveries == 0 && !Pd.Contract.Valid);
  CHECK(Run(200U) == USB_PD_POLL_IDLE_MS);
  /* A message in Disabled is not answered. */
  S.Sent = 0U;
  Queue(1U, 3U, 0U, 0);
  Run(50U);
  CHECK(S.Sent == 0U && Pd.State == UsbPdSrcDisabled);
  /* A Hard Reset from the partner starts PD again. */
  S.Ack = 1;
  QueueHardReset(1U);
  Run(12U);
  CHECK(Pd.State == UsbPdSrcHardReset && UsbPdHoldsVbus(&Pd));
  RunUntil(SrcReady, 2500U);
  CHECK(Pd.HardResetsReceived == 1U && S.Boost == 1);
}

/* Hard Resets: from the partner in a contract (VBUS and VCONN through
 * vSafe0V and tSrcRecover), and from this port when the sink never asks. */
static void
TestSourceHardReset(void)
{
  uint32_t Off;

  Reset(PartnerSink, 2U, 0);
  StartSource(1, USB_PD_CAN_VCONN_OFF | USB_PD_CAN_VCONN_ON);
  RunUntil(Discovered, 1500U);
  QueueHardReset(1U);
  Run(12U);
  CHECK(Pd.State == UsbPdSrcHardReset && !Pd.Contract.Valid && UsbPdHoldsVbus(&Pd));
  CHECK(S.Boost == 1);  /* tPSHardReset first */
  Run(USB_PD_T_PS_HARD_RESET + 4U);
  CHECK(S.Boost == 0 && S.Vconn == 0 && Pd.State == UsbPdSrcToDefault);
  Off = S.Now;
  while (!S.Boost) {
    Deliver();
    S.Now += UsbPdStep(&Pd, S.Now);
    CHECK(S.Now - Off < 1200U);
  }
  CHECK(S.Now - Off >= USB_PD_T_SRC_RECOVER && S.Vconn == 1);
  CHECK(S.RxDetect == 0U || S.RxDetect == USB_PD_RX_SOP_CABLE);
  RunUntil(SrcReady, 1000U);
  CHECK(S.RxDetect == USB_PD_RX_SOP_CABLE);
  CHECK(Pd.HardResetsReceived == 1U && Pd.Contracts == 2U && S.ErrorRecoveries == 0);

  /* Get_Source_Cap under a contract and no GoodCRC for the answer: a Soft
   * Reset, which fails too, then a Hard Reset (stock
   * pd_process_hw_msg_tx_failed), not the discovery retries. */
  Run(500U);
  S.Ack = 0;
  Queue(1U, 7U, 0U, 0);
  Run(60U);
  CHECK(Pd.SoftResets >= 1U && Pd.HardResetsSent == 1U && Pd.CapsSent < 20U);
  S.Ack = 1;
  RunUntil(SrcReady, 3000U);
  CHECK(Pd.Contract.Valid && S.ErrorRecoveries == 0);

  /* The sink takes the capabilities and never sends a Request:
   * tSenderResponse, then a Hard Reset each round, as stock (the GoodCRC
   * for the capabilities clears the Hard Reset counter). */
  Reset(PartnerSink, 2U, 0);
  S.Request = 0;
  StartSource(0, 0U);
  Run(4000U);
  CHECK(Pd.HardResetsSent >= 3U && S.ErrorRecoveries == 0 && UsbPdActive(&Pd));
  /* Once it stops answering: tNoResponse after each Hard Reset, three Hard
   * Resets in all, then error recovery for a partner that spoke PD. */
  S.Ack = 0;
  Run(25000U);
  CHECK(Pd.HardResetCount == USB_PD_HARD_RESET_COUNT + 1U);
  CHECK(S.ErrorRecoveries == 1 && Pd.State == UsbPdErrorRecovery && Pd.Recoveries == 1U);
  CHECK(((Pd.LastError >> 16) & 0xFFU) == UsbPdErrNoResponse);
  CHECK(Run(50U) == USB_PD_POLL_IDLE_MS);
}

/* Detach in the middle: UsbPdStop leaves the TCPC alone, and a new attach
 * starts from fresh message IDs. */
static void
TestDetachMidNegotiation(void)
{
  unsigned Reads, Writes;

  Reset(PartnerSink, 2U, 0);
  StartSource(0, 0U);
  while (Pd.State != UsbPdSrcWaitRequest) {
    Deliver();
    S.Now += UsbPdStep(&Pd, S.Now);
  }
  UsbPdStop(&Pd);
  Reads = S.Reads;
  Writes = S.Writes;
  CHECK(Run(500U) == USB_PD_POLL_IDLE_MS);
  CHECK(S.Reads == Reads && S.Writes == Writes && !UsbPdActive(&Pd) && !Pd.Contract.Valid);
  /* Attach again. */
  S.Queued = 0U;
  S.RxFull = 0;
  S.Alert = 0U;
  S.NextId = 0U;
  S.LastOurId = -1;
  StartSource(0, 0U);
  RunUntil(SrcReady, 500U);
  CHECK(Pd.Starts == 2U && Pd.Contracts == 1U);

  /* Detach of a sink while waiting for PS_RDY. */
  Reset(PartnerCharger, 2U, 0);
  S.CapsCount = 1U;
  S.Caps[0] = 0x0801912CU;
  StartSink();
  ChargerCaps(30U);
  while (Pd.State != UsbPdSnkTransition) {
    Deliver();
    S.Now += UsbPdStep(&Pd, S.Now);
  }
  UsbPdStop(&Pd);
  Reads = S.Reads;
  Run(200U);
  CHECK(S.Reads == Reads && !Pd.Contract.Valid);
}

/* This port as sink: stock policy over a charger's capabilities, inside the
 * limits, standby power during the transition, Reject and Wait, Hard Reset. */
static void
TestChargerSink(void)
{
  USB_PD_SINK_LIMITS Charger = {5000U, 9000U, 2000U, 18000U};
  uint32_t Inputs;

  Reset(PartnerCharger, 2U, 1);
  S.CapsCount = 4U;
  S.Caps[0] = 0x0801912CU;  /* 5 V 3 A, dual-role etc. */
  S.Caps[1] = 0x0002D0C8U;  /* 9 V 2 A */
  S.Caps[2] = 0x0003C096U;  /* 12 V 1.5 A */
  S.Caps[3] = 0xC1A4215AU;  /* PPS 3.3-21 V 4.5 A */
  StartSink();
  CHECK(S.PowerRole == USB_PD_ROLE_SINK && S.DataRole == USB_PD_ROLE_UFP);
  ChargerCaps(100U);
  RunUntil(SnkReady, 600U);
  CHECK(S.RxDetect == USB_PD_RX_SOP);
  /* Default limits: 5 V 500 mA. */
  CHECK(S.Rdo == 0x1300C832U && S.InputMv == 5000U && S.InputMa == 500U);
  CHECK(Pd.Contract.Pdo == S.Caps[0] && Pd.Contract.PowerRole == USB_PD_ROLE_SINK);
  /* The charger owner's limits: 9 V 2 A, but a PD 3.0 source must show
   * SinkTxOk first. */
  S.SinkTxOk = 0;
  UsbPdSetSinkLimits(&Pd, &Charger);
  Run(300U);
  CHECK(S.Rdo == 0x1300C832U);
  S.SinkTxOk = 1;
  Inputs = S.Inputs;
  Run(25U);
  CHECK(Pd.State == UsbPdSnkSelectCap || Pd.State == UsbPdSnkTransition);
  RunToContract(2U, 600U);
  CHECK(S.Rdo == 0x230320C8U);
  /* Standby (2.5 W at 5 V) while VBUS moves, then the contract. */
  CHECK(S.Inputs == Inputs + 2U && S.InputMv == 9000U && S.InputMa == 2000U);
  CHECK(Pd.Contract.MilliVolts == 9000U && Pd.Contracts == 2U);

  /* Wait: asked again after tSinkRequest. Reject: the contract stays. */
  S.WaitNext = 1;
  ChargerCaps(1U);
  Run(60U);
  CHECK(Pd.State == UsbPdSnkReady && Pd.RetryRequest && Pd.Contract.Valid);
  RunToContract(3U, 400U);
  Run(200U);
  CHECK(!Pd.RetryRequest && Pd.Contracts == 3U);
  S.RejectNext = 1;
  ChargerCaps(1U);
  Run(100U);
  CHECK(Pd.State == UsbPdSnkReady && Pd.Contract.Valid && Pd.Contract.MilliVolts == 9000U);

  /* A Hard Reset from the charger: 500 mA, VBUS through vSafe0V, start over. */
  QueueHardReset(1U);
  S.PartnerVbus = 0;
  S.VbusOffAt = S.Now;
  Run(25U);
  CHECK(Pd.State == UsbPdSnkToDefault && UsbPdHoldsVbus(&Pd));
  CHECK(S.InputMv == 5000U && S.InputMa == 500U && !Pd.Contract.Valid);
  /* The reset keeps the state it came in and the messages before it. */
  CHECK((Pd.HardResetAt & 0xFFFF8000U) == (((uint32_t)UsbPdSnkReady << 24) | 0x18000U));
  CHECK(Pd.HardResetHistory[USB_PD_HISTORY - 1U] != 0U &&
        ((Pd.HardResetHistory[USB_PD_HISTORY - 1U] >> 28) & 7U) != USB_PD_FRAME_HARD_RESET);
  CHECK(((Pd.History[(Pd.HistoryCount - 1U) % USB_PD_HISTORY] >> 28) & 7U) ==
        USB_PD_FRAME_HARD_RESET);
  Run(300U);
  S.PartnerVbus = 1;
  S.NextId = 0U;
  ChargerCaps(50U);
  RunToContract(4U, 800U);
  CHECK(Pd.HardResetsReceived == 1U && S.InputMv == 9000U);

  /* A charger without PD: tSinkWaitCap, three Hard Resets, then Type-C. */
  Reset(PartnerCharger, 2U, 1);
  S.Ack = 0;
  StartSink();
  Run(8000U);
  CHECK(Pd.State == UsbPdSnkDisabled && Pd.HardResetsSent == USB_PD_HARD_RESET_COUNT + 1U);
  CHECK(S.InputMv == 0U && S.InputMa == 0U && S.ErrorRecoveries == 0 && S.RxDetect == 0U);
  /* Later Hard Resets of the run keep the first one's cause. */
  CHECK(Pd.HardResetAt == (((uint32_t)UsbPdSnkWaitCaps << 24) | 0x8001U));
  CHECK(Pd.HardResetError == (((uint32_t)UsbPdSnkWaitCaps << 24) | ((uint32_t)UsbPdErrTimeout << 16)));

  /* PD 2.0 charger: the revision follows it and no SinkTxOk is needed. */
  Reset(PartnerCharger, 1U, 0);
  S.CapsCount = 2U;
  S.Caps[0] = 0x0801912CU;
  S.Caps[1] = 0x0002D0C8U;
  StartSink();
  ChargerCaps(100U);
  RunUntil(SnkReady, 600U);
  CHECK(Pd.Revision == 1U && ((S.Log[(S.Logged - 1U) % 64U].Header >> 6) & 3U) == 1U);
  UsbPdSetSinkLimits(&Pd, &Charger);
  RunToContract(2U, 600U);
  CHECK(S.Rdo == 0x230320C8U);

  /* Capability mismatch rejected once: asked again without the flag. */
  Reset(PartnerCharger, 2U, 1);
  S.CapsCount = 1U;
  S.Caps[0] = 0x08019064U;  /* 5 V 1 A */
  Pd.Limits = Charger;
  StartSink();
  S.RejectNext = 1;
  ChargerCaps(20U);
  Run(100U);
  CHECK((S.Rdo & (1U << 26)) && Pd.State == UsbPdSnkWaitCaps);
  ChargerCaps(1U);
  RunUntil(SnkReady, 600U);
  CHECK(!(S.Rdo & (1U << 26)) && (S.Rdo & 0x3FFU) == ((S.Rdo >> 10) & 0x3FFU) && S.InputMa == 1000U);
}

static int SinkHardReset(void) { return S.HardResets != 0U; }
static int SinkThirdReset(void) { return S.HardResets == 3U; }

/* The sink timers of the stock tcpc_class.ko (tcpc_timer_desc) and what
 * pd_process_evt_snk.c does when they run out. */
static void
TestSinkTimers(void)
{
  uint32_t First, Took;

  /* SINK_WAIT_CAP 772 ms: a charger that offers late is not reset. */
  Reset(PartnerCharger, 2U, 0);
  S.CapsCount = 1U;
  S.Caps[0] = 0x0801912CU;
  StartSink();
  ChargerCaps(740U);
  Took = RunUntil(SnkReady, 900U);
  CHECK(Took >= 740U && !S.HardResets);
  /* PS_TRANSITION 870 ms, from Accept to PS_RDY. */
  S.PsRdyDelay = 840U;
  ChargerCaps(1U);
  RunToContract(2U, 950U);
  CHECK(!S.HardResets && Pd.Contract.Valid);
  S.PsRdyDelay = 1200U;
  ChargerCaps(1U);
  Took = RunUntil(SinkHardReset, 1000U);
  CHECK(Took >= 870U && Took < 900U);

  /* No capabilities: the first Hard Reset comes after 772 ms. A charger that
   * keeps VBUS on gets the next one after HARD_RESET_SAFE0V (685 ms), three
   * in all, and then Type-C power (CONFIG_USB_PD_RETRY_HRESET). */
  Reset(PartnerCharger, 2U, 0);
  S.Ack = 0;
  StartSink();
  Took = RunUntil(SinkHardReset, 900U);
  CHECK(Took >= 772U && Took < 800U);
  First = S.Now;
  Run(2U * (USB_PD_T_HARD_RESET_SAFE0V + USB_PD_T_PS_HARD_RESET) + 40U);
  CHECK(S.HardResets == USB_PD_HARD_RESET_COUNT + 1U && S.Now - First < 1500U);
  Run(800U);
  CHECK(Pd.State == UsbPdSnkDisabled && S.HardResets == USB_PD_HARD_RESET_COUNT + 1U);
  CHECK(!S.ErrorRecoveries && !UsbPdHoldsVbus(&Pd) && S.RxDetect == 0U);

  /* VBUS went away for the Hard Reset and never came back: 1275 ms. */
  Reset(PartnerCharger, 2U, 0);
  StartSink();
  RunUntil(SinkHardReset, 900U);
  Run(1200U);
  CHECK(S.HardResets == 1U && Pd.State == UsbPdSnkToDefault);
  Run(200U);
  CHECK(S.HardResets == 2U);
  /* It does come back and still offers nothing: Type-C power, and reception
   * off (stock pd_report_typec_only_charger). */
  S.PartnerVbus = 1;
  RunUntil(SinkThirdReset, 1500U);
  Run(100U);
  S.PartnerVbus = 1;
  Run(100U);
  CHECK(Pd.State == UsbPdSnkWaitCaps && S.RxDetect == USB_PD_RX_SOP);
  Run(800U);
  CHECK(Pd.State == UsbPdSnkDisabled && S.HardResets == 3U && S.RxDetect == 0U);

  /* A source the driver found on VBUS has spent its capabilities: attach
   * again instead of the first Hard Reset. */
  Reset(PartnerCharger, 2U, 0);
  StartSink();
  Pd.SilentSource = 1U;
  Run(790U);
  CHECK(S.ErrorRecoveries == 1 && !S.HardResets && Pd.State == UsbPdErrorRecovery);
  /* One that does offer is an ordinary source from there on. */
  Reset(PartnerCharger, 2U, 0);
  S.CapsCount = 1U;
  S.Caps[0] = 0x0801912CU;
  StartSink();
  Pd.SilentSource = 1U;
  ChargerCaps(100U);
  RunUntil(SnkReady, 400U);
  CHECK(!Pd.SilentSource && !S.ErrorRecoveries);
}

static void
TestSelectPolicy(void)
{
  USB_PD_SINK_LIMITS Default = USB_PD_DEFAULT_SINK_LIMITS, Charger = {5000U, 9000U, 2000U, 18000U};
  uint32_t Pdos[4], Mv, Ma;

  Pdos[0] = 0x0801912CU;
  Pdos[1] = 0x0002D0C8U;
  Pdos[2] = 0x0003C096U;
  CHECK(UsbPdSelectSource(&Default, Pdos, 3U, &Mv, &Ma) == 0x1300C832U && Mv == 5000U && Ma == 500U);
  CHECK(UsbPdSelectSource(&Charger, Pdos, 3U, &Mv, &Ma) == 0x230320C8U && Mv == 9000U && Ma == 2000U);
  /* 18 W cap: 9 V 3 A is held to 2 A by the sink PDO and the budget. */
  Pdos[1] = 0x0002D12CU;
  CHECK(UsbPdSelectSource(&Charger, Pdos, 2U, &Mv, &Ma) == 0x230320C8U);
  /* A 9 V object below the 5 V power keeps 5 V (MAX_POWER). */
  Pdos[1] = 0x0002D032U;  /* 9 V 0.5 A = 4.5 W against 5 V 2 A = 10 W */
  CHECK(UsbPdSelectSource(&Charger, Pdos, 2U, &Mv, &Ma) == 0x130320C8U && Mv == 5000U);
  /* Mismatch: the source has less than the sink object wants. */
  Pdos[0] = 0x08019064U;
  CHECK(UsbPdSelectSource(&Charger, Pdos, 1U, &Mv, &Ma) == 0x170190C8U && Ma == 1000U);
  /* Variable objects never pair with the fixed sink objects; the first
   * object is the fallback. */
  Pdos[0] = 0x0801912CU;
  Pdos[1] = 0x8B4190C8U;  /* variable 5-9 V 2 A */
  CHECK(((UsbPdSelectSource(&Charger, Pdos, 2U, &Mv, &Ma) >> 28) & 7U) == 1U);
  /* Battery object at 5 V: power in 250 mW units. */
  Pdos[0] = 0x4641900AU;  /* battery 5-5 V 2.5 W */
  CHECK(UsbPdSelectSource(&Charger, Pdos, 1U, &Mv, &Ma) == (0x17000000U | (10U << 10) | 40U));
  /* Augmented first object: no request. */
  Pdos[0] = 0xC1A4215AU;
  CHECK(UsbPdSelectSource(&Charger, Pdos, 1U, &Mv, &Ma) == 0U);
  CHECK(UsbPdSelectSource(&Charger, Pdos, 0U, &Mv, &Ma) == 0U);
}

/* Swaps from the partner, Soft_Reset, unexpected messages, revision sync. */
static void
TestSwapsAndResets(void)
{
  unsigned Rejects;
  unsigned PsRdys;
  uint32_t VconnOnAt;

  Reset(PartnerSink, 2U, 0);
  StartSource(1, USB_PD_CAN_VCONN_OFF | USB_PD_CAN_VCONN_ON);
  RunUntil(Discovered, 1500U);
  /* VCONN_Swap: the partner takes VCONN. */
  Queue(1U, 11U, 0U, 0);
  Run(25U);
  CHECK(S.Accepts == 2U && Pd.State == UsbPdVconnSwap && S.Vconn == 1);
  Queue(1U, 6U, 0U, 0);
  Run(25U);
  CHECK(S.Vconn == 0 && Pd.VconnOn == 0U && S.RxDetect == USB_PD_RX_SOP && Pd.State == UsbPdSrcReady);
  /* And back: VCONN on, then PS_RDY. */
  PsRdys = S.PsRdys;
  Queue(1U, 11U, 0U, 0);
  Run(USB_PD_T_VCONN_STABLE - 10U);
  CHECK(S.Vconn == 1 && Pd.VconnOn == 1U && S.PsRdys == PsRdys && Pd.State == UsbPdVconnSwap);
  VconnOnAt = S.VconnOnAt;
  Run(25U);
  CHECK(S.Vconn == 1 && Pd.VconnOn == 1U && S.PsRdys == PsRdys + 1U && Pd.State == UsbPdSrcReady);
  CHECK((uint32_t)(S.LastPsRdyAt - VconnOnAt) >= USB_PD_T_VCONN_STABLE);
  CHECK(Pd.Swaps == 2U);
  /* DR_Swap and PR_Swap: this port cannot, so Reject. */
  Rejects = S.Rejects;
  Queue(1U, 9U, 0U, 0);
  Queue(15U, 10U, 0U, 0);
  Run(40U);
  CHECK(S.Rejects == Rejects + 2U && Pd.DataRole == USB_PD_ROLE_DFP && Pd.PowerRole == USB_PD_ROLE_SOURCE);
  /* VCONN_Swap without the VCONN supply: Reject. */
  Pd.Caps = 0U;
  Queue(1U, 11U, 0U, 0);
  Run(25U);
  CHECK(S.Rejects == Rejects + 3U && S.Vconn == 1);
  /* Soft_Reset from the partner: Accept, capabilities again. */
  Queue(1U, 13U, 0U, 0);
  S.NextId = 0U;
  S.Queue[S.Queued - 1U].Header = (uint16_t)(13U | (2U << 6));
  S.NextId = 1U;
  S.LastOurId = -1;
  RunToContract(2U, 300U);
  CHECK(S.CapsSeen == 2U && Pd.Contracts == 2U && Pd.SoftResets == 1U);
  /* An Accept nobody asked for: this port sends Soft_Reset. */
  Queue(1U, 3U, 0U, 0);
  Run(25U);
  CHECK(Pd.SoftResets == 2U && Logged((uint16_t)(13U | (2U << 6) | (1U << 5) | (1U << 8))));
  RunToContract(3U, 300U);
  CHECK(S.CapsSeen == 3U);
  /* A repeated MessageID is dropped (its GoodCRC already went out). */
  Queue(1U, 8U, 0U, 0);
  Run(25U);
  CHECK(S.Last.Header & 0x7000U);  /* Sink_Capabilities answered */
  S.Sent = 0U;
  S.NextId = (uint8_t)((S.NextId - 1U) & 7U);
  Queue(1U, 8U, 0U, 0);
  Run(25U);
  CHECK(S.Sent == 0U);

  /* PR_Swap where the port can: VBUS off, Rd, PS_RDY, the new source's
   * PS_RDY, then the capabilities from it. */
  Reset(PartnerSink, 2U, 0);
  StartSource(0, USB_PD_CAN_PR_SWAP);
  RunUntil(SrcReady, 500U);
  /* DRP, fixed 5 V / 500 mA, and no dual-role data claim on the host-only path. */
  CHECK(LoggedSourcePdo(0x24019032U));
  Queue(1U, 10U, 0U, 0);
  Run(25U);
  CHECK(Pd.State == UsbPdPrsSrcOff && UsbPdHoldsVbus(&Pd));
  PsRdys = S.PsRdys;
  Run(USB_PD_T_SRC_TRANSITION + 5U);
  CHECK(S.Boost == 0 && S.PresentCalls == 0 && S.PsRdys == PsRdys);
  Run(25U);
  CHECK(S.Boost == 0 && S.Presented == USB_PD_ROLE_SINK && S.PowerRole == USB_PD_ROLE_SINK);
  CHECK(S.DataRole == USB_PD_ROLE_DFP && S.PresentCalls == 1 && S.PsRdys == PsRdys + 1U);
  CHECK(S.PresentedAt - S.VbusOffAt >= 20U && S.LastPsRdyOrder > S.PresentOrder);
  CHECK(((S.Last.Header >> 8) & 1U) == USB_PD_ROLE_SINK &&
        ((S.Last.Header >> 5) & 1U) == USB_PD_ROLE_DFP);
  Run(10U);
  CHECK(Pd.State == UsbPdPrsSrcOff && !Pd.Contract.Valid);
  S.Kind = PartnerCharger;
  S.PartnerVbus = 1;
  Queue(5U, 6U, 0U, 0);
  /* Both sides start the protocol over in their Startup states. */
  S.NextId = 0U;
  S.LastOurId = -1;
  S.CapsCount = 1U;
  S.Caps[0] = 0x0801912CU;
  ChargerCaps(30U);
  S.Rdo = 0U;
  RunUntil(SnkReady, 600U);
  CHECK(S.Rdo == 0x1300C832U && Pd.Contract.PowerRole == USB_PD_ROLE_SINK && Pd.Swaps == 1U);

  /* PR_Swap as sink: stop drawing, the source's PS_RDY, Rp and VBUS. */
  Reset(PartnerCharger, 2U, 1);
  S.SinkTxOk = 1;
  S.CapsCount = 1U;
  S.Caps[0] = 0x2801912CU;
  StartSink();
  Pd.Caps = USB_PD_CAN_PR_SWAP;
  ChargerCaps(20U);
  RunUntil(SnkReady, 600U);
  PsRdys = S.PsRdys;
  Queue(1U, 10U, 0U, 0);
  Run(25U);
  CHECK(Pd.State == UsbPdPrsSnkWaitOff && S.InputMv == 5000U && S.InputMa == 0U);
  CHECK(S.PsRdys == PsRdys);
  Queue(1U, 6U, 0U, 0);
  Run(10U);
  CHECK(S.Boost == 0 && S.PresentCalls == 0U && S.PsRdys == PsRdys);
  S.PartnerVbus = 0;
  S.VbusOffAt = S.Now;
  S.WaitForRd = 1;
  Run(30U);
  CHECK(S.Boost == 0 && S.PresentCalls == 1U && S.PsRdys == PsRdys);
  S.WaitForRd = 0;
  Run(10U);
  CHECK(S.Boost == 1 && S.Presented == USB_PD_ROLE_SOURCE);
  CHECK(S.PresentCalls == 1 && S.PresentedAt - S.VbusOffAt >= 20U &&
        S.PsRdys == PsRdys + 1U && S.LastPsRdyOrder > S.PresentOrder);
  CHECK(((S.Last.Header >> 8) & 1U) == USB_PD_ROLE_SOURCE &&
        ((S.Last.Header >> 5) & 1U) == USB_PD_ROLE_UFP);
  S.Kind = PartnerSink;
  S.NextId = 0U;
  S.LastOurId = -1;
  S.Rdo = 0x1300C832U;
  RunUntil(SrcReady, 600U);
  CHECK(S.PowerRole == USB_PD_ROLE_SOURCE && S.DataRole == USB_PD_ROLE_UFP && S.InputMv == 0U);
  CHECK(LoggedSourcePdo(0x24019032U));
  /* A PD 3.0 source shows SinkTxOk in Ready. */
  CHECK(S.SinkTxShown == 1);

  /* DR_Swap to DFP as sink where the port can: discovery follows. */
  Reset(PartnerCharger, 2U, 1);
  S.SinkTxOk = 1;
  S.CapsCount = 1U;
  S.Caps[0] = 0x0801912CU;
  StartSink();
  Pd.Caps = USB_PD_CAN_DR_TO_DFP;
  ChargerCaps(20U);
  RunUntil(SnkReady, 600U);
  Queue(1U, 9U, 0U, 0);
  Run(100U);
  CHECK(S.DataRole == USB_PD_ROLE_DFP && Pd.DataRole == USB_PD_ROLE_DFP && S.Discovers == 1U);
  Queue(1U, 9U, 0U, 0);
  Run(25U);
  CHECK(S.Rejects == 1U && Pd.DataRole == USB_PD_ROLE_DFP);
}

static void
StartDataSink(uint8_t Rev)
{
  Reset(PartnerCharger, Rev, 1);
  S.CapsCount = 1U;
  S.Caps[0] = 0x2601912CU;
  StartSink();
  Pd.Caps = USB_PD_CAN_DR_TO_DFP | USB_PD_CAN_DR_TO_UFP;
  ChargerCaps(20U);
  RunUntil(SnkReady, 600U);
  CHECK(UsbPdSinkHasData(&Pd));
}

static int
DataSwapSent(void)
{
  return Pd.State == UsbPdSendRoleSwap && Pd.Entered && (S.Last.Header & 0x1FU) == 9U;
}

static void
TestLocalDataSwap(void)
{
  static const uint8_t Refusals[] = {0, 4, 12, 16}; /* silence, Reject, Wait, Not_Supported */
  unsigned Inputs, Transmits, I;
  USB_PD_CONTRACT Contract;

  StartDataSink(2U);
  Inputs = S.Inputs;
  Transmits = S.Sent;
  Contract = Pd.Contract;
  S.SinkTxOk = 0;
  CHECK(UsbPdRequestRoleSwap(&Pd, UsbPdDataRoleSwap, USB_PD_ROLE_DFP, S.Now));
  CHECK(!UsbPdRequestRoleSwap(&Pd, UsbPdDataRoleSwap, USB_PD_ROLE_DFP, S.Now));
  Run(100U);
  CHECK(Pd.SwapResult == UsbPdSwapPending && S.Sent == Transmits && S.DataRole == USB_PD_ROLE_UFP);
  S.SinkTxOk = 1;
  RunUntil(DataSwapSent, 50U);
  CHECK(S.DataRole == USB_PD_ROLE_UFP && Pd.SwapResult == UsbPdSwapPending);
  Queue(1U, 3U, 0U, 0);
  Run(12U);
  CHECK(Pd.SwapResult == UsbPdSwapSucceeded && Pd.State == UsbPdSnkReady &&
        Pd.DataRole == USB_PD_ROLE_DFP && S.DataRole == USB_PD_ROLE_DFP);
  CHECK(!memcmp(&Contract, &Pd.Contract, sizeof(Contract)) && S.Inputs == Inputs &&
        !S.PresentCalls && !S.Boost && S.PowerRole == USB_PD_ROLE_SINK);
  Queue(1U, 9U, 0U, 0); /* a partner may not undo the Windows-selected role */
  Run(12U);
  CHECK(S.Rejects == 1U && Pd.DataRole == USB_PD_ROLE_DFP);
  CHECK(UsbPdRequestRoleSwap(&Pd, UsbPdDataRoleSwap, USB_PD_ROLE_UFP, S.Now));
  RunUntil(DataSwapSent, 50U);
  Queue(1U, 3U, 0U, 0);
  S.Queue[S.Queued - 1U].Header &= (uint16_t)~(1U << 5); /* peer is now UFP */
  Run(12U);
  CHECK(Pd.SwapResult == UsbPdSwapSucceeded && Pd.DataRole == USB_PD_ROLE_UFP &&
        Pd.Swaps == 2U && S.Inputs == Inputs && !S.Boost);

  for (I = 0U; I < sizeof(Refusals); ++I) {
    StartDataSink(I == 1U ? 1U : 2U);
    S.SinkTxOk = 1;
    Contract = Pd.Contract;
    CHECK(UsbPdRequestRoleSwap(&Pd, UsbPdDataRoleSwap, USB_PD_ROLE_DFP, S.Now));
    RunUntil(DataSwapSent, 50U);
    if (Refusals[I]) Queue(1U, Refusals[I], 0U, 0);
    Run(75U);
    CHECK(Pd.SwapResult == UsbPdSwapFailed && Pd.DataRole == USB_PD_ROLE_UFP &&
          Pd.State == UsbPdSnkReady && Pd.Swaps == 0U && !S.HardResets);
    CHECK(!memcmp(&Contract, &Pd.Contract, sizeof(Contract)));
  }

  StartDataSink(2U);
  Transmits = S.Sent;
  CHECK(UsbPdRequestRoleSwap(&Pd, UsbPdDataRoleSwap, USB_PD_ROLE_DFP, S.Now));
  Run(USB_PD_T_ROLE_SWAP_QUEUE + 15U);
  CHECK(Pd.SwapResult == UsbPdSwapFailed && S.Sent == Transmits && Pd.Contract.Valid);
  CHECK(UsbPdRequestRoleSwap(&Pd, UsbPdDataRoleSwap, USB_PD_ROLE_DFP, S.Now));
  UsbPdStop(&Pd);
  CHECK(Pd.SwapResult == UsbPdSwapFailed && Pd.State == UsbPdOff);
  StartSink();
  CHECK(Pd.SwapResult == UsbPdSwapIdle && !Pd.DataRoleFixed);

  StartDataSink(2U);
  S.SinkTxOk = 1;
  CHECK(UsbPdRequestRoleSwap(&Pd, UsbPdDataRoleSwap, USB_PD_ROLE_DFP, S.Now));
  RunUntil(DataSwapSent, 50U);
  QueueHardReset(1U);
  Run(12U);
  CHECK(Pd.SwapResult == UsbPdSwapFailed && Pd.State == UsbPdSnkToDefault &&
        Pd.DataRole == USB_PD_ROLE_UFP);

  StartDataSink(2U);
  S.SinkTxOk = 1;
  CHECK(UsbPdRequestRoleSwap(&Pd, UsbPdDataRoleSwap, USB_PD_ROLE_DFP, S.Now));
  RunUntil(DataSwapSent, 50U);
  S.FailSetRoles = 1;
  Queue(1U, 3U, 0U, 0);
  Run(12U);
  CHECK(Pd.SwapResult == UsbPdSwapFailed && Pd.State == UsbPdErrorRecovery &&
        Pd.DataRole == USB_PD_ROLE_UFP && S.ErrorRecoveries == 1);
}

static int
PowerSwapSent(void)
{
  return Pd.State == UsbPdSendRoleSwap && Pd.Entered && (S.Last.Header & 0x1FU) == 10U;
}

static void
StartPowerSource(void)
{
  Reset(PartnerSink, 2U, 1);
  StartSource(0, USB_PD_CAN_PR_SWAP);
  RunUntil(Discovered, 1500U);
  CHECK(S.SinkTxShown == 1 && Pd.Contract.Valid && S.Boost);
}

static void
TestLocalPowerSwap(void)
{
  static const uint8_t Refusals[] = {0, 4, 12, 16}; /* silence, Reject, Wait, Not_Supported */
  unsigned PsRdys, InputChanges, Transmits, I;

  StartDataSink(2U);
  Pd.Caps |= USB_PD_CAN_PR_SWAP;
  InputChanges = S.Inputs;
  Transmits = S.Sent;
  CHECK(UsbPdRequestRoleSwap(&Pd, UsbPdPowerRoleSwap, USB_PD_ROLE_SOURCE, S.Now));
  CHECK(!UsbPdRequestRoleSwap(&Pd, UsbPdDataRoleSwap, USB_PD_ROLE_DFP, S.Now));
  Run(25U);
  CHECK(S.Sent == Transmits && Pd.SwapResult == UsbPdSwapPending && S.Inputs == InputChanges);
  S.SinkTxOk = 1;
  RunUntil(PowerSwapSent, 50U);
  CHECK(!S.Boost && S.Inputs == InputChanges && Pd.Contract.Valid);
  Queue(1U, 3U, 0U, 0);
  Run(12U);
  CHECK(Pd.State == UsbPdPrsSnkWaitOff && !Pd.Contract.Valid && S.InputMa == 0U &&
        Pd.SwapResult == UsbPdSwapPending && !S.Boost);
  PsRdys = S.PsRdys;
  Queue(1U, 6U, 0U, 0); /* The old source says it is done while VBUS is still high. */
  Run(20U);
  CHECK(Pd.State == UsbPdPrsSnkOn && !S.Boost && !S.PresentCalls && S.PsRdys == PsRdys);
  S.PartnerVbus = 0;
  S.VbusOffAt = S.Now;
  S.WaitForRd = 1;
  Run(30U);
  CHECK(!S.Boost && S.PresentCalls == 1U && S.PsRdys == PsRdys);
  S.WaitForRd = 0;
  Run(12U);
  CHECK(Pd.SwapResult == UsbPdSwapSucceeded && S.Boost && !S.PartnerVbus &&
        S.PowerRole == USB_PD_ROLE_SOURCE && S.DataRole == USB_PD_ROLE_UFP);
  CHECK(S.PresentedAt - S.VbusOffAt >= 20U && S.PsRdys == PsRdys + 1U &&
        S.LastPsRdyOrder > S.PresentOrder && Pd.Swaps == 1U);
  S.Kind = PartnerSink;
  S.NextId = 0U;
  S.LastOurId = -1;
  S.Rdo = 0x1300C832U;
  RunUntil(SrcReady, 600U);
  Queue(1U, 10U, 0U, 0); /* the OS-selected power role persists */
  Run(18U);
  CHECK(S.Rejects == 1U && S.Boost && Pd.PowerRoleFixed);

  StartPowerSource();
  uint32_t Queued = S.Now;
  CHECK(UsbPdRequestRoleSwap(&Pd, UsbPdPowerRoleSwap, USB_PD_ROLE_SINK, S.Now));
  RunUntil(PowerSwapSent, 80U);
  CHECK(S.Last.At - Queued >= USB_PD_T_SINK_TX && !S.SinkTxShown && S.Boost);
  Queue(1U, 3U, 0U, 0);
  Run(72U);
  CHECK(Pd.State == UsbPdPrsSrcOff && S.PresentCalls == 1U && !S.Boost &&
        Pd.SwapResult == UsbPdSwapPending && S.DataRole == USB_PD_ROLE_DFP);
  S.Kind = PartnerCharger;
  Queue(1U, 6U, 0U, 0);
  Run(20U);
  CHECK(Pd.SwapResult == UsbPdSwapPending); /* PS_RDY alone is insufficient */
  S.PartnerVbus = 1;
  Run(12U);
  CHECK(Pd.SwapResult == UsbPdSwapSucceeded && Pd.State == UsbPdSnkWaitCaps &&
        Pd.Swaps == 1U && S.PowerRole == USB_PD_ROLE_SINK &&
        S.DataRole == USB_PD_ROLE_DFP && !S.Boost);

  for (I = 0; I < sizeof(Refusals); ++I) {
    StartPowerSource();
    PsRdys = S.PsRdys;
    CHECK(UsbPdRequestRoleSwap(&Pd, UsbPdPowerRoleSwap, USB_PD_ROLE_SINK, S.Now));
    RunUntil(PowerSwapSent, 80U);
    if (Refusals[I]) Queue(1U, Refusals[I], 0U, 0);
    Run(65U);
    CHECK(Pd.SwapResult == UsbPdSwapFailed && S.Boost && S.SinkTxShown &&
          Pd.Contract.Valid && !S.PresentCalls && S.PsRdys == PsRdys &&
          Pd.PowerRole == USB_PD_ROLE_SOURCE && Pd.Swaps == 0U);
  }

  StartPowerSource();
  PsRdys = S.PsRdys;
  CHECK(UsbPdRequestRoleSwap(&Pd, UsbPdPowerRoleSwap, USB_PD_ROLE_SINK, S.Now));
  RunUntil(PowerSwapSent, 80U);
  S.PartnerVbus = 1; /* a stuck rail after BAT0 disables its boost */
  Queue(1U, 3U, 0U, 0);
  Run(USB_PD_T_SRC_TRANSITION + USB_PD_T_SAFE0V + 20U);
  CHECK(Pd.SwapResult == UsbPdSwapFailed && Pd.State == UsbPdErrorRecovery &&
        !S.Boost && !S.PresentCalls && S.PsRdys == PsRdys);

  StartPowerSource();
  CHECK(UsbPdRequestRoleSwap(&Pd, UsbPdPowerRoleSwap, USB_PD_ROLE_SINK, S.Now));
  RunUntil(PowerSwapSent, 80U);
  Queue(1U, 3U, 0U, 0);
  Run(72U);
  S.Kind = PartnerCharger;
  Queue(1U, 6U, 0U, 0); /* the new source never raises VBUS */
  Run(USB_PD_T_PS_SOURCE_ON + 20U);
  CHECK(Pd.SwapResult == UsbPdSwapFailed && Pd.State == UsbPdErrorRecovery && !S.Boost);

  StartDataSink(2U);
  Pd.Caps |= USB_PD_CAN_PR_SWAP;
  S.SinkTxOk = 1;
  CHECK(UsbPdRequestRoleSwap(&Pd, UsbPdPowerRoleSwap, USB_PD_ROLE_SOURCE, S.Now));
  RunUntil(PowerSwapSent, 50U);
  Queue(1U, 3U, 0U, 0);
  Run(12U);
  CHECK(Pd.State == UsbPdPrsSnkWaitOff);
  S.FailReads = 2000U;
  Run(USB_PD_T_PS_SOURCE_OFF + USB_PD_T_PS_SOURCE_ON + 40U);
  CHECK(Pd.SwapResult == UsbPdSwapFailed && Pd.State == UsbPdErrorRecovery && !S.Boost);

  StartDataSink(2U);
  Pd.Caps |= USB_PD_CAN_PR_SWAP;
  CHECK(UsbPdRequestRoleSwap(&Pd, UsbPdPowerRoleSwap, USB_PD_ROLE_SOURCE, S.Now));
  UsbPdStop(&Pd);
  CHECK(Pd.SwapResult == UsbPdSwapFailed && !S.Boost);
}

static void
StepTo(USB_PD_STATE State)
{
  while (Pd.State != State) {
    Deliver();
    S.Now += UsbPdStep(&Pd, S.Now);
    CHECK(S.Now < 100000U);
  }
}

/* A message that fails or is discarded (stock pd_process_tx_failed_discard):
 * a Soft Reset, a Hard Reset for the Accept of a Soft_Reset, and nothing for
 * the answer to a structured VDM. VBUS stays on for a Soft Reset. */
static void
TestDiscards(void)
{
  unsigned I;

  /* The Request of a sink in a contract: discarded by the TCPC, by a repeat
   * of the capabilities (our GoodCRC was lost), by another message. */
  for (I = 0U; I < 3U; ++I) {
    StartDataSink(2U);
    ChargerCaps(1U);
    if (I == 0U) S.DiscardNext = 1;
    else S.Silent = 1;
    StepTo(UsbPdSnkSelectCap);
    S.Silent = 0;
    if (I == 1U) {
      S.NextId = (uint8_t)((S.NextId - 1U) & 7U);
      ChargerCaps(1U);
    } else if (I == 2U) {
      Queue(1U, 8U, 0U, 0);
    }
    RunToContract(2U, 300U);
    CHECK(S.SoftResets == 1U && Pd.SoftResets == 1U && !S.HardResets && Pd.TxDiscarded == 1U);
    Run(300U);
    CHECK(Pd.State == UsbPdSnkReady && Pd.Contracts == 2U && S.SoftResets == 1U && !S.HardResets);
  }

  /* As a source: an answer from Ready, the Accept of a Request, PS_RDY. */
  for (I = 0U; I < 3U; ++I) {
    StartPowerSource();
    Queue(1U, 8U, 0U, 0);
    if (I == 0U) {
      S.DiscardNext = 1;
      Run(20U);
      CHECK(S.SoftResets == 1U && !S.DiscardNext);
    } else {
      Run(20U);
      Queue(1U, 7U, 0U, 0);
      StepTo(I == 1U ? UsbPdSrcWaitRequest : UsbPdSrcTransition);
      S.DiscardNext = 1;
    }
    RunToContract(2U, 400U);
    CHECK(S.SoftResets == 1U && !S.HardResets && S.Boost && S.VbusOffAt == 0U && !S.DiscardNext);
  }

  /* A swap request: the swap fails and the contract is made again. */
  StartDataSink(2U);
  S.SinkTxOk = 1;
  S.DiscardNext = 1;
  CHECK(UsbPdRequestRoleSwap(&Pd, UsbPdDataRoleSwap, USB_PD_ROLE_DFP, S.Now));
  RunToContract(2U, 300U);
  CHECK(Pd.SwapResult == UsbPdSwapFailed && Pd.DataRole == USB_PD_ROLE_UFP &&
        S.SoftResets == 1U && !S.HardResets);

  /* The Accept of a Soft_Reset. */
  StartPowerSource();
  S.NextId = 0U;
  S.LastOurId = -1;
  S.DiscardNext = 1;
  Queue(1U, 13U, 0U, 0);
  Run(20U);
  CHECK(S.HardResets == 1U && !S.SoftResets && !S.DiscardNext);
  RunUntil(SrcReady, 3000U);

  /* The answer to Discover Identity. */
  StartPowerSource();
  {
    uint32_t Vdm = 0xFF008001U | (1U << 13);

    S.DiscardNext = 1;
    Queue(1U, 15U, 1U, &Vdm);
    Run(100U);
    CHECK(!S.DiscardNext && Pd.State == UsbPdSrcReady && !S.SoftResets && !S.HardResets &&
          Pd.Contract.Valid && Pd.TxDiscarded == 1U);
  }

  /* The partner's Soft_Reset voids an answer that still waits: it gets its
   * Accept and no Soft_Reset from this port. */
  StartPowerSource();
  S.Silent = 1;
  Queue(1U, 8U, 0U, 0);
  Run(12U);
  CHECK(Pd.Reply == UsbPdReplyMessage && Pd.TxPending);
  S.Silent = 0;
  S.NextId = 0U;
  S.LastOurId = -1;
  I = S.Accepts;
  Queue(0U, 13U, 0U, 0);
  RunToContract(2U, 400U);
  CHECK(S.Accepts == I + 2U && !S.SoftResets && !S.HardResets && Pd.SoftResets == 1U);
}

/* PD 3.0 requests answered from the stock data; PD 2.0 gets Reject. */
static void
TestPd3Requests(void)
{
  uint8_t Ref[2] = {0, 0};
  uint32_t Bist;

  Reset(PartnerSink, 2U, 1);
  StartSource(0, 0U);
  RunUntil(Discovered, 1500U);
  CHECK(S.SinkTxShown == 1 && S.SetSinkTxCalls >= 3);  /* NG before discovery */
  Queue(1U, 17U, 0U, 0);
  Run(25U);
  CHECK((S.Last.Header & 0x801FU) == 0x8001U && S.Last.Count == 7U);
  CHECK((S.Last.Objects[0] & 0x1FFU) == 24U && (S.Last.Objects[0] >> 16) == 0x29CFU);
  CHECK(S.Last.Objects[6] == 0x00000200U);
  Queue(1U, 18U, 0U, 0);
  Run(25U);
  CHECK((S.Last.Header & 0x801FU) == 0x8002U && (S.Last.Objects[0] & 0x1FFU) == 6U);
  QueueExtended(1U, 6U, 2U, Ref);
  Run(25U);
  CHECK((S.Last.Header & 0x801FU) == 0x8007U && (S.Last.Objects[0] >> 16) == 0x2E99U &&
        S.Last.Objects[1] == 0x79480311U);  /* PID 0x0311, "Hy" */
  QueueExtended(1U, 3U, 1U, Ref);
  Run(25U);
  CHECK((S.Last.Header & 0x801FU) == 0x8005U && (S.Last.Objects[1] & 0xFFFFU) == 0x0311U &&
        (S.Last.Objects[1] >> 16) == USB_PD_STOCK_BATTERY_DESIGN_CAP);
  QueueExtended(1U, 4U, 1U, Ref);
  Run(25U);
  CHECK((S.Last.Header & 0x801FU) == 5U && S.Last.Objects[0] == 0xFFFF0200U);
  Queue(1U, 20U, 0U, 0);  /* Get_PPS_Status */
  Run(25U);
  CHECK((S.Last.Header & 0x1FU) == 16U && (S.Last.Header & 0x7000U) == 0U);
  Queue(1U, 21U, 0U, 0);  /* Get_Country_Codes */
  Run(25U);
  CHECK((S.Last.Header & 0x801FU) == 0x800EU && (S.Last.Objects[0] & 0x1FFU) == 2U);
  {
    uint32_t Vdm = 0xFF008001U | (1U << 13);  /* Discover Identity to this port */

    Queue(1U, 15U, 1U, &Vdm);
    Run(25U);
    CHECK(S.Last.Count == 4U && S.Last.Objects[0] == (0xFF008041U | (1U << 13)) &&
          S.Last.Objects[1] == USB_PD_STOCK_ID_HEADER && S.Last.Objects[3] == USB_PD_STOCK_PRODUCT);
    Vdm = 0xFF008002U | (1U << 13);
    Queue(1U, 15U, 1U, &Vdm);
    Run(25U);
    CHECK(S.Last.Count == 1U && ((S.Last.Objects[0] >> 6) & 3U) == 2U);
  }
  /* BIST carrier mode at vSafe5V; test data until a Hard Reset. */
  Bist = 0x50000000U;
  Queue(1U, 3U, 1U, &Bist);
  Run(25U);
  CHECK(S.Bist == 1U && Pd.State == UsbPdSrcReady);
  Bist = 0x80000000U;
  Queue(1U, 3U, 1U, &Bist);
  Run(25U);
  CHECK(Pd.State == UsbPdBistTestData);
  S.Sent = 0U;
  Queue(1U, 7U, 0U, 0);
  Run(30U);
  CHECK(S.Sent == 0U && Pd.State == UsbPdBistTestData);
  QueueHardReset(1U);
  RunUntil(SrcReady, 2500U);

  /* PD 2.0 partner: the revision follows and Reject stands in for
   * Not_Supported. */
  Reset(PartnerSink, 1U, 1);
  StartSource(0, 0U);
  RunUntil(SrcReady, 500U);
  CHECK(Pd.Revision == 1U && Pd.Contract.Revision == 1U);
  /* Rp 3.0 A with the contract, as stock, and no SinkTxNG for PD 2.0. */
  Run(200U);
  CHECK(S.SinkTxShown == 1 && S.SetSinkTxCalls == 1);
  Queue(1U, 17U, 0U, 0);
  Run(25U);
  CHECK(S.Rejects == 1U && ((S.Log[(S.Logged - 1U) % 64U].Header >> 6) & 3U) == 1U);
}

/* Register failures are counted and every wait still ends. */
static void
TestIoErrors(void)
{
  Reset(PartnerSink, 2U, 0);
  StartSource(0, 0U);
  S.FailReads = 5U;
  RunUntil(SrcReady, 600U);
  CHECK(Pd.IoErrors == 5U);
  /* A TCPC that never reports a transmit result: tTxResult, then the
   * capabilities again tSourceCapability later. */
  Reset(PartnerSink, 2U, 0);
  S.Silent = 1;
  StartSource(0, 0U);
  Run(USB_PD_T_SOURCE_CAP * 3U);
  CHECK(Pd.TxFailed >= 2U && Pd.State == UsbPdSrcSendCaps && Pd.CapsSent >= 3U);
}

static void
TestRxBuffer(void)
{
  const uint32_t Vdm = 0xFF008001U;
  Reset(PartnerSink, 2U, 1);
  StartSource(0, 0U);
  RunUntil(SrcReady, 500U);
  Queue(0U, 15U, 1U, &Vdm);
  Deliver();
  S.Alert |= ALERT_CC;
  S.FailRxData = 1;
  (void)UsbPdStep(&Pd, S.Now);
  CHECK(Pd.IoErrors == 1 && S.RxFull && (S.Alert & ALERT_RX));
  S.OverflowDuringRead = 1;
  (void)UsbPdStep(&Pd, S.Now + 1);
  CHECK(!S.RxFull && (S.Alert & ALERT_CC) && !(S.Alert & (ALERT_RX | ALERT_OVERFLOW)));
}

int
main(void)
{
  TestSelectPolicy();
  TestRxBuffer();
  TestAmaSource();
  TestNonPdSink();
  TestSourceHardReset();
  TestDetachMidNegotiation();
  TestChargerSink();
  TestSinkTimers();
  TestSwapsAndResets();
  TestLocalDataSwap();
  TestLocalPowerSwap();
  TestDiscards();
  TestPd3Requests();
  TestIoErrors();
  printf("USB PD engine: %u checks passed (alternate mode adapter, sinks without PD, "
         "chargers, Hard Resets, detach, swaps, PD 3.0 requests)\n", Checks);
  return 0;
}
