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
#define LVTS_FIRST_SAMPLE 0x90
// polling-delay of the stock thermal zones that poll: 500 ms for the GPU
// junction (effective.dtb gpu2, passive at 85 C) and 1000 ms off the die.
#define THERMAL_POLL_100NS 5000000ULL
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
typedef enum { AdcRegisters, LvtsRegisters, ResourceCount } NTC_RESOURCE;
static const struct {
    ULONG Address;
    ULONG Length;
} NtcResources[ResourceCount] = {
    {0x11001000, 0x1000},
    {0x1100b000, 0x1000},
};

/* The factory trim. The stock nvmem provider "mediatek,devinfo" is not the
 * efuse block at 0x11c10000: it serves offset R as word R / 4 of the array LK
 * passed in /chosen atag,devinfo (mtk-devinfo.c mtk_reg_read). LK fills that
 * array from its own address table (stock LK 0xb2100), which has word 109 at
 * 0x11c101a4 and word 113 at 0x11c101b4. The firmware republishes the array
 * unchanged, a count and then the words, and \_SB.NTC0.DVIN returns it. */
#define DEVINFO_WORDS 220u
#define DEVINFO_AUXADC (0x198u / 4)     // auxadc mediatek,cali-efuse-reg-offset
#define DEVINFO_LVTS_DATA1 (0x1b4u / 4) // lvts e_data1, 11 words
#define DEVINFO_LVTS_DATA2 (0x2f8u / 4) // lvts e_data2, the first of its 2 words
C_ASSERT(DEVINFO_LVTS_DATA1 + MTK_LVTS_EFUSE_DATA1_WORDS <= DEVINFO_WORDS && DEVINFO_LVTS_DATA2 < DEVINFO_WORDS);
#define NTC_DEVINFO_BYTES ((1u + DEVINFO_WORDS) * (ULONG)sizeof(ULONG))
#define NTC_GATE_BYTES 8u
#define NTC_EVAL_BYTES(Bytes) (FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data) + (Bytes))
C_ASSERT(NTC_EVAL_BYTES(NTC_GATE_BYTES) >= sizeof(ACPI_EVAL_OUTPUT_BUFFER));

typedef struct {
    WDFDEVICE Handle;
    PULONG Region[ResourceCount];
    /* LK's trim words, or zeros: those of a chip without calibration. */
    BOOLEAN TrimFromLk;
    ULONG AdcTrim;
    unsigned int LvtsTrim[MTK_LVTS_EFUSE_WORDS];
    LONG Gain;
    LONG Offset;
    BOOLEAN EnabledPower;
    BOOLEAN Online;
    BOOLEAN LvtsStarted;
    ULONG LvtsGolden;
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

/* Evaluate a method of this device that returns one buffer of Bytes bytes.
 * Output has room for it. Only callable at PASSIVE_LEVEL; any IRQL, transport
 * or format failure is reported as an error. */
static NTSTATUS NtcEvalBuffer(const NTC_DEVICE *Device, const char Name[4],
                              ACPI_EVAL_OUTPUT_BUFFER *Output, ULONG Bytes) {
    ACPI_EVAL_INPUT_BUFFER Input = {0};
    WDF_MEMORY_DESCRIPTOR InputMemory, OutputMemory;
    WDF_REQUEST_SEND_OPTIONS Options;
    ULONG_PTR Returned = 0;
    NTSTATUS Status;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !Device->Handle) return STATUS_INVALID_DEVICE_STATE;
    Input.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    RtlCopyMemory(Input.MethodName, Name, sizeof(Input.MethodName));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&InputMemory, &Input, sizeof(Input));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&OutputMemory, Output, NTC_EVAL_BYTES(Bytes));
    WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_SEC(1));
    Status = WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(Device->Handle), NULL,
        IOCTL_ACPI_EVAL_METHOD, &InputMemory, &OutputMemory, &Options, &Returned);
    if (!NT_SUCCESS(Status)) return Status;
    if (Returned != NTC_EVAL_BYTES(Bytes) || Output->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE ||
        Output->Length != NTC_EVAL_BYTES(Bytes) || Output->Count != 1 ||
        Output->Argument[0].Type != ACPI_METHOD_ARGUMENT_BUFFER || Output->Argument[0].DataLength != Bytes)
        return STATUS_DEVICE_DATA_ERROR;
    return STATUS_SUCCESS;
}

