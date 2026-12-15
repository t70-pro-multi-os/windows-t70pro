/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "RoleLease.h"
#include <assert.h>
#include <limits.h>
#include <stdio.h>

static uint64_t Assign(MTK_USB_ROLE_LEASE_STATE *State, MTK_USB_ROLE Role, uint64_t Observation)
{
  MtkUsbRoleObserve(State, Role, Observation);
  uint64_t Transition = MtkUsbRoleBegin(State, Role);
  assert(Transition);
  assert(MtkUsbRoleComplete(State, Transition, true));
  uint64_t Lease = MtkUsbRoleAcquire(State, Role, Observation);
  assert(Lease && MtkUsbRoleReady(State, Lease));
  return Lease;
}

static void Switch(MTK_USB_ROLE OldRole, MTK_USB_ROLE NewRole, bool Clean)
{
  MTK_USB_ROLE_LEASE_STATE State = {0};
  MtkUsbRoleSetOnline(&State, true);
  uint64_t OldLease = Assign(&State, OldRole, 1);
  assert(!MtkUsbRoleAcquire(&State, OldRole, 1));
  MtkUsbRoleObserve(&State, NewRole, 2);
  assert(!MtkUsbRoleReady(&State, OldLease));
  assert(MtkUsbRoleNextAction(&State, OldRole, false, true, true) == MtkUsbRoleReportDetach);
  assert(MtkUsbRoleNextAction(&State, MtkUsbRoleNone, true, true, true) == MtkUsbRoleWait);
  assert(!MtkUsbRoleBegin(&State, NewRole));
  assert(!MtkUsbRoleBegin(&State, MtkUsbRoleNone));
  assert(!MtkUsbRoleRelease(&State, OldLease + 1, false));
  assert(MtkUsbRoleRelease(&State, OldLease, Clean));
  assert(!MtkUsbRoleAcquire(&State, NewRole, 2));
  assert(MtkUsbRoleNextAction(&State, MtkUsbRoleNone, true, true, true) == MtkUsbRoleParkController);
  uint64_t Park = MtkUsbRoleBegin(&State, MtkUsbRoleNone);
  assert(Park && MtkUsbRoleComplete(&State, Park, true));
  assert(MtkUsbRoleNextAction(&State, MtkUsbRoleNone, true, false, false) ==
         (NewRole == MtkUsbRoleHost ? MtkUsbRoleReportHost : MtkUsbRoleReportFunction));
  uint64_t NewLease = Assign(&State, NewRole, 2);
  assert(NewLease != OldLease && !MtkUsbRoleRelease(&State, OldLease, false));
  assert(MtkUsbRoleReady(&State, NewLease));
}

static void RevocationDuringProgram(void)
{
  MTK_USB_ROLE_LEASE_STATE State = {0};
  MtkUsbRoleSetOnline(&State, true);
  MtkUsbRoleObserve(&State, MtkUsbRoleFunction, 3);
  uint64_t Transition = MtkUsbRoleBegin(&State, MtkUsbRoleFunction);
  assert(Transition && !MtkUsbRoleBegin(&State, MtkUsbRoleFunction));
  assert(!MtkUsbRoleAcquire(&State, MtkUsbRoleFunction, 3));
  assert(!MtkUsbRoleComplete(&State, Transition + 1, true));
  MtkUsbRoleObserve(&State, MtkUsbRoleNone, 0);
  MtkUsbRoleObserve(&State, MtkUsbRoleFunction, 3);
  assert(!MtkUsbRoleComplete(&State, Transition, true));
  assert(State.ProgrammedRole == MtkUsbRoleFunction);
  assert(!MtkUsbRoleAcquire(&State, MtkUsbRoleFunction, 3));
  uint64_t NewLease = Assign(&State, MtkUsbRoleFunction, 3);
  assert(NewLease);
  MtkUsbRoleObserve(&State, MtkUsbRoleNone, 0);
  MtkUsbRoleObserve(&State, MtkUsbRoleFunction, 3);
  assert(!MtkUsbRoleReady(&State, NewLease));
}

static void ShutdownAndRecovery(void)
{
  MTK_USB_ROLE_LEASE_STATE State = {0};
  assert(!MtkUsbRoleBegin(&State, MtkUsbRoleHost));
  MtkUsbRoleSetOnline(&State, true);
  uint64_t Lease = Assign(&State, MtkUsbRoleHost, 7);
  MtkUsbRoleSetOnline(&State, false);
  assert(!MtkUsbRoleReady(&State, Lease));
  assert(!MtkUsbRoleBegin(&State, MtkUsbRoleNone));
  assert(MtkUsbRoleRelease(&State, Lease, false));
  assert(State.Faulted);

  uint64_t Transition = MtkUsbRoleBegin(&State, MtkUsbRoleNone);
  assert(Transition && !MtkUsbRoleComplete(&State, Transition, false) && State.Faulted);
  Transition = MtkUsbRoleBegin(&State, MtkUsbRoleNone);
  assert(Transition && MtkUsbRoleComplete(&State, Transition, true) && !State.Faulted);
  MtkUsbRoleSetOnline(&State, true);
  assert(!MtkUsbRoleAcquire(&State, MtkUsbRoleHost, 7));
  assert(Assign(&State, MtkUsbRoleHost, 8));
}

int main(void)
{
  for (MTK_USB_ROLE Old = MtkUsbRoleHost; Old <= MtkUsbRoleFunction; ++Old)
    for (MTK_USB_ROLE New = MtkUsbRoleHost; New <= MtkUsbRoleFunction; ++New) {
      Switch(Old, New, false);
      Switch(Old, New, true);
    }
  RevocationDuringProgram();
  ShutdownAndRecovery();
  MTK_USB_ROLE_LEASE_STATE State = {0};
  State.Serial = UINT64_MAX;
  MtkUsbRoleSetOnline(&State, true);
  assert(Assign(&State, MtkUsbRoleFunction, 1) == 2);
  puts("USB role leases: 8 switch/reacquire cases, stale programming and lease, failed cleanup, D0 and token rollover passed");
  return 0;
}
