// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "DeepIdleCore.h"
#ifndef MTK_IDLE_HOST_TEST
#include <ntddk.h>
#else
#define SYST_HOST_TEST 1
#endif
#include "../MtkSystTimer/SystTimerCore.h"

static const MTK_IDLE_STATE_DESC States[2][MTK_IDLE_STATES] = {
  { {0xFFFFFFFFu, 1u, 1u}, {0x00010001u, 150u, 1600u},
    {0x01010101u, 350u, 2100u}, {0x01010701u, 1050u, 4000u} },
  { {0xFFFFFFFFu, 1u, 1u}, {0x00010002u, 150u, 1400u},
    {0x01010102u, 350u, 1900u}, {0x01010701u, 1050u, 4000u} },
};

const MTK_IDLE_STATE_DESC *MtkIdleStateDesc(uint32_t Uid, uint32_t State) {
  if (Uid >= MTK_IDLE_CPUS || State >= MTK_IDLE_STATES) return 0;
  return &States[Uid < 6u ? 0 : 1][State];
}

void MtkIdleGuardDefaults(MTK_IDLE_GUARD *Guard) {
  Guard->Policy = MTK_IDLE_LEVEL_MAX; Guard->Cap = MTK_IDLE_LEVEL_MAX;
  Guard->Confirmed = 0; Guard->Running = 0; Guard->Strikes = 0;
  Guard->Fallbacks = 0; Guard->LastFailure = 0; Guard->Boots = 0;
}

void MtkIdleGuardSanitize(MTK_IDLE_GUARD *Guard) {
  if (Guard->Policy > MTK_IDLE_LEVEL_MAX) Guard->Policy = MTK_IDLE_LEVEL_MAX;
  if (Guard->Cap > MTK_IDLE_LEVEL_MAX) Guard->Cap = MTK_IDLE_LEVEL_MAX;
  if (Guard->Confirmed > Guard->Cap) Guard->Confirmed = Guard->Cap;
  /* An out-of-range marker still means "an armed boot did not end". */
  if (Guard->Running > MTK_IDLE_LEVEL_MAX) Guard->Running = MTK_IDLE_LEVEL_MAX;
  if (Guard->LastFailure > MTK_IDLE_LEVEL_MAX) Guard->LastFailure = MTK_IDLE_LEVEL_MAX;
  if (Guard->Strikes > MTK_IDLE_CONFIRMED_STRIKES) Guard->Strikes = MTK_IDLE_CONFIRMED_STRIKES;
}

uint32_t MtkIdleGuardBoot(MTK_IDLE_GUARD *Guard, uint32_t *Flags) {
  uint32_t Level;
  MtkIdleGuardSanitize(Guard);
  Guard->Boots++;
  if (Guard->Running != 0) {
    uint32_t Failed = Guard->Running;
    Guard->Running = 0;
    Guard->Fallbacks++;
    Guard->LastFailure = Failed;
    if (Failed > Guard->Confirmed) {
      /* The newest state never finished a clean boot: retire it now. */
      Guard->Cap = Failed - 1u;
      Guard->Strikes = 0;
    } else if (++Guard->Strikes >= MTK_IDLE_CONFIRMED_STRIKES) {
      Guard->Cap = Failed - 1u;
      Guard->Strikes = 0;
      if (Guard->Confirmed > Guard->Cap) Guard->Confirmed = Guard->Cap;
    }
    *Flags |= MTK_IDLE_GUARD_FALLBACK;
    return 0;
  }
  /* One new level per clean boot: cpuoff, then clusteroff, then mcusysoff. */
  Level = Guard->Confirmed + 1u;
  if (Level > Guard->Cap) Level = Guard->Cap;
  if (Level > Guard->Policy) Level = Guard->Policy;
  return Level;
}

void MtkIdleGuardClean(MTK_IDLE_GUARD *Guard, uint32_t Level, uint32_t DeepestResumes) {
  if (Level != 0 && Guard->Running == Level) {
    if (Level > Guard->Confirmed && Level <= Guard->Cap &&
        DeepestResumes >= MTK_IDLE_CONFIRM_RESUMES)
      Guard->Confirmed = Level;
    Guard->Strikes = 0;
  }
  Guard->Running = 0;
}

static uint32_t Read32(const uint8_t *P) {
  return (uint32_t)P[0] | (uint32_t)P[1] << 8 | (uint32_t)P[2] << 16 | (uint32_t)P[3] << 24;
}
static uint64_t Read64(const uint8_t *P) { return Read32(P) | (uint64_t)Read32(P + 4) << 32; }