static ULONG NtcWord(const UCHAR *Data, ULONG Index) {
    Data += Index * sizeof(ULONG);
    return (ULONG)Data[0] | ((ULONG)Data[1] << 8) | ((ULONG)Data[2] << 16) | ((ULONG)Data[3] << 24);
}

/* CKST. Both gates are checked at D0 entry and then stay open: the AUXADC gate
 * is the _PR0 power resource of NTC0, and nothing closes the LVTS gate. */
static NTSTATUS NtcReadGates(const NTC_DEVICE *Device, PULONG AuxadcStatus, PULONG LvtsStatus) {
    union {
        ACPI_EVAL_OUTPUT_BUFFER Header;
        UCHAR Bytes[NTC_EVAL_BYTES(NTC_GATE_BYTES)];
    } Output = {0};
    NTSTATUS Status = NtcEvalBuffer(Device, "CKST", &Output.Header, NTC_GATE_BYTES);

    if (!NT_SUCCESS(Status)) return Status;
    *AuxadcStatus = NtcWord(Output.Header.Argument[0].Data, 0);
    *LvtsStatus = NtcWord(Output.Header.Argument[0].Data, 1);
    return STATUS_SUCCESS;
}

/* DVIN, once per start: fuses do not change. Without LK's words (firmware from
 * before 12/26/2026 has no NTC0.DVIN, and without LK's property it returns an
 * empty buffer) the trim stays zero, and the stock rule for a blank chip
 * applies: AUXADC uncorrected, LVTS golden 60 and the default counts. */
static VOID NtcReadTrim(NTC_DEVICE *Device) {
    union {
        ACPI_EVAL_OUTPUT_BUFFER Header;
        UCHAR Bytes[NTC_EVAL_BYTES(NTC_DEVINFO_BYTES)];
    } Output = {0};
    const UCHAR *Count = Output.Header.Argument[0].Data, *Words = Count + sizeof(ULONG);

    Device->AdcTrim = 0;
    RtlZeroMemory(Device->LvtsTrim, sizeof(Device->LvtsTrim));
    Device->TrimFromLk = NT_SUCCESS(NtcEvalBuffer(Device, "DVIN", &Output.Header, NTC_DEVINFO_BYTES)) &&
        NtcWord(Count, 0) == DEVINFO_WORDS;
    if (!Device->TrimFromLk) return;
    Device->AdcTrim = NtcWord(Words, DEVINFO_AUXADC);
    for (ULONG Index = 0; Index < MTK_LVTS_EFUSE_DATA1_WORDS; Index++)
        Device->LvtsTrim[Index] = NtcWord(Words, DEVINFO_LVTS_DATA1 + Index);
    Device->LvtsTrim[MTK_LVTS_EFUSE_DATA1_WORDS] = NtcWord(Words, DEVINFO_LVTS_DATA2);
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

static VOID NtcDelayMs(VOID) {
    LARGE_INTEGER Interval;
    Interval.QuadPart = -10000;
    KeDelayExecutionThread(KernelMode, FALSE, &Interval);
}

static VOID NtcUnmap(NTC_DEVICE *Device) {
    for (ULONG Index = 0; Index < ResourceCount; Index++) {
        if (Device->Region[Index]) {
            MmUnmapIoSpace(Device->Region[Index], NtcResources[Index].Length);
            Device->Region[Index] = NULL;
        }
    }
    Device->LvtsStarted = FALSE;
    Device->LvtsResetPending = FALSE;
}

static BOOLEAN NtcResourceMatches(PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor, ULONG Index) {
    // Only the writability bits are contractual; ACPI may add other memory flags.
    return Descriptor && Descriptor->Type == CmResourceTypeMemory &&
        Descriptor->u.Memory.Start.QuadPart == NtcResources[Index].Address &&
        Descriptor->u.Memory.Length == NtcResources[Index].Length &&
        (Descriptor->Flags & CM_RESOURCE_MEMORY_WRITEABILITY_MASK) == CM_RESOURCE_MEMORY_READ_WRITE;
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

    // _CRS also lists efuse ranges for the drivers that took the trim from there.
    ULONG Count = WdfCmResourceListGetCount(Raw);
    if (Device->Region[AdcRegisters] || WdfCmResourceListGetCount(Translated) != Count)
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
    for (ULONG Index = 0; Index < ResourceCount; Index++) {
        ULONG At = 0;
        while (At < Count && !NtcResourceMatches(WdfCmResourceListGetDescriptor(Raw, At), Index)) At++;
        if (At == Count || !NtcResourceMatches(WdfCmResourceListGetDescriptor(Translated, At), Index))
            return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
    }

    Device->Handle = Handle;
    NtcReadTrim(Device);
    for (ULONG Index = 0; Index < ResourceCount; Index++) {
        PHYSICAL_ADDRESS Address;
        Address.QuadPart = NtcResources[Index].Address;
        Device->Region[Index] = MmMapIoSpaceEx(Address, NtcResources[Index].Length, PAGE_READWRITE | PAGE_NOCACHE);
        if (!Device->Region[Index]) {
            NtcUnmap(Device);
            return (NTSTATUS)T70_TRACE_RESULT(STATUS_INSUFFICIENT_RESOURCES);
        }
    }
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

enum THERMAL_POWER_STAGE {
    ThermalProxy=1, ThermalClock=3, ThermalCalibration,
    ThermalControl, ThermalPowerRejected=7, ThermalLvts, ThermalReady, ThermalStop
};
typedef struct {
    ULONG Version, Bytes, Stage, PowerState, Status, DetailStatus, CleanupStatus, Flags;
    ULONGLONG SystemTime, InterruptTime;
} THERMAL_POWER_RECORD;
C_ASSERT(sizeof(THERMAL_POWER_RECORD) == 48);

static VOID NtcSave(WDFDEVICE Handle, PCUNICODE_STRING Name, PVOID Record, ULONG Bytes) {
    WDFKEY Key;
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(Handle, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE,
        WDF_NO_OBJECT_ATTRIBUTES, &Key))) return;
    (VOID)WdfRegistryAssignValue(Key, Name, REG_BINARY, Bytes, Record);
    WdfRegistryClose(Key);
}

