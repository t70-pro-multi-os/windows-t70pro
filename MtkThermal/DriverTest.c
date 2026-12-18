// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#include <wdf.h>

static ULONG TestRead(PULONG Address);
static VOID TestWrite(PULONG Address, ULONG Value);
static PVOID TestMap(PHYSICAL_ADDRESS Address, SIZE_T Bytes, ULONG Protection);
static VOID TestUnmap(PVOID Address, SIZE_T Bytes);
static ULONGLONG TestTime(PULONGLONG Counter);
static NTSTATUS TestDelay(KPROCESSOR_MODE Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval);
static VOID TestStall(ULONG Microseconds);
static KIRQL CurrentIrql;
static KIRQL TestCurrentIrql(VOID) { return CurrentIrql; }
static NTSTATUS TestGetInterfaces(const GUID *Guid, PDEVICE_OBJECT Physical, ULONG Flags, PZZWSTR *List);
static VOID TestFreePool(PVOID Buffer);

#undef READ_REGISTER_ULONG
#undef KeGetCurrentIrql
#define KeGetCurrentIrql TestCurrentIrql
#undef WRITE_REGISTER_ULONG
#define READ_REGISTER_ULONG TestRead
#define WRITE_REGISTER_ULONG TestWrite
#define MmMapIoSpaceEx TestMap
#define MmUnmapIoSpace TestUnmap
#define KeQueryInterruptTimePrecise TestTime
#define KeDelayExecutionThread TestDelay
#define KeStallExecutionProcessor TestStall
#undef IoGetDeviceInterfaces
#undef ExFreePool
#define IoGetDeviceInterfaces TestGetInterfaces
#define ExFreePool TestFreePool
#include "../MtkSpm/PmicPrm.h"
static ULONG PmicSite, PmicLoads;
static USHORT PmicRaw;
static MALI_RESULT PmicResult;
static MALI_RESULT TestPmicSite(uint32_t Site, uint16_t *Raw, uint16_t *Trim) {
    PmicSite = Site;
    if (PmicResult != MaliOk) return PmicResult;
    if (Trim) {
        ++PmicLoads;
        for (ULONG I = 0; I < 6; I++) Trim[I] = 0;
    }
    *Raw = PmicRaw;
    return MaliOk;
}
static VOID TestSystemTime(PLARGE_INTEGER Time) { Time->QuadPart = 123456; }
#undef KeQuerySystemTime
#define KeQuerySystemTime TestSystemTime
static ULONG TestThermalDebug(ULONG Component, ULONG Level, PCSTR Format, ...) {
    UNREFERENCED_PARAMETER(Component); UNREFERENCED_PARAMETER(Level); UNREFERENCED_PARAMETER(Format);
    return 0;
}
#define DbgPrintEx TestThermalDebug
#define MtkSpmPmicPrmReadThermalSite TestPmicSite
#include "Driver.c"

#define HANDLE_OF(Type, Number) ((Type)(ULONG_PTR)(Number))
#define TEST_DEVICE HANDLE_OF(WDFDEVICE, 0x100)
#define TEST_QUEUE HANDLE_OF(WDFQUEUE, 0x101)
#define TEST_REQUEST HANDLE_OF(WDFREQUEST, 0x102)
#define TEST_RAW HANDLE_OF(WDFCMRESLIST, 0x103)
#define TEST_TRANSLATED HANDLE_OF(WDFCMRESLIST, 0x104)
#define TEST_WAIT_QUEUE HANDLE_OF(WDFQUEUE, 0x105)
#define TEST_TIMER HANDLE_OF(WDFTIMER, 0x106)
#define TEST_LOCK HANDLE_OF(WDFSPINLOCK, 0x107)
#define TEST_IMMEDIATE HANDLE_OF(WDFREQUEST, 0x108)
#define TEST_LOWER HANDLE_OF(WDFIOTARGET, 0x109)
#define TEST_PROVIDER HANDLE_OF(WDFIOTARGET, 0x10a)
#define TEST_WAIT_LOCK HANDLE_OF(WDFWAITLOCK, 0x10b)
#define TEST_MEMORY HANDLE_OF(WDFMEMORY, 0x10c)
#define TEST_INIT HANDLE_OF(PWDFDEVICE_INIT, 0x10d)
#define CHECK(Condition) do { if (!(Condition) && !Failure) Failure = __LINE__; } while (0)

static int Failure;
static WDFFUNC TestWdf[WdfFunctionTableNumEntries];
const WDFFUNC *WdfFunctions = TestWdf;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;
static NTC_DEVICE Device;
static CM_PARTIAL_RESOURCE_DESCRIPTOR Descriptors[2][ResourceCount];
static ULONG Registers[0x1000 / sizeof(ULONG)], Clock, Fuse, RawCode, TriggerMask;
static ULONG SocRegisters[0x1000 / sizeof(ULONG)], SocClock, SocReads, DescriptorCount;
static ULONG SocFuse[MTK_LVTS_EFUSE_DATA1_WORDS], SocRcFuse[2];
static ULONG SocWrites, LvtsResetCalls, LvtsResetResult;
static BOOLEAN StallLvtsCommand, WrongLvtsId;
static ULONG DeferLvtsSampleBank, DeferLvtsSampleValue;
static BOOLEAN LoseSocClockOnSample, ChangeCalibrationOnSample, RestoreSocClock;
static NTSTATUS RestoreClockStatus, CkstStatus;
static ULONG RestoreClockCalls, CkstCalls, CkstDataLength;
static UCHAR CkstType;
static ULONG Maps, Unmaps, MapFailure, Writes, ChannelReads, LastTrigger;
static BOOLEAN StaleReady, MissingReady, LoseClockOnWait, RejectPower;
static ULONGLONG Now;
static NTSTATUS Completed;
static ULONG_PTR Information;
static union { ULONG Channel; MTK_NTC_READING Reading; } BufferedIo;
static union { THERMAL_WAIT_READ Input; ULONG Output; } ThermalIo[2];
static NTC_THERMAL_WAIT WaitContext;
static WDFREQUEST PendingThermal;
static ULONGLONG NextPoll;
static ULONG WaitQueueStarts, WaitQueuePurges, QueueRefs;
static BOOLEAN Locked, CancelOnRetrieve;
/* Skin sensor role: CHAN evaluation, NTC0 interface lookup and the remote
 * target that carries IOCTL_MTK_READ_NTC. */
static NTSTATUS ChanStatus, InterfaceStatus, TargetCreateStatus, TargetOpenStatus, ProviderStatus;
static ULONGLONG ChanValue;
static USHORT ChanType, ChanLength;
static ULONG ChanCalls, InterfaceLookups, PoolFrees, TargetCreates, TargetOpens, ProviderDeletes;
static ULONG ProviderReads, LastProviderChannel;
static ULONG_PTR ProviderBytes;
static MTK_NTC_READING ProviderReading;
static WDF_IO_TARGET_STATE ProviderState;
static BOOLEAN WaitLocked;
static WCHAR InterfaceList[128];
/* Device creation. */
static NTSTATUS HardwareIdStatus;
static const WCHAR *HardwareIds;
static size_t HardwareIdBytes;
static ULONG MemoryDeletes, DeviceCreates, QueueCreates, InterfaceCreates, WaitLockCreates;

static NTSTATUS TestGetInterfaces(const GUID *Guid, PDEVICE_OBJECT Physical, ULONG Flags, PZZWSTR *List) {
    CHECK(Guid == (Device.SensorChannel == 0x300 ? &MtkBtifTemperatureInterface : &GUID_DEVINTERFACE_MTK_NTC));
    CHECK(!Physical && !Flags && List && WaitLocked);
    InterfaceLookups++;
    if (!NT_SUCCESS(InterfaceStatus)) {
        *List = NULL;
        return InterfaceStatus;
    }
    *List = InterfaceList;
    return InterfaceStatus;
}
static VOID TestFreePool(PVOID Buffer) {
    CHECK(Buffer == InterfaceList);
    PoolFrees++;
}

static ULONG TestRead(PULONG Address) {
    /* Clock and SocClock are the INFRACFG_AO gate words; only CKST reports them. */
    if (Address == &Fuse) return Fuse;
    if ((ULONG_PTR)Address >= (ULONG_PTR)SocFuse &&
        (ULONG_PTR)Address < (ULONG_PTR)(SocFuse + ARRAYSIZE(SocFuse)))
        return *Address;
    if (Address == SocRcFuse) return *Address;
    if ((ULONG_PTR)Address >= (ULONG_PTR)SocRegisters &&
        (ULONG_PTR)Address < (ULONG_PTR)(SocRegisters + ARRAYSIZE(SocRegisters))) {
        CHECK(!(SocClock & LVTS_GATE));
        SocReads++;
        ULONG Offset = (ULONG)((ULONG_PTR)Address - (ULONG_PTR)SocRegisters) % LVTS_BANK_BYTES;
        if (Offset >= LVTS_FIRST_SAMPLE && Offset < LVTS_FIRST_SAMPLE + 16) {
            if (LoseSocClockOnSample) SocClock |= LVTS_GATE;
            if (ChangeCalibrationOnSample)
                Address[(LVTS_FIRST_CALIBRATION - LVTS_FIRST_SAMPLE) / 4] ^= 1;
        }
        return *Address;
    }
    CHECK(!(Clock & AUXADC_GATE));
    if (Address == &Registers[AUXADC_MISC / 4]) return *Address;
    ULONG Channel = Address == &Registers[AUXADC_FIRST_SAMPLE / 4] ? 0 : 1;
    CHECK(Address == &Registers[AUXADC_FIRST_SAMPLE / 4 + Channel]);
    CHECK(Registers[AUXADC_MISC / 4] & AUXADC_POWER);
    ChannelReads++;
    return RawCode | (StaleReady || (!MissingReady && (TriggerMask & (1u << Channel))) ? AUXADC_READY : 0);
}

static VOID TestWrite(PULONG Address, ULONG Value) {
    if ((ULONG_PTR)Address >= (ULONG_PTR)SocRegisters &&
        (ULONG_PTR)Address < (ULONG_PTR)(SocRegisters + ARRAYSIZE(SocRegisters))) {
        ULONG Offset = (ULONG)(Address - SocRegisters) * sizeof(ULONG);
        ULONG Bank = Offset / LVTS_BANK_BYTES;
        ULONG Register = Offset % LVTS_BANK_BYTES;
        PULONG Base = SocRegisters + Bank * (LVTS_BANK_BYTES / sizeof(ULONG));
        CHECK(!(SocClock & LVTS_GATE) && Device.WritableLvts && LvtsResetCalls && Bank < 4);
        SocWrites++;
        *Address = Value;
        if (Register == 0x50 && !StallLvtsCommand) {
            CHECK(Base[LVTS_CLOCK_ENABLE / 4] == 1 && (Value & (1u << 24)));
            *Address &= ~(1u << 24);
            if ((Value & 0xff00) == 0xfc00) Base[0x4c / 4] = WrongLvtsId ? 0 : 0x81 + Bank;
            if ((Value & 0x1ffff) == 0) Base[0xb0 / 4] = 2800;
        }
        if (Register == 0 && (Value & 0x0f)) {
            // Only publish readings when the sensor starts from calibrated
            // monitor mode with a hardware reset threshold already set.
            CHECK((Value & 0x20f) == (Bank < 3 ? 0x20f : 0x201));
            CHECK(Base[0xcc / 4] == 10921 && Base[0x0c / 4] == 0 && (Base[0xc0 / 4] & 0xffff) == 0x3fff);
            for (ULONG Slot = 0; Slot < (Bank < 3 ? 4u : 1u); Slot++) {
                CHECK(Base[LVTS_FIRST_CALIBRATION / 4 + Slot] == 5981);
                Base[LVTS_FIRST_SAMPLE / 4 + Slot] =
                    Bank == DeferLvtsSampleBank ? DeferLvtsSampleValue :
                    LVTS_SAMPLE_VALID + 16384 - Bank * 4 - Slot;
            }
        }
        return;
    }
    CHECK(!(Clock & AUXADC_GATE));
    Writes++;
    if (Address == &Registers[AUXADC_MISC / 4]) {
        CHECK(((*Address ^ Value) & ~AUXADC_POWER) == 0);
        if (!RejectPower) *Address = Value;
        return;
    }
    CHECK(Value == 1 || Value == 2);
    if (Address == &Registers[AUXADC_TRIGGER_SET / 4]) {
        CHECK(!(TriggerMask & Value));
        TriggerMask |= Value;
        LastTrigger = Value;
    } else {
        CHECK(Address == &Registers[AUXADC_TRIGGER_CLEAR / 4]);
        TriggerMask &= ~Value;
    }
}

