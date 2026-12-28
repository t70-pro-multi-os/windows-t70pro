/* SPDX-License-Identifier: GPL-2.0-only */
/* Modem start routine; see MdBoot.h. */
#include "MdBoot.h"
#include <string.h>

#define HEADER_BYTES 16U

void MtkMdBootInitialize(MTK_MD_BOOT *Boot, uint32_t QueryBytes) {
  if (!Boot) return;
  memset(Boot, 0, sizeof(*Boot));
  Boot->State = MtkMdBootGated;
  Boot->QueryBytes = QueryBytes;
}

static void Enter(MTK_MD_BOOT *Boot, const MTK_MD_BOOT_OPS *Ops, MTK_MD_BOOT_STATE State,
                  uint32_t Detail) {
  Boot->State = State;
  if (Ops->Stage) Ops->Stage(Ops->Context, State, Detail);
}

static MTK_MD_BOOT_RESULT WaitReady(MTK_MD_BOOT *Boot, const MTK_MD_BOOT_OPS *Ops) {
  const uint64_t Start = Ops->NowMs(Ops->Context);
  for (;;) {
    MTK_MD_EVENT Event;
    const int Got = Ops->NextEvent(Ops->Context, &Event);
    const uint64_t Now = Ops->NowMs(Ops->Context);
    const uint64_t Elapsed = Now - Start;
    Boot->WaitMs = (uint32_t)Elapsed;
    if (Boot->Hs1Got && Ops->LastBootReply) {
      const uint64_t Reply = Ops->LastBootReply(Ops->Context);
      if (Reply > Start && Reply <= Now)
        Boot->LastReplyMs = (uint32_t)(Reply - Start);
    }
    if (Got) {
      switch (Event.Id) {
      case MtkMdEventHs1:
        Boot->Hs1Got = 1;
        Boot->Hs1Bytes = Event.Bytes;
        Boot->Hs1Ms = Boot->WaitMs;
        Enter(Boot, Ops, MtkMdBootWaitHs2, Event.Bytes);
        /* fsm_routine_start logs the send result and still waits for HS2,
         * an early exception, or the shared boot timeout. */
        Boot->RuntimeStatus = Ops->SendRuntime(Ops->Context, Event.Data, Event.Bytes,
            Event.Data && Event.Bytes == HEADER_BYTES + Boot->QueryBytes);
        break;
      case MtkMdEventHs2:
        /* fsm_broadcast_state ignores READY unless HS2 is awaited. */
        if (Boot->Hs1Got) return MtkMdBootOk;
        Boot->IgnoredHs2++;
        break;
      case MtkMdEventException:
        return MtkMdBootEarlyException;
      case MtkMdEventWatchdog:
        return MtkMdBootWatchdog;
      case MtkMdEventStop:
        return MtkMdBootStopped;
      default:
        break;
      }
    }
    if (Elapsed >= MTK_MD_BOOT_TIMEOUT_MS &&
        (!Boot->Hs1Got || Boot->RuntimeStatus || !Boot->LastReplyMs ||
         Elapsed - Boot->LastReplyMs >= MTK_MD_BOOT_SERVICE_GRACE_MS ||
         Elapsed >= MTK_MD_BOOT_MAX_TIMEOUT_MS))
      return Boot->Hs1Got ? MtkMdBootHs2Timeout : MtkMdBootHs1Timeout;
    if (!Got) Ops->Wait(Ops->Context, MTK_MD_BOOT_POLL_MS);
  }
}

MTK_MD_BOOT_RESULT MtkMdBootStart(MTK_MD_BOOT *Boot, const MTK_MD_BOOT_OPS *Ops) {
  MTK_MD_BOOT_RESULT Result;
  if (!Boot || !Ops || !Ops->HifStart || !Ops->ClearViolation || !Ops->PowerStart ||
      !Ops->NextEvent || !Ops->DropEvents || !Ops->SendRuntime || !Ops->NowMs || !Ops->Wait)
    return MtkMdBootInvalid;
  if (Boot->State == MtkMdBootReady) return MtkMdBootOk;
  if (Boot->State != MtkMdBootGated) return MtkMdBootWrongState;
  Boot->WaitMs = Boot->Hs1Ms = Boot->Hs1Bytes = Boot->LastReplyMs = 0;
  Boot->HifStatus = Boot->PowerStatus = Boot->RuntimeStatus = 0;
  Boot->Hs1Got = Boot->IgnoredHs2 = 0;
  Enter(Boot, Ops, MtkMdBootStarting, Boot->BootCount);
  /* No Windows client holds a modem port across a start, so the stock
   * critical-user wait has nothing to wait for. */
  Ops->DropEvents(Ops->Context);
  Enter(Boot, Ops, MtkMdBootHifStart, 0);
  Boot->HifStatus = Ops->HifStart(Ops->Context);
  if (Boot->HifStatus) {
    Result = MtkMdBootHifFailed;
  } else {
    Ops->ClearViolation(Ops->Context);
    Enter(Boot, Ops, MtkMdBootPowerStart, Boot->BootCount == 0);
    Boot->PowerStatus = Ops->PowerStart(Ops->Context);
    if (Boot->PowerStatus) {
      Result = MtkMdBootStartFailed;
    } else {
      Boot->BootCount++;
      Enter(Boot, Ops, MtkMdBootWaitHs1, 0);
      Result = WaitReady(Boot, Ops);
    }
  }
  if (Result == MtkMdBootOk)
    Enter(Boot, Ops, MtkMdBootReady, Boot->WaitMs);
  else
    Enter(Boot, Ops, Result == MtkMdBootStopped ? MtkMdBootStopping : MtkMdBootException, Result);
  return Result;
}

MTK_MD_EVENT_ID MtkMdBootClassifyControl(uint32_t Data1, uint32_t Reserved) {
  if (Data1 == 0)
    return Reserved == 0x5555FFFFU ? MtkMdEventHs1 : MtkMdEventHs2;
  return MtkMdEventNone;
}

void MtkMdBootSetException(MTK_MD_BOOT *Boot) {
  if (Boot) Boot->State = MtkMdBootException;
}

void MtkMdBootSetStopped(MTK_MD_BOOT *Boot) {
  if (Boot) Boot->State = MtkMdBootGated;
}
