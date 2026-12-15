/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_USB_ROLE_LEASE_H
#define MTK_USB_ROLE_LEASE_H
#include <stdbool.h>
#include <stdint.h>

typedef enum {
  MtkUsbRoleNone = 0,
  MtkUsbRoleHost,
  MtkUsbRoleFunction
} MTK_USB_ROLE;

typedef struct {
  MTK_USB_ROLE ObservedRole;
  MTK_USB_ROLE ProgrammedRole;
  MTK_USB_ROLE ProgrammingRole;
  uint64_t Observation;
  uint64_t ProgrammedObservation;
  uint64_t ProgrammingObservation;
  uint64_t Transition;
  uint64_t Lease;
  uint64_t Serial;
  bool Online;
  bool Faulted;
} MTK_USB_ROLE_LEASE_STATE;

typedef enum {
  MtkUsbRoleWait,
  MtkUsbRoleReportDetach,
  MtkUsbRoleParkController,
  MtkUsbRoleReportHost,
  MtkUsbRoleReportFunction
} MTK_USB_ROLE_ACTION;

/* Zero-initialize the state. Serialize access, including at DISPATCH_LEVEL.
 * Hardware programming runs outside that lock between Begin and Complete.
 * A lease keeps the controller and PHY mapped until the child has drained
 * every MMIO caller and its interrupt. Revocation does not release a lease. */
void MtkUsbRoleSetOnline(MTK_USB_ROLE_LEASE_STATE *State, bool Online);
void MtkUsbRoleObserve(MTK_USB_ROLE_LEASE_STATE *State, MTK_USB_ROLE Role, uint64_t Observation);
uint64_t MtkUsbRoleBegin(MTK_USB_ROLE_LEASE_STATE *State, MTK_USB_ROLE Role);
bool MtkUsbRoleComplete(MTK_USB_ROLE_LEASE_STATE *State, uint64_t Transition, bool HardwareVerified);
uint64_t MtkUsbRoleAcquire(MTK_USB_ROLE_LEASE_STATE *State, MTK_USB_ROLE Role, uint64_t Observation);
bool MtkUsbRoleReady(const MTK_USB_ROLE_LEASE_STATE *State, uint64_t Lease);
bool MtkUsbRoleRelease(MTK_USB_ROLE_LEASE_STATE *State, uint64_t Lease, bool ControllerClean);
MTK_USB_ROLE_ACTION MtkUsbRoleNextAction(const MTK_USB_ROLE_LEASE_STATE *State,
                                          MTK_USB_ROLE ReportedRole, bool DetachReported,
                                          bool MustDetach, bool MustPark);

#endif
