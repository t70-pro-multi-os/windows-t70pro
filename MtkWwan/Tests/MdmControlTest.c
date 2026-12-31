/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Run the production control plane, from the NVRAM gate to the stop, against a
 * model of the CCIF block, the SoC power owner and the modem. Messages and SRAM
 * layout on the modem side are the stock numbers, not the driver's types. */
#include <initguid.h>
#include "../MdmControl.h"
#include "../MdmBattery.h"
#include "../MdmDisk.h"
#include "../../MtkSpm/PmicInterface.h"
#include <Library/MtkMdPrm.h>
#include <bcrypt.h>

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define RUN(x) do { const int Line = (x); if (Line) return Line; } while (0)
#define MUST(x) do { if (!(x) && !Broken) Broken = __LINE__; } while (0) /* a rule of the model */
#define BIT(n) (1U << (n))
#define SMEM_BASE UINT64_C(0x8e000000)

enum { /* AP CCIF words (ccif_hif_reg.h); the SRAM ends with the boot trace */
    Busy = 0x04 / 4, Tchnum = 0x0c / 4, Rchnum = 0x10 / 4, Ack = 0x14 / 4, Mask0 = 0x20 / 4,
    Sram = 0x100 / 4, Hs2 = Sram + (16 + 224) / 4, Trace = 0x2f4 / 4,
};

static MDM_CONTROL C;
static ULONG Ap[256], Md[256], Soc[3][1024];
static DECLSPEC_ALIGN(4096) uint8_t Smem[0x100000];
static uint64_t Clock;
static char Order[32]; /* what the hardware saw */
static unsigned Steps, Held, Notified, Reports, Imports, AtBytes, Waits, Wakes;
static BOOLEAN TimedWait, BootFsBusy;
static int Broken; /* the line of the first MUST that failed */
static ULONG64 PrmResult;
static uint32_t Import, Doorbells, Released, StuckOn, Served, M[256];
static void (*OnWait)(void);
static NTSTATUS PrmState;  /* what prm.sys, or the kernel without it, answers */
static NTSTATUS DrdiState; /* the md1img partition */
static uint8_t DrdiImage[64];
static PDRIVER_NOTIFICATION_CALLBACK_ROUTINE Arrival;
static PVOID ArrivalContext;

static void Step(char What)
{
    if (Steps < sizeof(Order) - 1 && (!Steps || Order[Steps - 1] != What))
        Order[Steps++] = What;
}

static BOOLEAN Saw(const char *Expected)
{
    const BOOLEAN Same = !strncmp(Order, Expected, sizeof(Order));
    RtlZeroMemory(Order, sizeof(Order));
    Steps = 0;
    return Same;
}

/* A gated CCIF hangs the bus. */
static unsigned Gated(void)
{
    return (Soc[MtkMdPowerInfra][MTK_MD_INFRA_CG1_STA / 4] & (MTK_MD_CG1_CCIF_AP | MTK_MD_CG1_CCIF_MD)) != 0;
}
/* 0: the DPMAIF runs, 2: both of its clock gates are closed. */
static unsigned DataGates(void)
{
    return ((Soc[MtkMdPowerInfra][MTK_MD_INFRA_CG3_STA / 4] & MTK_MD_CG3_DPMAIF) != 0) +
           ((Soc[MtkMdPowerTopckgen][MTK_MD_TOP_CLK_CFG_13 / 4] & MTK_MD_TOP_DPMAIF_PDN) != 0);
}

static ULONG FakeRead(volatile ULONG *Register)
{
    MUST(!Gated());
    return *Register;
}

static void FakeWrite(volatile ULONG *Register, ULONG Value)
{
    MUST(!Gated());
    if (Register == Ap + Ack)
        Ap[Rchnum] &= ~Value;
    else if (Register == Ap + Busy)
        Ap[Busy] |= Value; /* each written bit sets a separate busy lane */
    else
        *Register = Value;
    if (Register == Ap + Tchnum) { /* the modem takes every doorbell at once */
        Ap[Busy] &= ~BIT(Value);
        Doorbells |= BIT(Value);
        if (Value == 15)
            Step('H');
    }
    if (Register == Ap + Trace)
        Step('S');
}

static NTSTATUS FakeWait(PVOID Object, KWAIT_REASON Reason, KPROCESSOR_MODE Mode, BOOLEAN Alertable,
                         PLARGE_INTEGER Timeout)
{
    (void)Reason; (void)Mode; (void)Alertable;
    MUST(Object == &C.Wake);
    TimedWait = Timeout != NULL;
    Clock += Timeout ? (uint64_t)-Timeout->QuadPart : 0;
    if (++Waits > 20000)
        MdmControlCancel(&C); /* a wait that nothing ends */
    OnWait();
    return STATUS_SUCCESS;
}

static NTSTATUS FakeDelay(KPROCESSOR_MODE Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval)
{
    (void)Mode; (void)Alertable;
    Clock += (uint64_t)-Interval->QuadPart;
    return STATUS_SUCCESS;
}

static LONG FakeSet(PRKEVENT Event)
{
    MUST(Event == &C.Wake);
    ++Wakes;
    return 0;
}

static NTSTATUS QueryPrm(LPGUID Handler, PBOOLEAN Found)
{
    (void)Handler;
    *Found = NT_SUCCESS(PrmState);
    return PrmState;
}

static NTSTATUS InvokePrm(LPGUID Handler, PVOID Buffer, ULONG Reserved, PULONG64 EfiStatus)
{
    MTK_MD_PRM_REQUEST *Request = Buffer;
    (void)Handler; (void)Reserved;
    MUST(NT_SUCCESS(PrmState) && Request->Request == 7 && Request->Argument <= 1); /* MD_FLIGHT_MODE_SET */
    Request->Completed = 1;
    *EfiStatus = PrmResult;
    return STATUS_SUCCESS;
}

static NTSTATUS FakePrm(ULONG Version, PPRM_INTERFACE Interface)
{
    *Interface = (PRM_INTERFACE){.Version = Version, .QueryHandler = QueryPrm, .InvokeHandler = InvokePrm};
    return STATUS_SUCCESS;
}

