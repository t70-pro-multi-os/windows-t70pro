// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#define T70_TRACE_DRIVER "MtkThermal"
#include "../Tools/T70DriverTrace.h"
#include <wdf.h>
#include <acpiioct.h>
#include <poclass.h>
#include <initguid.h>
#include <Library/MtkThermalCore.h>
#include "ThermalIo.h"
#include "../MtkBtif/Thermal.h"
#include "../MtkSpm/PmicPrm.h"

#define AUXADC_TRIGGER_SET 0x08
#define AUXADC_TRIGGER_CLEAR 0x0c
#define AUXADC_FIRST_SAMPLE 0x14
#define AUXADC_MISC 0x94
#define AUXADC_READY (1u << 12)
#define AUXADC_POWER (1u << 14)
#define AUXADC_GATE (1u << 10)
#define AUXADC_TIMEOUT_100NS 100000ULL

#define LVTS_GATE (1u << 10)
#define LVTS_BANK_BYTES 0x100
#define LVTS_MON_ENABLE (1u << 9)
#define LVTS_SENSOR_SELECT 0x40
#define LVTS_CALIBRATION_SCALE 0x48
#define LVTS_FIRST_CALIBRATION 0x54
#define LVTS_FIRST_SAMPLE 0x90
#define LVTS_CLOCK_ENABLE 0xe4
#define LVTS_SAMPLE_VALID (1u << 16)
#define THERMAL_POLL_100NS 1000000ULL
#define SENSOR_POLL_100NS 10000000ULL
// CHAN 0 and 1 are AUXADC. 0x101..0x10D encode stock LVTS IDs 1..13.
// Keep 0x100 invalid. Only NTC0 itself represents the maximum.
#define LVTS_CHANNEL_BASE 0x100u
#define PMIC_CHANNEL_BASE 0x200u
#define CONSYS_CHANNEL 0x300u
#define SENSOR_PATH_CHARS 1024u
C_ASSERT(MTK_SOC_SENSOR_COUNT == MTK_LVTS_SENSOR_COUNT);

/* The INFRACFG_AO gate words belong to the SPM0 page. NTC0 does not claim
 * them; \_SB.NTC0.CKST returns them instead (DWORD 0 = +0x94 bank 1 with the
 * AUXADC gate, DWORD 1 = +0x90 bank 0 with the LVTS gate, both bit 10). */
typedef enum {
    AdcRegisters, Calibration, LvtsRegisters, LvtsCalibration, LvtsRcCalibration,
    ResourceCount
} NTC_RESOURCE;
#define NTC_RESOURCE_COUNT (Calibration + 1)
static const struct {
    ULONG Address;
    ULONG Length;
    USHORT Access;
} NtcResources[ResourceCount] = {
    {0x11001000, 0x1000, CM_RESOURCE_MEMORY_READ_WRITE},
    {0x11c10198, 4, CM_RESOURCE_MEMORY_READ_ONLY},
    {0x1100b000, 0x1000, CM_RESOURCE_MEMORY_READ_ONLY},
    {0x11c101b4, 0x2c, CM_RESOURCE_MEMORY_READ_ONLY},
    {0x11c102f8, 8, CM_RESOURCE_MEMORY_READ_ONLY},
};
#define NTC_GATE_BYTES 8u
C_ASSERT(FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data) + NTC_GATE_BYTES >=
         sizeof(ACPI_EVAL_OUTPUT_BUFFER));

typedef struct {
    WDFDEVICE Handle;
    PULONG Region[ResourceCount];
    LONG Gain;
    LONG Offset;
    BOOLEAN EnabledPower;
    BOOLEAN Online;
    BOOLEAN LegacyLvts;
    BOOLEAN WritableLvts;
    BOOLEAN LvtsStarted;
    unsigned int LvtsResetPending;
    WDFQUEUE ThermalWaitQueue;
    WDFTIMER ThermalTimer;
    WDFSPINLOCK ThermalTimerLock;
    BOOLEAN ThermalStopping;
    ULONGLONG ThermalPollDue;
    /* HANA679C uses the NTC0 provider for SoC sites and PRM for MT6366. */
    USHORT PmicTrim[6];
    BOOLEAN PmicTrimValid;
    BOOLEAN Sensor;
    ULONG SensorChannel;
    WDFWAITLOCK ProviderLock;
    WDFIOTARGET Provider;
} NTC_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(NTC_DEVICE, NtcDevice)

typedef struct {
    ULONG Low;
    ULONG High;
    ULONGLONG Deadline;
} NTC_THERMAL_WAIT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(NTC_THERMAL_WAIT, NtcThermalWait)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD NtcAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE NtcPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE NtcRelease;
EVT_WDF_DEVICE_D0_ENTRY NtcD0Entry;
EVT_WDF_DEVICE_D0_EXIT NtcD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL NtcIoControl;
EVT_WDF_TIMER NtcThermalPoll;

static BOOLEAN LvtsClockReady(const NTC_DEVICE *Device);
static BOOLEAN LvtsReadCalibration(const NTC_DEVICE *Device, MTK_LVTS_CALIBRATION *Trim);

/* Evaluate CKST on this device's ACPI stack. Only callable at PASSIVE_LEVEL;
 * any IRQL, transport or format failure is reported as an error, which every
 * caller treats as "clock gated / not ready". */
static NTSTATUS NtcReadGates(const NTC_DEVICE *Device, PULONG AuxadcStatus, PULONG LvtsStatus) {
    ACPI_EVAL_INPUT_BUFFER Input = {0};
    union {
        ACPI_EVAL_OUTPUT_BUFFER Header;
        UCHAR Bytes[FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data) + NTC_GATE_BYTES];
    } Output = {0};
    WDF_MEMORY_DESCRIPTOR InputMemory, OutputMemory;
    WDF_REQUEST_SEND_OPTIONS Options;
    ULONG_PTR Returned = 0;
    const UCHAR *Data;
    NTSTATUS Status;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !Device->Handle) return STATUS_INVALID_DEVICE_STATE;
    Input.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    Input.MethodName[0] = 'C'; Input.MethodName[1] = 'K';
    Input.MethodName[2] = 'S'; Input.MethodName[3] = 'T';
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&InputMemory, &Input, sizeof(Input));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&OutputMemory, &Output, sizeof(Output));
    WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_SEC(1));
    Status = WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(Device->Handle), NULL,
        IOCTL_ACPI_EVAL_METHOD, &InputMemory, &OutputMemory, &Options, &Returned);
    if (!NT_SUCCESS(Status)) return Status;
    if (Returned != sizeof(Output) || Output.Header.Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE ||
        Output.Header.Length != sizeof(Output) || Output.Header.Count != 1 ||
        Output.Header.Argument[0].Type != ACPI_METHOD_ARGUMENT_BUFFER ||
        Output.Header.Argument[0].DataLength != NTC_GATE_BYTES)
        return STATUS_DEVICE_DATA_ERROR;
    Data = Output.Header.Argument[0].Data;
    *AuxadcStatus = (ULONG)Data[0] | ((ULONG)Data[1] << 8) | ((ULONG)Data[2] << 16) | ((ULONG)Data[3] << 24);
    *LvtsStatus = (ULONG)Data[4] | ((ULONG)Data[5] << 8) | ((ULONG)Data[6] << 16) | ((ULONG)Data[7] << 24);
    return STATUS_SUCCESS;
}