static PVOID TestMap(PHYSICAL_ADDRESS Address, SIZE_T Bytes, ULONG Protection) {
    ULONG Index = Maps++ % ResourceCount;
    CHECK(Address.QuadPart == NtcResources[Index].Address && Bytes == NtcResourceLength(Index, DescriptorCount == LvtsRcCalibration));
    BOOLEAN Writable = Index == AdcRegisters ||
        (Index == LvtsRegisters &&
         (Descriptors[0][Index].Flags & CM_RESOURCE_MEMORY_WRITEABILITY_MASK) == CM_RESOURCE_MEMORY_READ_WRITE);
    CHECK(Protection == (PAGE_NOCACHE | (Writable ? PAGE_READWRITE : PAGE_READONLY)));
    if (Maps == MapFailure) return NULL;
    PVOID Regions[ResourceCount] = {Registers, &Fuse, SocRegisters, SocFuse, SocRcFuse};
    return Regions[Index];
}
static VOID TestUnmap(PVOID Address, SIZE_T Bytes) {
    CHECK(((Address == Registers || Address == SocRegisters) && Bytes == 0x1000) ||
          (Address == &Fuse && Bytes == 4) ||
          (Address == SocFuse && Bytes == NtcResourceLength(LvtsCalibration, DescriptorCount == LvtsRcCalibration)) ||
          (Address == SocRcFuse && Bytes == sizeof(SocRcFuse)));
    Unmaps++;
}
static ULONGLONG TestTime(PULONGLONG Counter) {
    *Counter = Now;
    return Now;
}
static NTSTATUS TestDelay(KPROCESSOR_MODE Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval) {
    CHECK(Mode == KernelMode && !Alertable && Interval->QuadPart == -10000);
    Now -= Interval->QuadPart;
    if (LoseClockOnWait) Clock |= AUXADC_GATE;
    return STATUS_SUCCESS;
}
static VOID TestStall(ULONG Microseconds) {
    CHECK(Microseconds == 25 || (Device.WritableLvts && Microseconds && Microseconds <= 50));
    Now += Microseconds * 10;
}

static PVOID TestContext(PWDF_DRIVER_GLOBALS Globals, WDFOBJECT Object, PCWDF_OBJECT_CONTEXT_TYPE_INFO Type) {
    UNREFERENCED_PARAMETER(Globals);
    if (Object == TEST_REQUEST) {
        CHECK(Type == WDF_GET_CONTEXT_TYPE_INFO(NTC_THERMAL_WAIT));
        return &WaitContext;
    }
    CHECK(Object == TEST_DEVICE && Type == WDF_GET_CONTEXT_TYPE_INFO(NTC_DEVICE));
    return &Device;
}
static ULONG TestCount(PWDF_DRIVER_GLOBALS Globals, WDFCMRESLIST List) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(List == TEST_RAW || List == TEST_TRANSLATED);
    return DescriptorCount;
}
static PCM_PARTIAL_RESOURCE_DESCRIPTOR TestDescriptor(PWDF_DRIVER_GLOBALS Globals, WDFCMRESLIST List, ULONG Index) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK((List == TEST_RAW || List == TEST_TRANSLATED) && Index < ResourceCount);
    return &Descriptors[List == TEST_TRANSLATED][Index];
}
static WDFDEVICE TestQueueDevice(PWDF_DRIVER_GLOBALS Globals, WDFQUEUE Queue) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Queue == TEST_QUEUE);
    return TEST_DEVICE;
}
static WDFIOTARGET TestLowerTarget(PWDF_DRIVER_GLOBALS Globals, WDFDEVICE Handle) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Handle == TEST_DEVICE);
    return TEST_LOWER;
}
static NTSTATUS TestAcpi(PWDF_DRIVER_GLOBALS Globals, WDFIOTARGET Target, WDFREQUEST Request,
    ULONG Code, PWDF_MEMORY_DESCRIPTOR Input, PWDF_MEMORY_DESCRIPTOR Output,
    PWDF_REQUEST_SEND_OPTIONS Options, PULONG_PTR Bytes) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(CurrentIrql == PASSIVE_LEVEL);
    CHECK(Options->Flags == WDF_REQUEST_SEND_OPTION_TIMEOUT && Options->Timeout == WDF_REL_TIMEOUT_IN_SEC(1));
    if (Target == TEST_PROVIDER) {
        if (Device.SensorChannel == 0x300) {
            CHECK(!Input && Output && Bytes && !Request && WaitLocked && Code == IOCTL_MTK_BTIF_TEMPERATURE);
            CHECK(Output->u.BufferType.Length == sizeof(LONG));
            ProviderReads++;
            if (ProviderStatus != STATUS_SUCCESS) return ProviderStatus;
            *(LONG *)Output->u.BufferType.Buffer = ProviderReading.MilliCelsius / 1000;
            *Bytes = ProviderBytes;
            return STATUS_SUCCESS;
        }
        /* NTC0's buffered channel read, sent only on the open target. */
        CHECK(!Request && WaitLocked && Device.Provider == TEST_PROVIDER);
        CHECK(Code == (Device.SensorChannel > 0x100 ? IOCTL_MTK_READ_SOC_TEMP : IOCTL_MTK_READ_NTC));
        CHECK(ProviderState == WdfIoTargetStarted);
        CHECK(Input->Type == WdfMemoryDescriptorTypeBuffer && Input->u.BufferType.Length == sizeof(ULONG));
        CHECK(Output && Output->Type == WdfMemoryDescriptorTypeBuffer &&
              Output->u.BufferType.Length == sizeof(MTK_NTC_READING) && Bytes);
        LastProviderChannel = *(PULONG)Input->u.BufferType.Buffer;
        ProviderReads++;
        if (!NT_SUCCESS(ProviderStatus)) return ProviderStatus;
        *(MTK_NTC_READING *)Output->u.BufferType.Buffer = ProviderReading;
        *Bytes = ProviderBytes;
        return STATUS_SUCCESS;
    }
    CHECK(Target == TEST_LOWER && !Request && Code == IOCTL_ACPI_EVAL_METHOD);
    CHECK(Input->Type == WdfMemoryDescriptorTypeBuffer && Input->u.BufferType.Length == sizeof(ACPI_EVAL_INPUT_BUFFER));
    PACPI_EVAL_INPUT_BUFFER Acpi = Input->u.BufferType.Buffer;
    CHECK(Acpi->Signature == ACPI_EVAL_INPUT_BUFFER_SIGNATURE);
    if (Acpi->MethodName[0] == 'C' && Acpi->MethodName[1] == 'H' &&
        Acpi->MethodName[2] == 'A' && Acpi->MethodName[3] == 'N') {
        /* \_SB.TSKN.CHAN: the AUXADC channel of the skin thermistor. */
        CHECK(Device.Sensor && Output && Bytes && Output->Type == WdfMemoryDescriptorTypeBuffer);
        CHECK(Output->u.BufferType.Length == FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data) + 8);
        ChanCalls++;
        if (!NT_SUCCESS(ChanStatus)) return ChanStatus;
        PACPI_EVAL_OUTPUT_BUFFER Eval = Output->u.BufferType.Buffer;
        Eval->Signature = ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE;
        Eval->Length = FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data) + ChanLength;
        Eval->Count = 1;
        Eval->Argument[0].Type = ChanType;
        Eval->Argument[0].DataLength = ChanLength;
        for (ULONG Index = 0; Index < ChanLength; Index++)
            Eval->Argument[0].Data[Index] = (UCHAR)(ChanValue >> (8 * Index));
        *Bytes = Eval->Length;
        return STATUS_SUCCESS;
    }
    CHECK(!Device.Sensor);  // A sensor never evaluates NTC0's clock methods.
    if (Acpi->MethodName[0] == 'C' && Acpi->MethodName[1] == 'K' &&
        Acpi->MethodName[2] == 'S' && Acpi->MethodName[3] == 'T') {
        /* \_SB.NTC0.CKST: Buffer(8) {INFRACFG_AO+0x94, INFRACFG_AO+0x90}. */
        CHECK(!Locked);  // Never evaluated under the thermal timer spinlock.
        CHECK(Output && Bytes && Output->Type == WdfMemoryDescriptorTypeBuffer);
        CHECK(Output->u.BufferType.Length == FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data) + 8);
        CkstCalls++;
        if (!NT_SUCCESS(CkstStatus)) return CkstStatus;
        PACPI_EVAL_OUTPUT_BUFFER Eval = Output->u.BufferType.Buffer;
        Eval->Signature = ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE;
        Eval->Length = (ULONG)Output->u.BufferType.Length;
        Eval->Count = 1;
        Eval->Argument[0].Type = CkstType;
        Eval->Argument[0].DataLength = (USHORT)CkstDataLength;
        for (ULONG Index = 0; Index < 4; Index++) {
            Eval->Argument[0].Data[Index] = (UCHAR)(Clock >> (8 * Index));
            Eval->Argument[0].Data[4 + Index] = (UCHAR)(SocClock >> (8 * Index));
        }
        *Bytes = Eval->Length;
        return STATUS_SUCCESS;
    }
    if (Acpi->MethodName[0] == 'L' && Acpi->MethodName[1] == 'V' &&
        Acpi->MethodName[2] == 'R' && Acpi->MethodName[3] == 'S') {
        CHECK(Device.WritableLvts && !(SocClock & LVTS_GATE) && Output && Bytes);
        CHECK(Output->Type == WdfMemoryDescriptorTypeBuffer &&
              Output->u.BufferType.Length == FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data) + 8);
        LvtsResetCalls++;
        PACPI_EVAL_OUTPUT_BUFFER Eval = Output->u.BufferType.Buffer;
        Eval->Signature = ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE;
        Eval->Length = FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data) + sizeof(ULONG);
        Eval->Count = 1;
        Eval->Argument[0].Type = ACPI_METHOD_ARGUMENT_INTEGER;
        Eval->Argument[0].DataLength = sizeof(ULONG);
        Eval->Argument[0].Data[0] = (UCHAR)LvtsResetResult;
        *Bytes = Eval->Length;
        if (LvtsResetResult == 1) RtlZeroMemory(SocRegisters, sizeof(SocRegisters));
        return STATUS_SUCCESS;
    }
    CHECK(!Output && !Bytes);
    CHECK(Acpi->MethodName[0] == 'L' && Acpi->MethodName[1] == 'V' &&
        Acpi->MethodName[2] == 'O' && Acpi->MethodName[3] == 'N');
    CHECK(Device.Region[LvtsRcCalibration] && SocClock != MAXULONG && (SocClock & LVTS_GATE));
    RestoreClockCalls++;
    if (RestoreSocClock) SocClock &= ~LVTS_GATE;
    return RestoreClockStatus;
}
static NTSTATUS TestInput(PWDF_DRIVER_GLOBALS Globals, WDFREQUEST Request, size_t Bytes, PVOID *Buffer, size_t *Length) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(!Length);
    if (Bytes == sizeof(THERMAL_WAIT_READ)) {
        CHECK(Request == TEST_REQUEST || Request == TEST_IMMEDIATE);
        *Buffer = &ThermalIo[Request == TEST_IMMEDIATE].Input;
    } else {
        CHECK(Request == TEST_REQUEST && Bytes == sizeof(ULONG));
        *Buffer = &BufferedIo.Channel;
    }
    return STATUS_SUCCESS;
}
static NTSTATUS TestOutput(PWDF_DRIVER_GLOBALS Globals, WDFREQUEST Request, size_t Bytes, PVOID *Buffer, size_t *Length) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(!Length);
    if (Bytes == sizeof(ULONG)) {
        CHECK(Request == TEST_REQUEST || Request == TEST_IMMEDIATE);
        *Buffer = &ThermalIo[Request == TEST_IMMEDIATE].Output;
    } else {
        CHECK(Request == TEST_REQUEST && Bytes == sizeof(MTK_NTC_READING));
        *Buffer = &BufferedIo.Reading;
    }
    return STATUS_SUCCESS;
}
static VOID TestComplete(PWDF_DRIVER_GLOBALS Globals, WDFREQUEST Request, NTSTATUS Status, ULONG_PTR Bytes) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK((Request == TEST_REQUEST || Request == TEST_IMMEDIATE) && Information == (ULONG_PTR)-1);
    Completed = Status;
    Information = Bytes;
}