static NTSTATUS NtcRecordPower(WDFDEVICE Handle, const NTC_DEVICE *Device,
    BOOLEAN Enter, ULONG Stage, WDF_POWER_DEVICE_STATE State, NTSTATUS Status,
    NTSTATUS DetailStatus, NTSTATUS CleanupStatus) {
    LARGE_INTEGER Time;
    THERMAL_POWER_RECORD Record = {0};
    UNICODE_STRING Name;
    T70_TRACE_STAGE(Stage, Status, DetailStatus);
    Record.Version = 1;
    Record.Bytes = sizeof(Record);
    Record.Stage = Stage;
    Record.PowerState = State;
    Record.Status = (ULONG)Status;
    Record.DetailStatus = (ULONG)DetailStatus;
    Record.CleanupStatus = (ULONG)CleanupStatus;
    Record.Flags = (Device->Sensor ? 1u : 0u) | (Device->Online ? 2u : 0u) |
        (Device->LvtsStarted ? 8u : 0u) | (Device->LvtsResetPending ? 16u : 0u) |
        (Device->EnabledPower ? 32u : 0u) | (Device->TrimFromLk ? 64u : 0u);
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
    NtcSave(Handle, &Name, &Record, sizeof(Record));
    return (NTSTATUS)T70_TRACE_RESULT(Status);
}

