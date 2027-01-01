// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../Bootstrap.h"
#include "../RadioChannels.h"
#include "../Firmware.h"
#include <ntifs.h>
#include <bcrypt.h>

#define main ConnRomCoreTest
#include "../../../Platforms/Teclast/t70proPkg/Tests/MtkConnRomTest.c"
#undef main

#define WINDOW_PA 0x19000000LL
#define RESET_PA 0x11007018LL
#define POWER_TOKEN 19U
#define PINS_TOKEN 23U
#define PMIC_TOKEN 29U

static MTK_CONN_BOOTSTRAP Device;
static BOOT_MODEL Board;
static ULONG Window[0x100000 / sizeof(ULONG)];
static ULONG ResetWord;
static PUCHAR Grant;
static LONGLONG PhysicalBase;
static unsigned Maps, Unmaps, Allocs, Frees, MapFailure, FailAllocation;
static unsigned WlanAdie;
static BOOLEAN CorruptWlan;
static unsigned PinLease, PowerLease, PowerRefs, PinRefs, PmicActive;
static unsigned PowerAcquireCalls, PinAcquireCalls;
static unsigned FailPins, FailPmic, FailUnlock, FailPowerRelease, RaisedIrql, DrainPins;
static BOOLEAN FailPowerAcquire, FailStopFromBoot;
static BOOLEAN ResourcesRevoked;
static ULONG BtifGate;
static unsigned BtifEnableCalls, BtifRestoreCalls;
static BOOLEAN FailBtifEnable, FailBtifRestore, RestoreAfterPowerOff;
static BOOLEAN FailScoMaskWriteOnce, FailScoRestoreOnce;
static BOOLEAN DeadIsland;
static BOOLEAN Vcn28Available, Vcn28Settling, FailLnaSet;
static ULONG PdmaRready;
static unsigned PdmaWrites;
static ULONG LnaRefs, ActiveLna, ActiveLnaOn;
static unsigned Vcn28Writes;
static ULONGLONG Now100ns;

/* Start progress reports, with the board state each one was reported in. */
typedef struct {
    ULONG Stage;
    BOOLEAN Emi, Power, Pins, Pmic, On, Held;
    unsigned Probes, Copies, Starts;
} PROGRESS;
static PROGRESS Reports[32];
static unsigned ReportCount;

#define RECORD_PA 0x23f7f1c0LL
static MTK_CONN_EMI_HANDOFF RecordImage;
static unsigned RecordMaps, RecordUnmaps;

PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS Start, SIZE_T Bytes, ULONG Protect)
{
    if (Start.QuadPart == RECORD_PA) {
        CHECK(Bytes == sizeof(RecordImage) && Protect == (PAGE_READONLY | PAGE_NOCACHE) &&
              RecordMaps == RecordUnmaps);
        ++RecordMaps;
        return &RecordImage;
    }
    if (Bytes == MTK_CONN_EMI_SIZE) {
        // The LK-reserved consys EMI named by the firmware record, never an allocation.
        CHECK(!Grant && Start.QuadPart == PhysicalBase &&
              Protect == (PAGE_READWRITE | PAGE_WRITECOMBINE));
        if (FailAllocation) {
            return NULL;
        }
        Grant = malloc(Bytes);
        CHECK(Grant);
        memset(Grant, GUARD, Bytes);
        ++Allocs;
        return Grant;
    }
    CHECK(Protect == (PAGE_READWRITE | PAGE_NOCACHE));
    CHECK((Start.QuadPart == WINDOW_PA && Bytes == sizeof(Window)) ||
          (Start.QuadPart == RESET_PA && Bytes == sizeof(ResetWord)));
    if (++Maps == MapFailure) {
        return NULL;
    }
    return Start.QuadPart == WINDOW_PA ? (PVOID)Window : &ResetWord;
}

VOID MmUnmapIoSpace(PVOID Address, SIZE_T Bytes)
{
    if (Address == &RecordImage) {
        CHECK(Bytes == sizeof(RecordImage) && RecordUnmaps < RecordMaps);
        ++RecordUnmaps;
        return;
    }
    if (Grant && Address == Grant) {
        CHECK(Bytes == MTK_CONN_EMI_SIZE && !PowerLease && !PinLease && !PmicActive &&
              PowerRefs == 1 && PinRefs == 1 && !BootOn(&Board));
        if (FailPowerAcquire) {
            for (SIZE_T Index = 0; Index < MTK_CONN_EMI_SIZE; ++Index)
                assert(Grant[Index] == GUARD);
        }
        free(Grant);
        Grant = NULL;
        ++Frees;
        return;
    }
    if (ResourcesRevoked) {
        CHECK(Grant && PowerLease && PinLease && PmicActive && BootOn(&Board));
    } else {
        CHECK(!Grant && !PowerLease && !PinLease && !PmicActive && !BootOn(&Board));
    }
    CHECK((Address == Window && Bytes == sizeof(Window)) ||
          (Address == &ResetWord && Bytes == sizeof(ResetWord)));
    ++Unmaps;
}

static MTK_CONN_ROM_REGION Decode(volatile ULONG *Address, unsigned *Offset)
{
    if (Address == &ResetWord) {
        *Offset = 0x18U;
        return MtkConnRomRgu;
    }
    uintptr_t AddressValue = (uintptr_t)Address;
    CHECK(AddressValue >= (uintptr_t)Window && AddressValue < (uintptr_t)Window + sizeof(Window));
    unsigned Index = (unsigned)(AddressValue - (uintptr_t)Window);
    *Offset = Index & 0xfffU;
    switch (Index & ~0xfffU) {
    case 0xb1000U: return MtkConnRomTop;
    case 0x02000U: return MtkConnRomMcuCfg;
    case 0x07000U: return MtkConnHostCsr;
    case 0xc1000U: return MtkConnSysram; // stock mcu_top_misc_on_base, not PDMA 0x04000
    case 0xc0000U: return MtkConnMcuMem;
    case 0xc6000U: return MtkConnRfSpi;
    default: CHECK(0); return MtkConnRomRgu;
    }
}

#define PDMA_RREADY ((volatile ULONG *)((uintptr_t)Window + 0x4154U))

ULONG READ_REGISTER_ULONG(volatile ULONG *Address)
{
    unsigned Offset, Value;
    if (Address == PDMA_RREADY) {
        CHECK(BootOn(&Board) && !BootReset(&Board));
        return PdmaRready;
    }
    MTK_CONN_ROM_REGION Region = Decode(Address, &Offset);
    CHECK(PowerLease && PinLease);
    CHECK(!BootRead32(&Board, Region, Offset, &Value));
    return Value;
}

VOID WRITE_REGISTER_ULONG(volatile ULONG *Address, ULONG Value)
{
    unsigned Offset;
    if (Address == PDMA_RREADY) {
        CHECK(BootOn(&Board) && !BootReset(&Board));
        PdmaRready = Value;
        ++PdmaWrites;
        return;
    }
    MTK_CONN_ROM_REGION Region = Decode(Address, &Offset);
    CHECK(PowerLease && PinLease && PmicActive);
    CHECK(!BootWrite32(&Board, Region, Offset, Value));
}

VOID KeMemoryBarrier(VOID)
{
    if (Board.Writes > Board.Fences) {
        BootFence(&Board);
    }
}

VOID WRITE_REGISTER_BUFFER_ULONG(volatile ULONG *Address, PULONG Buffer, ULONG Count)
{
    uintptr_t Offset = (uintptr_t)Address - (uintptr_t)Grant;
    SIZE_T Bytes = (SIZE_T)Count * sizeof(ULONG);
    CHECK(Grant && Bytes && !((uintptr_t)Address & 3U) && !((uintptr_t)Buffer & 3U) &&
          Offset <= MTK_CONN_EMI_SIZE && Bytes <= MTK_CONN_EMI_SIZE - Offset);
    if (!BootOn(&Board)) {
        CHECK(PowerLease && PinLease && PmicActive && !Board.Copies);
        for (ULONG I = 0; I < Count; ++I)
            assert(Buffer[I] == 0);
    } else {
        CHECK(BootReset(&Board) && !BootWriteEmi(&Board, EMI_BASE + Offset,
                                                (const unsigned char *)Buffer, (unsigned)Bytes));
    }
    memcpy((void *)Address, Buffer, Bytes);
}

VOID RtlCopyMemory(PVOID To, const void *From, SIZE_T Bytes)
{
    uintptr_t Destination = (uintptr_t)To, Source = (uintptr_t)From;
    if (Grant && Destination >= (uintptr_t)Grant && Destination < (uintptr_t)Grant + MTK_CONN_EMI_SIZE) {
        CHECK(0 && "ROM must use ordered register I/O");
    } else if (Grant && Source >= (uintptr_t)Grant && Source < (uintptr_t)Grant + MTK_CONN_EMI_SIZE) {
        CHECK(0 && "stock never reads the EMI back");
    }
    memcpy(To, From, Bytes);
}

UCHAR KeGetCurrentIrql(VOID)
{
    return (UCHAR)RaisedIrql;
}

static NTSTATUS WaitBoard(ULONG Microseconds)
{
    if (Vcn28Settling && Microseconds == MTK_VCN28_ENABLE_DELAY_US) {
        Vcn28Settling = FALSE;
        Board.RailTime += Microseconds;
        return STATUS_SUCCESS;
    }
    if (Microseconds == 270 || (Microseconds == 10 && !BootReset(&Board)) ||
        (Microseconds == 300 && Board.RuntimeAdie)) {
        CHECK(!WaitRail(&Board, Microseconds));
        return STATUS_SUCCESS;
    }
    if (Microseconds == 300) {
        Board.RailTime += Microseconds;
    }
    return BootWait(&Board, Microseconds) ? STATUS_IO_TIMEOUT : STATUS_SUCCESS;
}

VOID KeStallExecutionProcessor(ULONG Microseconds)
{
    Now100ns += (ULONGLONG)Microseconds * 10U;
    CHECK(Microseconds <= 50 && WaitBoard(Microseconds) == STATUS_SUCCESS);
}

