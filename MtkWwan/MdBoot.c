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

MTK_MD_BOOT_RESULT MtkMdBootStart(MTK_MD_BOOT *Boot, const MTK_MD_BOOT_OPS *Ops) {
  uint32_t Count = 0, Limit = MTK_MD_BOOT_TIMEOUT_MS / MTK_MD_BOOT_POLL_MS;
  MTK_MD_EVENT Event;
  if (!Boot || !Ops || !Ops->HifStart || !Ops->PowerStart || !Ops->NextEvent || !Ops->SleepMs ||
      !Ops->SendRuntime)
    return MtkMdBootInvalid;
  if (Boot->State == MtkMdBootReady) return MtkMdBootOk;
  if (Boot->State != MtkMdBootGated) return MtkMdBootWrongState;
  Boot->Polls = Boot->FsResets = Boot->Hs1Bytes = 0;
  Boot->HifStatus = Boot->PowerStatus = Boot->RuntimeStatus = 0;
  Boot->Hs1Got = Boot->Hs2Got = Boot->IgnoredHs2 = 0;
  Enter(Boot, Ops, MtkMdBootStarting, Boot->BootCount);
  /* No Windows client holds a modem port across a start, so the stock
   * critical-user wait has nothing to wait for. */
  if (Ops->DropEvents) Ops->DropEvents(Ops->Context);
  Enter(Boot, Ops, MtkMdBootHifStart, 0);
  Boot->HifStatus = Ops->HifStart(Ops->Context);
  if (Boot->HifStatus) {
    Enter(Boot, Ops, MtkMdBootException, MtkMdBootHifFailed);
    return MtkMdBootHifFailed;
  }
  Enter(Boot, Ops, MtkMdBootPowerStart, Boot->BootCount == 0);
  Boot->PowerStatus = Ops->PowerStart(Ops->Context, Boot->BootCount == 0);
  if (Boot->PowerStatus) {
    Enter(Boot, Ops, MtkMdBootException, MtkMdBootStartFailed);
    return MtkMdBootStartFailed;
  }
  Boot->BootCount++;
  Enter(Boot, Ops, MtkMdBootWaitHs1, 0);
  while (Count < Limit) {
    if (Ops->NextEvent(Ops->Context, &Event)) {
      switch (Event.Id) {
      case MtkMdEventHs1: {
        int Valid = Event.Data && Event.Bytes == HEADER_BYTES + Boot->QueryBytes;
        Boot->Hs1Got = 1;
        Boot->Hs1Bytes = Event.Bytes;
        Enter(Boot, Ops, MtkMdBootWaitHs2, Event.Bytes);
        Boot->RuntimeStatus = Ops->SendRuntime(Ops->Context, Event.Data, Event.Bytes, Valid);
        if (Boot->RuntimeStatus) {
          Enter(Boot, Ops, MtkMdBootException, MtkMdBootRuntimeFailed);
          return MtkMdBootRuntimeFailed;
        }
        break;
      }
      case MtkMdEventHs2:
        /* fsm_broadcast_state ignores READY unless HS2 is awaited. */
        if (!Boot->Hs1Got) {
          Boot->IgnoredHs2++;
          break;
        }
        Boot->Hs2Got = 1;
        break;
      case MtkMdEventException:
        Enter(Boot, Ops, MtkMdBootException, MtkMdBootEarlyException);
        return MtkMdBootEarlyException;
      case MtkMdEventWatchdog:
        Enter(Boot, Ops, MtkMdBootException, MtkMdBootWatchdog);
        return MtkMdBootWatchdog;
      case MtkMdEventStop:
        Enter(Boot, Ops, MtkMdBootStopping, MtkMdBootStopped);
        return MtkMdBootStopped;
      default:
        break;
      }
    }
    if (Boot->Hs2Got) {
      Enter(Boot, Ops, MtkMdBootReady, Boot->Polls);
      return MtkMdBootOk;
    }
    if (Ops->FsActive && Ops->FsActive(Ops->Context)) {
      Count = 0;
      Boot->FsResets++;
    } else {
      Count++;
    }
    Boot->Polls++;
    Ops->SleepMs(Ops->Context, MTK_MD_BOOT_POLL_MS);
  }
  Enter(Boot, Ops, MtkMdBootException, Boot->Hs1Got ? MtkMdBootHs2Timeout : MtkMdBootHs1Timeout);
  return Boot->Hs1Got ? MtkMdBootHs2Timeout : MtkMdBootHs1Timeout;
}

MTK_MD_EVENT_ID MtkMdBootClassifyControl(uint32_t Data1, uint32_t Reserved) {
  /* ccci_fsm_recv_control_packet classifies MD_INIT_START_BOOT here.
   * fsm_ee_message_handler only consumes exception records in EXCEPTION. */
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