/* Evaluate an integer object (for example \_SB.TSKN.CHAN) on this device's
 * ACPI stack. ACPI may report the value as 32 or 64 bits. */
static NTSTATUS NtcEvalInteger(const NTC_DEVICE *Device, const char Name[4], PULONG Value) {
    ACPI_EVAL_INPUT_BUFFER Input = {0};
    union {
        ACPI_EVAL_OUTPUT_BUFFER Header;
        UCHAR Bytes[FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data) + sizeof(ULONGLONG)];
    } Output = {0};
    WDF_MEMORY_DESCRIPTOR InputMemory, OutputMemory;
    WDF_REQUEST_SEND_OPTIONS Options;
    ULONG_PTR Returned = 0;
    const ACPI_METHOD_ARGUMENT *Argument = &Output.Header.Argument[0];
    ULONG Needed;
    NTSTATUS Status;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !Device->Handle) return STATUS_INVALID_DEVICE_STATE;
    Input.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    RtlCopyMemory(Input.MethodName, Name, sizeof(Input.MethodName));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&InputMemory, &Input, sizeof(Input));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&OutputMemory, &Output, sizeof(Output));
    WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_SEC(1));
    Status = WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(Device->Handle), NULL,
        IOCTL_ACPI_EVAL_METHOD, &InputMemory, &OutputMemory, &Options, &Returned);
    if (!NT_SUCCESS(Status)) return Status;
    Needed = FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data) + Argument->DataLength;
    if (Output.Header.Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || Output.Header.Count != 1 ||
        Argument->Type != ACPI_METHOD_ARGUMENT_INTEGER ||
        (Argument->DataLength != sizeof(ULONG) && Argument->DataLength != sizeof(ULONGLONG)) ||
        Returned < Needed || Returned > sizeof(Output) || Output.Header.Length < Needed)
        return STATUS_DEVICE_DATA_ERROR;
    for (ULONG Index = sizeof(ULONG); Index < Argument->DataLength; Index++) {
        if (Argument->Data[Index]) return STATUS_DEVICE_DATA_ERROR;
    }
    *Value = (ULONG)Argument->Data[0] | ((ULONG)Argument->Data[1] << 8) |
        ((ULONG)Argument->Data[2] << 16) | ((ULONG)Argument->Data[3] << 24);
    return STATUS_SUCCESS;
}

static BOOLEAN NtcClockReady(const NTC_DEVICE *Device) {
    ULONG Auxadc, Lvts;
    return NT_SUCCESS(NtcReadGates(Device, &Auxadc, &Lvts)) &&
        Auxadc != MAXULONG && !(Auxadc & AUXADC_GATE);
}

static VOID NtcDelayMs(VOID) {
    LARGE_INTEGER Interval;
    Interval.QuadPart = -10000;
    KeDelayExecutionThread(KernelMode, FALSE, &Interval);
}

static ULONG NtcResourceLength(ULONG Index, BOOLEAN LegacyLvts) {
    return LegacyLvts && Index == LvtsCalibration ? sizeof(ULONG) : NtcResources[Index].Length;
}

static VOID NtcUnmap(NTC_DEVICE *Device) {
    for (ULONG Index = 0; Index < ResourceCount; Index++) {
        if (Device->Region[Index]) {
            MmUnmapIoSpace(Device->Region[Index], NtcResourceLength(Index, Device->LegacyLvts));
            Device->Region[Index] = NULL;
        }
    }
    Device->LegacyLvts = FALSE;
    Device->WritableLvts = FALSE;
    Device->LvtsStarted = FALSE;
    Device->LvtsResetPending = FALSE;
}

static BOOLEAN NtcResourceMatches(PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor, ULONG Index,
                                  ULONG Length, USHORT Access) {
    // Only the writability bits are contractual; ACPI may add other memory flags.
    return Descriptor && Descriptor->Type == CmResourceTypeMemory &&
        Descriptor->u.Memory.Start.QuadPart == NtcResources[Index].Address &&
        Descriptor->u.Memory.Length == Length &&
        (Descriptor->Flags & CM_RESOURCE_MEMORY_WRITEABILITY_MASK) == Access;
}

static NTSTATUS SensorPrepare(NTC_DEVICE *Device, WDFDEVICE Handle, WDFCMRESLIST Raw,
                              WDFCMRESLIST Translated) {
    ULONG Channel;
    NTSTATUS Status;

    if (WdfCmResourceListGetCount(Raw) || WdfCmResourceListGetCount(Translated))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    Device->Handle = Handle;
    Status = NtcEvalInteger(Device, "CHAN", &Channel);
    if (!NT_SUCCESS(Status)) return Status;
    if (Channel > 1 && Channel != CONSYS_CHANNEL &&
        !(Channel > LVTS_CHANNEL_BASE && Channel <= LVTS_CHANNEL_BASE + MTK_SOC_SENSOR_COUNT) &&
        !(Channel >= PMIC_CHANNEL_BASE && Channel < PMIC_CHANNEL_BASE + MTK_PMIC_THERMAL_SITES))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    Device->PmicTrimValid = FALSE;
    Device->SensorChannel = Channel;
    return STATUS_SUCCESS;
}

NTSTATUS NtcPrepare(WDFDEVICE Handle, WDFCMRESLIST Raw, WDFCMRESLIST Translated) {
    T70_TRACE_ENTRY();
    NTC_DEVICE *Device = NtcDevice(Handle);

    if (Device->Sensor) return (NTSTATUS)T70_TRACE_RESULT(SensorPrepare(Device, Handle, Raw, Translated));

    ULONG Count = WdfCmResourceListGetCount(Raw);
    BOOLEAN LegacyLvts = Count == LvtsRcCalibration;

    if (Device->Region[AdcRegisters] ||
        (Count != NTC_RESOURCE_COUNT && !LegacyLvts && Count != ResourceCount) ||
        WdfCmResourceListGetCount(Translated) != Count)
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);

    BOOLEAN WritableLvts = FALSE;
    for (ULONG Index = 0; Index < Count; Index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor = WdfCmResourceListGetDescriptor(Raw, Index);
        ULONG Length = NtcResourceLength(Index, LegacyLvts);
        USHORT Access = NtcResources[Index].Access;
        // Only a complete LVTS resource set may grant programming access.
        if (Index == LvtsRegisters && Count == ResourceCount && Descriptor &&
            (Descriptor->Flags & CM_RESOURCE_MEMORY_WRITEABILITY_MASK) == CM_RESOURCE_MEMORY_READ_WRITE) {
            Access = CM_RESOURCE_MEMORY_READ_WRITE;
            WritableLvts = TRUE;
        }
        if (!NtcResourceMatches(Descriptor, Index, Length, Access) ||
            !NtcResourceMatches(WdfCmResourceListGetDescriptor(Translated, Index), Index, Length, Access))
            return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
    }

    Device->Handle = Handle;
    Device->LegacyLvts = LegacyLvts;
    Device->WritableLvts = WritableLvts;
    Device->LvtsStarted = FALSE;
    Device->LvtsResetPending = FALSE;
    for (ULONG Index = 0; Index < Count; Index++) {
        PHYSICAL_ADDRESS Address;
        ULONG Protection = Index == AdcRegisters || (Index == LvtsRegisters && WritableLvts) ?
            PAGE_READWRITE : PAGE_READONLY;
        Address.QuadPart = NtcResources[Index].Address;
        Device->Region[Index] = MmMapIoSpaceEx(Address, NtcResourceLength(Index, LegacyLvts), Protection | PAGE_NOCACHE);
        if (!Device->Region[Index]) {
            NtcUnmap(Device);
            return (NTSTATUS)T70_TRACE_RESULT(STATUS_INSUFFICIENT_RESOURCES);
        }
    }
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

