/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Private KMDF bus-to-client interface shared by MtkMdm.sys (Class=System bus
 * parent on ACPI\HANA67B8) and MtkMdmNet.sys (Class=Net MBBCx/NetAdapterCx
 * client on MTKMDM\EXEC0 and MTKMDM\EXEC1). Keeping the parent outside Class=Net
 * ensures it has no NetCfgInstanceId, so WwanSvc treats both child executors as
 * independent physical Mobile Broadband interfaces rather than virtual PDP
 * context children. */
#ifndef MTK_MDM_EXEC_INTERFACE_H
#define MTK_MDM_EXEC_INTERFACE_H

#include <ntddk.h>
#include <wdm.h>
#include <initguid.h>
#include <stdint.h>

#define MDM_EXEC_INTERFACE_VERSION 2U
#define MDM_CONTROL_MTU 4096U
#define MDM_EXEC_IP_MTU 1500U
#define MDM_EXEC_MAX_SESSIONS 4U

DEFINE_GUID(GUID_MTKMDM_EXEC_INTERFACE,
            0x7b93c41e, 0x2d8a, 0x4f61, 0x9c, 0x52, 0x8e, 0x10, 0x4a, 0x77, 0x6b, 0x01);

typedef struct {
    VOID (*ResponseAvailable)(PVOID ClientCtx);
    VOID (*LinkStateChanged)(PVOID ClientCtx, ULONG LocalSession, BOOLEAN Up);
    VOID (*NotifyQueues)(PVOID ClientCtx, ULONG LocalRxMask, BOOLEAN Tx);
    VOID (*SetRadioHold)(PVOID ClientCtx);
} MDM_EXEC_CLIENT;

typedef struct {
    INTERFACE Header;
    ULONG ExecIndex;
    NTSTATUS (*Attach)(PVOID BusCtx, ULONG ExecIndex, const MDM_EXEC_CLIENT *Client,
                       PVOID ClientCtx, ULONG *OutSessionMask);
    VOID (*Detach)(PVOID BusCtx, ULONG ExecIndex, PVOID ClientCtx);
    VOID (*SetActive)(PVOID BusCtx, ULONG ExecIndex, BOOLEAN Active);
    NTSTATUS (*SubmitFragment)(PVOID BusCtx, ULONG ExecIndex, const void *Buffer, size_t Bytes);
    NTSTATUS (*FetchResponse)(PVOID BusCtx, ULONG ExecIndex, void *Buffer, size_t Capacity,
                              size_t *Bytes, BOOLEAN *More);
    BOOLEAN (*SendPacket)(PVOID BusCtx, ULONG ExecIndex, ULONG LocalSession,
                          const uint8_t *Packet, ULONG Bytes);
    ULONG (*ReceivePacket)(PVOID BusCtx, ULONG ExecIndex, ULONG LocalSession,
                           uint8_t *Packet, ULONG Capacity);
    BOOLEAN (*HasRxReady)(PVOID BusCtx, ULONG ExecIndex, ULONG LocalSession);
    VOID (*RequestLinkSync)(PVOID BusCtx, ULONG ExecIndex, ULONG LocalSession);
    BOOLEAN (*IsRadioWanted)(PVOID BusCtx, ULONG ExecIndex);
} MDM_EXEC_INTERFACE;

#endif