static VOID NTAPI Reference(PVOID Context) { (void)Context; }
static MALI_RESULT NTAPI Rails(PVOID Context, MTK_PMIC_REQUEST *Request)
{
    Step('B');
    return Context == &C && Request->Operation == MtkPmicSetModemBootRails ? MaliOk : MaliInvalid;
}
static NTSTATUS FakeQuery(WDFIOTARGET Target, LPCGUID Type, PINTERFACE Interface, USHORT Size, USHORT Version,
                          PVOID Data)
{
    (void)Target; (void)Type; (void)Data;
    *(MTK_PMIC_INTERFACE *)Interface = (MTK_PMIC_INTERFACE){{Size, Version, &C, Reference, Reference}, Rails};
    return STATUS_SUCCESS;
}

extern const GUID GUID_DEVINTERFACE_DISK;
static NTSTATUS FakeRegister(IO_NOTIFICATION_EVENT_CATEGORY Category, ULONG Flags, PVOID Class,
                             PDRIVER_NOTIFICATION_CALLBACK_ROUTINE Callback, PVOID Context, PVOID *Notification)
{
    MUST(Category == EventCategoryDeviceInterfaceChange);
    MUST(Flags == PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES);
    MUST(RtlEqualMemory(Class, NT_SUCCESS(PrmState) ? &GUID_DEVINTERFACE_DISK : &GUID_PRM_DEVICE, sizeof(GUID)));
    MUST(!Notified++);
    Arrival = Callback;
    ArrivalContext = Context;
    *Notification = &Notified;
    return STATUS_SUCCESS;
}

static NTSTATUS FakeUnregister(PVOID Notification)
{
    MUST(Notification == &Notified && Notified == 1);
    Notified = 0;
    return STATUS_SUCCESS;
}

#undef READ_REGISTER_ULONG
#undef WRITE_REGISTER_ULONG
#undef KeQueryInterruptTime
#undef DbgPrintEx
#define READ_REGISTER_ULONG FakeRead
#define WRITE_REGISTER_ULONG FakeWrite
#define KeQueryInterruptTime() Clock
#define DbgPrintEx(...) ((void)0)
#define KeWaitForSingleObject FakeWait
#define KeDelayExecutionThread FakeDelay
#define KeStallExecutionProcessor(Us) ((void)(Clock += (Us) * 10U))
#define KeSetEvent(Event, Boost, Wait) FakeSet(Event)
#define KeQuerySystemTimePrecise(Time) ((void)((Time)->QuadPart = INT64_C(134110944000000000)))
#define ExSystemTimeToLocalTime(System, Local) ((void)(*(Local) = *(System)))
#define _ReadStatusReg(Register) Clock
#define ExGetPrmInterface FakePrm
#define IoRegisterPlugPlayNotification(Category, Flags, Class, Driver, Callback, Context, Notification) \
    FakeRegister(Category, Flags, Class, Callback, Context, Notification)
#define IoUnregisterPlugPlayNotificationEx FakeUnregister
#define WdfIoTargetQueryForInterface FakeQuery
#define BCryptGenRandom(Algorithm, Data, Bytes, Flags) (RtlFillMemory(Data, Bytes, 0x5a), STATUS_SUCCESS)
/* MdmControlPrepare and MdmControlRelease are not run. */
#define IoGetDeviceInterfaces(Class, Pdo, Flags, Links) STATUS_NOT_SUPPORTED
#define RtlInitUnicodeString(Name, Text) ((void)(Name), (void)(Text))
#define WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(Open, Name, Access) RtlZeroMemory(Open, sizeof(*(Open)))
#define WdfIoTargetCreate(Device, Attributes, Target) ((void)(Device), STATUS_NOT_SUPPORTED)
#define WdfIoTargetOpen(Target, Open) STATUS_NOT_SUPPORTED
#define WdfDeviceWdmGetPhysicalDevice(Device) ((PDEVICE_OBJECT)(Device))
#define WdfObjectDelete(Object) ((void)(Object))
#define MmMapIoSpaceEx(Physical, Bytes, Protect) ((void)(Bytes), (void)(Protect), (void *)(Physical).QuadPart)
#define MmUnmapIoSpace(Va, Bytes) ((void)(Va))
#define ExAllocatePool2(Flags, Bytes, Tag) NULL
#define ExFreePoolWithTag(Memory, Tag) ((void)(Memory))
static BOOLEAN FileLocked;
static unsigned FileUnlocks;
static void TestFileUnlock(WDFWAITLOCK Lock)
{
    MUST(Lock == (WDFWAITLOCK)1 && FileLocked);
    ++FileUnlocks;
    FileLocked = FALSE;
}
static void TestFileLock(WDFWAITLOCK Lock)
{
    MUST(Lock == (WDFWAITLOCK)1 && !FileLocked);
    FileLocked = TRUE;
}
#define WdfWaitLockRelease(Lock) TestFileUnlock(Lock)
#define WdfWaitLockAcquire(Lock, Timeout) TestFileLock(Lock)
#include "../MdmControl.c"

NTSTATUS MdmFsInitialize(MDM_FS_STORE *Store, PDEVICE_OBJECT Pdo) { (void)Store; (void)Pdo; return STATUS_NOT_SUPPORTED; }
void MdmFsRelease(MDM_FS_STORE *Store) { (void)Store; }
NTSTATUS MdmPlatformMap(MDM_PLATFORM *Platform) { (void)Platform; return STATUS_NOT_SUPPORTED; }
void MdmPlatformUnmap(MDM_PLATFORM *Platform) { (void)Platform; }
uint32_t MdmPlatformGpioInput(const MDM_PLATFORM *Platform, uint32_t Pin) { (void)Platform; (void)Pin; return 0; }
uint32_t MdmBatteryMilliVolts(void) { return 3842; }
NTSTATUS MdmDiskLoadDrdi(const uint8_t *Check, uint32_t CheckBytes, MDM_DISK_STOP Stopping,
                         void *Context, uint8_t **Image, uint32_t *Bytes)
{
    MUST(Check == C.CheckHeader && CheckBytes == C.CheckHeaderBytes && !C.Rpc.Drdi && !Steps);
    MUST(Stopping && Context == &C && !Stopping(Context));
    Clock += 7U * 10000U;
    *Image = NT_SUCCESS(DrdiState) ? DrdiImage : NULL;
    *Bytes = NT_SUCCESS(DrdiState) ? sizeof(DrdiImage) : 0;
    return DrdiState;
}