enum THERMAL_POWER_STAGE {
    ThermalProxy=1, ThermalResources, ThermalClock, ThermalCalibration,
    ThermalControl, ThermalClockLost, ThermalPowerRejected, ThermalLvts,
    ThermalReady, ThermalStop
};
typedef struct {
    ULONG Version, Bytes, Stage, PowerState, Status, DetailStatus, CleanupStatus, Flags;
    ULONGLONG SystemTime, InterruptTime;
} THERMAL_POWER_RECORD;
C_ASSERT(sizeof(THERMAL_POWER_RECORD) == 48);

static NTSTATUS NtcRecordPower(WDFDEVICE Handle, const NTC_DEVICE *Device,
    BOOLEAN Enter, ULONG Stage, WDF_POWER_DEVICE_STATE State, NTSTATUS Status,
    NTSTATUS DetailStatus, NTSTATUS CleanupStatus) {
    LARGE_INTEGER Time;
    THERMAL_POWER_RECORD Record = {0};
    UNICODE_STRING Name;
    WDFKEY Key;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return (NTSTATUS)T70_TRACE_RESULT(Status);
    T70_TRACE_STAGE(Stage, Status, DetailStatus);
    Record.Version = 1;
    Record.Bytes = sizeof(Record);
    Record.Stage = Stage;
    Record.PowerState = State;
    Record.Status = (ULONG)Status;
    Record.DetailStatus = (ULONG)DetailStatus;
    Record.CleanupStatus = (ULONG)CleanupStatus;
    Record.Flags = (Device->Sensor ? 1u : 0u) | (Device->Online ? 2u : 0u) |
        (Device->WritableLvts ? 4u : 0u) | (Device->LvtsStarted ? 8u : 0u) |
        (Device->LvtsResetPending ? 16u : 0u) | (Device->EnabledPower ? 32u : 0u);
    KeQuerySystemTime(&Time);
    Record.SystemTime = (ULONGLONG)Time.QuadPart;
    ULONGLONG Counter;
    Record.InterruptTime = KeQueryInterruptTimePrecise(&Counter);
    BOOLEAN Failed = !NT_SUCCESS(Status) || !NT_SUCCESS(DetailStatus) || !NT_SUCCESS(CleanupStatus);
    static WCHAR EntryOkName[] = L"MtkThermalD0EntryDiag";
    static const UNICODE_STRING EntryOk = {sizeof(EntryOkName) - sizeof(WCHAR), sizeof(EntryOkName), EntryOkName};
    static WCHAR EntryFailName[] = L"MtkThermalD0EntryFailDiag";
    static const UNICODE_STRING EntryFail = {sizeof(EntryFailName) - sizeof(WCHAR), sizeof(EntryFailName), EntryFailName};
    static WCHAR ExitOkName[] = L"MtkThermalD0ExitDiag";
    static const UNICODE_STRING ExitOk = {sizeof(ExitOkName) - sizeof(WCHAR), sizeof(ExitOkName), ExitOkName};
    static WCHAR ExitFailName[] = L"MtkThermalD0ExitFailDiag";
    static const UNICODE_STRING ExitFail = {sizeof(ExitFailName) - sizeof(WCHAR), sizeof(ExitFailName), ExitFailName};
    Name = Enter ? (Failed ? EntryFail : EntryOk) : (Failed ? ExitFail : ExitOk);
    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Handle, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE,
        WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
        (VOID)WdfRegistryAssignValue(Key, &Name, REG_BINARY, sizeof(Record), &Record);
        WdfRegistryClose(Key);
    }
    return (NTSTATUS)T70_TRACE_RESULT(Status);
}

static NTSTATUS NtcPowerDown(NTC_DEVICE *Device) {
    NTSTATUS Cleanup = STATUS_SUCCESS;
    Device->Online = FALSE;
    Device->LvtsStarted = FALSE;
    if (Device->EnabledPower) {
        if (NtcClockReady(Device)) {
            PULONG Misc = Device->Region[AdcRegisters] + AUXADC_MISC / sizeof(ULONG);
            ULONG Value = READ_REGISTER_ULONG(Misc);
            if (Value != MAXULONG) WRITE_REGISTER_ULONG(Misc, Value & ~AUXADC_POWER);
            else Cleanup = STATUS_DEVICE_DATA_ERROR;
        } else {
            Cleanup = STATUS_DEVICE_POWER_FAILURE;
        }
    }
    Device->EnabledPower = FALSE;
    /* Success means no write was needed or the original write was issued,
     * not that another MMIO read verified it. */
    return Cleanup;
}

NTSTATUS NtcRelease(WDFDEVICE Handle, WDFCMRESLIST Translated) {
    T70_TRACE_ENTRY();
    NTC_DEVICE *Device = NtcDevice(Handle);
    UNREFERENCED_PARAMETER(Translated);

    NtcPowerDown(Device);
    NtcUnmap(Device);
    if (Device->Sensor) {
        // Drop the handle on NTC0 so it can be stopped or removed freely.
        WdfWaitLockAcquire(Device->ProviderLock, NULL);
        if (Device->Provider) {
            WdfObjectDelete(Device->Provider);
            Device->Provider = NULL;
        }
        WdfWaitLockRelease(Device->ProviderLock);
    }
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static VOID LvtsRestoreClock(WDFDEVICE Handle, const NTC_DEVICE *Device) {
    ULONG Auxadc, Clock;
    if (!Device->Region[LvtsRcCalibration]) return;

    // An unreadable gate is left alone; LvtsRead then reports not ready.
    if (!NT_SUCCESS(NtcReadGates(Device, &Auxadc, &Clock)) ||
        Clock == MAXULONG || !(Clock & LVTS_GATE)) return;

    ACPI_EVAL_INPUT_BUFFER Input = {0};
    WDF_MEMORY_DESCRIPTOR Buffer;
    WDF_REQUEST_SEND_OPTIONS Options;
    Input.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    RtlCopyMemory(Input.MethodName, "LVON", sizeof(Input.MethodName));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Buffer, &Input, sizeof(Input));
    WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_SEC(1));

    // An unavailable method must leave AUXADC available. LvtsRead checks
    // the live gate and sensor configuration before using this bank.
    (VOID)WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(Handle), NULL,
        IOCTL_ACPI_EVAL_METHOD, &Buffer, NULL, &Options, NULL);
}

