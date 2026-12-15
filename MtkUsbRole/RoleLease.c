/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "RoleLease.h"

static uint64_t NextSerial(MTK_USB_ROLE_LEASE_STATE *State)
{
  if (++State->Serial == 0) State->Serial = 1;
  return State->Serial;
}

static bool IsDataRole(MTK_USB_ROLE Role)
{
  return Role == MtkUsbRoleHost || Role == MtkUsbRoleFunction;
}

void MtkUsbRoleSetOnline(MTK_USB_ROLE_LEASE_STATE *State, bool Online)
{
  State->Online = Online;
  if (!Online) MtkUsbRoleObserve(State, MtkUsbRoleNone, 0);
}

void MtkUsbRoleObserve(MTK_USB_ROLE_LEASE_STATE *State, MTK_USB_ROLE Role, uint64_t Observation)
{
  if (!IsDataRole(Role) || Observation == 0) {
    Role = MtkUsbRoleNone;
    Observation = 0;
  }
  if (State->ObservedRole != Role || State->Observation != Observation) {
    /* A revoked lease cannot become ready again, even if a hard reset or
     * rapid swap returns the connector to the same observed role. */
    State->ProgrammedObservation = 0;
    State->ProgrammingObservation = 0;
  }
  State->ObservedRole = Role;
  State->Observation = Observation;
}

uint64_t MtkUsbRoleBegin(MTK_USB_ROLE_LEASE_STATE *State, MTK_USB_ROLE Role)
{
  if (State->Lease || State->Transition) return 0;
  if (Role != MtkUsbRoleNone &&
      (!IsDataRole(Role) || !State->Online || Role != State->ObservedRole || !State->Observation))
    return 0;

  State->ProgrammingRole = Role;
  State->ProgrammingObservation = Role == MtkUsbRoleNone ? 0 : State->Observation;
  State->ProgrammedObservation = 0;
  return State->Transition = NextSerial(State);
}

bool MtkUsbRoleComplete(MTK_USB_ROLE_LEASE_STATE *State, uint64_t Transition, bool HardwareVerified)
{
  if (!Transition || State->Transition != Transition) return false;

  State->Transition = 0;
  State->Faulted = !HardwareVerified;
  State->ProgrammedRole = HardwareVerified ? State->ProgrammingRole : MtkUsbRoleNone;
  State->ProgrammedObservation = 0;
  if (!HardwareVerified) return false;
  if (State->ProgrammedRole == MtkUsbRoleNone) return true;
  if (!State->Online || State->ProgrammedRole != State->ObservedRole ||
      !State->ProgrammingObservation || State->ProgrammingObservation != State->Observation)
    return false;

  State->ProgrammedObservation = State->ProgrammingObservation;
  return true;
}

static bool CanUse(const MTK_USB_ROLE_LEASE_STATE *State)
{
  return State->Online && !State->Transition && !State->Faulted &&
         IsDataRole(State->ProgrammedRole) && State->ProgrammedRole == State->ObservedRole &&
         State->ProgrammedObservation && State->ProgrammedObservation == State->Observation;
}

uint64_t MtkUsbRoleAcquire(MTK_USB_ROLE_LEASE_STATE *State, MTK_USB_ROLE Role, uint64_t Observation)
{
  if (State->Lease || !CanUse(State) || Role != State->ProgrammedRole ||
      Observation != State->ProgrammedObservation)
    return 0;
  return State->Lease = NextSerial(State);
}

bool MtkUsbRoleReady(const MTK_USB_ROLE_LEASE_STATE *State, uint64_t Lease)
{
  return Lease && State->Lease == Lease && CanUse(State);
}

bool MtkUsbRoleRelease(MTK_USB_ROLE_LEASE_STATE *State, uint64_t Lease, bool ControllerClean)
{
  if (!Lease || State->Lease != Lease) return false;
  State->Lease = 0;
  State->ProgrammedObservation = 0;
  if (!ControllerClean) State->Faulted = true;
  return true;
}

MTK_USB_ROLE_ACTION MtkUsbRoleNextAction(const MTK_USB_ROLE_LEASE_STATE *State,
                                          MTK_USB_ROLE ReportedRole, bool DetachReported,
                                          bool MustDetach, bool MustPark)
{
  if (!State->Online || State->Transition) return MtkUsbRoleWait;
  MTK_USB_ROLE Want = State->ObservedRole;
  if (IsDataRole(ReportedRole))
    return MustDetach || Want != ReportedRole ? MtkUsbRoleReportDetach : MtkUsbRoleWait;
  if (State->Lease) return MtkUsbRoleWait;
  if (DetachReported && (MustPark || MustDetach || State->Faulted)) return MtkUsbRoleParkController;
  if (MustDetach || MustPark || State->Faulted) return MtkUsbRoleReportDetach;
  if (Want == MtkUsbRoleHost) return MtkUsbRoleReportHost;
  if (Want == MtkUsbRoleFunction) return MtkUsbRoleReportFunction;
  return DetachReported ? MtkUsbRoleWait : MtkUsbRoleReportDetach;
}
