// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_DEEP_IDLE_CORE_H
#define MTK_DEEP_IDLE_CORE_H
#include <stdint.h>
#include <Library/MtkIdleRecord.h>

/* Processor idle states from the stock effective DTB (idle-states node, all
 * local-timer-stop, PSCI original power_state format). Latency is entry plus
 * exit latency; both times in microseconds. Index [cluster][state] with
 * cluster 0 = CPU0-5 (A55), 1 = CPU6-7 (A76). */
typedef struct {
  uint32_t PowerState;
  uint32_t LatencyUs;
  uint32_t BreakEvenUs;
} MTK_IDLE_STATE_DESC;
const MTK_IDLE_STATE_DESC *MtkIdleStateDesc(uint32_t Uid, uint32_t State);

/* Boot guard kept in the registry. Levels: 0 = WFI only, n = states 1..n. */
#define MTK_IDLE_LEVEL_MAX 3u
#define MTK_IDLE_CONFIRM_RESUMES 64u   /* resumes from the deepest state that confirm a level */
#define MTK_IDLE_CONFIRMED_STRIKES 2u  /* unclean ends that retire a confirmed level */
typedef struct {
  uint32_t Policy;      /* deepest level wanted (0 disables deep idle) */
  uint32_t Cap;         /* deepest level still allowed after failures */
  uint32_t Confirmed;   /* deepest level that ended a boot cleanly with use */
  uint32_t Running;     /* level armed in the last boot, 0 after a clean end */
  uint32_t Strikes;     /* unclean ends at a confirmed level since a clean end */
  uint32_t Fallbacks;   /* boots that fell back to WFI only */
  uint32_t LastFailure; /* level armed when the last unclean end happened */
  uint32_t Boots;
} MTK_IDLE_GUARD;
void MtkIdleGuardDefaults(MTK_IDLE_GUARD *Guard);
void MtkIdleGuardSanitize(MTK_IDLE_GUARD *Guard);
/* Decides this boot's level. A previous boot that armed a level and did not
 * end cleanly makes this boot WFI only (MTK_IDLE_GUARD_FALLBACK in *Flags). */
uint32_t MtkIdleGuardBoot(MTK_IDLE_GUARD *Guard, uint32_t *Flags);
/* Clean shutdown of a boot that ran at Level. */
void MtkIdleGuardClean(MTK_IDLE_GUARD *Guard, uint32_t Level, uint32_t DeepestResumes);

/* CSRT: the record page named by the MTKS always-on timer descriptor. */
int MtkIdleFindRecordPage(const uint8_t *Csrt, uint32_t Length, uint64_t *Address);
/* The always-on timer was registered and taken into use in this boot. */
int MtkIdleTimerActive(const volatile uint8_t *Page);
/* The session left in the page belongs to the boot before this one. */
int MtkIdlePreviousSession(const volatile uint8_t *Page);

void MtkIdleSessionStart(volatile MTK_IDLE_SESSION *Session, uint64_t Sequence,
                         uint32_t Level, uint32_t Flags, uint64_t CounterFrequency);
/* Called with interrupts disabled on the CPU that owns Cpu. */
void MtkIdleEnter(volatile MTK_IDLE_CPU_RECORD *Cpu, uint32_t State, uint64_t Now);
#define MTK_IDLE_STATUS_UNSUCCESSFUL ((int32_t)0xC0000001)
void MtkIdleExit(volatile MTK_IDLE_CPU_RECORD *Cpu, uint32_t State, uint64_t Now,
                 int32_t Status, uint64_t BreakEvenTicks);
uint32_t MtkIdleResumes(const volatile MTK_IDLE_SESSION *Session, uint32_t State);
uint32_t MtkIdleInsideMask(const volatile MTK_IDLE_SESSION *Session);
#endif