static unsigned int LvtsInitRead(void *Context, unsigned int Offset) {
    const NTC_DEVICE *Device = Context;
    return READ_REGISTER_ULONG(Device->Region[LvtsRegisters] + Offset / sizeof(ULONG));
}

static void LvtsInitWrite(void *Context, unsigned int Offset, unsigned int Value) {
    const NTC_DEVICE *Device = Context;
    WRITE_REGISTER_ULONG(Device->Region[LvtsRegisters] + Offset / sizeof(ULONG), Value);
}

static void LvtsInitDelay(void *Context, unsigned int Microseconds) {
    UNREFERENCED_PARAMETER(Context);
    if (Microseconds <= 50) {
        KeStallExecutionProcessor(Microseconds);
    } else {
        LARGE_INTEGER Interval;
        Interval.QuadPart = -10LL * Microseconds;
        KeDelayExecutionThread(KernelMode, FALSE, &Interval);
    }
}

static int LvtsInitReset(void *Context) {
    const NTC_DEVICE *Device = Context;
    ULONG Reset;
    return NT_SUCCESS(NtcEvalInteger(Device, "LVRS", &Reset)) && Reset == 1 && LvtsClockReady(Device);
}

static BOOLEAN LvtsStart(NTC_DEVICE *Device) {
    MTK_LVTS_CALIBRATION Trim;
    const MTK_LVTS_INIT_IO Io = {
        .Context = Device,
        .Read32 = LvtsInitRead,
        .Write32 = LvtsInitWrite,
        .DelayUs = LvtsInitDelay,
        .Reset = LvtsInitReset,
        .OwnedResetPending = &Device->LvtsResetPending,
    };

    // LVON leaves the domain clock enabled. D0Entry owns initialization
    // while the device's power-managed queues are stopped.
    return LvtsClockReady(Device) && LvtsReadCalibration(Device, &Trim) &&
        MtkThermalLvtsInitialize(&Io, &Trim) != 0;
}

static VOID NtcResumeThermalWaits(NTC_DEVICE *Device) {
    if (Device->ThermalWaitQueue) {
        WdfIoQueueStart(Device->ThermalWaitQueue);
        WdfSpinLockAcquire(Device->ThermalTimerLock);
        Device->ThermalStopping = FALSE;
        WdfSpinLockRelease(Device->ThermalTimerLock);
    }
}

NTSTATUS NtcD0Entry(WDFDEVICE Handle, WDF_POWER_DEVICE_STATE Previous) {
    T70_TRACE_POWER(Previous);
    NTC_DEVICE *Device = NtcDevice(Handle);
    PULONG Misc;
    ULONG Fuse, Value, Auxadc, Lvts, Stage;
    NTSTATUS Status = STATUS_SUCCESS, Detail = STATUS_SUCCESS, Cleanup = STATUS_SUCCESS;

    if (Device->Sensor) {
        Stage = ThermalProxy;
        if (!Device->Handle) { Status = STATUS_DEVICE_NOT_READY; goto Done; }
        Device->Online = TRUE;
        NtcResumeThermalWaits(Device);
        goto Done;
    }

    /* Same gate check, keeping the ACPI error separate from a closed gate. */
    Stage = ThermalResources;
    if (!Device->Region[AdcRegisters] || !Device->Region[Calibration]) {
        Status = STATUS_DEVICE_NOT_READY; goto Done;
    }
    Stage = ThermalClock;
    Detail = NtcReadGates(Device, &Auxadc, &Lvts);
    if (!NT_SUCCESS(Detail) || Auxadc == MAXULONG || (Auxadc & AUXADC_GATE)) {
        Status = STATUS_DEVICE_NOT_READY;
        if (NT_SUCCESS(Detail)) Detail = Auxadc == MAXULONG ? STATUS_DEVICE_DATA_ERROR : STATUS_DEVICE_POWER_FAILURE;
        goto Done;
    }
    Stage = ThermalCalibration;
    Fuse = READ_REGISTER_ULONG(Device->Region[Calibration]);
    if (Fuse == MAXULONG) { Status = STATUS_DEVICE_DATA_ERROR; goto Done; }
    Device->Gain = 0;
    Device->Offset = 0;
    if (Fuse & (1u << 20)) {
        Device->Gain = (LONG)((Fuse >> 10) & 0x3ffu) - 512;
        Device->Offset = (LONG)(Fuse & 0x3ffu) - 512;
    }

    Stage = ThermalControl;
    Misc = Device->Region[AdcRegisters] + AUXADC_MISC / sizeof(ULONG);
    Value = READ_REGISTER_ULONG(Misc);
    if (Value == MAXULONG) { Status = STATUS_DEVICE_DATA_ERROR; goto Done; }
    if (!(Value & AUXADC_POWER)) {
        WRITE_REGISTER_ULONG(Misc, Value | AUXADC_POWER);
        Device->EnabledPower = TRUE;
        NtcDelayMs();
        if (!NtcClockReady(Device)) {
            Stage = ThermalClockLost;
            Cleanup = NtcPowerDown(Device);
            Status = STATUS_DEVICE_POWER_FAILURE; goto Done;
        }
        Value = READ_REGISTER_ULONG(Misc);
        if (Value == MAXULONG || !(Value & AUXADC_POWER)) {
            Stage = ThermalPowerRejected;
            Detail = Value == MAXULONG ? STATUS_DEVICE_DATA_ERROR : STATUS_DEVICE_POWER_FAILURE;
            Cleanup = NtcPowerDown(Device);
            Status = STATUS_DEVICE_POWER_FAILURE; goto Done;
        }
    }
    LvtsRestoreClock(Handle, Device);
    Device->LvtsStarted = Device->WritableLvts && LvtsStart(Device);
    Stage = ThermalReady;
    if (Device->WritableLvts && !Device->LvtsStarted) {
        Stage = ThermalLvts;
        Detail = STATUS_DEVICE_NOT_READY;
    }
    Device->Online = TRUE;
    NtcResumeThermalWaits(Device);
Done:
    return NtcRecordPower(Handle, Device, TRUE, Stage, Previous, Status, Detail, Cleanup);
}

NTSTATUS NtcD0Exit(WDFDEVICE Handle, WDF_POWER_DEVICE_STATE Target) {
    T70_TRACE_POWER(Target);
    NTC_DEVICE *Device = NtcDevice(Handle);
    if (Device->ThermalWaitQueue) {
        WdfSpinLockAcquire(Device->ThermalTimerLock);
        Device->ThermalStopping = TRUE;
        Device->ThermalPollDue = 0;
        WdfSpinLockRelease(Device->ThermalTimerLock);
        WdfTimerStop(Device->ThermalTimer, TRUE);
        WdfIoQueuePurgeSynchronously(Device->ThermalWaitQueue);
    }
    NTSTATUS Cleanup = NtcPowerDown(Device);
    return NtcRecordPower(Handle, Device, FALSE, ThermalStop, Target,
        STATUS_SUCCESS, STATUS_SUCCESS, Cleanup);
}