static NTSTATUS TestForward(PWDF_DRIVER_GLOBALS Globals, WDFREQUEST Request, WDFQUEUE Queue) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Queue == TEST_WAIT_QUEUE && Request == TEST_REQUEST && !PendingThermal && Device.Online);
    PendingThermal = Request;
    return STATUS_SUCCESS;
}
static WDF_IO_QUEUE_STATE TestWaitState(PWDF_DRIVER_GLOBALS Globals, WDFQUEUE Queue, PULONG Queued, PULONG Owned) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Queue == TEST_WAIT_QUEUE && Queued && !Owned);
    *Queued = PendingThermal ? 1 : 0;
    return WdfIoQueueAcceptRequests;
}
static NTSTATUS TestFind(PWDF_DRIVER_GLOBALS Globals, WDFQUEUE Queue, WDFREQUEST Found,
                         WDFFILEOBJECT File, PWDF_REQUEST_PARAMETERS Parameters, WDFREQUEST *Out) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Queue == TEST_WAIT_QUEUE && !Found && !File && !Parameters && !Locked);
    if (!PendingThermal) return STATUS_NO_MORE_ENTRIES;
    *Out = PendingThermal;
    QueueRefs++;
    return STATUS_SUCCESS;
}
static NTSTATUS TestRetrieve(PWDF_DRIVER_GLOBALS Globals, WDFQUEUE Queue, WDFREQUEST Found, WDFREQUEST *Out) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Queue == TEST_WAIT_QUEUE && Found == PendingThermal && QueueRefs == 1);
    PendingThermal = NULL;
    if (CancelOnRetrieve) return STATUS_NOT_FOUND;
    *Out = Found;
    return STATUS_SUCCESS;
}
static VOID TestDeref(PWDF_DRIVER_GLOBALS Globals, WDFOBJECT Object, PVOID Tag, LONG Line, PCCH Path) {
    UNREFERENCED_PARAMETER(Globals);
    UNREFERENCED_PARAMETER(Tag);
    UNREFERENCED_PARAMETER(Line);
    UNREFERENCED_PARAMETER(Path);
    CHECK(Object == TEST_REQUEST && QueueRefs == 1);
    QueueRefs--;
}
static VOID TestQueueStart(PWDF_DRIVER_GLOBALS Globals, WDFQUEUE Queue) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Queue == TEST_WAIT_QUEUE && Device.Online);
    WaitQueueStarts++;
}
static VOID TestQueuePurge(PWDF_DRIVER_GLOBALS Globals, WDFQUEUE Queue) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Queue == TEST_WAIT_QUEUE && Device.ThermalStopping && !NextPoll && !Locked);
    PendingThermal = NULL;
    WaitQueuePurges++;
}
static WDFOBJECT TestTimerParent(PWDF_DRIVER_GLOBALS Globals, WDFTIMER Timer) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Timer == TEST_TIMER);
    return TEST_DEVICE;
}
static BOOLEAN TestTimerStart(PWDF_DRIVER_GLOBALS Globals, WDFTIMER Timer, LONGLONG Due) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Timer == TEST_TIMER && Locked && !Device.ThermalStopping && Due < 0);
    BOOLEAN AlreadyStarted = NextPoll != 0;
    NextPoll = Now - Due;
    return AlreadyStarted;
}
static BOOLEAN TestTimerStop(PWDF_DRIVER_GLOBALS Globals, WDFTIMER Timer, BOOLEAN Wait) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Timer == TEST_TIMER && Wait && Device.ThermalStopping && !Locked);
    BOOLEAN WasStarted = NextPoll != 0;
    NextPoll = 0;
    return WasStarted;
}
static WDF_IO_TARGET_STATE TestTargetState(PWDF_DRIVER_GLOBALS Globals, WDFIOTARGET Target) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Target == TEST_PROVIDER && Device.Provider == TEST_PROVIDER && WaitLocked);
    return ProviderState;
}
static NTSTATUS TestTargetCreate(PWDF_DRIVER_GLOBALS Globals, WDFDEVICE Parent, PWDF_OBJECT_ATTRIBUTES Attributes,
                                 WDFIOTARGET *Target) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Parent == TEST_DEVICE && Attributes == WDF_NO_OBJECT_ATTRIBUTES && Target && WaitLocked);
    CHECK(!Device.Provider);
    TargetCreates++;
    if (!NT_SUCCESS(TargetCreateStatus)) return TargetCreateStatus;
    *Target = TEST_PROVIDER;
    ProviderState = WdfIoTargetClosed;
    return STATUS_SUCCESS;
}
static NTSTATUS TestTargetOpen(PWDF_DRIVER_GLOBALS Globals, WDFIOTARGET Target, PWDF_IO_TARGET_OPEN_PARAMS Params) {
    ULONG Length = 0;
    UNREFERENCED_PARAMETER(Globals);
    while (InterfaceList[Length]) Length++;
    CHECK(Target == TEST_PROVIDER && WaitLocked && Params->Size == sizeof(*Params));
    CHECK(Params->Type == WdfIoTargetOpenByName && Params->TargetDeviceName.Buffer == InterfaceList);
    CHECK(Params->TargetDeviceName.Length == Length * sizeof(WCHAR));
    CHECK(Params->DesiredAccess == FILE_READ_DATA &&
          Params->ShareAccess == (FILE_SHARE_READ | FILE_SHARE_WRITE));
    /* The framework's default query-remove, cancel and removal handling. */
    CHECK(!Params->EvtIoTargetQueryRemove && !Params->EvtIoTargetRemoveCanceled &&
          !Params->EvtIoTargetRemoveComplete);
    TargetOpens++;
    if (NT_SUCCESS(TargetOpenStatus)) ProviderState = WdfIoTargetStarted;
    return TargetOpenStatus;
}
static VOID TestDelete(PWDF_DRIVER_GLOBALS Globals, WDFOBJECT Object) {
    UNREFERENCED_PARAMETER(Globals);
    if (Object == (WDFOBJECT)TEST_MEMORY) {
        MemoryDeletes++;
        return;
    }
    CHECK(Object == (WDFOBJECT)TEST_PROVIDER && WaitLocked);
    ProviderDeletes++;
    ProviderState = WdfIoTargetDeleted;
}
static NTSTATUS TestWaitAcquire(PWDF_DRIVER_GLOBALS Globals, WDFWAITLOCK Lock, PLONGLONG Timeout) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Lock == TEST_WAIT_LOCK && !Timeout && !WaitLocked && !Locked && CurrentIrql == PASSIVE_LEVEL);
    WaitLocked = TRUE;
    return STATUS_SUCCESS;
}
static VOID TestWaitRelease(PWDF_DRIVER_GLOBALS Globals, WDFWAITLOCK Lock) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Lock == TEST_WAIT_LOCK && WaitLocked);
    WaitLocked = FALSE;
}

static NTSTATUS TestQueryProperty(PWDF_DRIVER_GLOBALS Globals, PWDFDEVICE_INIT Init, DEVICE_REGISTRY_PROPERTY Property,
                                  POOL_TYPE Pool, PWDF_OBJECT_ATTRIBUTES Attributes, WDFMEMORY *Memory) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Init == TEST_INIT && Property == DevicePropertyHardwareID && Pool == NonPagedPoolNx);
    CHECK(Attributes == WDF_NO_OBJECT_ATTRIBUTES && Memory);
    if (!NT_SUCCESS(HardwareIdStatus)) return HardwareIdStatus;
    *Memory = TEST_MEMORY;
    return STATUS_SUCCESS;
}
static PVOID TestMemoryBuffer(PWDF_DRIVER_GLOBALS Globals, WDFMEMORY Memory, size_t *Bytes) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Memory == TEST_MEMORY && Bytes);
    *Bytes = HardwareIdBytes;
    return (PVOID)HardwareIds;
}
static VOID TestSetPower(PWDF_DRIVER_GLOBALS Globals, PWDFDEVICE_INIT Init, PWDF_PNPPOWER_EVENT_CALLBACKS Power) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Init == TEST_INIT && Power->EvtDevicePrepareHardware == NtcPrepare &&
          Power->EvtDeviceReleaseHardware == NtcRelease && Power->EvtDeviceD0Entry == NtcD0Entry &&
          Power->EvtDeviceD0Exit == NtcD0Exit && MemoryDeletes == 1);
}
static VOID TestSetRequestAttributes(PWDF_DRIVER_GLOBALS Globals, PWDFDEVICE_INIT Init, PWDF_OBJECT_ATTRIBUTES Attributes) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Init == TEST_INIT && Attributes->ContextTypeInfo == WDF_GET_CONTEXT_TYPE_INFO(NTC_THERMAL_WAIT));
}
static NTSTATUS TestDeviceCreate(PWDF_DRIVER_GLOBALS Globals, PWDFDEVICE_INIT *Init, PWDF_OBJECT_ATTRIBUTES Attributes,
                                 WDFDEVICE *Created) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(*Init == TEST_INIT && Attributes->ContextTypeInfo == WDF_GET_CONTEXT_TYPE_INFO(NTC_DEVICE));
    *Init = NULL;
    DeviceCreates++;
    *Created = TEST_DEVICE;
    return STATUS_SUCCESS;
}
static NTSTATUS TestQueueCreate(PWDF_DRIVER_GLOBALS Globals, WDFDEVICE Parent, PWDF_IO_QUEUE_CONFIG Config,
                                PWDF_OBJECT_ATTRIBUTES Attributes, WDFQUEUE *Created) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Parent == TEST_DEVICE);
    if (QueueCreates++ == 0) {
        CHECK(Config->DefaultQueue && Config->DispatchType == WdfIoQueueDispatchSequential &&
              Config->PowerManaged == WdfTrue && Config->EvtIoDeviceControl == NtcIoControl);
        CHECK(Attributes->ExecutionLevel == WdfExecutionLevelPassive && Created == WDF_NO_HANDLE);
    } else {
        CHECK(!Config->DefaultQueue && Config->DispatchType == WdfIoQueueDispatchManual &&
              Config->PowerManaged == WdfFalse && Attributes == WDF_NO_OBJECT_ATTRIBUTES && Created);
        *Created = TEST_WAIT_QUEUE;
    }
    return STATUS_SUCCESS;
}
static NTSTATUS TestSpinLockCreate(PWDF_DRIVER_GLOBALS Globals, PWDF_OBJECT_ATTRIBUTES Attributes, WDFSPINLOCK *Created) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Attributes->ParentObject == (WDFOBJECT)TEST_DEVICE);
    *Created = TEST_LOCK;
    return STATUS_SUCCESS;
}
static NTSTATUS TestTimerCreate(PWDF_DRIVER_GLOBALS Globals, PWDF_TIMER_CONFIG Config, PWDF_OBJECT_ATTRIBUTES Attributes,
                                WDFTIMER *Created) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Config->EvtTimerFunc == NtcThermalPoll && !Config->AutomaticSerialization);
    CHECK(Attributes->ParentObject == (WDFOBJECT)TEST_DEVICE &&
          Attributes->ExecutionLevel == WdfExecutionLevelPassive);
    *Created = TEST_TIMER;
    return STATUS_SUCCESS;
}
static NTSTATUS TestWaitLockCreate(PWDF_DRIVER_GLOBALS Globals, PWDF_OBJECT_ATTRIBUTES Attributes, WDFWAITLOCK *Created) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Attributes->ParentObject == (WDFOBJECT)TEST_DEVICE &&
          Attributes->ExecutionLevel == WdfExecutionLevelInheritFromParent);
    WaitLockCreates++;
    *Created = TEST_WAIT_LOCK;
    return STATUS_SUCCESS;
}
static NTSTATUS TestCreateInterface(PWDF_DRIVER_GLOBALS Globals, WDFDEVICE Parent, const GUID *Guid,
                                    PCUNICODE_STRING Reference) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Parent == TEST_DEVICE && Guid == &GUID_DEVINTERFACE_MTK_NTC && !Reference);
    InterfaceCreates++;
    return STATUS_SUCCESS;
}