int MdmPlatformRead(const MDM_PLATFORM *Platform, uint64_t Address, uint32_t *Value)
{
    (void)Platform;
    if (Address == MTK_MD_BROM_RESULT)
        Step('C');
    *Value = Address - MTK_MD_BROM_RESULT < 16 ? 1 : Address == MTK_MD_BOOT_STATUS ? MTK_MD_EXPECTED_BOOT_STATUS : 0;
    return 0;
}

int MdmPlatformWrite(const MDM_PLATFORM *Platform, uint64_t Address, uint32_t Value)
{
    (void)Platform;
    if (Address == 0x102191fc && Value == 0x80000000U)
        Step('E');
    if (Address == MTK_MD_BOOT_SLAVE_ENABLE) {
        Step('G');
        MUST(C.Interrupts); /* the modem may interrupt from here on */
        Released = Value;
    }
    return 0;
}

uint32_t MdmDiskImportNvram(MDM_FS_STORE *Store, int (*Stopping)(void *Context), void *Context, uint32_t *Files)
{
    MUST(Store == &C.Files && Stopping(Context) == C.Stopping);
    ++Imports;
    *Files = 0;
    return Import;
}

static NTSTATUS NTAPI AcquirePower(PVOID Context, PULONGLONG Token)
{
    (void)Context;
    if (Held)
        return STATUS_DEVICE_BUSY;
    *Token = Held = 7;
    return STATUS_SUCCESS;
}