static NTSTATUS NtcWaitSample(NTC_DEVICE *Device, PULONG Register, BOOLEAN Ready, PULONG Value) {
    ULONGLONG Counter;
    ULONGLONG Start = KeQueryInterruptTimePrecise(&Counter);
    do {
        ULONG Sample;
        if (!NtcClockReady(Device)) return STATUS_DEVICE_POWER_FAILURE;
        Sample = READ_REGISTER_ULONG(Register);
        if (Sample == MAXULONG) return STATUS_DEVICE_DATA_ERROR;
        if (((Sample & AUXADC_READY) != 0) == Ready) {
            *Value = Sample;
            return STATUS_SUCCESS;
        }
        NtcDelayMs();
    } while (KeQueryInterruptTimePrecise(&Counter) - Start < AUXADC_TIMEOUT_100NS);
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS NtcRead(NTC_DEVICE *Device, ULONG Channel, MTK_NTC_READING *Reading) {
    PULONG Adc, SampleReg;
    ULONG Trigger = 1u << Channel, Code;
    NTSTATUS Status;
    MTK_THERMAL_SAMPLE Sample;
    LONG Calibrated, ProcessedMv;
    unsigned int DeciKelvin;

    if (!Device->Online || !NtcClockReady(Device)) return STATUS_DEVICE_NOT_READY;
    Adc = Device->Region[AdcRegisters];
    SampleReg = Adc + AUXADC_FIRST_SAMPLE / sizeof(ULONG) + Channel;
    WRITE_REGISTER_ULONG(Adc + AUXADC_TRIGGER_CLEAR / sizeof(ULONG), Trigger);
    Status = NtcWaitSample(Device, SampleReg, FALSE, &Code);
    if (!NT_SUCCESS(Status)) return Status;
    WRITE_REGISTER_ULONG(Adc + AUXADC_TRIGGER_SET / sizeof(ULONG), Trigger);
    KeStallExecutionProcessor(25);
    Status = NtcWaitSample(Device, SampleReg, TRUE, &Code);
    if (NtcClockReady(Device))
        WRITE_REGISTER_ULONG(Adc + AUXADC_TRIGGER_CLEAR / sizeof(ULONG), Trigger);
    if (!NT_SUCCESS(Status)) return Status;

    Code &= 0xfffu;
    // Both DTB channels have the same lookup table. The MT6765-compatible
    // vendor ADC returns processed millivolts after gain and offset correction.
    Calibrated = 4096 * ((LONG)Code - Device->Offset) / (4096 + Device->Gain);
    ProcessedMv = Calibrated * 1500 / 4096;
    if (!MtkThermalApNtcConvert(ProcessedMv, &Sample) || Sample.Clamped ||
        !MtkThermalToAcpi(Sample.MilliCelsius, &DeciKelvin))
        return STATUS_DEVICE_DATA_ERROR;
    Reading->RawCode = Code;
    Reading->MilliCelsius = Sample.MilliCelsius;
    Reading->DeciKelvin = DeciKelvin;
    return STATUS_SUCCESS;
}

static BOOLEAN LvtsClockReady(const NTC_DEVICE *Device) {
    ULONG Auxadc, Lvts;
    return Device->Region[LvtsRegisters] && NT_SUCCESS(NtcReadGates(Device, &Auxadc, &Lvts)) &&
        Lvts != MAXULONG && !(Lvts & LVTS_GATE);
}

/* The caller confirmed the LVTS gate open; this re-checks it after the sample
 * and before any further bank read, so a closing gate stops MMIO. */
static NTSTATUS LvtsSample(NTC_DEVICE *Device, ULONG Index, const MTK_LVTS_CALIBRATION *Trim,
                           MTK_NTC_READING *Reading) {
    PULONG Bank = Device->Region[LvtsRegisters] +
        (Index / 4) * (LVTS_BANK_BYTES / sizeof(ULONG));
    ULONG Slot = Index % 4;
    PULONG CalibrationRegister = Bank + LVTS_FIRST_CALIBRATION / sizeof(ULONG) + Slot;
    ULONG Monitor, CalibrationCode, Sample;
    int MilliCelsius;
    unsigned int DeciKelvin;

    Monitor = READ_REGISTER_ULONG(Bank);
    if (Monitor == MAXULONG || (Monitor & (LVTS_MON_ENABLE | (1u << Slot))) !=
            (LVTS_MON_ENABLE | (1u << Slot)) ||
        READ_REGISTER_ULONG(Bank + LVTS_CLOCK_ENABLE / 4) != 1 ||
        READ_REGISTER_ULONG(Bank + LVTS_SENSOR_SELECT / 4) != 0x13121110 ||
        READ_REGISTER_ULONG(Bank + LVTS_CALIBRATION_SCALE / 4) != 0x300)
        return STATUS_DEVICE_NOT_READY;
    CalibrationCode = READ_REGISTER_ULONG(CalibrationRegister);
    // Accept the handoff's direct factory code or the stock manual RCK
    // result for this same site.
    if (!CalibrationCode || CalibrationCode > 0xffffff ||
        (!Device->LegacyLvts && CalibrationCode != Trim->CountR[Index] &&
         !MtkThermalLvtsCalibrationMatches(Trim, Index, CalibrationCode)))
        return STATUS_DEVICE_DATA_ERROR;
    Sample = READ_REGISTER_ULONG(Bank + LVTS_FIRST_SAMPLE / 4 + Slot);
    if (!LvtsClockReady(Device) || READ_REGISTER_ULONG(Bank) != Monitor ||
        READ_REGISTER_ULONG(CalibrationRegister) != CalibrationCode ||
        !(Sample & LVTS_SAMPLE_VALID) || Sample == MAXULONG)
        return STATUS_DEVICE_NOT_READY;
    Sample &= 0xffffu;
    if (!MtkThermalLvtsConvert(Sample, Trim->Golden, &MilliCelsius) ||
        !MtkThermalToAcpi(MilliCelsius, &DeciKelvin))
        return STATUS_DEVICE_DATA_ERROR;
    *Reading = (MTK_NTC_READING){Sample, MilliCelsius, DeciKelvin};
    return STATUS_SUCCESS;
}

static BOOLEAN LvtsReadCalibration(const NTC_DEVICE *Device, MTK_LVTS_CALIBRATION *Trim) {
    unsigned int Words[MTK_LVTS_EFUSE_WORDS];
    if (Device->LegacyLvts) {
        ULONG Word = READ_REGISTER_ULONG(Device->Region[LvtsCalibration]);
        if (Word == MAXULONG || !(Word >> 24)) return FALSE;
        Trim->Golden = Word >> 24;
        return TRUE;
    }

    for (ULONG Index = 0; Index < MTK_LVTS_EFUSE_DATA1_WORDS; Index++) {
        Words[Index] = READ_REGISTER_ULONG(Device->Region[LvtsCalibration] + Index);
    }
    Words[MTK_LVTS_EFUSE_DATA1_WORDS] = READ_REGISTER_ULONG(Device->Region[LvtsRcCalibration]);
    return MtkThermalLvtsCalibration(Words, Trim) != 0;
}

static NTSTATUS LvtsRead(NTC_DEVICE *Device, ULONG SensorId, MTK_NTC_READING *Reading) {
    ULONG First = SensorId ? SensorId - 1 : 0;
    ULONG End = SensorId ? SensorId : MTK_SOC_SENSOR_COUNT;
    MTK_LVTS_CALIBRATION Trim;
    MTK_NTC_READING Best;

    if (!Device->Online) return STATUS_DEVICE_NOT_READY;
    if (!Device->Region[LvtsRegisters]) return STATUS_NOT_SUPPORTED;
    if (!LvtsClockReady(Device)) return STATUS_DEVICE_NOT_READY;
    if (!LvtsReadCalibration(Device, &Trim)) return STATUS_DEVICE_DATA_ERROR;
    if (Device->WritableLvts && !Device->LvtsStarted) return STATUS_DEVICE_NOT_READY;
    for (ULONG Index = First; Index < End; Index++) {
        MTK_NTC_READING Sample;
        NTSTATUS Status = LvtsSample(Device, Index, &Trim, &Sample);
        if (!NT_SUCCESS(Status)) return Status;
        if (Index == First || Sample.MilliCelsius > Best.MilliCelsius) Best = Sample;
    }
    *Reading = Best;
    return STATUS_SUCCESS;
}

/* Open the selected NTC0 or BTIF interface; the caller holds ProviderLock. The framework closes
 * the target when NTC0 is query-removed and reopens it if the removal is
 * canceled. After a completed removal the target is closed, and this opens
 * whichever NTC0 instance has registered since. */
static NTSTATUS SensorOpenProvider(NTC_DEVICE *Device) {
    PWSTR Paths = NULL;
    UNICODE_STRING Name;
    WDF_IO_TARGET_OPEN_PARAMS Params;
    WDFIOTARGET Target;
    ULONG Length = 0;
    NTSTATUS Status;

    if (Device->Provider) {
        WDF_IO_TARGET_STATE State = WdfIoTargetGetState(Device->Provider);
        if (State == WdfIoTargetStarted) return STATUS_SUCCESS;
        if (State != WdfIoTargetClosed && State != WdfIoTargetDeleted) return STATUS_DEVICE_NOT_READY;
        WdfObjectDelete(Device->Provider);
        Device->Provider = NULL;
    }

    const GUID *Class = Device->SensorChannel == CONSYS_CHANNEL ?
        &MtkBtifTemperatureInterface : &GUID_DEVINTERFACE_MTK_NTC;
    Status = IoGetDeviceInterfaces(Class, NULL, 0, &Paths);
    if (Status != STATUS_SUCCESS) {
        if (Paths) ExFreePool(Paths);
        return NT_SUCCESS(Status) ? STATUS_DEVICE_NOT_READY : Status;
    }
    if (!Paths) return STATUS_DEVICE_NOT_READY;
    while (Length < SENSOR_PATH_CHARS && Paths[Length]) Length++;
    if (!Length) {
        Status = STATUS_DEVICE_NOT_READY;
    } else if (Length >= SENSOR_PATH_CHARS || Paths[Length + 1]) {
        // Each channel has a unique provider. Never guess among several.
        Status = STATUS_DEVICE_CONFIGURATION_ERROR;
    } else {
        Name.Buffer = Paths;
        Name.Length = (USHORT)(Length * sizeof(WCHAR));
        Name.MaximumLength = Name.Length;
        Status = WdfIoTargetCreate(Device->Handle, WDF_NO_OBJECT_ATTRIBUTES, &Target);
        if (NT_SUCCESS(Status)) {
            WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Params, &Name, FILE_READ_DATA);
            Params.ShareAccess = FILE_SHARE_READ | FILE_SHARE_WRITE;
            Status = WdfIoTargetOpen(Target, &Params);
            if (NT_SUCCESS(Status)) Device->Provider = Target;
            else WdfObjectDelete(Target);
        }
    }
    ExFreePool(Paths);
    return Status;
}