static VOID TestAcquire(PWDF_DRIVER_GLOBALS Globals, WDFSPINLOCK Lock) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Lock == TEST_LOCK && !Locked);
    Locked = TRUE;
}
static VOID TestRelease(PWDF_DRIVER_GLOBALS Globals, WDFSPINLOCK Lock) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Lock == TEST_LOCK && Locked);
    Locked = FALSE;
}

static VOID ResetFixture(VOID) {
    RtlZeroMemory(&Device, sizeof(Device));
    RtlZeroMemory(Registers, sizeof(Registers));
    RtlZeroMemory(Descriptors, sizeof(Descriptors));
    RtlZeroMemory(SocRegisters, sizeof(SocRegisters));
    RtlZeroMemory(SocFuse, sizeof(SocFuse));
    RtlZeroMemory(SocRcFuse, sizeof(SocRcFuse));
    Clock = Fuse = SocReads = 0;
    SocClock = LVTS_GATE;
    LoseSocClockOnSample = ChangeCalibrationOnSample = FALSE;
    RestoreSocClock = FALSE;
    RestoreClockStatus = STATUS_OBJECT_NAME_NOT_FOUND;
    RestoreClockCalls = 0;
    SocWrites = LvtsResetCalls = 0;
    LvtsResetResult = 1;
    StallLvtsCommand = WrongLvtsId = FALSE;
    DeferLvtsSampleBank = MAXULONG;
    DeferLvtsSampleValue = 0;
    CkstStatus = STATUS_SUCCESS;
    CkstCalls = 0;
    CkstDataLength = 8;
    CkstType = ACPI_METHOD_ARGUMENT_BUFFER;
    CurrentIrql = PASSIVE_LEVEL;
    DescriptorCount = ResourceCount;
    ChanStatus = InterfaceStatus = TargetCreateStatus = TargetOpenStatus = ProviderStatus = STATUS_SUCCESS;
    ChanValue = 0;
    ChanType = ACPI_METHOD_ARGUMENT_INTEGER;
    ChanLength = sizeof(ULONG);
    ChanCalls = InterfaceLookups = PoolFrees = TargetCreates = TargetOpens = ProviderDeletes = 0;
    ProviderReads = 0;
    LastProviderChannel = MAXULONG;
    ProviderBytes = sizeof(MTK_NTC_READING);
    ProviderReading = (MTK_NTC_READING){2048, 32263, 3054};
    ProviderState = WdfIoTargetDeleted;
    WaitLocked = FALSE;
    RtlZeroMemory(InterfaceList, sizeof(InterfaceList));
    HardwareIdStatus = STATUS_SUCCESS;
    HardwareIds = NULL;
    HardwareIdBytes = 0;
    MemoryDeletes = DeviceCreates = QueueCreates = InterfaceCreates = WaitLockCreates = 0;
    MapFailure = Maps = Unmaps = Writes = ChannelReads = LastTrigger = 0;
    StaleReady = MissingReady = LoseClockOnWait = RejectPower = FALSE;
    Now = 0;
    RawCode = 2048;
    TriggerMask = 4;  // A different consumer's channel is untouched.
    Registers[AUXADC_MISC / 4] = 0x80;
    for (ULONG Index = 0; Index < ResourceCount; Index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR Raw = &Descriptors[0][Index];
        Raw->Type = CmResourceTypeMemory;
        Raw->Flags = NtcResources[Index].Access;
        Raw->u.Memory.Start.QuadPart = NtcResources[Index].Address;
        Raw->u.Memory.Length = NtcResources[Index].Length;
        Descriptors[1][Index] = *Raw;
    }
}
static VOID Request(ULONG Channel, size_t InputBytes, size_t OutputBytes, ULONG Ioctl, NTSTATUS Expected) {
    BufferedIo.Reading.RawCode = Channel;
    BufferedIo.Reading.MilliCelsius = -777;
    BufferedIo.Reading.DeciKelvin = 777;
    Information = (ULONG_PTR)-1;
    NtcIoControl(TEST_QUEUE, TEST_REQUEST, OutputBytes, InputBytes, Ioctl);
    CHECK(Completed == Expected);
    CHECK(Information == (Expected == STATUS_SUCCESS ? sizeof(MTK_NTC_READING) : 0));
    if (Expected != STATUS_SUCCESS) {
        CHECK(BufferedIo.Reading.RawCode == Channel && BufferedIo.Reading.MilliCelsius == -777);
        CHECK(BufferedIo.Reading.DeciKelvin == 777);
    }
}
static VOID Read(ULONG Channel, NTSTATUS Expected) {
    Request(Channel, sizeof(ULONG), sizeof(MTK_NTC_READING), IOCTL_MTK_READ_NTC, Expected);
}

static VOID ReadSoc(ULONG Sensor, NTSTATUS Expected) {
    Request(Sensor, sizeof(ULONG), sizeof(MTK_NTC_READING), IOCTL_MTK_READ_SOC_TEMP, Expected);
}

static VOID PrimeLvts(BOOLEAN BlankFuses) {
    for (ULONG Index = 0; Index < MTK_SOC_SENSOR_COUNT; Index++) {
        ULONG *Bank = SocRegisters + (Index / 4) * (LVTS_BANK_BYTES / 4);
        Bank[0] |= LVTS_MON_ENABLE | (1u << (Index % 4));
        Bank[LVTS_CLOCK_ENABLE / 4] = 1;
        Bank[LVTS_SENSOR_SELECT / 4] = 0x13121110;
        Bank[LVTS_CALIBRATION_SCALE / 4] = 0x300;
        ULONG Trim = BlankFuses ? 0x88b8 : 0xabc + Index;
        Bank[LVTS_FIRST_CALIBRATION / 4 + Index % 4] = Trim;
        if (!BlankFuses) SocFuse[1 + Index / 2] |= Trim << (16 * (Index % 2));
        Bank[LVTS_FIRST_SAMPLE / 4 + Index % 4] = LVTS_SAMPLE_VALID + 16384 - Index;
    }
}

static THERMAL_POWER_RECORD PowerRecord;
static BOOLEAN PowerFailureRecord;
static ULONG PowerRecordWrites, PowerKeyCloses;
static NTSTATUS TestOpenPowerKey(PWDF_DRIVER_GLOBALS Globals, WDFDEVICE Handle,
    ULONG Type, ACCESS_MASK Access, PWDF_OBJECT_ATTRIBUTES Attributes, WDFKEY *Key) {
    UNREFERENCED_PARAMETER(Globals); UNREFERENCED_PARAMETER(Attributes);
    CHECK(Handle == TEST_DEVICE && Type == PLUGPLAY_REGKEY_DEVICE && Access == KEY_SET_VALUE);
    *Key = HANDLE_OF(WDFKEY, 0x200);
    return STATUS_SUCCESS;
}
static NTSTATUS TestWritePower(PWDF_DRIVER_GLOBALS Globals, WDFKEY Key,
    PCUNICODE_STRING Name, ULONG Type, ULONG Length, PVOID Value) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Key == HANDLE_OF(WDFKEY, 0x200) && Type == REG_BINARY && Length == sizeof(PowerRecord));
    CHECK(Name->Length > 0 && !WaitLocked && CurrentIrql == PASSIVE_LEVEL);
    PowerFailureRecord = Name->Length == sizeof(L"MtkThermalD0EntryFailDiag") - sizeof(WCHAR) ||
        Name->Length == sizeof(L"MtkThermalD0ExitFailDiag") - sizeof(WCHAR);
    RtlCopyMemory(&PowerRecord, Value, sizeof(PowerRecord));
    ++PowerRecordWrites;
    return STATUS_ACCESS_DENIED; /* Telemetry failure must not alter the callback. */
}
static VOID TestClosePowerKey(PWDF_DRIVER_GLOBALS Globals, WDFKEY Key) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Key == HANDLE_OF(WDFKEY, 0x200));
    ++PowerKeyCloses;
}
static VOID CheckPowerRecord(VOID) {
    ResetFixture();
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    ULONG WritesBefore = PowerRecordWrites;
    CkstStatus = STATUS_IO_TIMEOUT;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_DEVICE_NOT_READY);
    CHECK(PowerRecordWrites == WritesBefore + 1 && PowerKeyCloses == PowerRecordWrites);
    CHECK(PowerFailureRecord && PowerRecord.Version == 1 && PowerRecord.Bytes == 48 &&
          PowerRecord.Stage == ThermalClock && PowerRecord.Status == (ULONG)STATUS_DEVICE_NOT_READY &&
          PowerRecord.DetailStatus == (ULONG)STATUS_IO_TIMEOUT && PowerRecord.SystemTime == 123456);
    CkstStatus = STATUS_SUCCESS;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && Device.EnabledPower);
    Clock = AUXADC_GATE;
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && !Device.EnabledPower);
    CHECK(PowerFailureRecord && PowerRecord.Stage == ThermalStop && PowerRecord.Status == STATUS_SUCCESS &&
          PowerRecord.CleanupStatus == (ULONG)STATUS_DEVICE_POWER_FAILURE && PowerKeyCloses == PowerRecordWrites);
    CHECK(NtcRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS);
}