NTSTATUS KeDelayExecutionThread(int Mode, BOOLEAN Alertable, const LARGE_INTEGER *Delay)
{
    CHECK(Mode == KernelMode && !Alertable && Delay->QuadPart < -500 && Delay->QuadPart % 10 == 0);
    Now100ns += (ULONGLONG)(-Delay->QuadPart);
    return WaitBoard((ULONG)(-Delay->QuadPart / 10));
}

NTSTATUS BCryptHash(PVOID Handle, PUCHAR Secret, ULONG SecretSize, PUCHAR Data,
    ULONG Bytes, PUCHAR Output, ULONG OutputSize)
{
    CHECK(Handle == BCRYPT_SHA256_ALG_HANDLE && !Secret && !SecretSize && OutputSize == 32);
    if (WlanAdie)
        return SHA256(Data, Bytes, Output) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
    return BootHash(&Board, Data, Bytes, Output) ? STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS;
}

static void AddReference(PVOID Context)
{
    unsigned *Refs = Context;
    CHECK((*Refs)++ == 1);
}

static void DropReference(PVOID Context)
{
    unsigned *Refs = Context;
    CHECK((*Refs)-- == 2);
}

static NTSTATUS AcquirePower(PVOID Context, ULONGLONG Base, PULONGLONG Token)
{
    ++PowerAcquireCalls;
    CHECK(Context == &PowerRefs && PowerRefs == 2 && !PowerLease && Grant && Base == EMI_BASE && PmicActive);
    for (SIZE_T Index = 0; Index < MTK_CONN_EMI_SIZE; ++Index)
        assert(Grant[Index] == GUARD);
    if (FailPowerAcquire) return STATUS_DEVICE_BUSY;
    PowerLease = POWER_TOKEN;
    *Token = PowerLease;
    return STATUS_SUCCESS;
}

static NTSTATUS ReleasePower(PVOID Context, ULONGLONG Token)
{
    CHECK(Context == &PowerRefs && Token == POWER_TOKEN && Token == PowerLease &&
          !PmicActive && !PinLease && !BootOn(&Board));
    if (FailPowerRelease) {
        return STATUS_DEVICE_BUSY;
    }
    PowerLease = 0;
    return STATUS_SUCCESS;
}

static ULONG PowerField(MTK_CONN_REGION Region, ULONG Offset)
{
    if (Region == MtkConnSpm) {
        switch (Offset) {
        case 0: return 0xffffU;
        case 0x304: return 0x1fU;
        case 0x16c: case 0x170: return 2U;
        default: return 0;
        }
    }
    CHECK(Region == MtkConnInfra);
    switch (Offset) {
    case 0x0c8: return CcifBit;
    case 0x220: case 0x228: return 0x46000U;
    case 0x250: case 0x258: return 0x400U;
    case 0x380: case 0x388: case MTK_CONN_MD_DIRECT_OFFSET: return 0xfffffU;
    case 0x0f00: return 0x00000800U;
    default: return 0;
    }
}

static NTSTATUS PowerRead(PVOID Context, ULONGLONG Token, MTK_CONN_REGION Region, ULONG Address, PULONG Value)
{
    CHECK(Context == &PowerRefs && Token == POWER_TOKEN && Token == PowerLease);
    if (Region == MtkConnInfra && Address == MTK_CONN_BTIF_GATE_STATUS) {
        CHECK(!ResourcesRevoked && BootOn(&Board));
        *Value = BtifGate;
        return STATUS_SUCCESS;
    }
    ULONG Mask = PowerField(Region, Address);
    CHECK(Mask && !BootReadPower(&Board, Region, Address, Value));
    if (DeadIsland && Region == MtkConnSpm && (Address == 0x16c || Address == 0x170)) {
        *Value = 0;  // the CONN island never acknowledges power-on
    }
    *Value &= Mask;
    return STATUS_SUCCESS;
}

static NTSTATUS PowerWrite(PVOID Context, ULONGLONG Token, MTK_CONN_REGION Region, ULONG Address, ULONG Value)
{
    CHECK(Context == &PowerRefs && Token == POWER_TOKEN && Token == PowerLease);
    if (Region == MtkConnInfra && Address == MTK_CONN_BTIF_GATE_CLEAR) {
        CHECK(Value == MTK_CONN_BTIF_GATE_MASK && !ResourcesRevoked && BootOn(&Board));
        ++BtifEnableCalls;
        BtifGate = 0;
        return FailBtifEnable ? STATUS_IO_TIMEOUT : STATUS_SUCCESS;
    }
    if (Region == MtkConnInfra && Address == MTK_CONN_BTIF_GATE_SET) {
        CHECK(Value == MTK_CONN_BTIF_GATE_MASK && !ResourcesRevoked);
        CHECK(!RestoreAfterPowerOff || !BootOn(&Board));
        ++BtifRestoreCalls;
        if (FailBtifRestore) {
            return STATUS_IO_DEVICE_ERROR;
        }
        BtifGate = MTK_CONN_BTIF_GATE_MASK;
        return STATUS_SUCCESS;
    }
    if (Region == MtkConnInfra && Address == 0x0f00U) {
        const ULONG Mask = 0x00000800U;
        CHECK((Value & ~Mask) == 0);
        ULONG *Register = &REG(&Board, BootInfra, Address);
        *Register = (*Register & ~Mask) | Value;
        if (Value == Mask && FailScoMaskWriteOnce) {
            FailScoMaskWriteOnce = FALSE;
            return STATUS_IO_DEVICE_ERROR;
        }
        if (Value == Device.ScoIrqMaskBaseline && FailScoRestoreOnce) {
            FailScoRestoreOnce = FALSE;
            return STATUS_IO_DEVICE_ERROR;
        }
        return STATUS_SUCCESS;
    }
    ULONG Mask = PowerField(Region, Address);
    if (Mask && (Region != MtkConnSpm || Address != 0)) {
        unsigned Bank = Region == MtkConnSpm ? BootSpm : BootInfra;
        CHECK(!(Value & ~Mask));
        Value |= REG(&Board, Bank, Address) & ~Mask;
    }
    return BootWritePower(&Board, Region, Address, Value) ? STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS;
}

static NTSTATUS AcquirePins(PVOID Context, PULONGLONG Token)
{
    ++PinAcquireCalls;
    CHECK(Context == &PinRefs && PinRefs == 2 && !PinLease && PowerLease && PmicActive);
    for (SIZE_T Index = 0; Index < MTK_CONN_EMI_SIZE; ++Index)
        assert(Grant[Index] == GUARD);
    if (FailPins) {
        return STATUS_DEVICE_BUSY;
    }
    PinLease = PINS_TOKEN;
    *Token = PinLease;
    return STATUS_SUCCESS;
}

static NTSTATUS ReleasePins(PVOID Context, ULONGLONG Token)
{
    CHECK(Context == &PinRefs && Token == PINS_TOKEN && Token == PinLease && !PmicActive && !BootOn(&Board));
    PinLease = 0;
    return STATUS_SUCCESS;
}

static ULONG PinField(MTK_CONN_PIN_SPACE Region, ULONG Offset)
{
    if (Region == MtkConnPinsIoCfg) {
        CHECK(Offset == 0x10);
        return 0x3ffffff8U;
    }
    CHECK(Region == MtkConnPinsGpio);
    switch (Offset) {
    case 0x20: case 0x120: return 0x10U;
    case 0x380: return 0xf0000U;
    case 0x460: return 0x77777770U;
    case 0x470: return 0x77U;
    case 0x50: case 0x54: case 0x58:
    case 0x150: case 0x154: case 0x158: return 0x02000000U;
    default: CHECK(0); return 0;
    }
}

static NTSTATUS PinsRead(PVOID Context, ULONGLONG Token, MTK_CONN_PIN_SPACE Region, ULONG Address, PULONG Value)
{
    CHECK(Context == &PinRefs && Token == PINS_TOKEN && Token == PinLease && PmicActive);
    if (Region == MtkConnPinsGpio && (Address == 0x20 || Address == 0x120 || Address == 0x380)) {
        CHECK(!ReadRailPin(&Board, Address, Value));
    } else {
        CHECK(!BootRead32(&Board, Region == MtkConnPinsGpio ? MtkConnGpio : MtkConnIoCfg, Address, Value));
    }
    *Value &= PinField(Region, Address);
    return STATUS_SUCCESS;
}

static NTSTATUS PinsWrite(PVOID Context, ULONGLONG Token, MTK_CONN_PIN_SPACE Region, ULONG Address, ULONG Value)
{
    CHECK(Context == &PinRefs && Token == PINS_TOKEN && Token == PinLease && PmicActive);
    int Error;
    ULONG Mask = PinField(Region, Address);
    MTK_CONN_ROM_REGION Bank = Region == MtkConnPinsGpio ? MtkConnGpio : MtkConnIoCfg;
    CHECK(!(Value & ~Mask));
    if (Address != 0x54 && Address != 0x58 && Address != 0x154 && Address != 0x158) {
        Value |= REG(&Board, Bank, Address) & ~Mask;
    }
    if (Region == MtkConnPinsGpio && (Address == 0x20 || Address == 0x120 || Address == 0x380)) {
        Error = WriteRailPin(&Board, Address, Value);
    } else {
        Error = BootWrite32(&Board, Bank, Address, Value);
    }
    return Error ? STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS;
}

NTSTATUS MtkPmicLeaseAcquire(MTK_PMIC_LEASE *Pmic, MTK_PMIC_LEASE_KIND Kind, ULONG Flags)
{
    CHECK(Kind == MtkPmicLeaseConnRails && Flags == MTK_PMIC_LEASE_TRY);
    CHECK(Grant && !PowerLease && !PinLease && !PmicActive && !Pmic->Lease);
    if (FailPmic) {
        Pmic->LastAcquireStep = FailPmic == 3 ? MtkPmicLeaseStepNone : FailPmic == 2 ? MtkPmicLeaseStepLockModule : MtkPmicLeaseStepAcquire;
        Pmic->LastAcquireFailure = FailPmic == 1 ? STATUS_PRM_INTERFACE_INACCESSIBLE : STATUS_DEVICE_BUSY;
        if (FailPmic == 2) Pmic->LastAcquireLockRaw = STATUS_PRM_CONCURRENT_OPERATION;
        return Pmic->LastAcquireFailure;
    }
    PmicActive = Pmic->Lease = PMIC_TOKEN;
    CHECK(!Pmic->ModuleLocked); // PRM unlocks after the acquire call.
    return STATUS_SUCCESS;
}

