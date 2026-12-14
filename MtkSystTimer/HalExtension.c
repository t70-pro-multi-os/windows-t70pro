// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * HAL extension: always-on wake timer.
 *
 * Windows ARM64 needs a timer with TIMER_ALWAYS_ON before it may enter an
 * idle state that loses the per-core generic timer (HalpTimerClockPowerChange
 * bugchecks 0x5C/0x113/0x21 when HalpAlwaysOnTimer is NULL). The HAL only
 * knows SBSA timer frames from the GTDT, and the SoC has none; this extension
 * registers the SoC timer described by a CSRT resource group instead.
 *
 * winload loads it through
 *   HKLM\SYSTEM\CurrentControlSet\Control\OsExtensionDatabase\
 *       VEN_MTKS&DEV_0001&REV_0001   HALExtension = <this DLL>
 * and only when the image carries the HAL extension EKU (testsigning relaxes
 * the root, not the EKU).
 */

#include <ntddk.h>
#include <nthalext.h>
#include "SystTimerCore.h"
#include <Library/MtkIdleRecord.h>

#define SYST_PHYS_CTL   ARM64_SYSREG(3, 3, 14, 2, 1)   /* CNTP_CTL_EL0 */
#define SYST_PHYS_TVAL  ARM64_SYSREG(3, 3, 14, 2, 0)   /* CNTP_TVAL_EL0 */
#define SYST_CNTFRQ     ARM64_SYSREG(3, 3, 14, 0, 0)   /* CNTFRQ_EL0 */

C_ASSERT(sizeof(SYST_DIAG) <= MTK_IDLE_TIMER_SIZE);
C_ASSERT(SYST_DIAG_REGION_SIZE == MTK_IDLE_TIMER_SIZE);

/* Used when no record page is described. */
static SYST_DIAG SystLocalDiag;

static UINT32 SystRead32(void *Context, UINT32 Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG *)((UCHAR *)Context + Offset));
}

static void SystWrite32(void *Context, UINT32 Offset, UINT32 Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)((UCHAR *)Context + Offset), Value);
}

static UINT64 SystReadCounter(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
    _InstructionSynchronizationBarrier();
    return (UINT64)_ReadStatusReg(ARM64_CNTVCT);
}

static UINT64 SystReadPhysCtl(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
    return (UINT64)_ReadStatusReg(SYST_PHYS_CTL);
}

static void SystWritePhysCtl(void *Context, UINT64 Value)
{
    UNREFERENCED_PARAMETER(Context);
    _WriteStatusReg(SYST_PHYS_CTL, (__int64)Value);
    _InstructionSynchronizationBarrier();
}

static void SystWritePhysTval(void *Context, UINT32 Value)
{
    UNREFERENCED_PARAMETER(Context);
    _WriteStatusReg(SYST_PHYS_TVAL, (__int64)Value);
}

static NTSTATUS SystHalInitialize(PVOID TimerData)
{
    return (NTSTATUS)SystTimerInitialize((SYST_TIMER *)TimerData);
}

static NTSTATUS SystHalArm(PVOID TimerData, TIMER_MODE Mode, ULONGLONG TickCount)
{
    return (NTSTATUS)SystTimerArm((SYST_TIMER *)TimerData, Mode == TimerModeOneShot, TickCount);
}

static VOID SystHalAcknowledge(PVOID TimerData)
{
    SystTimerAcknowledge((SYST_TIMER *)TimerData);
}

static VOID SystHalStop(PVOID TimerData)
{
    SystTimerStop((SYST_TIMER *)TimerData);
}