static VOID CheckLvts(VOID) {
    ResetFixture();
    DescriptorCount = NTC_RESOURCE_COUNT;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    Read(0, STATUS_SUCCESS);
    ReadSoc(1, STATUS_NOT_SUPPORTED);
    CHECK(!SocReads && Maps == NTC_RESOURCE_COUNT);
    CHECK(NtcRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS && Unmaps == NTC_RESOURCE_COUNT);

    ResetFixture();
    DescriptorCount = LvtsRcCalibration;
    Descriptors[0][LvtsCalibration].u.Memory.Length = sizeof(ULONG);
    Descriptors[1][LvtsCalibration] = Descriptors[0][LvtsCalibration];
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    SocClock = 0;
    PrimeLvts(FALSE);
    ReadSoc(1, STATUS_DEVICE_DATA_ERROR); // The old AML contains only the golden byte.
    CHECK(!SocReads);
    SocFuse[0] = 62u << 24;
    ReadSoc(1, STATUS_SUCCESS);
    CHECK(BufferedIo.Reading.MilliCelsius == 31000);
    CHECK(NtcRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS && Unmaps == LvtsRcCalibration);

    ResetFixture();
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    ULONG BaselineWrites = Writes;
    ReadSoc(MTK_SOC_SENSOR_COUNT + 1, STATUS_INVALID_PARAMETER);
    ReadSoc(1, STATUS_DEVICE_NOT_READY); // Gated before any bank MMIO.
    CHECK(!SocReads);
    SocClock = 0;
    ReadSoc(1, STATUS_DEVICE_NOT_READY); // Calibration alone does not start the sensor.
    PrimeLvts(TRUE);
    SocFuse[0] = 0x1234;        // An unused part of the golden word.
    SocFuse[7] = 0x43210000;    // There is no 14th sensor.
    SocRcFuse[0] = 0x80000000;  // An unused byte of the RC word.
    ReadSoc(1, STATUS_SUCCESS);
    CHECK(BufferedIo.Reading.MilliCelsius == 30000); // Stock blank-eFuse default.
    SocRcFuse[0] |= 1;
    ReadSoc(1, STATUS_DEVICE_DATA_ERROR); // Partly programmed fuses cannot use the defaults.
    SocRcFuse[0] = MAXULONG;
    ReadSoc(1, STATUS_DEVICE_DATA_ERROR);
    SocRcFuse[0] = 0;
    PrimeLvts(FALSE);
    ReadSoc(1, STATUS_SUCCESS);
    CHECK(BufferedIo.Reading.MilliCelsius == 0); // Programmed R keeps golden 0.
    SocFuse[0] = 62u << 24;
    for (ULONG Id = 1; Id <= MTK_SOC_SENSOR_COUNT; Id++) {
        ReadSoc(Id, STATUS_SUCCESS);
        CHECK(BufferedIo.Reading.RawCode == 16385 - Id);
        CHECK(BufferedIo.Reading.MilliCelsius == 31000 + (250460 * (Id - 1)) / 16384);
    }
    ReadSoc(0, STATUS_SUCCESS);
    CHECK(BufferedIo.Reading.RawCode == 16372 && BufferedIo.Reading.MilliCelsius == 31183);
    Read(1, STATUS_SUCCESS);
    CHECK(Writes == BaselineWrites + 3);
    BaselineWrites = Writes;

    SocRegisters[LVTS_FIRST_SAMPLE / 4 + 1] &= ~LVTS_SAMPLE_VALID;
    ReadSoc(0, STATUS_DEVICE_NOT_READY); // No partial maximum.
    SocRegisters[LVTS_FIRST_SAMPLE / 4 + 1] = LVTS_SAMPLE_VALID;
    ReadSoc(2, STATUS_DEVICE_DATA_ERROR);
    SocRegisters[LVTS_FIRST_CALIBRATION / 4] = 0;
    ReadSoc(1, STATUS_DEVICE_DATA_ERROR);
    SocRegisters[LVTS_FIRST_CALIBRATION / 4] = 0xabd; // Valid trim for a different slot.
    ReadSoc(1, STATUS_DEVICE_DATA_ERROR);
    SocRegisters[LVTS_FIRST_CALIBRATION / 4] = 0xabc;
    ChangeCalibrationOnSample = TRUE;
    ReadSoc(1, STATUS_DEVICE_NOT_READY);
    ChangeCalibrationOnSample = FALSE;
    SocRegisters[LVTS_FIRST_CALIBRATION / 4] = 0xabc;
    LoseSocClockOnSample = TRUE;
    ReadSoc(1, STATUS_DEVICE_NOT_READY);
    CHECK(SocClock & LVTS_GATE);
    CHECK(Writes == BaselineWrites);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    ReadSoc(1, STATUS_DEVICE_NOT_READY);
    CHECK(NtcRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS && Unmaps == ResourceCount);
}

static VOID CheckLvtsClockResume(VOID) {
    ResetFixture();
    SocClock = 1u << 9;
    SocFuse[0] = 62u << 24;
    PrimeLvts(FALSE);
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && !RestoreClockCalls);
    ReadSoc(0, STATUS_SUCCESS);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);

    SocClock |= LVTS_GATE;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && RestoreClockCalls == 1);
    ULONG Baseline = SocReads;
    ReadSoc(0, STATUS_DEVICE_NOT_READY); // Older AML has no LVON.
    CHECK(SocReads == Baseline);
    Read(0, STATUS_SUCCESS);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);

    RestoreClockStatus = STATUS_SUCCESS;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && RestoreClockCalls == 2);
    ReadSoc(0, STATUS_DEVICE_NOT_READY); // Method succeeded but the gate stayed closed.
    CHECK(SocReads == Baseline);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);

    RestoreSocClock = TRUE;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && RestoreClockCalls == 3);
    CHECK(SocClock == (1u << 9));
    ReadSoc(0, STATUS_SUCCESS);
    SocRegisters[0] = 0;
    ReadSoc(0, STATUS_DEVICE_NOT_READY); // Controller state did not survive.
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);

    SocClock = MAXULONG;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && RestoreClockCalls == 3);
    ReadSoc(0, STATUS_DEVICE_NOT_READY);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(NtcRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS && Unmaps == ResourceCount);
}

static VOID CheckLvtsColdStart(VOID) {
    ResetFixture();
    Descriptors[0][LvtsRegisters].Flags = Descriptors[1][LvtsRegisters].Flags = CM_RESOURCE_MEMORY_READ_WRITE;
    SocFuse[0] = 60u << 24;
    for (ULONG Index = 0; Index < MTK_SOC_SENSOR_COUNT; Index++)
        SocFuse[1 + Index / 2] |= 35000u << (16 * (Index % 2));
    for (ULONG Index = 8; Index < MTK_LVTS_EFUSE_DATA1_WORDS; Index++) SocFuse[Index] = 2750;
    SocRcFuse[0] = 2750;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS && Device.WritableLvts);

    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && !LvtsResetCalls && !SocWrites);
    ReadSoc(0, STATUS_DEVICE_NOT_READY);
    Read(0, STATUS_SUCCESS);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);

    RestoreSocClock = TRUE;
    RestoreClockStatus = STATUS_SUCCESS;
    SocRcFuse[0] = 0;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && !LvtsResetCalls && !SocWrites);
    ReadSoc(0, STATUS_DEVICE_NOT_READY);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);

    SocRcFuse[0] = 2750;
    LvtsResetResult = 0;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && LvtsResetCalls == 1 && !SocWrites);
    CHECK(!Device.LvtsStarted && Device.LvtsResetPending);
    ReadSoc(0, STATUS_DEVICE_NOT_READY);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && Device.LvtsResetPending);

    LvtsResetResult = 1;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && LvtsResetCalls == 2);
    CHECK(Device.LvtsStarted && !Device.LvtsResetPending && SocWrites);
    for (ULONG Bank = 0; Bank < 4; Bank++)
        CHECK(!(SocRegisters[(Bank * LVTS_BANK_BYTES + 0xc0) / 4] & 0xffff));
    ReadSoc(0, STATUS_SUCCESS);
    CHECK(BufferedIo.Reading.RawCode == 16384 - 12);
    for (ULONG Index = 0; Index < MTK_SOC_SENSOR_COUNT; Index++) {
        ReadSoc(Index + 1, STATUS_SUCCESS);
        CHECK(BufferedIo.Reading.RawCode == 16384 - Index);
    }
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);

    ULONG InitialWrites = SocWrites;
    SocClock |= LVTS_GATE;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && LvtsResetCalls == 2);
    CHECK(SocWrites == InitialWrites);
    ReadSoc(0, STATUS_SUCCESS);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);

    RtlZeroMemory(SocRegisters, sizeof(SocRegisters));
    SocClock |= LVTS_GATE;
    DeferLvtsSampleBank = 1; // Bank 0 starts; bank 1 has no valid sample.
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && LvtsResetCalls == 3);
    CHECK(!Device.LvtsStarted && Device.LvtsResetPending && SocWrites > InitialWrites);
    for (ULONG Bank = 0; Bank < 4; Bank++) {
        ULONG *BankRegisters = SocRegisters + Bank * (LVTS_BANK_BYTES / sizeof(ULONG));
        CHECK(BankRegisters[0xcc / 4] == 10921); // Retain the reboot trip in every bank.
        CHECK((BankRegisters[0xc0 / 4] & 0xffff) == (Bank == 0 ? 0 : 0x3fff));
        CHECK(((BankRegisters[0] & 0x0f) != 0) == (Bank <= 1));
    }
    ReadSoc(0, STATUS_DEVICE_NOT_READY);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && Device.LvtsResetPending);

    DeferLvtsSampleBank = MAXULONG; // Retry the same device-owned reset on its next D0 entry.
    ULONG PartialWrites = SocWrites;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && LvtsResetCalls == 4);
    CHECK(Device.LvtsStarted && !Device.LvtsResetPending && SocWrites > PartialWrites);
    for (ULONG Bank = 0; Bank < 4; Bank++) {
        ULONG *BankRegisters = SocRegisters + Bank * (LVTS_BANK_BYTES / sizeof(ULONG));
        CHECK(BankRegisters[0xcc / 4] == 10921);
        CHECK(!(BankRegisters[0xc0 / 4] & 0xffff));
    }
    for (ULONG Sensor = 0; Sensor <= MTK_SOC_SENSOR_COUNT; Sensor++)
        ReadSoc(Sensor, STATUS_SUCCESS);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);

    /* The valid flag alone is not enough when the raw temperature is zero. */
    RtlZeroMemory(SocRegisters, sizeof(SocRegisters));
    SocClock |= LVTS_GATE;
    DeferLvtsSampleBank = 1;
    DeferLvtsSampleValue = LVTS_SAMPLE_VALID;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && LvtsResetCalls == 5);
    CHECK(!Device.LvtsStarted && Device.LvtsResetPending);
    ULONG *FailedBank = SocRegisters + LVTS_BANK_BYTES / sizeof(ULONG);
    CHECK((FailedBank[LVTS_FIRST_SAMPLE / 4] & LVTS_SAMPLE_VALID) &&
          !(FailedBank[LVTS_FIRST_SAMPLE / 4] & 0xffff));
    CHECK((FailedBank[0xc0 / 4] & 0xffff) == 0x3fff &&
          FailedBank[0xcc / 4] == 10921);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);

    DeferLvtsSampleBank = MAXULONG;
    DeferLvtsSampleValue = 0;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && LvtsResetCalls == 6);
    CHECK(Device.LvtsStarted && !Device.LvtsResetPending);
    for (ULONG Bank = 0; Bank < 4; Bank++)
        CHECK(!(SocRegisters[(Bank * LVTS_BANK_BYTES + 0xc0) / 4] & 0xffff));
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);

    RtlZeroMemory(SocRegisters, sizeof(SocRegisters));
    SocClock |= LVTS_GATE;
    StallLvtsCommand = TRUE;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && LvtsResetCalls == 7);
    CHECK(!Device.LvtsStarted && Device.LvtsResetPending &&
          !(SocRegisters[0] & 0x0f) && !SocRegisters[0xcc / 4]);
    ReadSoc(0, STATUS_DEVICE_NOT_READY);
    Read(0, STATUS_SUCCESS);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);

    StallLvtsCommand = FALSE;
    SocRegisters[0x50 / 4] &= ~(1u << 24); // The timed-out transaction finally cleared.
    WrongLvtsId = TRUE;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && LvtsResetCalls == 8);
    CHECK(!Device.LvtsStarted && Device.LvtsResetPending &&
          !(SocRegisters[0] & 0x0f) && !SocRegisters[0xcc / 4]);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(NtcRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS);

    ResetFixture();
    Descriptors[0][LvtsRegisters].Flags = Descriptors[1][LvtsRegisters].Flags = CM_RESOURCE_MEMORY_READ_WRITE;
    SocClock = 0;
    SocFuse[0] = 62u << 24;
    PrimeLvts(FALSE);
    SocRegisters[LVTS_BANK_BYTES / 4] = 0; // Incomplete handoff. Keep the live bank.
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && !LvtsResetCalls && !SocWrites);
    ReadSoc(1, STATUS_SUCCESS);
    ReadSoc(0, STATUS_DEVICE_NOT_READY);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(NtcRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS);
}