static NTSTATUS NtcPowerDown(NTC_DEVICE *Device) {
    NTSTATUS Cleanup = STATUS_SUCCESS;
    Device->Online = FALSE;
    Device->LvtsStarted = FALSE;
    if (Device->EnabledPower) {
        PULONG Misc = Device->Region[AdcRegisters] + AUXADC_MISC / sizeof(ULONG);
        ULONG Value = READ_REGISTER_ULONG(Misc);
        if (Value != MAXULONG) WRITE_REGISTER_ULONG(Misc, Value & ~AUXADC_POWER);
        else Cleanup = STATUS_DEVICE_DATA_ERROR;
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

static BOOLEAN LvtsClockReady(const NTC_DEVICE *Device) {
    ULONG Auxadc, Lvts;
    return NT_SUCCESS(NtcReadGates(Device, &Auxadc, &Lvts)) && Lvts != MAXULONG && !(Lvts & LVTS_GATE);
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

static ULONG LvtsBankRead(const NTC_DEVICE *Device, ULONG Bank, ULONG Offset) {
    return READ_REGISTER_ULONG(Device->Region[LvtsRegisters] + (Bank * LVTS_BANK_BYTES + Offset) / sizeof(ULONG));
}

/* What gives a site a temperature: the sensing points each bank runs, and the
 * samples. A cold start also needs the factory RC counts. */
typedef struct {
    ULONG Golden, CountRc[MTK_LVTS_CONTROLLER_COUNT], Monitor[MTK_LVTS_CONTROLLER_COUNT];
    ULONG Sample[MTK_LVTS_SENSOR_COUNT];
} THERMAL_LVTS_RECORD;
C_ASSERT(sizeof(THERMAL_LVTS_RECORD) == 88);

static VOID LvtsRecord(const NTC_DEVICE *Device, const MTK_LVTS_CALIBRATION *Trim) {
    DECLARE_CONST_UNICODE_STRING(Name, L"MtkThermalLvtsDiag");
    THERMAL_LVTS_RECORD Record = {.Golden = Trim->Golden};
    for (ULONG Bank = 0; Bank < MTK_LVTS_CONTROLLER_COUNT; Bank++) {
        Record.CountRc[Bank] = Trim->CountRc[Bank];
        Record.Monitor[Bank] = LvtsBankRead(Device, Bank, 0);
    }
    for (ULONG Index = 0; Index < MTK_LVTS_SENSOR_COUNT; Index++)
        Record.Sample[Index] = LvtsBankRead(Device, Index / 4, LVTS_FIRST_SAMPLE + 4 * (Index % 4));
    NtcSave(Device->Handle, &Name, &Record, sizeof(Record));
}

static BOOLEAN LvtsStart(NTC_DEVICE *Device) {
    MTK_LVTS_CALIBRATION Trim;
    ACPI_EVAL_INPUT_BUFFER Input = {0};
    WDF_MEMORY_DESCRIPTOR Buffer;
    WDF_REQUEST_SEND_OPTIONS Options;
    BOOLEAN Started;
    const MTK_LVTS_INIT_IO Io = {
        .Context = Device,
        .Read32 = LvtsInitRead,
        .Write32 = LvtsInitWrite,
        .DelayUs = LvtsInitDelay,
        .Reset = LvtsInitReset,
        .OwnedResetPending = &Device->LvtsResetPending,
    };

    // LVON opens a closed gate and leaves it open, like clk_prepare_enable in
    // stock lvts_init. D0Entry owns initialization while the device's
    // power-managed queues are stopped.
    Input.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    RtlCopyMemory(Input.MethodName, "LVON", sizeof(Input.MethodName));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Buffer, &Input, sizeof(Input));
    WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_SEC(1));
    (VOID)WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(Device->Handle), NULL,
        IOCTL_ACPI_EVAL_METHOD, &Buffer, NULL, &Options, NULL);

    if (!LvtsClockReady(Device) || !MtkThermalLvtsCalibration(Device->LvtsTrim, &Trim)) return FALSE;
    Device->LvtsGolden = Trim.Golden;
    Started = MtkThermalLvtsInitialize(&Io, &Trim) != 0;
    LvtsRecord(Device, &Trim);
    return Started;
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
    ULONG Value, Auxadc, Lvts, Stage;
    NTSTATUS Status = STATUS_SUCCESS, Detail = STATUS_SUCCESS, Cleanup = STATUS_SUCCESS;

    if (Device->Sensor) {
        Stage = ThermalProxy;
        Device->Online = TRUE;
        NtcResumeThermalWaits(Device);
        goto Done;
    }

    /* Keep the ACPI error separate from a closed gate. */
    Stage = ThermalClock;
    Detail = NtcReadGates(Device, &Auxadc, &Lvts);
    if (!NT_SUCCESS(Detail) || Auxadc == MAXULONG || (Auxadc & AUXADC_GATE)) {
        Status = STATUS_DEVICE_NOT_READY;
        if (NT_SUCCESS(Detail)) Detail = Auxadc == MAXULONG ? STATUS_DEVICE_DATA_ERROR : STATUS_DEVICE_POWER_FAILURE;
        goto Done;
    }
    Stage = ThermalCalibration;
    if (Device->AdcTrim == MAXULONG) { Status = STATUS_DEVICE_DATA_ERROR; goto Done; }
    Device->Gain = 0;
    Device->Offset = 0;
    if (Device->AdcTrim & (1u << 20)) {
        Device->Gain = (LONG)((Device->AdcTrim >> 10) & 0x3ffu) - 512;
        Device->Offset = (LONG)(Device->AdcTrim & 0x3ffu) - 512;
    }

    Stage = ThermalControl;
    Misc = Device->Region[AdcRegisters] + AUXADC_MISC / sizeof(ULONG);
    Value = READ_REGISTER_ULONG(Misc);
    if (Value == MAXULONG) { Status = STATUS_DEVICE_DATA_ERROR; goto Done; }
    if (!(Value & AUXADC_POWER)) {
        WRITE_REGISTER_ULONG(Misc, Value | AUXADC_POWER);
        Device->EnabledPower = TRUE;
        NtcDelayMs();
        Value = READ_REGISTER_ULONG(Misc);
        if (Value == MAXULONG || !(Value & AUXADC_POWER)) {
            Stage = ThermalPowerRejected;
            Detail = Value == MAXULONG ? STATUS_DEVICE_DATA_ERROR : STATUS_DEVICE_POWER_FAILURE;
            Cleanup = NtcPowerDown(Device);
            Status = STATUS_DEVICE_POWER_FAILURE; goto Done;
        }
    }
    Device->LvtsStarted = LvtsStart(Device);
    Stage = ThermalReady;
    if (!Device->LvtsStarted) {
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

static EXT_CALLBACK NtcSamplePollReady;

static VOID NtcSamplePollReady(PEX_TIMER Timer, PVOID Context) {
    UNREFERENCED_PARAMETER(Timer);
    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
}

/* Like Linux readl_poll_timeout, take a final sample at the deadline. A
 * coarse Windows sleep may overshoot the entire hardware budget. Allocate
 * a high-resolution timer only if the first register read needs a retry. */
static NTSTATUS NtcWaitSample(PULONG Register, BOOLEAN Ready, PULONG Value) {
    ULONGLONG Counter;
    ULONGLONG Start = KeQueryInterruptTimePrecise(&Counter);
    PEX_TIMER Timer = NULL;
    BOOLEAN TimerAttempted = FALSE;
    KEVENT Poll;
    NTSTATUS Status;

    for (;;) {
        ULONGLONG Elapsed = KeQueryInterruptTimePrecise(&Counter) - Start;
        *Value = READ_REGISTER_ULONG(Register);
        if (*Value == MAXULONG) { Status = STATUS_DEVICE_DATA_ERROR; break; }
        if (((*Value & AUXADC_READY) != 0) == Ready) { Status = STATUS_SUCCESS; break; }
        if (Elapsed >= AUXADC_TIMEOUT_100NS) { Status = STATUS_IO_TIMEOUT; break; }
        if (!TimerAttempted) {
            TimerAttempted = TRUE;
            KeInitializeEvent(&Poll, SynchronizationEvent, FALSE);
            Timer = ExAllocateTimer(NtcSamplePollReady, &Poll, EX_TIMER_HIGH_RESOLUTION);
        }
        if (Timer) {
            (void)ExSetTimer(Timer, -(LONGLONG)min(10000ULL, AUXADC_TIMEOUT_100NS - Elapsed), 0, NULL);
            (void)KeWaitForSingleObject(&Poll, Executive, KernelMode, FALSE, NULL);
        } else {
            NtcDelayMs();
        }
    }
    if (Timer) (void)ExDeleteTimer(Timer, TRUE, TRUE, NULL);
    return Status;
}

/* Stock mt6577_auxadc_read (mt6577_auxadc.c:253-323), serialized by the queue. */
static NTSTATUS NtcRead(NTC_DEVICE *Device, ULONG Channel, MTK_NTC_READING *Reading) {
    PULONG Adc, SampleReg;
    ULONG Trigger = 1u << Channel, Code;
    NTSTATUS Status;
    MTK_THERMAL_SAMPLE Sample;
    LONG Calibrated, ProcessedMv;
    unsigned int DeciKelvin;

    if (!Device->Online) return STATUS_DEVICE_NOT_READY;
    Adc = Device->Region[AdcRegisters];
    SampleReg = Adc + AUXADC_FIRST_SAMPLE / sizeof(ULONG) + Channel;
    WRITE_REGISTER_ULONG(Adc + AUXADC_TRIGGER_CLEAR / sizeof(ULONG), Trigger);
    Status = NtcWaitSample(SampleReg, FALSE, &Code);
    if (!NT_SUCCESS(Status)) return Status;
    WRITE_REGISTER_ULONG(Adc + AUXADC_TRIGGER_SET / sizeof(ULONG), Trigger);
    KeStallExecutionProcessor(25);
    Status = NtcWaitSample(SampleReg, TRUE, &Code);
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

/* Stock lvts_read_tc_temperature and lvts_read_all_tc_temperature
 * (soc_temp_lvts.c:189-302): the low 16 bits are the sample, zero means none,
 * and the maximum covers the sites that have one. Bit 16 is no requirement: in
 * this filtered mode it is set only about 30% of the time (Linux 185673ca71d3). */
static NTSTATUS LvtsRead(NTC_DEVICE *Device, ULONG SensorId, MTK_NTC_READING *Reading) {
    ULONG First = SensorId ? SensorId - 1 : 0;
    ULONG End = SensorId ? SensorId : MTK_SOC_SENSOR_COUNT;
    MTK_NTC_READING Best = {0};

    if (!Device->LvtsStarted) return STATUS_DEVICE_NOT_READY;
    for (ULONG Index = First; Index < End; Index++) {
        ULONG Raw = LvtsBankRead(Device, Index / 4, LVTS_FIRST_SAMPLE + 4 * (Index % 4)) & 0xffffu;
        int MilliCelsius;
        unsigned int DeciKelvin;
        if (MtkThermalLvtsConvert(Raw, Device->LvtsGolden, &MilliCelsius) &&
            MtkThermalToAcpi(MilliCelsius, &DeciKelvin) &&
            (!Best.RawCode || MilliCelsius > Best.MilliCelsius))
            Best = (MTK_NTC_READING){Raw, MilliCelsius, DeciKelvin};
    }
    if (!Best.RawCode) return STATUS_DEVICE_NOT_READY;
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
 * LVTS site for NTC0, the configured site for a sensor device. */
static NTSTATUS NtcThermalSample(NTC_DEVICE *Device, MTK_NTC_READING *Reading) {
    return Device->Sensor ? SensorRead(Device, Reading) : LvtsRead(Device, 0, Reading);
}

static ULONGLONG NtcThermalPollInterval(const NTC_DEVICE *Device) {
    return Device->Sensor ? SENSOR_POLL_100NS : THERMAL_POLL_100NS;
}

static ULONGLONG NtcThermalNow(VOID) {
    ULONGLONG Counter;
    return KeQueryInterruptTimePrecise(&Counter);
}

/* A failed sample crosses no threshold; like the stock thermal core
 * (thermal_core.c thermal_zone_recheck), sample again at the next poll. An
 * error would make acpi.sys stall its device worker for a second. */
static BOOLEAN NtcThermalDue(const NTC_THERMAL_WAIT *Wait, NTSTATUS Status, ULONG Temperature) {
    return NtcThermalNow() >= Wait->Deadline ||
        (NT_SUCCESS(Status) && (Temperature < Wait->Low || Temperature > Wait->High));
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
    if (NtcThermalDue(&Wait, Status, Reading.DeciKelvin)) {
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
    if (NtcThermalDue(&Wait, Status, Reading.DeciKelvin)) {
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
    Timer.TolerableDelay = TolerableDelayUnlimited;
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