int MtkIdleFindRecordPage(const uint8_t *Csrt, uint32_t Length, uint64_t *Address) {
  uint32_t Offset = 36;
  if (Csrt == 0 || Address == 0 || Length < 36 || Read32(Csrt) != 0x54525343u /* "CSRT" */ ||
      Read32(Csrt + 4) > Length)
    return 0;
  Length = Read32(Csrt + 4);
  while (Offset + 24 <= Length) {
    uint32_t GroupLength = Read32(Csrt + Offset);
    uint32_t Shared = Read32(Csrt + Offset + 20);
    uint32_t Desc;
    if (GroupLength < 24 || GroupLength > Length - Offset || Shared > GroupLength - 24) return 0;
    Desc = Offset + 24 + Shared;
    if (Read32(Csrt + Offset + 4) == SYST_CSRT_VENDOR_ID &&
        (Read32(Csrt + Offset + 12) & 0xFFFFu) == SYST_CSRT_DEVICE_ID) {
      while (Desc + 12 <= Offset + GroupLength) {
        uint32_t DescLength = Read32(Csrt + Desc);
        if (DescLength < 12 || DescLength > Offset + GroupLength - Desc) return 0;
        if ((Read32(Csrt + Desc + 4) & 0xFFFFu) == 2u /* timer */ &&
            DescLength >= 12 + sizeof(SYST_CSRT_TIMER)) {
          const uint8_t *Body = Csrt + Desc + 12;
          uint64_t Page = Read64(Body + 32);
          if (Read32(Body) == SYST_DESCRIPTOR_VERSION && Page != 0 && (Page & 0xFFFu) == 0 &&
              Read32(Body + 40) >= MTK_IDLE_PAGE_SIZE) {
            *Address = Page;
            return 1;
          }
        }
        Desc += DescLength;
      }
    }
    Offset += GroupLength;
  }
  return 0;
}

int MtkIdleTimerActive(const volatile uint8_t *Page) {
  const volatile SYST_DIAG *Diag = (const volatile SYST_DIAG *)(Page + MTK_IDLE_TIMER_OFFSET);
  const volatile MTK_IDLE_BOOT_HEADER *Boot =
    (const volatile MTK_IDLE_BOOT_HEADER *)(Page + MTK_IDLE_BOOT_OFFSET);
  return MtkIdleBootHeaderValid(Boot) && Diag->Magic == SYST_DIAG_MAGIC &&
         Diag->Version == SYST_DIAG_VERSION && Diag->BootSequence == Boot->Sequence &&
         Diag->RegisterStatus == 0 && Diag->InitializeCount != 0;
}

int MtkIdlePreviousSession(const volatile uint8_t *Page) {
  const volatile MTK_IDLE_BOOT_HEADER *Boot =
    (const volatile MTK_IDLE_BOOT_HEADER *)(Page + MTK_IDLE_BOOT_OFFSET);
  const volatile MTK_IDLE_SESSION *Session =
    (const volatile MTK_IDLE_SESSION *)(Page + MTK_IDLE_SESSION_OFFSET);
  return MtkIdleBootHeaderValid(Boot) && Boot->Retained && Boot->PreviousSequence != 0 &&
         Session->Magic == MTK_IDLE_SESSION_MAGIC && Session->Version == MTK_IDLE_SESSION_VERSION &&
         Session->Size == sizeof(MTK_IDLE_SESSION) && Session->Sequence == Boot->PreviousSequence;
}

void MtkIdleSessionStart(volatile MTK_IDLE_SESSION *Session, uint64_t Sequence,
                         uint32_t Level, uint32_t Flags, uint64_t CounterFrequency) {
  volatile uint8_t *Bytes = (volatile uint8_t *)Session;
  for (uint32_t Index = 0; Index < sizeof(*Session); Index++) Bytes[Index] = 0;
  Session->Sequence = Sequence;
  Session->Version = MTK_IDLE_SESSION_VERSION;
  Session->Size = sizeof(*Session);
  Session->Level = Level;
  Session->GuardFlags = Flags;
  Session->CounterFrequency = CounterFrequency;
  Session->Magic = MTK_IDLE_SESSION_MAGIC;
}

void MtkIdleEnter(volatile MTK_IDLE_CPU_RECORD *Cpu, uint32_t State, uint64_t Now) {
  if (State >= MTK_IDLE_STATES) return;
  Cpu->State[State].Entries++;
  Cpu->Last = State;
  Cpu->EnterCounter = Now;
  Cpu->Current = State + 1u;
}

void MtkIdleExit(volatile MTK_IDLE_CPU_RECORD *Cpu, uint32_t State, uint64_t Now,
                 int32_t Status, uint64_t BreakEvenTicks) {
  volatile MTK_IDLE_STATE_COUNTERS *Counters;
  uint64_t Spent;
  if (State >= MTK_IDLE_STATES) return;
  Counters = &Cpu->State[State];
  Spent = Now >= Cpu->EnterCounter ? Now - Cpu->EnterCounter : 0;
  Counters->Ticks += Spent;
  if (Status >= 0) Counters->Resumed++;
  else if (Status == MTK_IDLE_STATUS_UNSUCCESSFUL) Counters->Returned++;
  else Counters->Failed++;
  if (Status >= 0 && Spent < BreakEvenTicks) Counters->Short++;
  Cpu->ExitCounter = Now;
  Cpu->Current = 0;
}

uint32_t MtkIdleResumes(const volatile MTK_IDLE_SESSION *Session, uint32_t State) {
  uint32_t Total = 0;
  if (State >= MTK_IDLE_STATES) return 0;
  for (uint32_t Cpu = 0; Cpu < MTK_IDLE_CPUS; Cpu++) {
    uint32_t Count = Session->Cpu[Cpu].State[State].Resumed;
    Total = Total + Count < Total ? UINT32_MAX : Total + Count;
  }
  return Total;
}

uint32_t MtkIdleInsideMask(const volatile MTK_IDLE_SESSION *Session) {
  uint32_t Mask = 0;
  for (uint32_t Cpu = 0; Cpu < MTK_IDLE_CPUS; Cpu++)
    if (Session->Cpu[Cpu].Current != 0) Mask |= 1u << Cpu;
  return Mask;
}