/* MT6366 never maps a second PMIC window. PRM serializes access with
 * the gauge. Publish the calibration only after a complete transaction. */
static NTSTATUS PmicSensorRead(NTC_DEVICE *Device, MTK_NTC_READING *Reading) {
    ULONG Site = Device->SensorChannel - PMIC_CHANNEL_BASE;
    USHORT Raw = 0;
    int Temperature;
    unsigned int Kelvin;
    MALI_RESULT Result;
    NTSTATUS Status = STATUS_DEVICE_DATA_ERROR;
    WdfWaitLockAcquire(Device->ProviderLock, NULL);
    Result = MtkSpmPmicPrmReadThermalSite(Site, &Raw,
        Device->PmicTrimValid ? NULL : Device->PmicTrim);
    if (Result != MaliOk) {
        Status = Result == MaliTimeout ? STATUS_IO_TIMEOUT : STATUS_DEVICE_NOT_READY;
    } else if (Raw && Raw <= 0xfffu &&
               MtkThermalPmicConvert(Device->PmicTrim, Site, (Raw * 1800u) >> 12, &Temperature) &&
               MtkThermalToAcpi(Temperature, &Kelvin)) {
        Device->PmicTrimValid = TRUE;
        *Reading = (MTK_NTC_READING){Raw, Temperature, Kelvin};
        Status = STATUS_SUCCESS;
    }
    WdfWaitLockRelease(Device->ProviderLock);
    return Status;
}

/* Query the one active BTIF owner. Do not acquire a second radio lease
 * or publish the vendor thermal fallback while the radio is unavailable. */
static NTSTATUS ConnSensorRead(NTC_DEVICE *Device, MTK_NTC_READING *Reading) {
    LONG Celsius = 0;
    unsigned int Kelvin;
    ULONG_PTR Bytes = 0;
    WDF_MEMORY_DESCRIPTOR Output;
    WDF_REQUEST_SEND_OPTIONS Options;
    NTSTATUS Status;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Output, &Celsius, sizeof(Celsius));
    WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_SEC(1));
    WdfWaitLockAcquire(Device->ProviderLock, NULL);
    Status = SensorOpenProvider(Device);
    if (Status == STATUS_SUCCESS)
        Status = WdfIoTargetSendIoctlSynchronously(Device->Provider, NULL, IOCTL_MTK_BTIF_TEMPERATURE,
                                                   NULL, &Output, &Options, &Bytes);
    WdfWaitLockRelease(Device->ProviderLock);
    if (Status != STATUS_SUCCESS) return NT_SUCCESS(Status) ? STATUS_DEVICE_NOT_READY : Status;
    if (Bytes != sizeof(Celsius) || Celsius < -40 || Celsius > 125 ||
        !MtkThermalToAcpi(Celsius * 1000, &Kelvin)) return STATUS_DEVICE_DATA_ERROR;
    *Reading = (MTK_NTC_READING){0, Celsius * 1000, Kelvin};
    return STATUS_SUCCESS;
}