static NTSTATUS SystRegisterOne(ULONG Handle, PCSRT_RESOURCE_GROUP_HEADER Group,
                                PCSRT_RESOURCE_DESCRIPTOR_HEADER Header)
{
    const SYST_CSRT_TIMER *desc = (const SYST_CSRT_TIMER *)(Header + 1);
    UINT32 body = Header->Length > sizeof(*Header) ? Header->Length - sizeof(*Header) : 0;
    TIMER_INITIALIZATION_BLOCK block;
    SYST_TIMER timer;
    SYST_IO io;
    SYST_DIAG *diag = &SystLocalDiag;
    volatile MTK_IDLE_BOOT_HEADER *boot = NULL;
    PHYSICAL_ADDRESS pa;
    PVOID regs;
    UINT64 counterHz;
    UINT32 frequency;
    NTSTATUS status;

    status = (NTSTATUS)SystValidateDescriptor(desc, body);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (desc->DiagAddress != 0) {
        UCHAR *page;

        pa.QuadPart = (LONGLONG)desc->DiagAddress;
        page = (UCHAR *)HalMapIoSpace(pa, MTK_IDLE_PAGE_SIZE, MmNonCached);
        if (page != NULL) {
            diag = (SYST_DIAG *)(page + MTK_IDLE_TIMER_OFFSET);
            boot = (volatile MTK_IDLE_BOOT_HEADER *)(page + MTK_IDLE_BOOT_OFFSET);
        }
    }
    SystDiagInit(diag, desc->Kind);
    if (boot != NULL && MtkIdleBootHeaderValid(boot)) {
        diag->BootSequence = boot->Sequence;
    }

    RtlZeroMemory(&io, sizeof(io));
    io.ReadCounter = SystReadCounter;
    if (desc->Kind == SYST_KIND_MTK_SYST) {
        pa.QuadPart = (LONGLONG)desc->BaseAddress;
        regs = HalMapIoSpace(pa, desc->Size, MmNonCached);
        if (regs == NULL) {
            diag->RegisterStatus = (UINT32)STATUS_INSUFFICIENT_RESOURCES;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        io.Context = regs;
        io.Read32 = SystRead32;
        io.Write32 = SystWrite32;
    } else {
        io.ReadPhysCtl = SystReadPhysCtl;
        io.WritePhysCtl = SystWritePhysCtl;
        io.WritePhysTval = SystWritePhysTval;
    }

    counterHz = (UINT64)_ReadStatusReg(SYST_CNTFRQ) & 0xFFFFFFFFull;
    frequency = desc->Frequency;
    if (desc->Kind == SYST_KIND_ARM_PHYS && frequency == 0) {
        /* The physical timer counts at the system counter rate. */
        frequency = (UINT32)counterHz;
    }
    if (frequency == 0) {
        diag->RegisterStatus = (UINT32)STATUS_DEVICE_CONFIGURATION_ERROR;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    SystTimerSetup(&timer, desc->Kind, frequency, counterHz, &io, diag);

    RtlZeroMemory(&block, sizeof(block));
    INITIALIZE_TIMER_HEADER(&block);
    block.FunctionTable.Initialize = SystHalInitialize;
    block.FunctionTable.AcknowledgeInterrupt = SystHalAcknowledge;
    block.FunctionTable.ArmTimer = SystHalArm;
    block.FunctionTable.Stop = SystHalStop;
    block.InternalData = &timer;
    block.InternalDataSize = sizeof(timer);
    block.CounterBitWidth = 32;
    block.CounterFrequency = frequency;
    block.MaxDivisor = 1;
    block.Capabilities = TIMER_ALWAYS_ON | TIMER_ONE_SHOT_CAPABLE |
                         TIMER_GENERATES_LINE_BASED_INTERRUPTS;
    block.Interrupt.LegacyIrq = -1;
    block.Interrupt.Gsi = (LONG)desc->Gsiv;
    block.Interrupt.Polarity = (desc->InterruptFlags & SYST_IRQ_FLAG_ACTIVE_LOW) ?
                               InterruptActiveLow : InterruptActiveHigh;
    block.Interrupt.Mode = (desc->InterruptFlags & SYST_IRQ_FLAG_EDGE) ? Latched : LevelSensitive;
    block.KnownType = TimerUnknown;
    block.Identifier = Header->Uid;

    status = RegisterResourceDescriptor(Handle, Group, Header, &block);
    diag->RegisterStatus = (UINT32)status;
    return status;
}

NTSTATUS AddResourceGroup(ULONG Handle, PCSRT_RESOURCE_GROUP_HEADER ResourceGroup)
{
    PCSRT_RESOURCE_DESCRIPTOR_HEADER header = NULL;
    NTSTATUS result = STATUS_NOT_FOUND;

    for (;;) {
        NTSTATUS status;

        header = GetNextResourceDescriptor(Handle, ResourceGroup, header,
                                           CSRT_RD_TYPE_TIMER, CSRT_RD_SUBTYPE_TIMER,
                                           CSRT_RD_UID_ANY);
        if (header == NULL) {
            break;
        }
        status = SystRegisterOne(Handle, ResourceGroup, header);
        if (NT_SUCCESS(status)) {
            result = STATUS_SUCCESS;
        } else if (result == STATUS_NOT_FOUND) {
            result = status;
        }
    }
    return result;
}