static NTSTATUS NTAPI ReleasePower(PVOID Context, ULONGLONG Token)
{
    (void)Context;
    MUST(Held && Token == Held);
    Held = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS NTAPI ReadLease(PVOID Context, ULONGLONG Token, MTK_MD_POWER_REGION Region, ULONG Offset, PULONG Value)
{
    (void)Context;
    MUST(Held && Token == Held);
    *Value = Soc[Region][Offset / 4];
    return STATUS_SUCCESS;
}

static NTSTATUS NTAPI WriteLease(PVOID Context, ULONGLONG Token, MTK_MD_POWER_REGION Region, ULONG Offset, ULONG Value)
{
    static const struct { MTK_MD_POWER_REGION Region; ULONG Set, Clear, Status; } Fields[] = {
        {MtkMdPowerInfra, MTK_MD_INFRA_PROT0_SET, MTK_MD_INFRA_PROT0_CLR, MTK_MD_INFRA_PROT0_STA},
        {MtkMdPowerInfra, MTK_MD_INFRA_PROT1_SET, MTK_MD_INFRA_PROT1_CLR, MTK_MD_INFRA_PROT1_STA},
        {MtkMdPowerInfra, MTK_MD_INFRA_CG1_SET, MTK_MD_INFRA_CG1_CLR, MTK_MD_INFRA_CG1_STA},
        {MtkMdPowerInfra, MTK_MD_INFRA_CG3_SET, MTK_MD_INFRA_CG3_CLR, MTK_MD_INFRA_CG3_STA},
        {MtkMdPowerTopckgen, MTK_MD_TOP_CLK_CFG_13_SET, MTK_MD_TOP_CLK_CFG_13_CLR, MTK_MD_TOP_CLK_CFG_13},
    };
    (void)Context;
    MUST(Held && Token == Held);
    for (unsigned I = 0; I < RTL_NUMBER_OF(Fields); ++I) {
        ULONG *Status = &Soc[Region][Fields[I].Status / 4];
        if (Region != Fields[I].Region || (Offset != Fields[I].Set && Offset != Fields[I].Clear))
            continue;
        *Status = Offset == Fields[I].Set ? *Status | Value : *Status & ~Value;
        if (Fields[I].Status == MTK_MD_INFRA_CG1_STA)
            Step(Offset == Fields[I].Set ? 'k' : 'K');
        if (Fields[I].Status == MTK_MD_INFRA_CG3_STA && Value == MTK_MD_CG3_DPMAIF)
            Step(Offset == Fields[I].Set ? 'n' : 'N');
        return STATUS_SUCCESS;
    }
    if (Region == MtkMdPowerSpm && Offset == MTK_MD_SPM_MD1_PWR_CON) {
        if ((Soc[Region][Offset / 4] ^ Value) & MTK_MD_PWR_ON)
            Step(Value & MTK_MD_PWR_ON ? 'P' : 'O');
        Soc[Region][MTK_MD_SPM_PWR_STATUS / 4] = Value & MTK_MD_PWR_ON ? 1 : StuckOn;
    }
    if (Region == MtkMdPowerInfra && Offset == MTK_MD_INFRA_RST0) {
        Step(Value == MTK_MD_INFRA_CCIF0_RESET ? 'R' : 'D');
        if (Value == MTK_MD_INFRA_CCIF0_RESET)
            Ap[Busy] = Ap[Rchnum] = 0;
        else
            MUST(DataGates() == 2); /* dpmaif_stop on MT6789 */
        return STATUS_SUCCESS;
    }
    if (Region == MtkMdPowerInfra && Offset == MTK_MD_INFRA_DPMAIF_CTRL)
        Step('W');
    Soc[Region][Offset / 4] = Value;
    return STATUS_SUCCESS;
}

/* LK leaves the modem powered; the model starts with the CCIF and the DPMAIF gated. */
static void Firmware(void)
{
    Soc[MtkMdPowerSpm][MTK_MD_SPM_MD1_PWR_CON / 4] = MTK_MD_PWR_ON | MTK_MD_PWR_RST_B;
    Soc[MtkMdPowerSpm][MTK_MD_SPM_PWR_STATUS / 4] = 1;
    Soc[MtkMdPowerInfra][MTK_MD_INFRA_CG1_STA / 4] = Soc[MtkMdPowerInfra][MTK_MD_INFRA_CG3_STA / 4] = UINT32_MAX;
    Soc[MtkMdPowerInfra][MTK_MD_INFRA_DPMAIF_CTRL / 4] = 0;
    Soc[MtkMdPowerTopckgen][MTK_MD_TOP_CLK_CFG_13 / 4] = MTK_MD_TOP_DPMAIF_PDN;
}

static int StartData(void *Context)
{
    Step('I');
    MUST(!DataGates() && (Soc[MtkMdPowerInfra][MTK_MD_INFRA_DPMAIF_CTRL / 4] & 0x3000) == 0x1000);
    return Context != &C;
}
static void AtReceive(void *Context, const uint8_t *Data, uint32_t Bytes)
{
    MUST(Context == &C && Data[0] == '+' && C.Boot.State == MtkMdBootReady);
    AtBytes += Bytes;
}
static void Fence(void *Context)
{
    Step('F');
    MUST(Context == &C && !C.Interrupts && !Gated());
}
static void Report(void *Context)
{
    MUST(Context == &C && C.Diag.Status == (uint32_t)STATUS_PENDING);
    MUST(C.Diag.Stage == (NT_SUCCESS(PrmState) ? MdmDiagStageBootImport : MdmDiagStageBootPrmWait));
    ++Reports;
}

/* Both level lines, until the driver has taken every channel. */
static void Raise(uint32_t Channels)
{
    Ap[Rchnum] |= Channels;
    for (unsigned Line = 0; Line < 2; ++Line)
        if (Ap[Rchnum] & Ap[Mask0 + Line])
            MUST(MdmControlInterrupt(&C, Line));
    MUST(!Ap[Rchnum]);
}

static uint32_t *Memory(uint32_t Id)
{
    uint32_t Bytes;
    return Region(&C, Id, &Bytes);
}

static MTK_CCCI_SHARED_RING *Ring(uint32_t Queue)
{
    return (C.Hif.UseException ? &C.Hif.Exception : &C.Hif.Normal)->View[Queue].Shared;
}

/* One frame from the modem. Channel: with the sequence number and assert bit above it. */
static void Publish(uint32_t Queue, uint32_t Channel, uint32_t Data1, uint32_t Reserved, const void *Payload,
                    uint32_t Bytes)
{
    MTK_CCCI_SHARED_RING *R = Ring(Queue);
    const uint32_t Aligned = (16 + Bytes + 7) & ~7U;
    uint32_t Frame[32] = {0xaabbaabb, 16 + Bytes, 0, Data1, Channel, Reserved};
    if ((Channel & 0xffffU) == 4 && Bytes == 0) Frame[2] = UINT32_MAX;
    memcpy(Frame + 6, Payload, Bytes);
    Frame[2 + Aligned / 4] = Frame[3 + Aligned / 4] = 0xccddeeff;
    for (uint32_t I = 0; I < 16 + Aligned; ++I)
        R->Buffer[(R->Receive.Write + I) % R->Receive.Length] = ((uint8_t *)Frame)[I];
    R->Receive.Write = (R->Receive.Write + 16 + Aligned) % R->Receive.Length;
    Raise(BIT(Queue));
}

/* The modem takes one frame of the driver into M; its size, 0 = none. */
static uint32_t Take(uint32_t Queue)
{
    MTK_CCCI_SHARED_RING *R = Ring(Queue);
    const uint8_t *Out = R->Buffer + R->Receive.Length;
    uint32_t Bytes = 0;
    if (R->Transmit.Read == R->Transmit.Write)
        return 0;
    for (unsigned I = 0; I < 4; ++I)
        ((uint8_t *)&Bytes)[I] = Out[(R->Transmit.Read + 4 + I) % R->Transmit.Length];
    for (uint32_t I = 0; I < Bytes && I < sizeof(M); ++I)
        ((uint8_t *)M)[I] = Out[(R->Transmit.Read + 8 + I) % R->Transmit.Length];
    R->Transmit.Read = (R->Transmit.Read + 16 + ((Bytes + 7) & ~7U)) % R->Transmit.Length;
    return Bytes;
}

/* {op, argc}: FS LOCKFAT, RPC TRNG with one argument. */
static const uint32_t LockFat[] = {0x1015, 0}, Trng[] = {0x4012, 1, 4, 0};

/* The modem from its release to handshake 2. */
static void Boots(void)
{
    if (Released) {
        RtlZeroMemory(Ap + Sram, 16 + 224);
        Ap[Sram + 3] = 0x5555ffff;                      /* MD_INIT_CHK_ID */
        Ap[Sram + 4] = Ap[Sram + 4 + 17] = 0x49434343; /* MD_FEATURE_QUERY_PATTERN */
        ((uint8_t *)(Ap + Sram + 5))[2] = 2;            /* CCIF_SHARE_MEMORY: must support */
        ((uint8_t *)(Ap + Sram + 5))[27] = 2;           /* MULTI_MD_MPU: must support */
        Released = Served = 0;
        Doorbells = 0;
        Raise(BIT(15));
    } else if (Doorbells & BIT(15) && !Served++) {
        if (BootFsBusy)
            Ap[Busy] |= BIT(MDM_FS_QUEUE);
        Publish(5, 10, 21, 0, "+EIND", 5);
        Publish(4, 14, 24, 0, LockFat, sizeof(LockFat));
        Publish(1, 32, 32, 0, Trng, sizeof(Trng));
        Publish(0, 2, 0x105, 0, "", 0);
    } else if (BootFsBusy && !(Doorbells & BIT(MDM_FS_QUEUE))) {
        /* The modem has ended the old notification. It needs a new one
         * before it will consume the queued reply and finish booting. */
        Ap[Busy] &= ~BIT(MDM_FS_QUEUE);
    } else if (Served == 2 || BootFsBusy) {
        Publish(0, 0, 0, 0, "", 0);
    } else if (Served) {
        ++Served;
    }
}

static void Arrives(void)
{
    MUST(TimedWait && !Steps);
    if (Imports == 2) {
        Import = 0;
        OnWait = Boots;
    }
}
static void Cancels(void) { MdmControlCancel(&C); }

/* StopDevice, with an engine that ran. */
static NTSTATUS StopAll(void)
{
    const NTSTATUS Status = MdmControlStop(&C);
    return NT_SUCCESS(Status) ? MdmControlResetData(&C) : Status;
}

/* The kernel's callback runs first and connects to prm.sys. */
static void PrmArrives(void)
{
    PrmState = STATUS_SUCCESS;
    Wakes = 0;
    MUST(NT_SUCCESS(Arrival(NULL, ArrivalContext)) && Wakes == 1);
}

static void PrmBecomesAccessible(void)
{
    /* The PRM interface is now callable without another interface arrival. */
    if (TimedWait)
        PrmState = STATUS_SUCCESS;
    else
        Cancels();
}

static void DiskArrives(void)
{
    DrdiState = STATUS_SUCCESS;
    OnWait = Boots;
    MUST(NT_SUCCESS(Arrival(NULL, ArrivalContext)));
}

static void DiskBecomesReadable(void)
{
    MUST(TimedWait && !Steps &&
         C.Diag.DrdiLoadStatus == (uint32_t)STATUS_DEVICE_NOT_READY);
    DrdiState = STATUS_SUCCESS;
    OnWait = Boots;
}

static int Gate(void)
{
    /* prm.sys is waited for, until it arrives or the stop ends that. */
    PrmState = STATUS_PRM_INTERFACE_INACCESSIBLE;
    OnWait = Cancels;
    CHECK(MdmControlStart(&C) == STATUS_CANCELLED && C.Diag.Stage == MdmDiagStageBootPrmWait && Reports == 1);
    CHECK(C.Diag.PrmStatus == (uint32_t)STATUS_PRM_INTERFACE_INACCESSIBLE && !Notified && !Imports && Saw(""));
    C.Stopping = 0;
    OnWait = PrmArrives;
    /* A drive that cannot be read ends the start before any hardware access. */
    Import = 0xf0f3f;
    CHECK(MdmControlStart(&C) == STATUS_DEVICE_DATA_ERROR && C.Diag.Status == (uint32_t)STATUS_DEVICE_DATA_ERROR);
    CHECK(C.Diag.Stage == MdmDiagStageBootImport && Imports == 1 && Reports == 2 && !Notified && Saw(""));
    /* Firmware without the modem's handler. */
    PrmState = STATUS_PRM_HANDLER_NOT_FOUND;
    CHECK(MdmControlStart(&C) == STATUS_PRM_HANDLER_NOT_FOUND && Imports == 1 && Reports == 2 && Saw(""));
    PrmState = STATUS_SUCCESS;
    /* A missing disk is waited for; the stop ends that. */
    OnWait = Cancels;
    Import = 0xfffff;
    CHECK(MdmControlStart(&C) == STATUS_CANCELLED && Reports == 3 && !Notified && Saw(""));
    CHECK(MdmControlStop(&C) == STATUS_SUCCESS && Saw(""));
    C.Stopping = 0;

    PrmState = STATUS_PRM_INTERFACE_INACCESSIBLE;
    OnWait = PrmBecomesAccessible;
    Import = 0xf0f3f;
    const unsigned WakesBeforeProbe = Wakes;
    const unsigned ImportsBeforeProbe = Imports;
    const unsigned ReportsBeforeProbe = Reports;
    CHECK(MdmControlStart(&C) == STATUS_DEVICE_DATA_ERROR);
    CHECK(C.Diag.Stage == MdmDiagStageBootImport &&
          Imports == ImportsBeforeProbe + 1 && Reports == ReportsBeforeProbe + 1 &&
          !Notified && Wakes == WakesBeforeProbe && Saw(""));
    return Broken;
}

static int Start(void)
{
    Import = 0xfffff;
    Imports = Reports = 0;
    OnWait = Arrives;
    BootFsBusy = TRUE;
    CHECK(MdmControlStart(&C) == STATUS_SUCCESS && !Notified && Reports == 1 && Imports == 3);
    BootFsBusy = FALSE;
    CHECK(!C.Diag.BootNotifyPending && C.Diag.BootNotifyDeferred == 1 && C.Diag.BootNotifyKicks == 1);
    CHECK(C.Diag.DrdiLoadMs == 7);
    /* fsm_routine_start: CCIF clocks and reset, DPMAIF wakeup routing and clocks,
     * violation clear, BROM check and first power-off, rails, power-on, release. */
    CHECK(Saw("KRWNSIECOBPGH") && !Held && C.Diag.Stage == MdmDiagStageReady && !C.Diag.Status);
    CHECK(!C.Diag.RuntimeBuildStatus && !C.Diag.RuntimeStatus && C.Diag.Hs1Bytes == 240);
    /* up_header and ap_query_md_feature_v2_1, behind md_rt_data. */
    CHECK(!Ap[Hs2] && Ap[Hs2 + 1] == 172 && Ap[Hs2 + 2] == 1 && Ap[Hs2 + 3] == 0x5555ffff);
    CHECK(Ap[Hs2 + 4] == 0x43434349);
    /* CCB block 0 (down page and size, end guard), runtime records 2 (the 16 rings)
     * and 27, DBM guards. */
    const uint32_t *Ccb = Memory(MTK_SMEM_USER_RAW_CCB_CTRL), *Dbm = Memory(MTK_SMEM_USER_RAW_DBM);
    CHECK(Ccb[5] == 1024 && Ccb[6] == 32768 && Ccb[7] == 0xeeff0011);
    const uint32_t *Record = Memory(MTK_SMEM_USER_RAW_RUNTIME_DATA);
    CHECK((Record[4] & 0xff) == 2 && Record[5] == 8 && Record[7] == 0xb4280 && Record[56] == (27 | 2 << 8));
    CHECK(Dbm[0] == 0x44444444 && Dbm[1] == 0x44444444 && !Dbm[2] && Dbm[36] == 0x1001 && Dbm[43] == 0x44444444);
    /* The services answer between the handshakes, with the assert bit. */
    CHECK(Take(4) == 32 && M[2] == 0x8000000f && M[4] == 0xffff1015 && M[5] == 1 && M[7] == 0);
    CHECK(Take(1) == 40 && M[2] == 0x80000021 && M[4] == 0xffff4012 && M[9] == 0x5a5a5a5a);
    /* The system channel does not, and the AT port is not open yet. */
    CHECK(!Take(0) && !AtBytes);
    CHECK(MdmControlService(&C) && AtBytes == 5 && !Take(0));
    /* The exception drain runs outside the MBIM control lock. A packet
     * identified by channel on another queue cannot enter that engine. */
    Publish(0, 10, 21, 0, "+EIND", 5);
    (void)ServiceException(&C);
    CHECK(AtBytes == 5);
    Publish(0, 10, 21, 0, "+EIND", 5);
    CHECK(MdmControlService(&C) && AtBytes == 10);
    return Broken;
}

static int Service(void)
{
    Publish(0, 2, 0x105, 0, "", 0);
    Publish(0, 2, 0x114, 0x1234, "", 0);
    Publish(0, 2, 0x116, 0x5678, "", 0);
    Publish(0, 2, 0x110, 0, "", 0);
    Publish(0, 2, 0x123, 0, "", 0);
    Publish(0, 0, 0, 0, "", 0); /* a repeated handshake 2 */
    CHECK(MdmControlService(&C) && C.Diag.SystemMessageDetail == 0x123);
    CHECK(Take(0) == 16 && M[0] == UINT32_MAX && M[1] == 0x105 && (M[2] & 0xffff) == 3 && M[3] == 3842);
    CHECK(Take(0) == 16 && M[1] == 0x115 && M[3] == 0x1234);
    CHECK(Take(0) == 16 && M[1] == 0x117 && M[3] == 0x5678);
    CHECK(Take(0) == 16 && M[1] == 0x10e && M[3] == 1 && !Take(0)); /* SWTP_NO_TX_POWER */
    CHECK(MdmControlSendAt(&C, (const uint8_t *)"AT\r", 3) && Take(5) == 19 && M[1] == 19 && (M[2] & 0xffff) == 12);

    Ap[Busy] = BIT(5);
    Doorbells = 0;
    CHECK(MdmControlSendAt(&C, (const uint8_t *)"AT\r", 3));
    CHECK(C.Hif.NotifyPending == BIT(5) && C.NotifyRetryUntil == Clock / 10000U + MDM_NOTIFY_WINDOW_MS);
    CHECK(MdmControlService(&C) && !Doorbells);
    Ap[Busy] = 0;
    CHECK(MdmControlService(&C) && Doorbells == BIT(5) && !C.Hif.NotifyPending);
    CHECK(Take(5) == 19 && !Take(5));

    /* Exercise the real queue, channel sequence and speech ACK delivery. */
    VOICE_REQUEST Request = {VOICE_VERSION, VOICE_BEGIN, 10, VOICE_WIRED, 0};
    VOICE_REPLY Reply;
    uint64_t Now = Clock / 10000U;
    CHECK(MdmVoiceRequest(&C.Voice, 1, 10, 20, &Request, &Reply, Now));
    MdmVoiceService(&C.Voice, 1, Now, MdmControlVoiceSend, &C);
    CHECK(Take(0) == 150 && !M[0] && M[1] == 150 && M[2] == 0x80000005 &&
          M[3] == 0x2f200086 && M[4] == 0x0019a2a2 && M[5] == 128);
    CHECK(((uint8_t *)M)[24] == 3 && ((uint8_t *)M)[32] == 6 && C.Voice.Step == VoiceWaitOn);
    Publish(0, 4, 0xaf2b0000, 0, "", 0);
    CHECK(MdmControlService(&C) && C.Voice.Step == VoiceWaitOn);
    Publish(0, 4, 0xaf200000, 0, "", 0);
    CHECK(MdmControlService(&C) && C.Voice.Step == VoiceRunning);
    MdmVoiceService(&C.Voice, 0, Now, MdmControlVoiceSend, &C);
    CHECK(Take(0) == 16 && M[0] == UINT32_MAX && M[1] == 0x2f210000 && M[2] == 0x80010005 && !M[3]);
    Publish(0, 4, 0xaf210000, 0, "", 0);
    CHECK(MdmControlService(&C) && C.Voice.Step == VoiceIdle && !Take(0));

    /* A full RPC ring holds the answer and the next request, no other port. */
    MTK_CCCI_SHARED_RING *R = Ring(1);
    const uint32_t Free = R->Transmit.Read;
    R->Transmit.Read = (R->Transmit.Write + 8) % R->Transmit.Length;
    Publish(1, 32, 32, 0, Trng, sizeof(Trng));
    Publish(1, 32, 32, 1, Trng, sizeof(Trng));
    Publish(5, 10, 21, 0, "+EIND", 5);
    CHECK(MdmControlService(&C) && MdmControlService(&C) && AtBytes == 15);
    CHECK(C.RpcReplyBytes == 40 && R->Receive.Read != R->Receive.Write);
    R->Transmit.Read = Free;
    CHECK(MdmControlService(&C) && !C.RpcReplyBytes && R->Receive.Read == R->Receive.Write);
    CHECK(Take(1) == 40 && M[3] == 0 && (M[2] & 0x8000ffff) == 33 && Take(1) == 40 && M[3] == 1 && !Take(1));

    /* A lost packet: MD_FORCE_ASSERT_BY_MD_SEQ_ERROR, once. */
    const uint32_t *Assert = Memory(MTK_SMEM_USER_RAW_FORCE_ASSERT);
    Publish(5, 10 | 7U << 16 | BIT(31), 21, 0, "+EIND", 5);
    Publish(5, 10 | 10U << 16 | BIT(31), 21, 0, "+EIND", 5);
    Doorbells = 0;
    C.Hif.RxSequence[10] = 6;
    CHECK(MdmControlService(&C) && AtBytes == 25 && Doorbells == BIT(21));
    CHECK(Assert[0] == 0x200 && Assert[1] == 10 && Assert[2] == 7 && Assert[3] == 10);
    CHECK(C.Diag.ForceAssertReason == 0x200 && C.Diag.SequenceGapDetail == (10U << 16 | 7));
    return Broken;
}

/* A busy queue is bounded per service pass, while another queue gets its
 * turn in the same round-robin sweep and the remaining packets are drained on
 * subsequent wakes. */
static int DrainBudget(void)
{
    const ULONG Before = AtBytes;
    const unsigned WakeBefore = Wakes;
    for (unsigned I = 0; I < 40; ++I)
        Publish(0, 10, 21, 0, "+EIND", 5);
    Publish(5, 10, 21, 0, "+EIND", 5);

    CHECK(MdmControlService(&C) && AtBytes == Before + 17U * 5U);
    CHECK(Wakes > WakeBefore);
    CHECK(Ring(0)->Receive.Read != Ring(0)->Receive.Write);
    CHECK(Ring(5)->Receive.Read == Ring(5)->Receive.Write);
    CHECK(MdmControlService(&C) && AtBytes == Before + 33U * 5U);
    CHECK(MdmControlService(&C) && AtBytes == Before + 41U * 5U);
    CHECK(MdmControlService(&C) && AtBytes == Before + 41U * 5U);
    CHECK(Ring(0)->Receive.Read == Ring(0)->Receive.Write);
    AtBytes = Before;
    return Broken;
}

static int Stop(void)
{
    /* A modem that stays powered keeps the CCIF clocked and serviced. */
    StuckOn = 1;
    CHECK(MdmControlStop(&C) == STATUS_DEVICE_HARDWARE_ERROR && C.StopStep == MtkMdStepAckOff);
    CHECK(Saw("O") && !Held && !Gated() && C.Interrupts);
    Raise(BIT(0));
    StuckOn = 0;
    CHECK(StopAll() == STATUS_SUCCESS && !C.StopStep);
    CHECK(Saw("RSFknD") && !Held && Gated() && !C.Interrupts && C.Boot.State == MtkMdBootGated);
    CHECK(!MdmControlInterrupt(&C, 0) && !MdmControlInterrupt(&C, 1));
    CHECK(MdmControlStop(&C) == STATUS_SUCCESS && Saw(""));
    return Broken;
}

/* Hibernation: the driver keeps its state, the firmware starts the modem again. */
static int Resume(void)
{
    Firmware();
    CHECK(MdmControlStart(&C) == STATUS_SUCCESS && Saw("KRWNSIECOBPGH") && MdmControlService(&C));
    /* The flight-mode answer does not decide whether the modem is off. */
    PrmResult = 1;
    CHECK(StopAll() == STATUS_SUCCESS && C.StopStep == MtkMdStepFlightModeOn && Saw("ORSFknD"));
    PrmResult = 0;
    return Broken;
}

/* The NVRAM was copied before; the disk with md1drdi arrives after the driver. */
static int LateDisk(void)
{
    CHECK(C.Rpc.Drdi == DrdiImage && C.Rpc.DrdiBytes == sizeof(DrdiImage));
    C.Rpc.Drdi = NULL;
    DrdiState = STATUS_NO_SUCH_DEVICE;
    Reports = 0;
    OnWait = Cancels;
    CHECK(MdmControlStart(&C) == STATUS_CANCELLED && Reports == 1 && !Notified && Saw(""));
    CHECK(C.Diag.Stage == MdmDiagStageBootImport && C.Diag.DrdiLoadStatus == (uint32_t)STATUS_NO_SUCH_DEVICE);
    C.Stopping = 0;
    OnWait = DiskArrives;
    CHECK(MdmControlStart(&C) == STATUS_SUCCESS && Reports == 2 && !Notified && Saw("KRNSIEBPGH"));
    CHECK(C.Rpc.Drdi == DrdiImage && !C.Diag.DrdiLoadStatus);
    CHECK(StopAll() == STATUS_SUCCESS && Saw("ORSFknD"));

    /* The disk is already enumerated but no new notification arrives. */
    C.Rpc.Drdi = NULL;
    DrdiState = STATUS_DEVICE_NOT_READY;
    OnWait = DiskBecomesReadable;
    CHECK(MdmControlStart(&C) == STATUS_SUCCESS && Reports == 3 && !Notified && Saw("KRNSIEBPGH"));
    CHECK(C.Rpc.Drdi == DrdiImage && !C.Diag.DrdiLoadStatus);
    CHECK(StopAll() == STATUS_SUCCESS && Saw("ORSFknD"));

    C.Rpc.Drdi = NULL;
    DrdiState = STATUS_REVISION_MISMATCH;
    OnWait = Cancels;
    CHECK(MdmControlStart(&C) == STATUS_REVISION_MISMATCH && Reports == 3 && !Notified && Saw(""));
    CHECK(C.Diag.Stage == MdmDiagStageBootImport &&
          C.Diag.DrdiLoadStatus == (uint32_t)STATUS_REVISION_MISMATCH);
    return Broken;
}

/* The modem asserts after handshake 1 and hands over its record. */
static void Asserts(void)
{
    static uint32_t Told;
    if (Released) {
        Boots();
        Told = 0;
    } else if (Doorbells & BIT(15)) {
        uint32_t *Record = Memory(MTK_SMEM_USER_RAW_MDSS_DBG);
        Record[0] = 0xab000000; /* ex_overview_t: magic, no core names, assert */
        Record[1] = 0;
        memcpy(Record + 112 / 4, "ccci_shm_bm.c", 14);
        Record[(112 + 256) / 4] = 607;
        Doorbells = 0;
        Raise(BIT(16));
    } else if (Doorbells & BIT(16)) {
        Doorbells = 0;
        Raise(BIT(17) | BIT(18));
    } else if (Doorbells & BIT(17)) {
        Doorbells = 0;
        Raise(BIT(19));
        Publish(0, 0, 4, 0x45584350, "", 0); /* MD_EX */
    } else if (C.Hif.UseException && !Told && Take(0)) {
        MUST(M[1] == 4 && M[3] == 0x45584350 && (M[2] & 0xffff) == 1);
        Told = 1;
        Publish(0, 0, 6, 0x45524543, "", 0); /* MD_EX_REC_OK */
        Publish(0, 0, 8, 0, "", 0);          /* MD_EX_PASS */
    }
}

static int Exception(void)
{
    static MTK_MD_EE_INFO Info;
    C.Rpc.Drdi = NULL;
    DrdiState = STATUS_SUCCESS;
    OnWait = Asserts;
    CHECK(MdmControlStart(&C) == STATUS_DEVICE_HARDWARE_ERROR && Saw("KRNSIEBPGH"));
    CHECK(!C.Diag.DrdiLoadStatus);
    CHECK(C.Diag.BootResult == MtkMdBootEarlyException && C.Fault == MtkMdEeException);
    C.RpcReplyBytes = 40; /* the RPC thread's wait ends */
    MdmControlException(&C);
    CHECK(!C.RpcReplyBytes && Saw("E") && C.Exception.Reason == MtkMdEeException && !C.Exception.FromMessage);
    CHECK((C.Exception.Flags & 0xf) == 0xf && C.FaultStatus[0] == MTK_MD_EXPECTED_BOOT_STATUS);
    MtkMdExceptionParse(C.Exception.Record, C.Exception.RecordBytes, &Info);
    CHECK(Info.Class == MTK_MD_EE_CLASS_ASSERT && !strncmp(Info.File, "ccci_shm_bm.c", 14) && Info.Line == 607);
    CHECK(StopAll() == STATUS_SUCCESS && Saw("ORSFknD"));

    /* The watchdog of a running modem. */
    OnWait = Boots;
    CHECK(MdmControlStart(&C) == STATUS_SUCCESS && Saw("KRNSIEBPGH") && MdmControlService(&C));
    CHECK(MdmControlInterrupt(&C, 3) && !MdmControlService(&C) && C.Fault == MtkMdEeWatchdog);
    CHECK(!MdmControlSendAt(&C, (const uint8_t *)"AT\r", 3));
    CHECK(StopAll() == STATUS_SUCCESS && Saw("ORSFknD"));
    return Broken;
}

int TestMain(void)
{
    static const struct { uint32_t Id, Bytes; } Regions[] = {
        {MTK_SMEM_USER_RAW_DBM, 0x1000}, {MTK_SMEM_USER_RAW_CCB_CTRL, 0x1000},
        {MTK_SMEM_USER_RAW_MDCCCI_DBG, 0x1000}, {MTK_SMEM_USER_RAW_MDSS_DBG, 0x1000},
        {MTK_SMEM_USER_RAW_RUNTIME_DATA, 0x1000}, {MTK_SMEM_USER_RAW_FORCE_ASSERT, 0x1000},
        {MTK_SMEM_USER_CCISM_MCU, 0xb5000}, {MTK_SMEM_USER_CCISM_MCU_EXP, 0x1f000},
    };
    uint32_t Used = 0;
    for (unsigned I = 0; I < RTL_NUMBER_OF(Regions); Used += Regions[I++].Bytes)
        C.Layout.NcRegions[I] = (MTK_MD_SMEM_REGION){
            .Id = Regions[I].Id, .Size = Regions[I].Bytes, .ApPhys = SMEM_BASE + Used,
            .ApAccess = SMEM_BASE + Used, .MdView = 0x40000000 + Used, .Present = 1, .Mapped = 1};
    CHECK(Used <= sizeof(Smem));
    C.Layout.HdrCount = 1;
    C.Layout.MdGeneration = 6295;
    C.Layout.ApPlatform = 6789;
    C.Runtime.SharedBase = SMEM_BASE;
    C.Runtime.SharedBytes = sizeof(Smem);
    C.Shared = (MDM_VIEW){Smem, sizeof(Smem)};
    /* The state MdmControlPrepare leaves. */
    C.Ap = (MTK_CCCI_CCIF_IO){Ap, ReadCcif, WriteCcif};
    C.Md = (MTK_CCCI_CCIF_IO){Md, ReadCcif, WriteCcif};
    C.Power = (MTK_MD_POWER_INTERFACE){.Acquire = AcquirePower, .Read = ReadLease, .Write = WriteLease,
                                       .Release = ReleasePower};
    C.Ops = (MTK_MD_POWER_OPS){&C, ReadPower, WritePower, InvokeModem, ReadPhysical, WritePhysical, DelayUs};
    C.Fs.Context = C.Rpc.Context = C.Context = &C;
    C.Fs.Send = FsSend;
    C.Fs.Dispatch = FsDispatch;
    C.Rpc.Random = RpcRandom;
    C.StartData = StartData;
    C.AtReceive = AtReceive;
    C.FenceInterrupts = Fence;
    C.Report = Report;
    C.Cold = TRUE;
    MtkMdBootInitialize(&C.Boot, MTK_MD_RT_MD_QUERY_BYTES);
    Firmware();
    Ap[Mask0] = 0xffff;
    Ap[Mask0 + 1] = 0x7fff0000;

    uint8_t FileReply[16] = {0};
    MDM_FS_RESULT Reply = {FileReply, 4, sizeof(FileReply), 0};
    C.RuntimeLock = (WDFWAITLOCK)1;
    C.ServingRuntime = FileLocked = TRUE;
    FsDispatch(&C, UINT32_MAX, NULL, 0, &Reply);
    CHECK(FileLocked && FileUnlocks == 1 && Reply.Count == 1);
    C.RuntimeLock = NULL;
    C.ServingRuntime = FALSE;

    RUN(Gate());
    RUN(Start());
    RUN(DrainBudget());
    RUN(Service());
    RUN(Stop());
    RUN(Resume());
    RUN(LateDisk());
    return Exception();
}