static VOID ThermalRequest(WDFREQUEST Request, ULONG Timeout, ULONG Low, ULONG High) {
    ThermalIo[Request == TEST_IMMEDIATE].Input = (THERMAL_WAIT_READ){Timeout, Low, High};
    Information = (ULONG_PTR)-1;
    NtcIoControl(TEST_QUEUE, Request, sizeof(ULONG), sizeof(THERMAL_WAIT_READ), IOCTL_THERMAL_READ_TEMPERATURE);
}
static VOID FireThermalPoll(VOID) {
    CHECK(NextPoll && Now <= NextPoll);
    Now = NextPoll;
    NextPoll = 0;
    NtcThermalPoll(TEST_TIMER);
    CHECK(!QueueRefs && !Locked);
}

static VOID CheckThermalWait(VOID) {
    ResetFixture();
    Device.ThermalWaitQueue = TEST_WAIT_QUEUE;
    Device.ThermalTimer = TEST_TIMER;
    Device.ThermalTimerLock = TEST_LOCK;
    Device.ThermalStopping = TRUE;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && WaitQueueStarts == 1);
    SocClock = 0;
    SocFuse[0] = 62u << 24;
    PrimeLvts(FALSE);

    ThermalRequest(TEST_IMMEDIATE, 0, 0, MAXULONG);
    CHECK(Completed == STATUS_SUCCESS && Information == sizeof(ULONG) && !NextPoll);
    ULONG Temperature = ThermalIo[1].Output;
    CHECK(Temperature == 3043);
    ThermalRequest(TEST_IMMEDIATE, 0, 2, 1);
    CHECK(Completed == STATUS_INVALID_PARAMETER && Information == 0 && !NextPoll);
    Information = (ULONG_PTR)-1;
    NtcIoControl(TEST_QUEUE, TEST_IMMEDIATE, 3, sizeof(THERMAL_WAIT_READ), IOCTL_THERMAL_READ_TEMPERATURE);
    CHECK(Completed == STATUS_BUFFER_TOO_SMALL && Information == 0);

    ThermalRequest(TEST_REQUEST, 350, Temperature, Temperature + 5);
    CHECK(PendingThermal == TEST_REQUEST && Information == (ULONG_PTR)-1 && NextPoll == Now + THERMAL_POLL_100NS);
    ThermalRequest(TEST_IMMEDIATE, 0, 0, MAXULONG);
    CHECK(Completed == STATUS_SUCCESS && ThermalIo[1].Output == Temperature && PendingThermal);
    ThermalRequest(TEST_IMMEDIATE, 100, 0, MAXULONG);
    CHECK(Completed == STATUS_DEVICE_BUSY && Information == 0 && PendingThermal);
    Information = (ULONG_PTR)-1;
    FireThermalPoll();
    CHECK(Information == (ULONG_PTR)-1 && PendingThermal && NextPoll == Now + THERMAL_POLL_100NS);
    SocRegisters[LVTS_FIRST_SAMPLE / 4] = LVTS_SAMPLE_VALID + 15872;
    FireThermalPoll();
    CHECK(Completed == STATUS_SUCCESS && Information == sizeof(ULONG) && !PendingThermal && !NextPoll);
    CHECK(ThermalIo[0].Output > Temperature + 5);

    ThermalRequest(TEST_REQUEST, 13, 0, MAXULONG);
    CHECK(PendingThermal && NextPoll == Now + 130000);
    FireThermalPoll();
    CHECK(Completed == STATUS_SUCCESS && Information == sizeof(ULONG) && !PendingThermal && !NextPoll);
    ThermalRequest(TEST_IMMEDIATE, THERMAL_WAIT_READ_TIMEOUT_NONE, Temperature + 200, MAXULONG);
    CHECK(Completed == STATUS_SUCCESS && Information == sizeof(ULONG) && !PendingThermal && !NextPoll);

    ThermalRequest(TEST_REQUEST, THERMAL_WAIT_READ_TIMEOUT_NONE, 0, MAXULONG);
    SocClock = LVTS_GATE;
    CancelOnRetrieve = TRUE;
    FireThermalPoll();
    CHECK(Information == (ULONG_PTR)-1 && !NextPoll && !PendingThermal);
    CancelOnRetrieve = FALSE;
    SocClock = 0;

    ThermalRequest(TEST_REQUEST, THERMAL_WAIT_READ_TIMEOUT_NONE, 0, MAXULONG);
    SocClock = LVTS_GATE;
    FireThermalPoll();
    CHECK(Completed == STATUS_DEVICE_NOT_READY && Information == 0 && !NextPoll && !PendingThermal);
    SocClock = 0;

    ThermalRequest(TEST_REQUEST, THERMAL_WAIT_READ_TIMEOUT_NONE, 0, MAXULONG);
    CHECK(WaitContext.Deadline == MAXULONGLONG && PendingThermal && NextPoll);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && !Device.Online);
    CHECK(WaitQueuePurges == 1 && !PendingThermal && !NextPoll && Information == (ULONG_PTR)-1);
    ULONG ReadsBefore = SocReads;
    NtcThermalPoll(TEST_TIMER);
    CHECK(SocReads == ReadsBefore && !NextPoll);
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && WaitQueueStarts == 2);
    ThermalRequest(TEST_IMMEDIATE, 0, 0, MAXULONG);
    CHECK(Completed == STATUS_SUCCESS && Information == sizeof(ULONG) && !NextPoll);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && WaitQueuePurges == 2);
    CHECK(NtcRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS && Unmaps == ResourceCount);
}

static const WCHAR ControllerIds[] = L"ACPI\\VEN_HANA&DEV_6794\0ACPI\\HANA6794\0*HANA6794\0";
static const WCHAR SensorIds[] = L"ACPI\\VEN_HANA&DEV_679C\0ACPI\\HANA679C\0*HANA679C\0";

static VOID CheckRole(VOID) {
    static const WCHAR Lower[] = L"*hana679c\0acpi\\hana679c\0";
    static const WCHAR Longer[] = L"ACPI\\HANA679C0\0ACPI\\HANA679\0";
    static const WCHAR Open[] = L"ACPI\\HANA679C";

    CHECK(NtcIdsNameSensor(SensorIds, sizeof(SensorIds)));
    CHECK(NtcIdsNameSensor(Lower, sizeof(Lower)));
    CHECK(!NtcIdsNameSensor(ControllerIds, sizeof(ControllerIds)));
    CHECK(!NtcIdsNameSensor(Longer, sizeof(Longer)));
    CHECK(!NtcIdsNameSensor(Open, sizeof(Open) - sizeof(WCHAR)));  // No terminator.
    CHECK(!NtcIdsNameSensor(SensorIds, 0));
    CHECK(!NtcIdsNameSensor(L"", sizeof(WCHAR)));

    /* NTC0 publishes the provider interface; a sensor gets the provider lock. */
    for (ULONG Role = 0; Role < 2; Role++) {
        PWDFDEVICE_INIT Init = TEST_INIT;
        ResetFixture();
        HardwareIds = Role ? SensorIds : ControllerIds;
        HardwareIdBytes = Role ? sizeof(SensorIds) : sizeof(ControllerIds);
        CHECK(NtcAdd(NULL, Init) == STATUS_SUCCESS);
        CHECK(MemoryDeletes == 1 && DeviceCreates == 1 && QueueCreates == 2);
        CHECK(Device.Sensor == (BOOLEAN)Role && Device.ThermalStopping);
        CHECK(Device.ThermalWaitQueue == TEST_WAIT_QUEUE && Device.ThermalTimer == TEST_TIMER);
        CHECK(Device.ThermalTimerLock == TEST_LOCK);
        CHECK(InterfaceCreates == 1 - Role && WaitLockCreates == Role);
        CHECK(Device.ProviderLock == (Role ? TEST_WAIT_LOCK : NULL));
    }
    ResetFixture();
    HardwareIdStatus = STATUS_INSUFFICIENT_RESOURCES;
    CHECK(NtcAdd(NULL, TEST_INIT) == STATUS_INSUFFICIENT_RESOURCES && !DeviceCreates);
}

static VOID SensorFixture(VOID) {
    static const WCHAR Path[] = L"\\??\\ACPI#HANA6794#0#{c5e8b4ee-ea13-456d-b2d7-7e314f0b3e56}";
    ResetFixture();
    Device.Sensor = TRUE;
    Device.ProviderLock = TEST_WAIT_LOCK;
    DescriptorCount = 0;
    PendingThermal = NULL;
    NextPoll = 0;
    WaitQueueStarts = WaitQueuePurges = QueueRefs = 0;
    CancelOnRetrieve = FALSE;
    RtlCopyMemory(InterfaceList, Path, sizeof(Path));
}

static ULONG SensorThermalRead(NTSTATUS Expected) {
    ThermalRequest(TEST_IMMEDIATE, 0, 0, MAXULONG);
    CHECK(Completed == Expected && !WaitLocked);
    CHECK(Information == (Expected == STATUS_SUCCESS ? sizeof(ULONG) : 0));
    return ThermalIo[1].Output;
}

static VOID CheckConnSensor(VOID) {
    SensorFixture();
    ChanValue = 0x301;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_DEVICE_CONFIGURATION_ERROR);
    ChanValue = 0x300;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    Device.ThermalWaitQueue = TEST_WAIT_QUEUE;
    Device.ThermalTimer = TEST_TIMER;
    Device.ThermalTimerLock = TEST_LOCK;
    Device.ThermalStopping = TRUE;
    SensorThermalRead(STATUS_DEVICE_NOT_READY);
    CHECK(!InterfaceLookups);
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    ProviderBytes = sizeof(LONG);
    ProviderReading.MilliCelsius = 42000;
    CHECK(SensorThermalRead(STATUS_SUCCESS) == 3152);
    ProviderReading.MilliCelsius = -7000;
    CHECK(SensorThermalRead(STATUS_SUCCESS) == 2662);
    ProviderReading.MilliCelsius = 126000;
    SensorThermalRead(STATUS_DEVICE_DATA_ERROR);
    ProviderReading.MilliCelsius = 37000;
    ProviderBytes = sizeof(LONG) - 1;
    SensorThermalRead(STATUS_DEVICE_DATA_ERROR);
    ProviderStatus = STATUS_IO_TIMEOUT;
    SensorThermalRead(STATUS_IO_TIMEOUT);
    CHECK(ProviderReads == 5 && InterfaceLookups == 1 && TargetOpens == 1);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    SensorThermalRead(STATUS_DEVICE_NOT_READY);
    CHECK(ProviderReads == 5 && !Maps && !CkstCalls);
    CHECK(NtcRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS && ProviderDeletes == 1);
}