static NTSTATUS SensorRead(NTC_DEVICE *Device, MTK_NTC_READING *Reading) {
    BOOLEAN Lvts = Device->SensorChannel > LVTS_CHANNEL_BASE;
    ULONG Channel = Lvts ? Device->SensorChannel - LVTS_CHANNEL_BASE : Device->SensorChannel;
    ULONG Code = Lvts ? IOCTL_MTK_READ_SOC_TEMP : IOCTL_MTK_READ_NTC;
    MTK_NTC_READING Sample = {0};
    WDF_MEMORY_DESCRIPTOR Input, Output;
    WDF_REQUEST_SEND_OPTIONS Options;
    ULONG_PTR Returned = 0;
    unsigned int DeciKelvin;
    NTSTATUS Status;

    if (!Device->Online) return STATUS_DEVICE_NOT_READY;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    if (Device->SensorChannel == CONSYS_CHANNEL) return ConnSensorRead(Device, Reading);
    if (Device->SensorChannel >= PMIC_CHANNEL_BASE) return PmicSensorRead(Device, Reading);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Input, &Channel, sizeof(Channel));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Output, &Sample, sizeof(Sample));
    WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_SEC(1));
    WdfWaitLockAcquire(Device->ProviderLock, NULL);
    Status = SensorOpenProvider(Device);
    if (NT_SUCCESS(Status))
        Status = WdfIoTargetSendIoctlSynchronously(Device->Provider, NULL, Code,
            &Input, &Output, &Options, &Returned);
    WdfWaitLockRelease(Device->ProviderLock);
    if (!NT_SUCCESS(Status)) return Status;
    // LVTS has a nonzero 16-bit sample. AUXADC has a 12-bit sample.
    if (Returned != sizeof(Sample) ||
        (Lvts ? (!Sample.RawCode || Sample.RawCode > 0xffffu) : Sample.RawCode > 0xfffu) ||
        !MtkThermalToAcpi(Sample.MilliCelsius, &DeciKelvin) || DeciKelvin != Sample.DeciKelvin)
        return STATUS_DEVICE_DATA_ERROR;
    *Reading = Sample;
    return STATUS_SUCCESS;
}

/* The temperature reported by IOCTL_THERMAL_READ_TEMPERATURE: the hottest
 * LVTS site for NTC0, the configured thermistor for a sensor device. */
static NTSTATUS NtcThermalSample(NTC_DEVICE *Device, MTK_NTC_READING *Reading) {
    return Device->Sensor ? SensorRead(Device, Reading) : LvtsRead(Device, 0, Reading);
}

// A board thermistor changes over seconds; LVTS follows the die directly.
static ULONGLONG NtcThermalPollInterval(const NTC_DEVICE *Device) {
    return Device->Sensor ? SENSOR_POLL_100NS : THERMAL_POLL_100NS;
}

static ULONGLONG NtcThermalNow(VOID) {
    ULONGLONG Counter;
    return KeQueryInterruptTimePrecise(&Counter);
}

static BOOLEAN NtcThermalDue(const NTC_THERMAL_WAIT *Wait, ULONG Temperature, ULONGLONG Now) {
    return Temperature < Wait->Low || Temperature > Wait->High || Now >= Wait->Deadline;
}

static VOID NtcScheduleThermalPoll(NTC_DEVICE *Device, ULONGLONG Deadline) {
    WdfSpinLockAcquire(Device->ThermalTimerLock);
    if (!Device->ThermalStopping) {
        ULONGLONG Now = NtcThermalNow();
        ULONGLONG Due = min(Deadline, Now + NtcThermalPollInterval(Device));
        if (!Device->ThermalPollDue || Due < Device->ThermalPollDue) {
            Device->ThermalPollDue = Due;
            WdfTimerStart(Device->ThermalTimer, Due > Now ? -(LONGLONG)(Due - Now) : -1);
        }
    }
    WdfSpinLockRelease(Device->ThermalTimerLock);
}

static VOID NtcThermalComplete(WDFREQUEST Request, NTSTATUS Status, ULONG Temperature) {
    PULONG Output;
    if (NT_SUCCESS(Status)) {
        Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*Output), (PVOID *)&Output, NULL);
        if (NT_SUCCESS(Status)) *Output = Temperature;
    }
    WdfRequestCompleteWithInformation(Request, Status, NT_SUCCESS(Status) ? sizeof(Temperature) : 0);
}

VOID NtcThermalPoll(WDFTIMER Timer) {
    NTC_DEVICE *Device = NtcDevice(WdfTimerGetParentObject(Timer));
    WDFREQUEST Found, Request;
    MTK_NTC_READING Reading = {0};
    NTSTATUS Status;
    BOOLEAN Stopping;

    WdfSpinLockAcquire(Device->ThermalTimerLock);
    Device->ThermalPollDue = 0;
    Stopping = Device->ThermalStopping;
    WdfSpinLockRelease(Device->ThermalTimerLock);
    if (Stopping || !NT_SUCCESS(WdfIoQueueFindRequest(Device->ThermalWaitQueue, NULL, NULL, NULL, &Found)))
        return;

    NTC_THERMAL_WAIT Wait = *NtcThermalWait(Found);
    Status = NtcThermalSample(Device, &Reading);
    if (!NT_SUCCESS(Status) || NtcThermalDue(&Wait, Reading.DeciKelvin, NtcThermalNow())) {
        // Cancellation can remove a request between Find and Retrieve.
        if (NT_SUCCESS(WdfIoQueueRetrieveFoundRequest(Device->ThermalWaitQueue, Found, &Request)))
            NtcThermalComplete(Request, Status, Reading.DeciKelvin);
    } else {
        NtcScheduleThermalPoll(Device, Wait.Deadline);
    }
    WdfObjectDereference(Found);
}

static VOID NtcThermalRead(NTC_DEVICE *Device, WDFREQUEST Request, size_t OutputLength, size_t InputLength) {
    PTHERMAL_WAIT_READ Input;
    NTC_THERMAL_WAIT Wait;
    MTK_NTC_READING Reading = {0};
    NTSTATUS Status;
    ULONG Pending;

    if (InputLength < sizeof(*Input) || OutputLength < sizeof(ULONG)) {
        NtcThermalComplete(Request, STATUS_BUFFER_TOO_SMALL, 0);
        return;
    }
    Status = WdfRequestRetrieveInputBuffer(Request, sizeof(*Input), (PVOID *)&Input, NULL);
    if (!NT_SUCCESS(Status) || Input->LowTemperature > Input->HighTemperature) {
        NtcThermalComplete(Request, NT_SUCCESS(Status) ? STATUS_INVALID_PARAMETER : Status, 0);
        return;
    }
    Wait.Low = Input->LowTemperature;
    Wait.High = Input->HighTemperature;
    Wait.Deadline = Input->Timeout == THERMAL_WAIT_READ_TIMEOUT_NONE ? MAXULONGLONG :
        NtcThermalNow() + (ULONGLONG)Input->Timeout * 10000;
    Status = NtcThermalSample(Device, &Reading);
    if (!NT_SUCCESS(Status) || NtcThermalDue(&Wait, Reading.DeciKelvin, NtcThermalNow())) {
        NtcThermalComplete(Request, Status, Reading.DeciKelvin);
        return;
    }

    // The default queue is sequential. A threshold wait moves to its own
    // queue so ACPI can still ask for an immediate sample while it is pending.
    WdfIoQueueGetState(Device->ThermalWaitQueue, &Pending, NULL);
    if (Pending) {
        NtcThermalComplete(Request, STATUS_DEVICE_BUSY, 0);
        return;
    }
    *NtcThermalWait(Request) = Wait;
    Status = WdfRequestForwardToIoQueue(Request, Device->ThermalWaitQueue);
    if (!NT_SUCCESS(Status)) {
        NtcThermalComplete(Request, Status, 0);
        return;
    }
    NtcScheduleThermalPoll(Device, Wait.Deadline);
}