NTSTATUS MtkPmicLeaseDrainModule(MTK_PMIC_LEASE *Pmic)
{
    if (Pmic->Uncertain) return STATUS_DEVICE_NOT_READY;
    if (Pmic->ModuleLocked) {
        Pmic->ModuleLocked = FALSE;
        ++DrainPins;
    }
    return STATUS_SUCCESS;
}

NTSTATUS MtkPmicLeaseRelease(MTK_PMIC_LEASE *Pmic)
{
    CHECK(!BootOn(&Board) && Pmic->Lease == PmicActive);
    if (FailUnlock && PmicActive) {
        return STATUS_DEVICE_BUSY;
    }
    if (PmicActive) {
        CHECK(!Pmic->ModuleLocked && !Board.Rails &&
              !(PMIC(&Board, 0x1c58) & 1));
        PmicActive = 0;
        Pmic->Lease = 0;
        Pmic->ModuleLocked = FALSE;
    }
    return STATUS_SUCCESS;
}

/* The next write to this address reaches the PMIC but its reply is lost: the
 * lease keeps the job, uncertain, for its next call to settle first. */
static ULONG UncertainPmicWrite;

static void SettlePmic(MTK_PMIC_LEASE *Pmic)
{
    Pmic->Uncertain = FALSE;
    Pmic->Outstanding = 0;
}

static NTSTATUS LeftUncertain(MTK_PMIC_LEASE *Pmic, ULONG Address, NTSTATUS Status)
{
    if (Status != STATUS_SUCCESS || Address != UncertainPmicWrite) return Status;
    UncertainPmicWrite = 0;
    Pmic->Uncertain = TRUE;
    Pmic->Outstanding = PMIC_TOKEN + 1;
    return STATUS_IO_TIMEOUT;
}

NTSTATUS MtkPmicLeaseRead(MTK_PMIC_LEASE *Pmic, ULONG Address, ULONG *Value)
{
    CHECK(Pmic == &Device.Pmic && Device.Pmic.Lease == PmicActive && PmicActive);
    SettlePmic(Pmic);
    if (Address == MTK_VCN28_STATUS) {
        if (!Vcn28Available) return STATUS_INVALID_PARAMETER;
        *Value = PMIC(&Board, MTK_VCN28_ENABLE) & 1U ? 0x8000U : 0;
        return STATUS_SUCCESS;
    }
    unsigned Read = 0;
    int Error = ReadRailPmic(&Board, Address, &Read);
    if (!Error) *Value = Read;
    return Error;
}

NTSTATUS MtkPmicLeaseWrite(MTK_PMIC_LEASE *Pmic, ULONG Address, ULONG Mask, ULONG Value)
{
    CHECK(Pmic == &Device.Pmic && Device.Pmic.Lease == PmicActive && PmicActive && Mask == 0xFFFFU);
    SettlePmic(Pmic);
    if (Device.Rails.RuntimeOwner) {
        Board.RuntimeAdie = Device.Rails.RuntimeAdie;
    }
    if (Address == MTK_VCN28_ENABLE || Address == MTK_VCN28_OP_ENABLE ||
        Address == MTK_VCN28_OP_CONFIG) {
        CHECK(Vcn28Available && Board.Chip == 0x6631U && Value <= 0xFFFFU);
        ++Vcn28Writes;
        if (Address == MTK_VCN28_ENABLE && (Value & ~PMIC(&Board, Address) & 1U)) Vcn28Settling = TRUE;
        PMIC(&Board, Address) = (unsigned short)Value;
        return LeftUncertain(Pmic, Address, STATUS_SUCCESS);
    }
    return LeftUncertain(Pmic, Address, WriteRailPmic(&Board, Address, Value));
}

static const MTK_CONN_POWER_INTERFACE Power = {
    {sizeof(Power), MTK_CONN_POWER_INTERFACE_VERSION, &PowerRefs, AddReference, DropReference},
    AcquirePower, PowerRead, PowerWrite, ReleasePower
};
static const MTK_CONN_PINS_INTERFACE Pins = {
    {sizeof(Pins), MTK_CONN_PINS_INTERFACE_VERSION, &PinRefs, AddReference, DropReference},
    AcquirePins, PinsRead, PinsWrite, ReleasePins
};

static CM_PARTIAL_RESOURCE_DESCRIPTOR Resource(LONGLONG Address, ULONG Length)
{
    CM_PARTIAL_RESOURCE_DESCRIPTOR R = {0};
    R.Type = CmResourceTypeMemory;
    R.ShareDisposition = CmResourceShareDeviceExclusive;
    R.u.Memory.Start.QuadPart = Address;
    R.u.Memory.Length = Length;
    return R;
}

static void FreshBoard(unsigned Chip)
{
    MTK_CONN_BOOT Scratch;
    ResetBoot(&Board, &Scratch);
    Board.Chip = Chip;
    Board.IdleAfter = 2U;
    PMIC(&Board, 0x1720) = 1;
}

static void Fresh(unsigned Chip)
{
    CHECK(!Device.Window && !Device.Reset && !Grant);
    PowerRefs = PinRefs = 1;
    PhysicalBase = EMI_BASE;
    Maps = Unmaps = Allocs = Frees = 0;
    FreshBoard(Chip);
    BtifGate = MTK_CONN_BTIF_GATE_MASK;
    BtifEnableCalls = BtifRestoreCalls = 0;
    FailBtifEnable = FailBtifRestore = RestoreAfterPowerOff = FALSE;
    FailScoMaskWriteOnce = FailScoRestoreOnce = FALSE;
}

static void Record(uint64_t Base)
{
    RecordImage = (MTK_CONN_EMI_HANDOFF){
        MTK_CONN_EMI_HANDOFF_SIGNATURE, MTK_CONN_EMI_HANDOFF_LEGACY, sizeof(RecordImage),
        Base, MTK_CONN_EMI_HANDOFF_EMI_BYTES, Base, MTK_CONN_EMI_HANDOFF_EMI_BYTES, 0, 0};
}

// Only a firmware record naming a valid LK consys window is accepted; the
// driver must otherwise fail start instead of allocating a substitute.
static void ReadEmiRecord(void)
{
    CM_PARTIAL_RESOURCE_DESCRIPTOR Raw = Resource((LONGLONG)MTK_CONN_EMI_HANDOFF_ADDRESS, 0x40);
    CM_PARTIAL_RESOURCE_DESCRIPTOR Translated = Resource(RECORD_PA, 0x40);
    Raw.Flags = Translated.Flags = CM_RESOURCE_MEMORY_READ_ONLY;
    unsigned Before = RecordMaps;
    CHECK(MtkConnReadEmiHandoff(&Device, NULL, &Translated) == STATUS_DEVICE_CONFIGURATION_ERROR);
    Raw.u.Memory.Start.QuadPart += 0x40;
    CHECK(MtkConnReadEmiHandoff(&Device, &Raw, &Translated) == STATUS_DEVICE_CONFIGURATION_ERROR);
    Raw.u.Memory.Start.QuadPart -= 0x40;
    CHECK(RecordMaps == Before);
    static const uint64_t Bad[] = {0, EMI_BASE + 0x100000ULL, 0x7f800000ULL, 0x80000000ULL};
    for (unsigned Index = 0; Index <= RTL_NUMBER_OF(Bad) + 1; ++Index) {
        Record(Index < RTL_NUMBER_OF(Bad) ? Bad[Index] : (uint64_t)EMI_BASE);
        if (Index == RTL_NUMBER_OF(Bad)) RecordImage.Signature ^= 1;
        if (Index == RTL_NUMBER_OF(Bad) + 1) RecordImage.EmiBytes = MTK_CONN_EMI_ALIGN;
        CHECK(MtkConnReadEmiHandoff(&Device, &Raw, &Translated) == STATUS_DEVICE_NOT_READY &&
              !Device.EmiHandoffValid && !Device.EmiHandoffBase);
    }
    Record(EMI_BASE);
    CHECK(MtkConnReadEmiHandoff(&Device, &Raw, &Translated) == STATUS_SUCCESS &&
          Device.EmiHandoffValid && Device.EmiHandoffBase == EMI_BASE);
    CHECK(RecordMaps == Before + RTL_NUMBER_OF(Bad) + 3 && RecordMaps == RecordUnmaps);
    CHECK(!Device.GpsEmiProtected);
    RecordImage.Version = MTK_CONN_EMI_HANDOFF_VERSION;
    RecordImage.Features = MTK_CONN_EMI_GPS_PROTECTED;
    CHECK(MtkConnReadEmiHandoff(&Device, &Raw, &Translated) == STATUS_SUCCESS && Device.GpsEmiProtected);
    RecordImage.Features |= 2U;
    CHECK(MtkConnReadEmiHandoff(&Device, &Raw, &Translated) == STATUS_DEVICE_NOT_READY &&
          !Device.GpsEmiProtected);
    Record(EMI_BASE);
    CHECK(MtkConnReadEmiHandoff(&Device, &Raw, &Translated) == STATUS_SUCCESS && !Device.GpsEmiProtected);
}