static VOID CheckSensor(VOID) {
    /* Prepare: no resources, CHAN from ACPI, never any MMIO. */
    SensorFixture();
    DescriptorCount = 1;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_DEVICE_CONFIGURATION_ERROR && !ChanCalls);
    DescriptorCount = 0;
    ChanStatus = STATUS_OBJECT_NAME_NOT_FOUND;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_OBJECT_NAME_NOT_FOUND);
    ChanStatus = STATUS_SUCCESS;
    ChanType = ACPI_METHOD_ARGUMENT_STRING;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_DEVICE_DATA_ERROR);
    ChanType = ACPI_METHOD_ARGUMENT_INTEGER;
    ChanLength = 2;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_DEVICE_DATA_ERROR);
    ChanLength = sizeof(ULONGLONG);
    ChanValue = 1ULL << 32;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_DEVICE_DATA_ERROR);
    ChanValue = 2;  // NTC0 has channels 0 and 1 only.
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_DEVICE_CONFIGURATION_ERROR);
    ChanValue = 1;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS && Device.SensorChannel == 1);
    ChanLength = sizeof(ULONG);
    ChanValue = 0;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS && Device.SensorChannel == 0);
    CHECK(ChanCalls == 7 && !Maps && !CkstCalls);

    /* Immediate reads before D0 entry go nowhere. */
    Device.ThermalWaitQueue = TEST_WAIT_QUEUE;
    Device.ThermalTimer = TEST_TIMER;
    Device.ThermalTimerLock = TEST_LOCK;
    Device.ThermalStopping = TRUE;
    SensorThermalRead(STATUS_DEVICE_NOT_READY);
    CHECK(!InterfaceLookups);
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && Device.Online && WaitQueueStarts == 1);
    CHECK(!CkstCalls && !Writes && !RestoreClockCalls);

    /* Provider lookup: NTC0 not started yet, lookup failure, duplicates. */
    InterfaceList[0] = 0;
    SensorThermalRead(STATUS_DEVICE_NOT_READY);
    CHECK(InterfaceLookups == 1 && PoolFrees == 1 && !TargetCreates);
    InterfaceStatus = STATUS_INVALID_DEVICE_REQUEST;
    SensorThermalRead(STATUS_INVALID_DEVICE_REQUEST);
    CHECK(InterfaceLookups == 2 && PoolFrees == 1 && !TargetCreates);
    InterfaceStatus = STATUS_SUCCESS;
    {
        static const WCHAR Two[] = L"\\??\\A\0\\??\\B\0";
        RtlCopyMemory(InterfaceList, Two, sizeof(Two));
        SensorThermalRead(STATUS_DEVICE_CONFIGURATION_ERROR);
        CHECK(InterfaceLookups == 3 && PoolFrees == 2 && !TargetCreates);
    }
    {
        static const WCHAR Path[] = L"\\??\\ACPI#HANA6794#0#{c5e8b4ee-ea13-456d-b2d7-7e314f0b3e56}";
        RtlZeroMemory(InterfaceList, sizeof(InterfaceList));
        RtlCopyMemory(InterfaceList, Path, sizeof(Path));
    }
    TargetCreateStatus = STATUS_INSUFFICIENT_RESOURCES;
    SensorThermalRead(STATUS_INSUFFICIENT_RESOURCES);
    CHECK(TargetCreates == 1 && !TargetOpens && PoolFrees == 3 && !Device.Provider);
    TargetCreateStatus = STATUS_SUCCESS;
    TargetOpenStatus = STATUS_OBJECT_NAME_NOT_FOUND;
    SensorThermalRead(STATUS_OBJECT_NAME_NOT_FOUND);
    CHECK(TargetOpens == 1 && ProviderDeletes == 1 && PoolFrees == 4 && !Device.Provider && !ProviderReads);
    TargetOpenStatus = STATUS_SUCCESS;

    /* Open once, then reuse the target for every sample of channel CHAN. */
    CHECK(SensorThermalRead(STATUS_SUCCESS) == 3054);
    CHECK(Device.Provider == TEST_PROVIDER && TargetOpens == 2 && PoolFrees == 5);
    CHECK(ProviderReads == 1 && LastProviderChannel == 0);
    Device.SensorChannel = 1;
    CHECK(SensorThermalRead(STATUS_SUCCESS) == 3054);
    CHECK(InterfaceLookups == 6 && TargetOpens == 2 && ProviderReads == 2 && LastProviderChannel == 1);
    Device.SensorChannel = 0;

    /* Only a complete, self-consistent sample reaches the thermal zone. */
    ProviderStatus = STATUS_IO_TIMEOUT;
    SensorThermalRead(STATUS_IO_TIMEOUT);
    ProviderStatus = STATUS_SUCCESS;
    ProviderBytes = sizeof(MTK_NTC_READING) - 1;
    SensorThermalRead(STATUS_DEVICE_DATA_ERROR);
    ProviderBytes = sizeof(MTK_NTC_READING);
    ProviderReading.DeciKelvin = 3055;
    SensorThermalRead(STATUS_DEVICE_DATA_ERROR);
    ProviderReading = (MTK_NTC_READING){0x1000, 32263, 3054};
    SensorThermalRead(STATUS_DEVICE_DATA_ERROR);
    ProviderReading = (MTK_NTC_READING){2048, 32263, 3054};
    CHECK(ProviderReads == 6 && TargetOpens == 2 && ProviderDeletes == 1);

    /* Raw channel and LVTS requests belong to NTC0. */
    Read(0, STATUS_INVALID_DEVICE_REQUEST);
    ReadSoc(0, STATUS_INVALID_DEVICE_REQUEST);
    CHECK(ProviderReads == 6);

    /* NTC0 query-removed: no I/O; canceled: the reopened target is used;
     * removed: the stale target is dropped and the new NTC0 opened. */
    ProviderState = WdfIoTargetClosedForQueryRemove;
    SensorThermalRead(STATUS_DEVICE_NOT_READY);
    CHECK(ProviderReads == 6 && ProviderDeletes == 1 && InterfaceLookups == 6);
    ProviderState = WdfIoTargetStarted;
    CHECK(SensorThermalRead(STATUS_SUCCESS) == 3054 && ProviderReads == 7);
    ProviderState = WdfIoTargetClosed;
    CHECK(SensorThermalRead(STATUS_SUCCESS) == 3054);
    CHECK(ProviderDeletes == 2 && InterfaceLookups == 7 && TargetOpens == 3 && ProviderReads == 8);
    ProviderState = WdfIoTargetDeleted;
    CHECK(SensorThermalRead(STATUS_SUCCESS) == 3054);
    CHECK(ProviderDeletes == 3 && InterfaceLookups == 8 && TargetOpens == 4 && ProviderReads == 9);

    /* Never sends from an elevated IRQL. */
    CurrentIrql = DISPATCH_LEVEL;
    SensorThermalRead(STATUS_INVALID_DEVICE_STATE);
    CurrentIrql = PASSIVE_LEVEL;
    CHECK(ProviderReads == 9);

    /* Threshold wait at the slower thermistor poll interval. */
    ThermalRequest(TEST_REQUEST, THERMAL_WAIT_READ_TIMEOUT_NONE, 3054, 3054 + 20);
    CHECK(PendingThermal == TEST_REQUEST && Information == (ULONG_PTR)-1);
    CHECK(NextPoll == Now + SENSOR_POLL_100NS);
    FireThermalPoll();
    CHECK(Information == (ULONG_PTR)-1 && PendingThermal && NextPoll == Now + SENSOR_POLL_100NS);
    ProviderReading = (MTK_NTC_READING){1100, 60000, 3332};
    FireThermalPoll();
    CHECK(Completed == STATUS_SUCCESS && Information == sizeof(ULONG) && ThermalIo[0].Output == 3332);
    CHECK(!PendingThermal && !NextPoll && ProviderReads == 12);

    ThermalRequest(TEST_REQUEST, 2500, 0, MAXULONG);
    CHECK(PendingThermal && NextPoll == Now + SENSOR_POLL_100NS && WaitContext.Deadline == Now + 25000000);
    ProviderStatus = STATUS_IO_TIMEOUT;
    FireThermalPoll();
    CHECK(Completed == STATUS_IO_TIMEOUT && Information == 0 && !PendingThermal && !NextPoll);
    ProviderStatus = STATUS_SUCCESS;

    /* MT6366 samples bypass NTC0 and keep the calibration only on success. */
    PmicLoads = 0;
    for (ULONG Site = 0; Site < 4; Site++) {
        ChanValue = 0x200 + Site;
        CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
        PmicResult = MaliBusy;
        SensorThermalRead(STATUS_DEVICE_NOT_READY);
        PmicResult = MaliTimeout;
        SensorThermalRead(STATUS_IO_TIMEOUT);
        PmicResult = MaliOk;
        PmicRaw = 1600;
        CHECK(SensorThermalRead(STATUS_SUCCESS) == 2982 && PmicSite == Site);
        CHECK(SensorThermalRead(STATUS_SUCCESS) == 2982 && PmicLoads == Site + 1);
        PmicRaw = 4095;
        SensorThermalRead(STATUS_DEVICE_DATA_ERROR);
        PmicRaw = 0;
        SensorThermalRead(STATUS_DEVICE_DATA_ERROR);
    }
    ChanValue = 0x204;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_DEVICE_CONFIGURATION_ERROR);
    /* Every per-site ACPI channel must select its own ID, never the maximum. */
    for (ULONG Id = 1; Id <= 13; ++Id) {
        ChanValue = 0x100 + Id;
        CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
        ProviderReading = (MTK_NTC_READING){16384, 25000, 2982};
        CHECK(SensorThermalRead(STATUS_SUCCESS) == 2982 && LastProviderChannel == Id);
    }
    ProviderReading.RawCode = 0;
    SensorThermalRead(STATUS_DEVICE_DATA_ERROR);
    ProviderReading.RawCode = 0x10000;
    SensorThermalRead(STATUS_DEVICE_DATA_ERROR);
    ChanValue = 0x100;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_DEVICE_CONFIGURATION_ERROR);
    ChanValue = 0x10e;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_DEVICE_CONFIGURATION_ERROR);
    ChanValue = 0;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    ProviderReading = (MTK_NTC_READING){1100, 60000, 3332};

    /* D0 exit purges waits; nothing is read while powered down. */
    ThermalRequest(TEST_REQUEST, THERMAL_WAIT_READ_TIMEOUT_NONE, 0, MAXULONG);
    CHECK(PendingThermal && NextPoll);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && !Device.Online);
    CHECK(WaitQueuePurges == 1 && !PendingThermal && !NextPoll);
    ULONG ReadsBefore = ProviderReads;
    NtcThermalPoll(TEST_TIMER);
    SensorThermalRead(STATUS_DEVICE_NOT_READY);
    CHECK(ProviderReads == ReadsBefore && Device.Provider == TEST_PROVIDER);

    /* Release drops the NTC0 handle; no MMIO was ever mapped. */
    CHECK(NtcRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS);
    CHECK(!Device.Provider && ProviderDeletes == 4 && !WaitLocked);
    CHECK(!Maps && !Unmaps && !Writes && !ChannelReads && !SocReads && !CkstCalls);
    CHECK(NtcRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS && ProviderDeletes == 4);
}