VOID NtcIoControl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutputLength, size_t InputLength, ULONG Code) {
    NTC_DEVICE *Device = NtcDevice(WdfIoQueueGetDevice(Queue));
    NTSTATUS Status;
    ULONG Channel;
    PULONG Input;
    MTK_NTC_READING Reading;
    MTK_NTC_READING *Output;

    if (Code == IOCTL_THERMAL_READ_TEMPERATURE) {
        NtcThermalRead(Device, Request, OutputLength, InputLength);
        return;
    }

    // Raw channel and LVTS reads belong to NTC0, the owner of the hardware.
    if ((Code != IOCTL_MTK_READ_NTC && Code != IOCTL_MTK_READ_SOC_TEMP) || Device->Sensor) {
        Status = STATUS_INVALID_DEVICE_REQUEST;
    } else if (InputLength != sizeof(ULONG)) {
        Status = STATUS_INVALID_PARAMETER;
    } else if (OutputLength < sizeof(Reading)) {
        Status = STATUS_BUFFER_TOO_SMALL;
    } else {
        Status = WdfRequestRetrieveInputBuffer(Request, sizeof(*Input), (PVOID *)&Input, NULL);
        if (NT_SUCCESS(Status)) {
            Channel = *Input;
            ULONG MaxChannel = Code == IOCTL_MTK_READ_NTC ? 1 : MTK_SOC_SENSOR_COUNT;
            Status = Channel > MaxChannel ? STATUS_INVALID_PARAMETER :
                WdfRequestRetrieveOutputBuffer(Request, sizeof(*Output), (PVOID *)&Output, NULL);
            if (NT_SUCCESS(Status)) {
                Status = Code == IOCTL_MTK_READ_NTC ? NtcRead(Device, Channel, &Reading) :
                    LvtsRead(Device, Channel, &Reading);
                if (NT_SUCCESS(Status)) *Output = Reading;
            }
        }
    }
    WdfRequestCompleteWithInformation(Request, Status, NT_SUCCESS(Status) ? sizeof(Reading) : 0);
}

/* True if a REG_MULTI_SZ hardware ID list names a per-site sensor device. */
static BOOLEAN NtcIdsNameSensor(PCWSTR Ids, size_t Bytes) {
    static const WCHAR Sensor[] = L"ACPI\\HANA679C";
    size_t Count = Bytes / sizeof(WCHAR), Start = 0;

    while (Start < Count && Ids[Start]) {
        size_t Length = 0;
        BOOLEAN Match = TRUE;
        while (Start + Length < Count && Ids[Start + Length]) {
            WCHAR Char = Ids[Start + Length];
            if (Char >= L'a' && Char <= L'z') Char = (WCHAR)(Char - L'a' + L'A');
            if (Length >= ARRAYSIZE(Sensor) - 1 || Char != Sensor[Length]) Match = FALSE;
            Length++;
        }
        if (Start + Length == Count) return FALSE;  // Not terminated.
        if (Match && Length == ARRAYSIZE(Sensor) - 1) return TRUE;
        Start += Length + 1;
    }
    return FALSE;
}

static NTSTATUS NtcQueryRole(PWDFDEVICE_INIT Init, BOOLEAN *Sensor) {
    WDFMEMORY Memory;
    size_t Bytes = 0;
    PCWSTR Ids;
    NTSTATUS Status = WdfFdoInitAllocAndQueryProperty(Init, DevicePropertyHardwareID,
        NonPagedPoolNx, WDF_NO_OBJECT_ATTRIBUTES, &Memory);
    if (!NT_SUCCESS(Status)) return Status;
    Ids = WdfMemoryGetBuffer(Memory, &Bytes);
    *Sensor = Ids && NtcIdsNameSensor(Ids, Bytes);
    WdfObjectDelete(Memory);
    return STATUS_SUCCESS;
}

NTSTATUS NtcAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init) {
    T70_TRACE_ENTRY();
    WDF_PNPPOWER_EVENT_CALLBACKS Power;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_IO_QUEUE_CONFIG Queue;
    WDF_TIMER_CONFIG Timer;
    WDFDEVICE Device;
    NTC_DEVICE *State;
    BOOLEAN Sensor = FALSE;
    NTSTATUS Status;
    UNREFERENCED_PARAMETER(Driver);

    Status = NtcQueryRole(Init, &Sensor);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Power);
    Power.EvtDevicePrepareHardware = NtcPrepare;
    Power.EvtDeviceReleaseHardware = NtcRelease;
    Power.EvtDeviceD0Entry = NtcD0Entry;
    Power.EvtDeviceD0Exit = NtcD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Power);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, NTC_THERMAL_WAIT);
    WdfDeviceInitSetRequestAttributes(Init, &Attributes);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, NTC_DEVICE);
    Status = WdfDeviceCreate(&Init, &Attributes, &Device);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&Queue, WdfIoQueueDispatchSequential);
    Queue.PowerManaged = WdfTrue;
    Queue.EvtIoDeviceControl = NtcIoControl;
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ExecutionLevel = WdfExecutionLevelPassive;
    Status = WdfIoQueueCreate(Device, &Queue, &Attributes, WDF_NO_HANDLE);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);

    State = NtcDevice(Device);
    State->Sensor = Sensor;
    State->ThermalStopping = TRUE;
    WDF_IO_QUEUE_CONFIG_INIT(&Queue, WdfIoQueueDispatchManual);
    Queue.PowerManaged = WdfFalse;
    Status = WdfIoQueueCreate(Device, &Queue, WDF_NO_OBJECT_ATTRIBUTES, &State->ThermalWaitQueue);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);

    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = Device;
    Status = WdfSpinLockCreate(&Attributes, &State->ThermalTimerLock);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);

    WDF_TIMER_CONFIG_INIT(&Timer, NtcThermalPoll);
    Timer.AutomaticSerialization = FALSE;
    Attributes.ExecutionLevel = WdfExecutionLevelPassive;
    Status = WdfTimerCreate(&Timer, &Attributes, &State->ThermalTimer);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);

    if (Sensor) {
        // A sensor serves only the thermal zone; it does not publish the
        // NTC interface, which would make it its own provider.
        WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
        Attributes.ParentObject = Device;
        return (NTSTATUS)T70_TRACE_RESULT(WdfWaitLockCreate(&Attributes, &State->ProviderLock));
    }
    return (NTSTATUS)T70_TRACE_RESULT(WdfDeviceCreateDeviceInterface(Device, &GUID_DEVINTERFACE_MTK_NTC, NULL));
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING Path) {
    T70_TRACE_ENTRY();
    WDF_DRIVER_CONFIG Config;
    WDF_DRIVER_CONFIG_INIT(&Config, NtcAdd);
    return (NTSTATUS)T70_TRACE_RESULT(WdfDriverCreate(Driver, Path, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE));
}

#undef T70_TRACE_DRIVER