static void Prepare(void)
{
    CM_PARTIAL_RESOURCE_DESCRIPTOR W = Resource(0x18000000, sizeof(Window));
    CM_PARTIAL_RESOURCE_DESCRIPTOR R = Resource(0x10007018, sizeof(ResetWord));
    CM_PARTIAL_RESOURCE_DESCRIPTOR TW = Resource(WINDOW_PA, sizeof(Window));
    CM_PARTIAL_RESOURCE_DESCRIPTOR TR = Resource(RESET_PA, sizeof(ResetWord));
    R.Flags = CM_RESOURCE_MEMORY_READ_ONLY;
    CHECK(MtkConnPrepareHardware(&Device, &W, &TW, &R, &TR) == STATUS_DEVICE_CONFIGURATION_ERROR);
    R.Flags = CM_RESOURCE_MEMORY_READ_WRITE;
    TR.u.Memory.Start.QuadPart = WINDOW_PA + 0x18;
    CHECK(MtkConnPrepareHardware(&Device, &W, &TW, &R, &TR) == STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(!Maps && !Unmaps);
    TR.u.Memory.Start.QuadPart = RESET_PA;
    MapFailure = 2;
    CHECK(MtkConnPrepareHardware(&Device, &W, &TW, &R, &TR) == STATUS_INSUFFICIENT_RESOURCES);
    CHECK(!Device.Window && !Device.Reset && Maps == 2 && Unmaps == 1);
    MapFailure = Maps = Unmaps = 0;
    CHECK(MtkConnPrepareHardware(&Device, &W, &TW, &R, &TR) == STATUS_SUCCESS);
    CHECK(MtkConnPrepareHardware(&Device, &W, &TW, &R, &TR) == STATUS_INVALID_DEVICE_STATE);
    CHECK(Maps == 2 && !Unmaps && MtkConnCheck(&Device) == STATUS_DEVICE_NOT_READY);
    ReadEmiRecord();
}

static void Closed(void)
{
    CHECK(MtkConnStop(&Device) == STATUS_SUCCESS);
    CHECK(MtkConnReleaseHardware(&Device) == STATUS_SUCCESS);
    CHECK(MtkConnReleaseHardware(&Device) == STATUS_SUCCESS);
    CHECK(!Device.Window && !Device.Reset && !Device.Emi && !Device.EmiBase && !Device.Adie);
    CHECK(Maps == Unmaps && Allocs == Frees && PowerRefs == 1 && PinRefs == 1);
    CHECK(!BootOn(&Board) && !BootReset(&Board) && !Board.Rails);
    CHECK(REG(&Board, BootInfra, 0x380) == 0xdab06300 && REG(&Board, BootInfra, 0x388) == 0x4ff04400);
    CHECK(REG(&Board, MtkConnRomRgu, 0x18) == 0x92344021 && REG(&Board, MtkConnGpio, 0x460) == 0x82a2000fU);
}

typedef enum {
    RomIoOk, RomIoMissingDirectory, RomIoMissingFile, RomIoQueryError,
    RomIoWrongSize, RomIoAllocationFailure, RomIoReadError, RomIoShortRead
} ROM_IO_FAULT;

static struct {
    const char *Path;
    FILE *File;
    unsigned OpenAttempts, OpenFiles, ClosedFiles, Pools, Frees, Directories, ClosedDirectories;
    ROM_IO_FAULT Fault;
} RomIo;
static char TestDriver, TestDirectory;

NTSTATUS IoGetDriverDirectory(PDRIVER_OBJECT Driver, ULONG Type, ULONG Flags, HANDLE *Handle)
{
    CHECK(Driver == &TestDriver && Type == DriverDirectoryImage && !Flags);
    CHECK(!RomIo.Directories);
    if (RomIo.Fault == RomIoMissingDirectory) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    ++RomIo.Directories;
    *Handle = &TestDirectory;
    return STATUS_SUCCESS;
}

NTSTATUS ZwOpenFile(HANDLE *Handle, ULONG Access, OBJECT_ATTRIBUTES *Attrs,
                    IO_STATUS_BLOCK *Status, ULONG Share, ULONG Options)
{
    (void)Status;
    CHECK(RomIo.Directories == 1 && !RomIo.ClosedDirectories && !RomIo.File);
    CHECK(Attrs->RootDirectory == &TestDirectory && Attrs->Attributes ==
          (OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE | OBJ_DONT_REPARSE));
    CHECK(Access == (FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE));
    CHECK(Share == FILE_SHARE_READ && Options == (FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE));
    unsigned Index = RomIo.OpenAttempts++;
    CHECK(Index < 2 * MtkConnRomPartCount);
    char Expected[40], Actual[40], Path[1024];
    int Bytes;
    if (WlanAdie) {
        CHECK(Index == 0);
        Bytes = snprintf(Expected, sizeof(Expected), "WIFI_RAM_CODE_soc2_2_%s_1.bin",
                         WlanAdie == 0x6631U ? "1d" : "1e");
    } else {
        Bytes = snprintf(Expected, sizeof(Expected), "soc2_2_ram_%s_%s_1_hdr.bin",
                         Name[Index % MtkConnRomPartCount], Index < MtkConnRomPartCount ? "1d" : "1e");
    }
    CHECK(Bytes > 0 && (size_t)Bytes < sizeof(Expected));
    CHECK(wcstombs(Actual, Attrs->ObjectName->Buffer, sizeof(Actual)) == (size_t)Bytes);
    CHECK(!strcmp(Expected, Actual));
    if (Index == 5 && RomIo.Fault == RomIoMissingFile) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    Bytes = snprintf(Path, sizeof(Path), "%s/%s", RomIo.Path, Actual);
    CHECK(Bytes > 0 && (size_t)Bytes < sizeof(Path));
    RomIo.File = fopen(Path, "rb");
    CHECK(RomIo.File);
    ++RomIo.OpenFiles;
    *Handle = RomIo.File;
    return STATUS_SUCCESS;
}

NTSTATUS ZwQueryInformationFile(HANDLE File, IO_STATUS_BLOCK *Status, void *Output,
                                ULONG Bytes, ULONG Class)
{
    CHECK(File == RomIo.File && Bytes == sizeof(FILE_STANDARD_INFORMATION) && Class == FileStandardInformation);
    if (RomIo.OpenAttempts == 6 && RomIo.Fault == RomIoQueryError) {
        return STATUS_IO_DEVICE_ERROR;
    }
    CHECK(!fseek(File, 0, SEEK_END));
    long Size = ftell(File);
    CHECK(Size > 0 && !fseek(File, 0, SEEK_SET));
    if (RomIo.OpenAttempts == 6 && RomIo.Fault == RomIoWrongSize) {
        ++Size;
    }
    *(FILE_STANDARD_INFORMATION *)Output = (FILE_STANDARD_INFORMATION){{.QuadPart = Size}, FALSE};
    Status->Information = Bytes;
    return STATUS_SUCCESS;
}

NTSTATUS ZwReadFile(HANDLE File, HANDLE Event, void *Routine, void *Context,
                    IO_STATUS_BLOCK *Status, void *Data, ULONG Bytes, LARGE_INTEGER *Offset, ULONG *Key)
{
    CHECK(File == RomIo.File && !Event && !Routine && !Context && !Offset->QuadPart && !Key);
    if (RomIo.OpenAttempts == 6 && RomIo.Fault == RomIoReadError) {
        return STATUS_IO_DEVICE_ERROR;
    }
    ULONG Requested = Bytes - (RomIo.OpenAttempts == 6 && RomIo.Fault == RomIoShortRead);
    Status->Information = fread(Data, 1, Requested, File);
    CHECK(Status->Information == Requested);
    if (CorruptWlan)
        ((PUCHAR)Data)[0] ^= 1;
    return STATUS_SUCCESS;
}

NTSTATUS ZwClose(HANDLE Handle)
{
    if (Handle == &TestDirectory) {
        CHECK(!RomIo.File && ++RomIo.ClosedDirectories == RomIo.Directories);
    } else {
        CHECK(Handle == RomIo.File && !fclose(RomIo.File));
        RomIo.File = NULL;
        ++RomIo.ClosedFiles;
    }
    return STATUS_SUCCESS;
}

PVOID ExAllocatePool2(ULONGLONG Flags, SIZE_T Bytes, ULONG Tag)
{
    CHECK(Flags == POOL_FLAG_PAGED && Bytes && Tag == 'mFnC' && RomIo.File);
    if (RomIo.OpenAttempts == 6 && RomIo.Fault == RomIoAllocationFailure) {
        return NULL;
    }
    PVOID Buffer = malloc(Bytes);
    CHECK(Buffer);
    ++RomIo.Pools;
    return Buffer;
}

VOID ExFreePoolWithTag(PVOID Buffer, ULONG Tag)
{
    CHECK(Buffer && Tag == 'mFnC' && RomIo.Frees < RomIo.Pools);
    ++RomIo.Frees;
    free(Buffer);
}

static void CheckFirmwareFailures(const char *Directory)
{
    static const NTSTATUS Expected[] = {
        [RomIoMissingDirectory] = STATUS_OBJECT_NAME_NOT_FOUND,
        [RomIoMissingFile] = STATUS_OBJECT_NAME_NOT_FOUND,
        [RomIoQueryError] = STATUS_IO_DEVICE_ERROR,
        [RomIoWrongSize] = STATUS_INVALID_IMAGE_FORMAT,
        [RomIoAllocationFailure] = STATUS_INSUFFICIENT_RESOURCES,
        [RomIoReadError] = STATUS_IO_DEVICE_ERROR,
        [RomIoShortRead] = STATUS_END_OF_FILE
    };
    for (unsigned Fault = RomIoMissingDirectory; Fault < RTL_NUMBER_OF(Expected); ++Fault) {
        MTK_CONN_FIRMWARE Firmware = {0};
        memset(&RomIo, 0, sizeof(RomIo));
        RomIo.Path = Directory;
        RomIo.Fault = Fault;
        CHECK(MtkConnLoadFirmware(&TestDriver, &Firmware) == Expected[Fault]);
        CHECK(RomIo.OpenFiles == RomIo.ClosedFiles && RomIo.Pools == RomIo.Frees &&
              RomIo.Directories == RomIo.ClosedDirectories);
        for (unsigned Variant = 0; Variant < 2; ++Variant) {
            for (unsigned Part = 0; Part < MtkConnRomPartCount; ++Part) {
                CHECK(!Firmware.Images[Variant].Image[Part].Data && !Firmware.Images[Variant].Image[Part].Bytes);
            }
        }
        MtkConnFreeFirmware(&Firmware);
    }
    CHECK(!MtkConnRomImageBytes(0x6632U, MtkConnRomMcu));
    CHECK(!MtkConnRomImageBytes(0x6631U, MtkConnRomPartCount));
}

static void CheckWlanStaging(const char *Directory)
{
    const unsigned Chips[] = {0x6631U, 0x6635U};
    const unsigned Sizes[][2] = {{531344, 166416}, {527712, 164592}};
    const unsigned CommandBytes[] = {13840, 14240};
    const unsigned Offsets[] = {0x2f0000, 0x386000};
    UCHAR *Emi = malloc(MTK_CONN_EMI_SIZE);
    CHECK(Emi);
    MTK_CONN_WLAN_FIRMWARE Firmware = {0};
    CHECK(MtkConnStageWlanEmi(&TestDriver, 0, Emi, MTK_CONN_EMI_SIZE, &Firmware) == STATUS_NOT_SUPPORTED);
    for (unsigned Variant = 0; Variant < 2; ++Variant) {
        WlanAdie = Chips[Variant];
        char Path[1024];
        snprintf(Path, sizeof(Path), "%s/WIFI_RAM_CODE_soc2_2_%s_1.bin", Directory, Variant ? "1e" : "1d");
        FILE *Reference = fopen(Path, "rb");
        CHECK(Reference && fseek(Reference, CommandBytes[Variant], SEEK_SET) == 0);
        for (unsigned Bad = 0; Bad < 2; ++Bad) {
            memset(&RomIo, 0, sizeof(RomIo));
            RomIo.Path = Directory;
            memset(Emi, GUARD, MTK_CONN_EMI_SIZE);
            CorruptWlan = (BOOLEAN)Bad;
            NTSTATUS Status = MtkConnStageWlanEmi(&TestDriver, WlanAdie, Emi, MTK_CONN_EMI_SIZE, &Firmware);
            CHECK(Status == (Bad ? STATUS_INVALID_IMAGE_FORMAT : STATUS_SUCCESS));
            if (!Bad) {
                const unsigned char *Image = Firmware.Image.Data;
                CHECK(MtkConnStageWlanEmi(&TestDriver, WlanAdie, Emi, MTK_CONN_EMI_SIZE, &Firmware) == STATUS_SUCCESS);
                CHECK(Firmware.Image.Data == Image && !RomIo.Frees);
                MtkConnFreeWlanFirmware(&Firmware);
            }
            CHECK(RomIo.Pools == 1 && RomIo.Frees == 1 && RomIo.ClosedDirectories == 1 && RomIo.ClosedFiles == 1);
            for (unsigned Part = 0; Part < 2; ++Part) {
                if (!Bad) {
                    unsigned Size = Sizes[Variant][Part];
                    UCHAR *Expected = malloc(Size);
                    CHECK(Expected && fread(Expected, 1, Size, Reference) == Size);
                    CHECK(!memcmp(Emi + Offsets[Part], Expected, Size));
                    free(Expected);
                } else {
                    CHECK(Emi[Offsets[Part]] == GUARD);
                }
                CHECK(Emi[Offsets[Part] - 1] == GUARD && Emi[Offsets[Part] + Sizes[Variant][Part]] == GUARD);
            }
            CHECK(Emi[0x77000] == GUARD);
        }
        CHECK(fclose(Reference) == 0);
    }
    CorruptWlan = FALSE;
    WlanAdie = 0;
    free(Emi);
}

static VOID LogProgress(PVOID Context, ULONG Stage)
{
    CHECK(Context == &Reports && ReportCount < RTL_NUMBER_OF(Reports) && !RaisedIrql);
    Reports[ReportCount++] = (PROGRESS){
        Stage, Grant != NULL, PowerLease != 0, PinLease != 0, PmicActive != 0,
        BootOn(&Board) != 0, BootReset(&Board) != 0, Board.ProbeAttempts, Board.Copies, Board.Starts};
    if (FailStopFromBoot && Stage == MtkConnStageMcuBoot) Board.FailVcn18Off = 1;
}

static void TrackProgress(void)
{
    ReportCount = 0;
    Device.Progress = LogProgress;
    Device.ProgressContext = &Reports;
}

/* Each stage is reported, in order, before its first hardware step. A failed
 * start then reports Stop before anything is undone: the owner fences the
 * CONN interrupts there. */
static void CheckProgress(ULONG Last, unsigned Probes, BOOLEAN Failed)
{
    Device.Progress = NULL;
    Device.ProgressContext = NULL;
    CHECK(ReportCount == Last - MtkConnStageEmi + 2 + (Failed ? 1U : 0U) && !Device.ProgressSet);
    CHECK(Reports[1].Stage == MtkConnStagePmicAdmission && Reports[1].Emi &&
          !Reports[1].Power && !Reports[1].Pins && !Reports[1].Pmic);
    if (Failed) {
        const PROGRESS *R = &Reports[--ReportCount];
        CHECK(R->Stage == MtkConnStageStop && Device.ProgressStage == MtkConnStageStop);
        CHECK(R->Emi && (Last < MtkConnStagePinLease || R->Power));
        CHECK(Last < MtkConnStageMcuBoot || (R->On && !R->Held && R->Starts == 1));
    }
    ULONG Expected = MtkConnStageEmi;
    for (unsigned Index = 0; Index < ReportCount; ++Index, ++Expected) {
        if (Index == 1) ++Index; // Admission has a stable non-ordinal persisted ID.
        const PROGRESS *R = &Reports[Index];
        CHECK(R->Stage == Expected);
        switch (R->Stage) {
        case MtkConnStageEmi:
            CHECK(!R->Emi && !R->Power && !R->Pins);
            break;
        case MtkConnStageSocLease:
            CHECK(R->Emi && !R->Power && !R->Pins);
            break;
        case MtkConnStagePinLease:
            CHECK(R->Power && !R->Pins && R->Pmic);
            break;
        case MtkConnStageAdieProbe:
            CHECK(R->Pins && R->Pmic && !R->Probes && !R->On);
            break;
        case MtkConnStagePowerOn:
            CHECK(R->Probes == Probes && !R->On && !R->Copies && !R->Starts);
            break;
        case MtkConnStageRomBluetooth:
        case MtkConnStageRomWifi:
        case MtkConnStageRomMcu:
            CHECK(R->On && R->Held && R->Copies == R->Stage - MtkConnStageRomBluetooth && !R->Starts);
            break;
        case MtkConnStageMcuBoot:
            CHECK(R->On && R->Held && R->Copies == 3 && !R->Starts);
            break;
        case MtkConnStageCheck:
            CHECK(R->On && !R->Held && R->Starts == 1);
            break;
        default:
            CHECK(0);
        }
    }
}

/* The ROM parts, zero where stock cleared (the whole EMI at its probe, the
 * coredump range at each power-on), and nothing else touched. */
static void CheckEmi(const MTK_CONN_ROM_SET *Set, BOOLEAN First)
{
    for (SIZE_T I = 0; I < MTK_CONN_EMI_SIZE; ++I) {
        unsigned char Expected = First || (I >= 0x88000U && I < 0x150000U) ? 0 : GUARD;
        for (unsigned Part = 0; Part < MtkConnRomPartCount; ++Part) {
            const MTK_CONN_ROM_IMAGE *Image = &Set->Image[Part];
            if (I >= Offset[Part] && I - Offset[Part] < Image->Bytes - HEADER)
                Expected = Image->Data[HEADER + I - Offset[Part]];
        }
        assert(Grant[I] == Expected);
    }
}

// A dead island ends every stock poll of the probe by its own bound and leaves
// nothing powered.
static void TestDeadIslandProbe(const MTK_CONN_ROM_SET Images[2])
{
    Fresh(0x6631U);
    Prepare();
    DeadIsland = TRUE;
    ULONGLONG Start = Now100ns;
    TrackProgress();
    NTSTATUS Status = MtkConnStart(&Device, &Power, &Pins, Images);
    CheckProgress(MtkConnStageAdieProbe, 0, TRUE);
    CHECK(!Device.StartAdie);
    ULONGLONG Elapsed = Now100ns - Start;
    DeadIsland = FALSE;
    CHECK(Status == STATUS_IO_DEVICE_ERROR || Status == STATUS_IO_TIMEOUT);
    // Three rounds of two candidates, 1 s each (stock scpsys poll timeout).
    CHECK(Elapsed >= 60000000ULL && Elapsed < 70000000ULL);
    CHECK(!Device.Emi && !Device.Adie && !Grant && !BootOn(&Board));
    Closed();
}

static void TestScoIrqMask(const MTK_CONN_ROM_SET Images[2])
{
    Fresh(0x6631U);
    Prepare();
    REG(&Board, BootInfra, 0x0f00U) = 0x12345678U;
    CHECK(MtkConnStart(&Device, &Power, &Pins, Images) == STATUS_SUCCESS);
    CHECK(Device.ScoIrqMaskCaptured && Device.ScoIrqMaskBaseline == 0U &&
          REG(&Board, BootInfra, 0x0f00U) == 0x12345e78U);
    CHECK(MtkConnStop(&Device) == STATUS_SUCCESS);
    CHECK(!Device.ScoIrqMaskCaptured && REG(&Board, BootInfra, 0x0f00U) == 0x12345678U);
    Closed();

    Fresh(0x6631U);
    Prepare();
    REG(&Board, BootInfra, 0x0f00U) = 0x12345e78U;
    CHECK(MtkConnStart(&Device, &Power, &Pins, Images) == STATUS_SUCCESS);
    CHECK(Device.ScoIrqMaskCaptured && Device.ScoIrqMaskBaseline == 0x800U);
    FailScoRestoreOnce = TRUE;
    CHECK(MtkConnStop(&Device) == STATUS_IO_DEVICE_ERROR &&
          Device.ScoIrqMaskCaptured && PowerLease && Grant);
    CHECK(MtkConnStop(&Device) == STATUS_SUCCESS &&
          !Device.ScoIrqMaskCaptured && REG(&Board, BootInfra, 0x0f00U) == 0x12345e78U);
    Closed();

    Fresh(0x6635U);
    Prepare();
    REG(&Board, BootInfra, 0x0f00U) = 0x12345678U;
    FailScoMaskWriteOnce = TRUE;
    CHECK(MtkConnStart(&Device, &Power, &Pins, Images) == STATUS_IO_DEVICE_ERROR &&
          REG(&Board, BootInfra, 0x0f00U) == 0x12345678U &&
          !Device.ScoIrqMaskCaptured);
    Closed();
}

static VOID NTAPI LnaReference(PVOID Context)
{
    CHECK(Context == &LnaRefs && !LnaRefs);
    ++LnaRefs;
}

static VOID NTAPI LnaDereference(PVOID Context)
{
    CHECK(Context == &LnaRefs && LnaRefs == 1 && !ActiveLna);
    --LnaRefs;
}

static NTSTATUS NTAPI LnaAcquire(PVOID Context, ULONG Pin, PULONGLONG Token)
{
    CHECK(Context == &LnaRefs && LnaRefs == 1 && (Pin == 25 || Pin == 26) &&
          !(ActiveLna & (1U << Pin)));
    ActiveLna |= 1U << Pin;
    *Token = Pin;
    return STATUS_SUCCESS;
}

static NTSTATUS NTAPI LnaSet(PVOID Context, ULONGLONG Token, MTK_GPS_LNA_STATE State)
{
    CHECK(Context == &LnaRefs && LnaRefs == 1 && (Token == 25 || Token == 26) &&
          (ActiveLna & (1U << Token)) && (State == MtkGpsLnaOn || State == MtkGpsLnaOff));
    if (FailLnaSet) return STATUS_IO_DEVICE_ERROR;
    if (State == MtkGpsLnaOn) ActiveLnaOn |= 1U << Token;
    else ActiveLnaOn &= ~(1U << Token);
    return STATUS_SUCCESS;
}

static NTSTATUS NTAPI LnaRelease(PVOID Context, ULONGLONG Token)
{
    CHECK(Context == &LnaRefs && LnaRefs == 1 && (Token == 25 || Token == 26) &&
          (ActiveLna & (1U << Token)));
    ActiveLna &= ~(1U << Token);
    ActiveLnaOn &= ~(1U << Token);
    return STATUS_SUCCESS;
}

static void TestRadioHardware(const MTK_CONN_ROM_SET Images[2])
{
    const MTK_GPS_LNA_INTERFACE Lna = {
        {sizeof(Lna), MTK_GPS_LNA_INTERFACE_VERSION, &LnaRefs, LnaReference, LnaDereference},
        LnaAcquire, LnaSet, LnaRelease
    };
    const ULONG Gps = 1U << MTK_CONN_RADIO_GPS, L5 = 1U << MTK_CONN_RADIO_GPS_L5;
    const ULONG Fm = 1U << MTK_CONN_RADIO_FM;
    for (unsigned Variant = 0; Variant < 2; ++Variant) {
        Fresh(Variant ? 0x6635U : 0x6631U);
        Prepare();
        Vcn28Available = !Variant;
        Vcn28Writes = 0;
        PMIC(&Board, MTK_VCN28_ENABLE) = 0x102;
        PMIC(&Board, MTK_VCN28_OP_ENABLE) = 0x100;
        PMIC(&Board, MTK_VCN28_OP_CONFIG) = 0x203;
        CHECK(MtkConnStart(&Device, &Power, &Pins, Images) == STATUS_SUCCESS);
        // Stock: VCN28 on in software mode from CONN power-on to the end of WMT init.
        CHECK(Device.Vcn28.Users == MTK_VCN28_EFUSE);
        CHECK(PMIC(&Board, MTK_VCN28_ENABLE) == (Variant ? 0x102 : 0x103) &&
              PMIC(&Board, MTK_VCN28_OP_ENABLE) == (Variant ? 0x100 : 0x103) &&
              PMIC(&Board, MTK_VCN28_OP_CONFIG) == (Variant ? 0x203 : 0x200));
        MtkConnInitRadioHardware(&Device, NULL);
        CHECK(Device.RadioAvailable == Fm && !LnaRefs);
        CHECK(MtkConnEndEfuse(&Device) == STATUS_SUCCESS && !Device.Vcn28.Users &&
              PMIC(&Board, MTK_VCN28_OP_ENABLE) == 0x100 && PMIC(&Board, MTK_VCN28_OP_CONFIG) == 0x203);
        CHECK(MtkConnEndEfuse(&Device) == STATUS_SUCCESS);
        MtkConnAttachGpsLna(&Device, &Lna);
        CHECK(Device.RadioAvailable == Fm && !LnaRefs);
        Device.GpsEmiProtected = TRUE;
        MtkConnAttachGpsLna(&Device, &Lna);
        CHECK(Device.RadioAvailable == (Gps | L5 | Fm) && LnaRefs == 1);
        MtkConnAttachGpsLna(&Device, &Lna);
        CHECK(Device.RadioAvailable == (Gps | L5 | Fm) && LnaRefs == 1);
        CHECK(MtkConnPrepareRadioFunction(&Device, MTK_CONN_RADIO_FM) == STATUS_SUCCESS);
        CHECK(MtkConnPrepareRadioFunction(&Device, MTK_CONN_RADIO_GPS) == STATUS_SUCCESS &&
              ActiveLna == 1U << 25);
        CHECK(MtkConnPrepareRadioFunction(&Device, MTK_CONN_RADIO_GPS_L5) == STATUS_SUCCESS &&
              ActiveLna == ((1U << 25) | (1U << 26)) && ActiveLnaOn == ActiveLna);
        CHECK(Device.Vcn28.Users == (MTK_VCN28_FM | MTK_VCN28_GPS));
        CHECK(MtkConnSuspendRadioFunction(&Device, MTK_CONN_RADIO_FM, TRUE) == STATUS_INVALID_PARAMETER);
        CHECK(MtkConnSuspendRadioFunction(&Device, MTK_CONN_RADIO_GPS, TRUE) == STATUS_SUCCESS &&
              Device.RadioSuspended == Gps && ActiveLnaOn == 1U << 26 &&
              Device.Vcn28.Users == (MTK_VCN28_FM | MTK_VCN28_GPS));
        CHECK(MtkConnSuspendRadioFunction(&Device, MTK_CONN_RADIO_GPS_L5, TRUE) == STATUS_SUCCESS &&
              Device.RadioSuspended == (Gps | L5) && !ActiveLnaOn &&
              Device.Vcn28.Users == MTK_VCN28_FM);
        CHECK(MtkConnSuspendRadioFunction(&Device, MTK_CONN_RADIO_GPS_L5, TRUE) == STATUS_SUCCESS &&
              Device.Vcn28.Users == MTK_VCN28_FM);
        CHECK(MtkConnSuspendRadioFunction(&Device, MTK_CONN_RADIO_GPS, FALSE) == STATUS_SUCCESS &&
              Device.RadioSuspended == L5 && ActiveLnaOn == 1U << 25 &&
              Device.Vcn28.Users == (MTK_VCN28_FM | MTK_VCN28_GPS));
        CHECK(MtkConnSuspendRadioFunction(&Device, MTK_CONN_RADIO_GPS_L5, FALSE) == STATUS_SUCCESS &&
              !Device.RadioSuspended && ActiveLnaOn == ActiveLna);
        CHECK(MtkConnSuspendRadioFunction(&Device, MTK_CONN_RADIO_GPS_L5, TRUE) == STATUS_SUCCESS &&
              Device.RadioSuspended == L5);
        CHECK(MtkConnReleaseRadioFunction(&Device, MTK_CONN_RADIO_GPS) == STATUS_SUCCESS &&
              Device.Vcn28.Users == MTK_VCN28_FM && Device.RadioSuspended == L5);
        CHECK(MtkConnSuspendRadioFunction(&Device, MTK_CONN_RADIO_GPS_L5, FALSE) == STATUS_SUCCESS &&
              Device.Vcn28.Users == (MTK_VCN28_FM | MTK_VCN28_GPS) && !Device.RadioSuspended);
        CHECK(MtkConnPrepareRadioFunction(&Device, MTK_CONN_RADIO_GPS) == STATUS_SUCCESS &&
              ActiveLnaOn == ActiveLna);
        FailLnaSet = TRUE;
        CHECK(MtkConnSuspendRadioFunction(&Device, MTK_CONN_RADIO_GPS, TRUE) == STATUS_IO_DEVICE_ERROR &&
              !Device.RadioSuspended && ActiveLnaOn == ActiveLna &&
              Device.Vcn28.Users == (MTK_VCN28_FM | MTK_VCN28_GPS));
        FailLnaSet = FALSE;
        CHECK(MtkConnSuspendRadioFunction(&Device, MTK_CONN_RADIO_GPS, TRUE) == STATUS_SUCCESS &&
              Device.RadioSuspended == Gps && ActiveLnaOn == 1U << 26);
        CHECK(MtkConnReleaseRadioFunction(&Device, MTK_CONN_RADIO_GPS) == STATUS_SUCCESS &&
              ActiveLna == 1U << 26 && ActiveLnaOn == ActiveLna && !Device.RadioSuspended &&
              Device.Vcn28.Users == (MTK_VCN28_FM | MTK_VCN28_GPS));
        CHECK(MtkConnSetGpsLna(&Device, MTK_CONN_RADIO_GPS_L5, FALSE) == STATUS_SUCCESS);
        FailLnaSet = TRUE;
        CHECK(MtkConnPrepareRadioFunction(&Device, MTK_CONN_RADIO_GPS) == STATUS_IO_DEVICE_ERROR &&
              Device.RadioUsers == (Fm | L5) && ActiveLna == 1U << 26);
        FailLnaSet = FALSE;
        CHECK(MtkConnReleaseRadioFunction(&Device, MTK_CONN_RADIO_FM) == STATUS_SUCCESS &&
              Device.Vcn28.Users == MTK_VCN28_GPS);
        CHECK(MtkConnSuspendRadioFunction(&Device, MTK_CONN_RADIO_GPS_L5, TRUE) == STATUS_SUCCESS &&
              Device.RadioSuspended == L5 && !Device.Vcn28.Users);
        CHECK(MtkConnStop(&Device) == STATUS_SUCCESS && !LnaRefs && !ActiveLna &&
              !ActiveLnaOn && !Device.RadioUsers && !Device.RadioSuspended);
        CHECK(PMIC(&Board, MTK_VCN28_OP_ENABLE) == 0x100 && PMIC(&Board, MTK_VCN28_OP_CONFIG) == 0x203);
        CHECK(PMIC(&Board, MTK_VCN28_ENABLE) == (Variant ? 0x102 : 0x103));
        CHECK(Variant ? Vcn28Writes == 0 : Vcn28Writes >= 5);
        Closed();
    }
}

/* A rail write left uncertain does not lock the rails: the stop or release
 * that follows settles it through the lease and verifies the rail again. */
static void TestUncertainRailWrite(const MTK_CONN_ROM_SET Images[2])
{
    Fresh(0x6631U);
    Prepare();
    CHECK(MtkConnStart(&Device, &Power, &Pins, Images) == STATUS_SUCCESS);
    UncertainPmicWrite = 0x1c58;
    CHECK(MtkConnStop(&Device) == STATUS_IO_DEVICE_ERROR && Device.Pmic.Uncertain && PmicActive);
    CHECK(MtkConnStop(&Device) == STATUS_SUCCESS && !PmicActive && !Grant);
    Closed();

    Fresh(0x6631U);
    Prepare();
    Vcn28Available = TRUE;
    PMIC(&Board, MTK_VCN28_ENABLE) = 0x102;
    PMIC(&Board, MTK_VCN28_OP_ENABLE) = 0x100;
    PMIC(&Board, MTK_VCN28_OP_CONFIG) = 0x203;
    CHECK(MtkConnStart(&Device, &Power, &Pins, Images) == STATUS_SUCCESS);
    MtkConnInitRadioHardware(&Device, NULL);
    CHECK(MtkConnEndEfuse(&Device) == STATUS_SUCCESS);
    CHECK(MtkConnPrepareRadioFunction(&Device, MTK_CONN_RADIO_FM) == STATUS_SUCCESS);
    UncertainPmicWrite = MTK_VCN28_OP_ENABLE;
    CHECK(MtkConnReleaseRadioFunction(&Device, MTK_CONN_RADIO_FM) == STATUS_IO_DEVICE_ERROR &&
          Device.Pmic.Uncertain && Device.Vcn28.Faulted && Device.Vcn28.Users == MTK_VCN28_FM);
    CHECK(MtkConnReleaseRadioFunction(&Device, MTK_CONN_RADIO_FM) == STATUS_SUCCESS &&
          !Device.Pmic.Uncertain && !Device.Vcn28.Users && !Device.Vcn28.Faulted && !Device.RadioUsers);
    CHECK(PMIC(&Board, MTK_VCN28_OP_ENABLE) == 0x100 && PMIC(&Board, MTK_VCN28_OP_CONFIG) == 0x203);
    Closed();
    Vcn28Available = FALSE;
}

/* Stock whole-chip reset forces PDMA rready high around the power cycle, and
 * a start that ends before WMT init drops the efuse vote with the stop. */
static void TestChipReset(const MTK_CONN_ROM_SET Images[2])
{
    Fresh(0x6631U);
    Prepare();
    Vcn28Available = TRUE;
    PMIC(&Board, MTK_VCN28_ENABLE) = 0x103;
    PMIC(&Board, MTK_VCN28_OP_ENABLE) = 0x100;
    PMIC(&Board, MTK_VCN28_OP_CONFIG) = 0x203;
    PdmaRready = 0x1234501U;
    PdmaWrites = 0;
    MtkConnForcePdmaReady(&Device, TRUE); // CONN is off: no register access
    CHECK(!PdmaWrites);
    CHECK(MtkConnStart(&Device, &Power, &Pins, Images) == STATUS_SUCCESS);
    CHECK(Device.Vcn28.Users == MTK_VCN28_EFUSE);
    MtkConnForcePdmaReady(&Device, TRUE);
    CHECK(PdmaRready == 0x1234503U && PdmaWrites == 1);
    CheckEmi(Images, TRUE);
    CHECK(MtkConnStop(&Device) == STATUS_SUCCESS && PMIC(&Board, MTK_VCN28_OP_ENABLE) == 0x100 &&
          PMIC(&Board, MTK_VCN28_OP_CONFIG) == 0x203);
    FreshBoard(0x6631U);
    CHECK(MtkConnStart(&Device, &Power, &Pins, Images) == STATUS_SUCCESS);
    CheckEmi(Images, FALSE);
    MtkConnForcePdmaReady(&Device, FALSE);
    CHECK(PdmaRready == 0x1234501U && PdmaWrites == 2);
    MtkConnForcePdmaReady(&Device, FALSE);
    CHECK(PdmaWrites == 2);
    CHECK(MtkConnStop(&Device) == STATUS_SUCCESS);
    Closed();
    Vcn28Available = FALSE;
}

static void TestBtifClock(const MTK_CONN_ROM_SET Images[2])
{
    Fresh(0x6631U);
    Prepare();
    CHECK(MtkConnEnableBtifClock(&Device) == STATUS_DEVICE_NOT_READY && !BtifEnableCalls);
    CHECK(MtkConnStart(&Device, &Power, &Pins, Images) == STATUS_SUCCESS);
    CHECK(MtkConnEnableBtifClock(&Device) == STATUS_SUCCESS && !BtifGate && Device.BtifRestore);
    CHECK(MtkConnRestoreBtifClock(&Device) == STATUS_SUCCESS);
    CHECK(BtifGate == MTK_CONN_BTIF_GATE_MASK && !Device.BtifRestore && BtifRestoreCalls == 1);
    CHECK(MtkConnRestoreBtifClock(&Device) == STATUS_SUCCESS && BtifRestoreCalls == 1);

    // An inherited live clock still goes through the parent checks.
    BtifGate = 0;
    CHECK(MtkConnEnableBtifClock(&Device) == STATUS_SUCCESS && !Device.BtifRestore && BtifEnableCalls == 2);
    CHECK(MtkConnRestoreBtifClock(&Device) == STATUS_SUCCESS && !BtifGate && BtifRestoreCalls == 1);
    Closed();
    CHECK(!BtifGate && BtifRestoreCalls == 1);

    Fresh(0x6635U);
    Prepare();
    CHECK(MtkConnStart(&Device, &Power, &Pins, Images) == STATUS_SUCCESS);
    FailBtifEnable = FailBtifRestore = TRUE;
    CHECK(MtkConnEnableBtifClock(&Device) == STATUS_IO_DEVICE_ERROR);
    CHECK(!BtifGate && Device.BtifRestore && Grant && BtifRestoreCalls == 1);

    // A retry uses the original inherited gate even after an ambiguous write.
    FailBtifEnable = FailBtifRestore = FALSE;
    CHECK(MtkConnEnableBtifClock(&Device) == STATUS_SUCCESS);
    CHECK(!BtifGate && Device.BtifRestore && BtifRestoreCalls == 2);
    ResourcesRevoked = TRUE;
    CHECK(MtkConnReleaseHardware(&Device) == STATUS_DEVICE_BUSY);
    CHECK(MtkConnRestoreBtifClock(&Device) == STATUS_DEVICE_NOT_READY);
    CHECK(!BtifGate && Device.BtifRestore && BtifRestoreCalls == 2);
    ResourcesRevoked = FALSE;
    CM_PARTIAL_RESOURCE_DESCRIPTOR W = Resource(0x18000000, sizeof(Window));
    CM_PARTIAL_RESOURCE_DESCRIPTOR R = Resource(0x10007018, sizeof(ResetWord));
    CM_PARTIAL_RESOURCE_DESCRIPTOR TW = Resource(WINDOW_PA, sizeof(Window));
    CM_PARTIAL_RESOURCE_DESCRIPTOR TR = Resource(RESET_PA, sizeof(ResetWord));
    CHECK(MtkConnPrepareHardware(&Device, &W, &TW, &R, &TR) == STATUS_SUCCESS);
    RestoreAfterPowerOff = FailBtifRestore = TRUE;
    CHECK(MtkConnStop(&Device) == STATUS_IO_DEVICE_ERROR);
    CHECK(!BootOn(&Board) && Device.BtifRestore && Grant && PowerLease && BtifRestoreCalls == 3);
    FailBtifRestore = FALSE;
    Closed();
    CHECK(BtifGate == MTK_CONN_BTIF_GATE_MASK && !Device.BtifRestore && BtifRestoreCalls == 4);
}

static void TestStopPinDrain(void)
{
    MTK_CONN_BOOTSTRAP Owner = {0};
    UCHAR Dummy;
    Owner.Emi = &Dummy;
    Owner.Pmic.Lease = PMIC_TOKEN;
    Owner.Pmic.ModuleLocked = TRUE;
    DrainPins = 0;
    CHECK(MtkConnStop(&Owner) == STATUS_DEVICE_NOT_READY && DrainPins == 1 &&
          !Owner.Pmic.ModuleLocked && Owner.Pmic.Lease == PMIC_TOKEN && Owner.Emi == &Dummy);
    Owner.Pmic.Uncertain = TRUE;
    Owner.Pmic.ModuleLocked = TRUE;
    CHECK(MtkConnStop(&Owner) == STATUS_DEVICE_NOT_READY && DrainPins == 1 &&
          Owner.Pmic.ModuleLocked && Owner.Pmic.Lease == PMIC_TOKEN);
}

int main(int Argc, char **Argv)
{
    TestStopPinDrain();
    CHECK(Argc == 2);
    CheckFirmwareFailures(Argv[1]);
    CheckWlanStaging(Argv[1]);
    memset(&RomIo, 0, sizeof(RomIo));
    RomIo.Path = Argv[1];
    MTK_CONN_FIRMWARE Firmware = {0};
    CHECK(MtkConnLoadFirmware(&TestDriver, &Firmware) == STATUS_SUCCESS);
    CHECK(RomIo.OpenFiles == 6 && RomIo.ClosedFiles == 6 && RomIo.ClosedDirectories == 1 && RomIo.Pools == 6);
    CHECK(MtkConnLoadFirmware(&TestDriver, &Firmware) == STATUS_INVALID_DEVICE_STATE);
    MTK_CONN_ROM_SET *Set = Firmware.Images;
    TestRadioHardware(Set);
    TestUncertainRailWrite(Set);
    for (unsigned Variant = 0; Variant < 2; ++Variant) {
        unsigned Chip = Variant == 0 ? 0x6631U : 0x6635U;
        Fresh(Chip);
        Prepare();
        /* Exercise the full probe, boot, check and stop with both stock ROMs.
         * The power provider exposes only the low 20 bits. */
        Device.MdDirectBase = 0x91600000ULL;
        REG(&Board, BootInfra, MTK_CONN_MD_DIRECT_OFFSET) = 0x5a501234U;
        TrackProgress();
        CHECK(MtkConnStart(&Device, &Power, &Pins, Set) == STATUS_SUCCESS);
        CHECK(REG(&Board, BootInfra, MTK_CONN_MD_DIRECT_OFFSET) == 0x5a509160U);
        CheckProgress(MtkConnStageCheck, Variant + 1, FALSE);
        CHECK(Device.StartAdie == Chip);
        CHECK(Device.Adie == Chip && MtkConnCheck(&Device) == STATUS_SUCCESS);
        CheckEmi(&Set[Variant], TRUE);
        unsigned Value;
        CHECK(Device.Boot.Io.Rom.Read32(&Device, MtkConnRomTop, 3, &Value) == STATUS_INVALID_PARAMETER);
        CHECK(Device.Boot.Io.Rom.Read32(&Device, MtkConnRomRgu, 0x24, &Value) == STATUS_INVALID_PARAMETER);
        CHECK(Device.Boot.Io.Write32(&Device, MtkConnRomRgu, 0x18, 0) == STATUS_INVALID_PARAMETER);
        CHECK(MtkConnStart(&Device, &Power, &Pins, Set) == STATUS_INVALID_DEVICE_STATE);
        CHECK(Board.ProbeAttempts == Variant + 1 && Board.IdleWait == 2 && Board.Starts == 1 &&
              Board.Copies == 3 && Board.Hashes == 3);
        Board.FailVcn18Off = 1;
        CHECK(MtkConnStop(&Device) == STATUS_IO_DEVICE_ERROR);
        CHECK(!Unmaps && !Frees && Grant && PinLease && PowerLease && PmicActive &&
              !BootOn(&Board) && MtkConnCheck(&Device) == STATUS_DEVICE_NOT_READY);
        Board.FailVcn18Off = 0;
        FailUnlock = 1;
        CHECK(MtkConnStop(&Device) == STATUS_DEVICE_BUSY && Grant && PinLease && PowerLease && PmicActive);
        FailUnlock = 0;
        FailPowerRelease = 1;
        CHECK(MtkConnStop(&Device) == STATUS_DEVICE_BUSY && Grant && PowerLease && !PinLease && !PmicActive);
        CHECK(!Unmaps && !Frees && PowerRefs == 2 && PinRefs == 2);
        FailPowerRelease = 0;
        Closed();
        CHECK(REG(&Board, BootInfra, MTK_CONN_MD_DIRECT_OFFSET) == 0x5a501234U);
    }

    Fresh(0x6631U);
    Prepare();
    RaisedIrql = 2;
    CHECK(MtkConnStart(&Device, &Power, &Pins, Set) == STATUS_INVALID_PARAMETER);
    RaisedIrql = 0;
    FailAllocation = 1;
    CHECK(MtkConnStart(&Device, &Power, &Pins, Set) == STATUS_INSUFFICIENT_RESOURCES);
    FailAllocation = 0;
    // No validated LK record: fail cleanly, never map or allocate a substitute.
    Device.EmiHandoffValid = FALSE;
    CHECK(MtkConnStart(&Device, &Power, &Pins, Set) == STATUS_DEVICE_NOT_READY && !Grant && !Allocs);
    Device.EmiHandoffValid = TRUE;
    FailPowerAcquire = TRUE;
    CHECK(MtkConnStart(&Device, &Power, &Pins, Set) == STATUS_DEVICE_BUSY);
    CHECK(!Grant && !PowerLease && !PinLease && Allocs == 1 && Frees == 1);
    FailPowerAcquire = FALSE;
    FailPins = 1;
    TrackProgress();
    CHECK(MtkConnStart(&Device, &Power, &Pins, Set) == STATUS_DEVICE_BUSY);
    CheckProgress(MtkConnStagePinLease, 0, TRUE);
    FailPins = 0;
    FailPmic = 1;
    CHECK(MtkConnStart(&Device, &Power, &Pins, Set) == STATUS_PRM_INTERFACE_INACCESSIBLE);
    CHECK(Device.StartPmicFailed && Device.StartPmicUnwound && !Device.Emi &&
          !Device.PowerToken && !Device.PinsToken && !Device.Pmic.ModuleLocked && !Device.Pmic.Uncertain);
    CHECK(Device.StartPmicStep == MtkPmicLeaseStepAcquire &&
          Device.StartPmicStatus == STATUS_PRM_INTERFACE_INACCESSIBLE &&
          Device.StartPmicUnlockStatus == STATUS_SUCCESS && Device.Pmic.LastAcquireStep == MtkPmicLeaseStepNone);
    FailPmic = 2;
    unsigned PowerBefore = PowerAcquireCalls, PinsBefore = PinAcquireCalls;
    TrackProgress();
    CHECK(MtkConnStart(&Device, &Power, &Pins, Set) == STATUS_DEVICE_BUSY);
    CHECK(Device.StartPmicUnwound && Device.StartPmicBusyNotRun && !Device.Emi &&
          Device.StartPmicStep == MtkPmicLeaseStepLockModule &&
          Device.StartPmicLockRawStatus == STATUS_PRM_CONCURRENT_OPERATION &&
          Device.StartPmicStatus == STATUS_DEVICE_BUSY);
    CHECK(PowerAcquireCalls == PowerBefore && PinAcquireCalls == PinsBefore &&
          !Device.PowerToken && !Device.PinsToken && !Device.ScoIrqMaskCaptured && !Board.Writes);
    CHECK(ReportCount == 3 && Reports[0].Stage == MtkConnStageEmi &&
          Reports[1].Stage == MtkConnStagePmicAdmission && Reports[2].Stage == MtkConnStageStop);
    Device.Progress = NULL;
    Device.ProgressContext = NULL;
    FailPmic = 3;
    CHECK(MtkConnStart(&Device, &Power, &Pins, Set) == STATUS_DEVICE_BUSY);
    CHECK(Device.StartPmicUnwound && !Device.StartPmicBusyNotRun && !Device.Emi);
    FailPmic = 0;
    CHECK(!Grant && !Board.Writes && Allocs == 5 && Frees == 5);
    Closed();

    Fresh(0x6635U);
    Prepare();
    MTK_CONN_ROM_IMAGE *Bad = &Set[1].Image[MtkConnRomMcu];
    unsigned char *Last = (unsigned char *)Bad->Data + Bad->Bytes - 1;
    *Last ^= 1;
    TrackProgress();
    CHECK(MtkConnStart(&Device, &Power, &Pins, Set) == STATUS_INVALID_PARAMETER);
    CheckProgress(MtkConnStagePowerOn, 2, TRUE);
    CHECK(Device.StartAdie == 0x6635U);
    CHECK(Board.Hashes == 3 && !Board.Copies && !Board.Starts && !Grant);
    *Last ^= 1;
    Closed();

    Fresh(0x6631U);
    Prepare();
    Board.IdleAfter = 100;
    TrackProgress();
    CHECK(MtkConnStart(&Device, &Power, &Pins, Set) == STATUS_IO_TIMEOUT);
    CheckProgress(MtkConnStageMcuBoot, 1, TRUE);
    CHECK(Board.Starts == 1 && !Grant && !Board.StartsAtIdle && Device.StartStopStatus == STATUS_SUCCESS);

    // The start says why it failed, also when the stop that follows fails too.
    FreshBoard(0x6631U);
    Board.IdleAfter = 100;
    FailStopFromBoot = TRUE;
    TrackProgress();
    CHECK(MtkConnStart(&Device, &Power, &Pins, Set) == STATUS_IO_TIMEOUT);
    CheckProgress(MtkConnStageMcuBoot, 1, TRUE);
    CHECK(Device.StartStopStatus == STATUS_IO_DEVICE_ERROR && Grant && PmicActive && !BootOn(&Board));
    FailStopFromBoot = FALSE;
    Board.FailVcn18Off = 0;
    Closed();

    Fresh(0x6635U);
    Prepare();
    CHECK(MtkConnStart(&Device, &Power, &Pins, Set) == STATUS_SUCCESS);
    unsigned Before = Board.Writes;
    ResourcesRevoked = TRUE;
    CHECK(MtkConnReleaseHardware(&Device) == STATUS_DEVICE_BUSY);
    CHECK(MtkConnReleaseHardware(&Device) == STATUS_DEVICE_BUSY);
    CHECK(MtkConnCheck(&Device) == STATUS_DEVICE_NOT_READY);
    CHECK(MtkConnStop(&Device) == STATUS_DEVICE_NOT_READY);
    CHECK(!Device.Window && !Device.Reset && Maps == Unmaps && !Frees &&
          Grant && PowerRefs == 2 && PinRefs == 2 && Board.Writes == Before);
    ResourcesRevoked = FALSE;

    CM_PARTIAL_RESOURCE_DESCRIPTOR W = Resource(0x18000000, sizeof(Window));
    CM_PARTIAL_RESOURCE_DESCRIPTOR R = Resource(0x10007018, sizeof(ResetWord));
    CM_PARTIAL_RESOURCE_DESCRIPTOR TW = Resource(WINDOW_PA, sizeof(Window));
    CM_PARTIAL_RESOURCE_DESCRIPTOR TR = Resource(RESET_PA, sizeof(ResetWord));
    CHECK(MtkConnPrepareHardware(&Device, &W, &TW, &R, &TR) == STATUS_SUCCESS);
    CHECK(MtkConnStart(&Device, &Power, &Pins, Set) == STATUS_INVALID_DEVICE_STATE);
    Closed();

    TestDeadIslandProbe(Set);
    TestScoIrqMask(Set);
    TestChipReset(Set);
    TestBtifClock(Set);
    MtkConnFreeFirmware(&Firmware);
    CHECK(RomIo.Frees == 6);
    MtkConnFreeFirmware(&Firmware);
    CHECK(RomIo.Frees == 6);
    printf("Windows CONN bootstrap: %u checks passed using stock ROMs and mocked kernel providers\n", Checks);
    return 0;
}