int TestMain(VOID) {
    TestWdf[WdfObjectGetTypedContextWorkerTableIndex] = (WDFFUNC)TestContext;
    TestWdf[WdfCmResourceListGetCountTableIndex] = (WDFFUNC)TestCount;
    TestWdf[WdfCmResourceListGetDescriptorTableIndex] = (WDFFUNC)TestDescriptor;
    TestWdf[WdfIoQueueGetDeviceTableIndex] = (WDFFUNC)TestQueueDevice;
    TestWdf[WdfDeviceGetIoTargetTableIndex] = (WDFFUNC)TestLowerTarget;
    TestWdf[WdfIoTargetSendIoctlSynchronouslyTableIndex] = (WDFFUNC)TestAcpi;
    TestWdf[WdfRequestRetrieveInputBufferTableIndex] = (WDFFUNC)TestInput;
    TestWdf[WdfRequestRetrieveOutputBufferTableIndex] = (WDFFUNC)TestOutput;
    TestWdf[WdfRequestCompleteWithInformationTableIndex] = (WDFFUNC)TestComplete;
    TestWdf[WdfRequestForwardToIoQueueTableIndex] = (WDFFUNC)TestForward;
    TestWdf[WdfIoQueueGetStateTableIndex] = (WDFFUNC)TestWaitState;
    TestWdf[WdfIoQueueFindRequestTableIndex] = (WDFFUNC)TestFind;
    TestWdf[WdfIoQueueRetrieveFoundRequestTableIndex] = (WDFFUNC)TestRetrieve;
    TestWdf[WdfObjectDereferenceActualTableIndex] = (WDFFUNC)TestDeref;
    TestWdf[WdfIoQueueStartTableIndex] = (WDFFUNC)TestQueueStart;
    TestWdf[WdfIoQueuePurgeSynchronouslyTableIndex] = (WDFFUNC)TestQueuePurge;
    TestWdf[WdfTimerGetParentObjectTableIndex] = (WDFFUNC)TestTimerParent;
    TestWdf[WdfTimerStartTableIndex] = (WDFFUNC)TestTimerStart;
    TestWdf[WdfTimerStopTableIndex] = (WDFFUNC)TestTimerStop;
    TestWdf[WdfSpinLockAcquireTableIndex] = (WDFFUNC)TestAcquire;
    TestWdf[WdfSpinLockReleaseTableIndex] = (WDFFUNC)TestRelease;
    TestWdf[WdfIoTargetGetStateTableIndex] = (WDFFUNC)TestTargetState;
    TestWdf[WdfIoTargetCreateTableIndex] = (WDFFUNC)TestTargetCreate;
    TestWdf[WdfIoTargetOpenTableIndex] = (WDFFUNC)TestTargetOpen;
    TestWdf[WdfObjectDeleteTableIndex] = (WDFFUNC)TestDelete;
    TestWdf[WdfWaitLockAcquireTableIndex] = (WDFFUNC)TestWaitAcquire;
    TestWdf[WdfWaitLockReleaseTableIndex] = (WDFFUNC)TestWaitRelease;
    TestWdf[WdfFdoInitAllocAndQueryPropertyTableIndex] = (WDFFUNC)TestQueryProperty;
    TestWdf[WdfMemoryGetBufferTableIndex] = (WDFFUNC)TestMemoryBuffer;
    TestWdf[WdfDeviceInitSetPnpPowerEventCallbacksTableIndex] = (WDFFUNC)TestSetPower;
    TestWdf[WdfDeviceInitSetRequestAttributesTableIndex] = (WDFFUNC)TestSetRequestAttributes;
    TestWdf[WdfDeviceCreateTableIndex] = (WDFFUNC)TestDeviceCreate;
    TestWdf[WdfIoQueueCreateTableIndex] = (WDFFUNC)TestQueueCreate;
    TestWdf[WdfSpinLockCreateTableIndex] = (WDFFUNC)TestSpinLockCreate;
    TestWdf[WdfTimerCreateTableIndex] = (WDFFUNC)TestTimerCreate;
    TestWdf[WdfWaitLockCreateTableIndex] = (WDFFUNC)TestWaitLockCreate;
    TestWdf[WdfDeviceCreateDeviceInterfaceTableIndex] = (WDFFUNC)TestCreateInterface;
    TestWdf[WdfDeviceOpenRegistryKeyTableIndex] = (WDFFUNC)TestOpenPowerKey;
    TestWdf[WdfRegistryAssignValueTableIndex] = (WDFFUNC)TestWritePower;
    TestWdf[WdfRegistryCloseTableIndex] = (WDFFUNC)TestClosePowerKey;
    CheckPowerRecord();

    for (ULONG Index = 0; Index < ResourceCount; Index++) {
        ResetFixture();
        Descriptors[1][Index].u.Memory.Start.QuadPart++;
        CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_DEVICE_CONFIGURATION_ERROR);
        CHECK(!Maps && !Writes);
        ResetFixture();
        MapFailure = Index + 1;
        CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_INSUFFICIENT_RESOURCES);
        CHECK(Unmaps == Index && !Writes);
    }

    /* Extra non-writability flag bits from ACPI are tolerated. */
    ResetFixture();
    Descriptors[1][AdcRegisters].Flags |= CM_RESOURCE_MEMORY_PREFETCHABLE;
    Descriptors[0][LvtsRegisters].Flags |= CM_RESOURCE_MEMORY_PREFETCHABLE;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    CHECK(NtcRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS && Unmaps == ResourceCount);
    ResetFixture();
    Descriptors[1][Calibration].Flags = CM_RESOURCE_MEMORY_READ_WRITE;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_DEVICE_CONFIGURATION_ERROR && !Maps);

    ResetFixture();
    Descriptors[0][LvtsRegisters].Flags = CM_RESOURCE_MEMORY_READ_WRITE;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_DEVICE_CONFIGURATION_ERROR && !Maps);
    Descriptors[1][LvtsRegisters].Flags = CM_RESOURCE_MEMORY_READ_WRITE;
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS && Device.WritableLvts);
    CHECK(NtcRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS && !Device.WritableLvts);
    ResetFixture();
    DescriptorCount = LvtsRcCalibration;
    Descriptors[0][LvtsRegisters].Flags = Descriptors[1][LvtsRegisters].Flags = CM_RESOURCE_MEMORY_READ_WRITE;
    Descriptors[0][LvtsCalibration].u.Memory.Length = Descriptors[1][LvtsCalibration].u.Memory.Length = sizeof(ULONG);
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_DEVICE_CONFIGURATION_ERROR && !Maps);

    /* A CKST failure of any kind is "clock gated": no AUXADC/LVTS MMIO. */
    ResetFixture();
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    CkstStatus = STATUS_OBJECT_NAME_NOT_FOUND;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_DEVICE_NOT_READY && !Writes && CkstCalls == 1);
    CkstStatus = STATUS_SUCCESS;
    CkstDataLength = 4;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_DEVICE_NOT_READY && !Writes && CkstCalls == 2);
    CkstDataLength = 8;
    CkstType = ACPI_METHOD_ARGUMENT_INTEGER;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_DEVICE_NOT_READY && !Writes && CkstCalls == 3);
    CkstType = ACPI_METHOD_ARGUMENT_BUFFER;
    Clock = MAXULONG;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_DEVICE_NOT_READY && !Writes);
    Clock = 0;
    CurrentIrql = DISPATCH_LEVEL;  // Never sends the ACPI IOCTL above PASSIVE_LEVEL.
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_DEVICE_NOT_READY && !Writes && CkstCalls == 4);
    CurrentIrql = PASSIVE_LEVEL;
    SocFuse[0] = 62u << 24;
    PrimeLvts(FALSE);
    SocClock = 0;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    ReadSoc(1, STATUS_SUCCESS);
    ULONG CkstBaseline = SocReads;
    CkstStatus = STATUS_IO_TIMEOUT;
    ReadSoc(1, STATUS_DEVICE_NOT_READY);
    Read(0, STATUS_DEVICE_NOT_READY);
    CHECK(SocReads == CkstBaseline);
    CkstStatus = STATUS_SUCCESS;
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(NtcRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS && Unmaps == ResourceCount);

    ResetFixture();
    CHECK(NtcPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    Read(0, STATUS_DEVICE_NOT_READY);
    Clock = AUXADC_GATE;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_DEVICE_NOT_READY && !Writes);
    Clock = 0;
    Fuse = MAXULONG;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_DEVICE_DATA_ERROR && !Writes);
    Fuse = 0;
    RejectPower = TRUE;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_DEVICE_POWER_FAILURE && !Device.Online);
    CHECK(Registers[AUXADC_MISC / 4] == 0x80);
    RejectPower = FALSE;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    ULONG BaselineWrites = Writes;
    Request(0, 0, sizeof(MTK_NTC_READING), IOCTL_MTK_READ_NTC, STATUS_INVALID_PARAMETER);
    Request(0, sizeof(ULONG), 4, IOCTL_MTK_READ_NTC, STATUS_BUFFER_TOO_SMALL);
    Request(0, sizeof(ULONG), sizeof(MTK_NTC_READING), 0, STATUS_INVALID_DEVICE_REQUEST);
    Read(2, STATUS_INVALID_PARAMETER);
    CHECK(Writes == BaselineWrites);

    Read(0, STATUS_SUCCESS);
    CHECK(BufferedIo.Reading.RawCode == 2048 && BufferedIo.Reading.MilliCelsius == 32263);
    CHECK(BufferedIo.Reading.DeciKelvin == 3054 && LastTrigger == 1 && TriggerMask == 4);
    CHECK(Writes == BaselineWrites + 3 && ChannelReads == 2);
    StaleReady = TRUE;
    Read(1, STATUS_IO_TIMEOUT);
    CHECK(LastTrigger == 1 && TriggerMask == 4);  // No trigger until stale ready clears.
    StaleReady = FALSE;
    MissingReady = TRUE;
    Read(1, STATUS_IO_TIMEOUT);
    CHECK(LastTrigger == 2 && TriggerMask == 4);  // Timeout still drops our trigger.
    MissingReady = FALSE;
    RawCode = 0;
    Read(1, STATUS_DEVICE_DATA_ERROR);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Registers[AUXADC_MISC / 4] == 0x80 && !Device.Online);
    Read(1, STATUS_DEVICE_NOT_READY);

    Fuse = (1u << 20) | (462u << 10) | 540u;  // Gain -50, offset +28.
    RawCode = 2560;
    for (ULONG Cycle = 0; Cycle < 8; Cycle++) {
        CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
        Read(Cycle & 1, STATUS_SUCCESS);
        CHECK(BufferedIo.Reading.RawCode == 2560 && BufferedIo.Reading.MilliCelsius == 23227);
        CHECK(BufferedIo.Reading.DeciKelvin == 2964 && LastTrigger == (1u << (Cycle & 1)));
        CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
        CHECK(Registers[AUXADC_MISC / 4] == 0x80);
    }
    Registers[AUXADC_MISC / 4] |= AUXADC_POWER;
    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(NtcD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Registers[AUXADC_MISC / 4] == (0x80 | AUXADC_POWER)); // Inherited power stays on.

    CHECK(NtcD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    MissingReady = LoseClockOnWait = TRUE;
    BaselineWrites = Writes;
    Read(0, STATUS_DEVICE_POWER_FAILURE);
    CHECK(Writes == BaselineWrites + 2);  // Gate loss prevents even a cleanup MMIO write.
    CHECK(NtcRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS && Unmaps == ResourceCount);
    Read(0, STATUS_DEVICE_NOT_READY);
    CHECK(Writes == BaselineWrites + 2);

    CheckLvts();
    CheckLvtsClockResume();
    CheckLvtsColdStart();
    CheckThermalWait();
    CheckRole();
    CheckSensor();
    CheckConnSensor();
    return Failure;
}
