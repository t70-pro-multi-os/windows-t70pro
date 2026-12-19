// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Bootstrap.h"
#define T70_TRACE_DRIVER "MtkConn"
#include "../Tools/T70DriverTrace.h"
#include "RadioChannels.h"
#include <bcrypt.h>

#define CONN_WINDOW_BASE 0x18000000ULL
#define CONN_WINDOW_SIZE 0x100000U
#define CONN_REGISTER_PAGE 0x1000U
#define CONN_RESET_ADDRESS 0x10007018ULL
#define CONN_RESET_OFFSET 0x18U
#define CONN_RESET_KEY 0x88000000U
#define CONN_RESET_FIELD 0x1000U
#define CONN_RESET_PRESERVE 0x00ffefffU
#define CONN_DRAM_BASE 0x40000000ULL
/* Stock MT6789 consys_reset_emi_coredump() owns only this range. */
#define CONN_COREDUMP_OFFSET 0x88000U
#define CONN_COREDUMP_BYTES  0xc8000U
#define CONN_EMI_IO_WORDS 64U
_Static_assert(CONN_COREDUMP_OFFSET + CONN_COREDUMP_BYTES <= MTK_CONN_EMI_SIZE &&
               CONN_COREDUMP_BYTES % (CONN_EMI_IO_WORDS * sizeof(ULONG)) == 0,
               "stock coredump region fits aligned EMI transfers");

/* Stock mtk-btcvsd-snd mediatek,offset: INFRACFG_AO +0xf00, bit 11. */
#define CONN_SCO_IRQ_MASK_OFFSET MTK_CONN_SCO_IRQ_MASK_OFFSET
#define CONN_SCO_IRQ_MASK MTK_CONN_SCO_IRQ_MASK
/* Whole A-die probe budget (3 rounds x 2 candidates). A healthy probe ends
 * after one or two candidates in well under this; a CONN island that never
 * acknowledges would otherwise spend the stock 1 s scpsys/bus-protection
 * poll timeout in every attempt. Expiry fails the remaining waits, the
 * per-candidate stop inside the probe included; the stop that unwinds the
 * failed start runs without a deadline and finishes that teardown. */
#define CONN_ADIE_PROBE_BUDGET_100NS 5000000ULL

static NTSTATUS ExactSuccess(NTSTATUS Status);

_Static_assert(MtkConnStageRomWifi == MtkConnStageRomBluetooth + MtkConnRomWifi &&
               MtkConnStageRomMcu == MtkConnStageRomBluetooth + MtkConnRomMcu &&
               MtkConnStageMcuBoot == MtkConnStageRomMcu + 1 &&
               MtkConnStageReadbackWifi == MtkConnStageReadbackBluetooth + MtkConnRomWifi &&
               MtkConnStageReadbackMcu == MtkConnStageReadbackBluetooth + MtkConnRomMcu &&
               MtkConnStageCount <= 0x100,
               "ROM stages follow the ROM part order and fit the attempt marker");

static VOID Progress(MTK_CONN_BOOTSTRAP *Owner, ULONG Stage)
{
    Owner->ProgressStage = Stage;
    if (Owner->Progress) {
        Owner->Progress(Owner->ProgressContext, Stage);
    }
}

/* MtkConnRomLoad copies the parts in order, each from its own image. Report
 * a part's stage when its copy begins (its readback follows the copy). */
static VOID RomProgress(MTK_CONN_BOOTSTRAP *Owner, const unsigned char *Data)
{
    const MTK_CONN_ROM_SET *Set = Owner->ProgressSet;
    if (!Set) {
        return;
    }
    SIZE_T At = (SIZE_T)Data;
    for (ULONG Part = 0; Part < MtkConnRomPartCount; ++Part) {
        SIZE_T Start = (SIZE_T)Set->Image[Part].Data;
        if (At >= Start && At - Start < Set->Image[Part].Bytes) {
            ULONG Stage = MtkConnStageRomBluetooth + Part;
            if (Stage != Owner->ProgressStage) {
                Progress(Owner, Stage);
            }
            return;
        }
    }
}

static NTSTATUS ConnStatus(MTK_CONN_POWER_STATUS Status)
{
    switch (Status) {
    case MtkConnPowerOk: return STATUS_SUCCESS;
    case MtkConnPowerInvalid: return STATUS_INVALID_PARAMETER;
    case MtkConnPowerBusy: return STATUS_DEVICE_BUSY;
    case MtkConnPowerNotReady: return STATUS_DEVICE_NOT_READY;
    case MtkConnPowerTimeout: return STATUS_IO_TIMEOUT;
    default: return STATUS_IO_DEVICE_ERROR;
    }
}

static BOOLEAN ValidResource(const CM_PARTIAL_RESOURCE_DESCRIPTOR *Resource, ULONG Bytes)
{
    return Resource && Resource->Type == CmResourceTypeMemory &&
           Resource->ShareDisposition == CmResourceShareDeviceExclusive &&
           (Resource->Flags & (CM_RESOURCE_MEMORY_READ_ONLY | CM_RESOURCE_MEMORY_WRITE_ONLY)) == 0 &&
           Resource->u.Memory.Length == Bytes && Resource->u.Memory.Start.QuadPart > 0 &&
           Resource->u.Memory.Start.QuadPart <= MAXLONGLONG - Bytes &&
           (Resource->u.Memory.Start.QuadPart & (sizeof(ULONG) - 1)) == 0;
}

NTSTATUS MtkConnPrepareHardware(MTK_CONN_BOOTSTRAP *Owner,
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *RawWindow,
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *TranslatedWindow,
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *RawReset,
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *TranslatedReset)
{
    T70_TRACE_ENTRY();
    if (!Owner || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_INVALID_PARAMETER);
    }
    if (Owner->Window || Owner->Reset) {
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_INVALID_DEVICE_STATE);
    }
    if (!ValidResource(RawWindow, CONN_WINDOW_SIZE) ||
        !ValidResource(TranslatedWindow, CONN_WINDOW_SIZE) ||
        !ValidResource(RawReset, sizeof(ULONG)) ||
        !ValidResource(TranslatedReset, sizeof(ULONG)) ||
        RawWindow->u.Memory.Start.QuadPart != CONN_WINDOW_BASE ||
        RawReset->u.Memory.Start.QuadPart != CONN_RESET_ADDRESS) {
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
    }
    LONGLONG Window = TranslatedWindow->u.Memory.Start.QuadPart;
    LONGLONG Reset = TranslatedReset->u.Memory.Start.QuadPart;
    if (Reset < Window + CONN_WINDOW_SIZE && Window < Reset + (LONGLONG)sizeof(ULONG)) {
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
    }
    PUCHAR Aperture = MmMapIoSpaceEx(TranslatedWindow->u.Memory.Start,
                                    CONN_WINDOW_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (!Aperture) {
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_INSUFFICIENT_RESOURCES);
    }
    PULONG ResetRegister = MmMapIoSpaceEx(TranslatedReset->u.Memory.Start,
                                        sizeof(ULONG), PAGE_READWRITE | PAGE_NOCACHE);
    if (!ResetRegister) {
        MmUnmapIoSpace(Aperture, CONN_WINDOW_SIZE);
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_INSUFFICIENT_RESOURCES);
    }
    Owner->Window = Aperture;
    Owner->Reset = ResetRegister;
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

_Static_assert(MTK_CONN_EMI_HANDOFF_EMI_BYTES == MTK_CONN_EMI_SIZE &&
               MTK_CONN_EMI_HANDOFF_ALIGNMENT == MTK_CONN_EMI_ALIGN &&
               MTK_CONN_EMI_HANDOFF_LIMIT == MTK_CONN_EMI_LIMIT,
               "firmware CONN EMI record must match the CONN power contract");

NTSTATUS MtkConnReadEmiHandoff(MTK_CONN_BOOTSTRAP *Owner,
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *RawRecord,
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *TranslatedRecord)
{
    if (!Owner || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    Owner->EmiHandoffValid = FALSE;
    Owner->EmiHandoffBase = 0;
    Owner->GpsEmiProtected = FALSE;
    if (!RawRecord || !TranslatedRecord ||
        RawRecord->Type != CmResourceTypeMemory || TranslatedRecord->Type != CmResourceTypeMemory ||
        RawRecord->u.Memory.Start.QuadPart != (LONGLONG)MTK_CONN_EMI_HANDOFF_ADDRESS ||
        RawRecord->u.Memory.Length != MTK_CONN_EMI_HANDOFF_BYTES ||
        TranslatedRecord->u.Memory.Length != MTK_CONN_EMI_HANDOFF_BYTES ||
        TranslatedRecord->u.Memory.Start.QuadPart <= 0 ||
        (TranslatedRecord->u.Memory.Start.QuadPart & (sizeof(ULONGLONG) - 1)) != 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    const volatile UCHAR *Record = MmMapIoSpaceEx(TranslatedRecord->u.Memory.Start,
                                                  MTK_CONN_EMI_HANDOFF_BYTES,
                                                  PAGE_READONLY | PAGE_NOCACHE);
    if (!Record) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    MTK_CONN_EMI_HANDOFF Handoff;
    PUCHAR Copy = (PUCHAR)&Handoff;
    for (ULONG Index = 0; Index < sizeof(Handoff); ++Index) {
        Copy[Index] = Record[Index];
    }
    MmUnmapIoSpace((PVOID)Record, MTK_CONN_EMI_HANDOFF_BYTES);
    if (!MtkConnEmiHandoffIsValid(&Handoff) || Handoff.EmiBase < CONN_DRAM_BASE) {
        return STATUS_DEVICE_NOT_READY;
    }
    Owner->GpsEmiProtected = (Handoff.Features & MTK_CONN_EMI_GPS_PROTECTED) != 0;
    Owner->EmiHandoffBase = Handoff.EmiBase;
    Owner->EmiHandoffValid = TRUE;
    return STATUS_SUCCESS;
}

/* Map the LK-reserved, firmware-validated consys EMI. Never allocate a
 * substitute: stock connsys DMA is confined to the LK region. Normal
 * non-cacheable (write-combined) memory permits the ROM copy and zeroing. */
static NTSTATUS ReserveEmi(MTK_CONN_BOOTSTRAP *Owner)
{
    if (!Owner->EmiHandoffValid || !Owner->EmiHandoffBase ||
        (Owner->EmiHandoffBase & (MTK_CONN_EMI_ALIGN - 1)) != 0 ||
        Owner->EmiHandoffBase < CONN_DRAM_BASE ||
        Owner->EmiHandoffBase > MTK_CONN_EMI_LIMIT - MTK_CONN_EMI_SIZE) {
        return STATUS_DEVICE_NOT_READY;
    }
    PHYSICAL_ADDRESS Base = { .QuadPart = (LONGLONG)Owner->EmiHandoffBase };
    PUCHAR Emi = MmMapIoSpaceEx(Base, MTK_CONN_EMI_SIZE, PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (!Emi) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Owner->Emi = Emi;
    Owner->EmiBase = Owner->EmiHandoffBase;
    return STATUS_SUCCESS;
}

static PULONG Register(MTK_CONN_BOOTSTRAP *Owner, MTK_CONN_ROM_REGION Region, unsigned Offset)
{
    if (Region == MtkConnRomRgu) {
        return Offset == CONN_RESET_OFFSET ? Owner->Reset : NULL;
    }
    /* MtkConnSysram carries the stock conn_reg.mcu_top_misc_on_base registers
     * (consys reg[8] = 0x180c1000: CONN_ON_RSV 0x130, MCU_EMI_SLPPROT_EN 0x168,
     * OSC_CTL 0x200/0x204, RC_OSC_CTL_0 0x240, CONN_ON_ADIE_CTL 0x500 in
     * wmt_drv mt6789.h/mt6789_pos_gen.h). 0x18004000 is reg[9], the WLAN
     * CONN_HIF PDMA block (WPDMA_INT_STA/MSK at +0x200/+0x204), which CONN
     * start must never program while WLAN is off. */
    static const ULONG Base[] = {
        [MtkConnRomTop] = 0xb1000, [MtkConnRomMcuCfg] = 0x02000,
        [MtkConnHostCsr] = 0x07000, [MtkConnSysram] = 0xc1000,
        [MtkConnMcuMem] = 0xc0000, [MtkConnRfSpi] = 0xc6000
    };
    if ((unsigned)Region >= RTL_NUMBER_OF(Base) || !Base[Region] ||
        Offset >= CONN_REGISTER_PAGE || (Offset & (sizeof(ULONG) - 1)) != 0) {
        return NULL;
    }
    return (PULONG)(Owner->Window + Base[Region] + Offset);
}

static int ReadPin(MTK_CONN_BOOTSTRAP *Owner, MTK_CONN_PIN_SPACE Region,
                   unsigned Offset, unsigned *Value)
{
    ULONG Result;
    NTSTATUS Status = Owner->Pins.Read(Owner->Pins.Header.Context, Owner->PinsToken,
                                      Region, Offset, &Result);
    if (Status == STATUS_SUCCESS) {
        *Value = Result;
    }
    return Status;
}

static int WritePin(MTK_CONN_BOOTSTRAP *Owner, MTK_CONN_PIN_SPACE Region,
                    unsigned Offset, unsigned Value)
{
    return Owner->Pins.Write(Owner->Pins.Header.Context, Owner->PinsToken, Region, Offset, Value);
}

static int ReadRegister(void *Context, MTK_CONN_ROM_REGION Region, unsigned Offset, unsigned *Value)
{
    MTK_CONN_BOOTSTRAP *Owner = Context;
    if (Region == MtkConnGpio || Region == MtkConnIoCfg) {
        return ReadPin(Owner, Region == MtkConnGpio ? MtkConnPinsGpio : MtkConnPinsIoCfg,
                       Offset, Value);
    }
    PULONG Address = Register(Owner, Region, Offset);
    if (!Address) {
        return STATUS_INVALID_PARAMETER;
    }
    *Value = READ_REGISTER_ULONG(Address);
    return STATUS_SUCCESS;
}

static int WriteRegister(void *Context, MTK_CONN_ROM_REGION Region, unsigned Offset, unsigned Value)
{
    MTK_CONN_BOOTSTRAP *Owner = Context;
    if (Region == MtkConnGpio || Region == MtkConnIoCfg) {
        return WritePin(Owner, Region == MtkConnGpio ? MtkConnPinsGpio : MtkConnPinsIoCfg,
                        Offset, Value);
    }
    PULONG Address = Register(Owner, Region, Offset);
    if (!Address) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Region == MtkConnRomRgu) {
        ULONG Current = READ_REGISTER_ULONG(Address);
        if (Current == MAXULONG) {
            return STATUS_IO_DEVICE_ERROR;
        }
        if (Value != (CONN_RESET_KEY | (Current & CONN_RESET_PRESERVE) | (Value & CONN_RESET_FIELD))) {
            return STATUS_INVALID_PARAMETER;
        }
        // A start releases the MCU reset once, with the island on, after the
        // MCU RAM is loaded and the MCU configured. Report it before the write.
        if (!(Value & CONN_RESET_FIELD) && Owner->ProgressStage == MtkConnStageReadbackMcu &&
            Owner->Boot.Power.State == MtkConnOn) {
            Progress(Owner, MtkConnStageMcuBoot);
        }
    }
    WRITE_REGISTER_ULONG(Address, Value);
    return STATUS_SUCCESS;
}

static int ReadPower(void *Context, MTK_CONN_REGION Region, unsigned Offset, unsigned *Value)
{
    MTK_CONN_BOOTSTRAP *Owner = Context;
    ULONG Result;
    NTSTATUS Status = Owner->Power.Read(Owner->Power.Header.Context, Owner->PowerToken,
                                       Region, Offset, &Result);
    if (Status == STATUS_SUCCESS) {
        *Value = Result;
    }
    return Status;
}

static int WritePower(void *Context, MTK_CONN_REGION Region, unsigned Offset, unsigned Value)
{
    MTK_CONN_BOOTSTRAP *Owner = Context;
    return Owner->Power.Write(Owner->Power.Header.Context, Owner->PowerToken, Region, Offset, Value);
}

/* Keep the sideband line quiet until a client owns the SCO data path. */
static NTSTATUS CaptureAndMaskScoIrq(MTK_CONN_BOOTSTRAP *Owner)
{
    unsigned Value;
    NTSTATUS Status = ExactSuccess(ReadPower(Owner, MtkConnInfra, CONN_SCO_IRQ_MASK_OFFSET, &Value));
    if (Status != STATUS_SUCCESS) return Status;
    if (Value & ~CONN_SCO_IRQ_MASK) return STATUS_DEVICE_CONFIGURATION_ERROR;
    Owner->ScoIrqMaskBaseline = Value;
    Owner->ScoIrqMaskCaptured = TRUE;
    Status = ExactSuccess(WritePower(Owner, MtkConnInfra, CONN_SCO_IRQ_MASK_OFFSET, CONN_SCO_IRQ_MASK));
    if (Status != STATUS_SUCCESS) return Status;
    Status = ExactSuccess(ReadPower(Owner, MtkConnInfra, CONN_SCO_IRQ_MASK_OFFSET, &Value));
    if (Status != STATUS_SUCCESS) return Status;
    return Value == CONN_SCO_IRQ_MASK ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
}

static NTSTATUS RestoreScoIrqMask(MTK_CONN_BOOTSTRAP *Owner)
{
    if (!Owner->ScoIrqMaskCaptured) return STATUS_SUCCESS;
    if (!Owner->PowerToken || !Owner->Power.Write || !Owner->Power.Read) return STATUS_DEVICE_NOT_READY;
    NTSTATUS Status = ExactSuccess(WritePower(Owner, MtkConnInfra, CONN_SCO_IRQ_MASK_OFFSET,
                                               Owner->ScoIrqMaskBaseline));
    if (Status != STATUS_SUCCESS) return Status;
    unsigned Value;
    Status = ExactSuccess(ReadPower(Owner, MtkConnInfra, CONN_SCO_IRQ_MASK_OFFSET, &Value));
    if (Status != STATUS_SUCCESS) return Status;
    if (Value != Owner->ScoIrqMaskBaseline) return STATUS_IO_DEVICE_ERROR;
    Owner->ScoIrqMaskCaptured = FALSE;
    Owner->ScoIrqMaskBaseline = 0;
    return STATUS_SUCCESS;
}

static int WaitUs(void *Context, unsigned Microseconds)
{
    MTK_CONN_BOOTSTRAP *Owner = Context;
    if (Owner && Owner->WaitDeadline) {
        ULONGLONG Counter;
        if (KeQueryInterruptTimePrecise(&Counter) >= Owner->WaitDeadline) {
            return STATUS_IO_TIMEOUT;
        }
    }
    if (Microseconds <= 50U) {
        KeStallExecutionProcessor(Microseconds);
        return STATUS_SUCCESS;
    }
    LARGE_INTEGER Delay = { .QuadPart = -(LONGLONG)Microseconds * 10 };
    return KeDelayExecutionThread(KernelMode, FALSE, &Delay);
}

static void OrderIo(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
    KeMemoryBarrier();
}

static int Digest(void *Context, const unsigned char *Data, unsigned Bytes, unsigned char Hash[32])
{
    UNREFERENCED_PARAMETER(Context);
    return BCryptHash(BCRYPT_SHA256_ALG_HANDLE, NULL, 0, (PUCHAR)Data, Bytes, Hash, 32);
}

static PUCHAR EmiRange(MTK_CONN_BOOTSTRAP *Owner, ULONGLONG Address, unsigned Size)
{
    if (!Owner->Emi || Address < Owner->EmiBase || !Size || Size > MTK_CONN_EMI_SIZE ||
        Address - Owner->EmiBase > MTK_CONN_EMI_SIZE - Size) {
        return NULL;
    }
    return Owner->Emi + (SIZE_T)(Address - Owner->EmiBase);
}

static int WriteEmi(void *Context, unsigned long long Address, const unsigned char *Data, unsigned Size)
{
    PUCHAR Target = EmiRange(Context, Address, Size);
    if (!Data || !Target || ((Address | Size | (SIZE_T)Data) & (sizeof(ULONG) - 1U))) {
        return STATUS_INVALID_PARAMETER;
    }
    RomProgress(Context, Data);
    // Like stock memcpy_toio: explicit I/O instead of a generic memory copy.
    // Retain the one WC mapping; never alias it with a conflicting attribute.
    WRITE_REGISTER_BUFFER_ULONG((volatile ULONG *)Target, (PULONG)Data, Size / sizeof(ULONG));
    return STATUS_SUCCESS;
}

static int ReadEmi(void *Context, unsigned long long Address, unsigned char *Data, unsigned Size)
{
    PUCHAR Source = EmiRange(Context, Address, Size);
    ULONG Words[CONN_EMI_IO_WORDS];
    if (!Data || !Source || Size > sizeof(Words) ||
        ((Address | Size) & (sizeof(ULONG) - 1U))) {
        return STATUS_INVALID_PARAMETER;
    }
    MTK_CONN_BOOTSTRAP *Owner = Context;
    ULONG Stage = Owner->ProgressStage;
    if (Owner->ProgressSet && Stage >= MtkConnStageRomBluetooth && Stage <= MtkConnStageRomMcu) {
        Progress(Owner, MtkConnStageReadbackBluetooth + Stage - MtkConnStageRomBluetooth);
    }
    READ_REGISTER_BUFFER_ULONG((volatile ULONG *)Source, Words, Size / sizeof(ULONG));
    RtlCopyMemory(Data, Words, Size);
    return STATUS_SUCCESS;
}

static void ResetCoredumpEmi(MTK_CONN_BOOTSTRAP *Owner)
{
    ULONG Zero[CONN_EMI_IO_WORDS] = {0};
    for (SIZE_T Offset = 0; Offset < CONN_COREDUMP_BYTES; Offset += sizeof(Zero)) {
        volatile ULONG *Target = (volatile ULONG *)(Owner->Emi + CONN_COREDUMP_OFFSET + Offset);
        WRITE_REGISTER_BUFFER_ULONG(Target, Zero, RTL_NUMBER_OF(Zero));
    }
    KeMemoryBarrier();
}

static int ReadRail(void *Context, unsigned Address, unsigned *Value)
{
    MTK_CONN_BOOTSTRAP *Owner = Context;
    ULONG Read = 0;
    NTSTATUS Status = Value ? MtkPmicLeaseRead(&Owner->Pmic, Address, &Read) : STATUS_INVALID_PARAMETER;
    if (Status == STATUS_SUCCESS) *Value = Read;
    return Status;
}

static int WriteRail(void *Context, unsigned Address, unsigned Value)
{
    MTK_CONN_BOOTSTRAP *Owner = Context;
    /* The broker owns the CONN field rules; the rail lease writes whole registers. */
    return MtkPmicLeaseWrite(&Owner->Pmic, Address, 0xFFFFU, Value);
}

static int ReadRailPin(void *Context, unsigned Offset, unsigned *Value)
{
    return ReadPin(Context, MtkConnPinsGpio, Offset, Value);
}

static int WriteRailPin(void *Context, unsigned Offset, unsigned Value)
{
    return WritePin(Context, MtkConnPinsGpio, Offset, Value);
}

/* Ownership only. A rail write whose outcome is not known yet is settled by
 * the lease's next call, before that call's own job, and the rail cores mark
 * a rail on only after its read-back, so an uncertain write is never taken as
 * done and the release or stop that follows can recover it. */
static int RailAuthorized(void *Context, MTK_CONN_RAIL Rail)
{
    MTK_CONN_BOOTSTRAP *Owner = Context;
    return (unsigned)Rail <= MtkConnRuntimeVcn33 && Owner->PinsToken && Owner->Pmic.Lease;
}

static BOOLEAN ValidInterface(const INTERFACE *Header, USHORT Size, USHORT Version)
{
    return Header->Size >= Size && Header->Version == Version && Header->Context &&
           Header->InterfaceReference && Header->InterfaceDereference;
}

static MTK_VCN28_STATUS_CODE Vcn28Read(void *Context, unsigned Address, unsigned *Value)
{
    return ReadRail(Context, Address, Value) == STATUS_SUCCESS ? MtkVcn28Ok : MtkVcn28IoError;
}

static MTK_VCN28_STATUS_CODE Vcn28Write(void *Context, unsigned Address, unsigned Value)
{
    return WriteRail(Context, Address, Value) == STATUS_SUCCESS ? MtkVcn28Ok : MtkVcn28IoError;
}

static MTK_VCN28_STATUS_CODE Vcn28Delay(void *Context, unsigned Microseconds)
{
    return WaitUs(Context, Microseconds) == STATUS_SUCCESS ? MtkVcn28Ok : MtkVcn28IoError;
}

/* As RailAuthorized: the VCN28 core verifies each write (WriteChecked). */
static unsigned Vcn28Authorized(void *Context)
{
    MTK_CONN_BOOTSTRAP *Owner = Context;
    return Owner->Pmic.Lease != 0;
}

static const ULONG GpsFunctions = (1UL << MTK_CONN_RADIO_GPS) | (1UL << MTK_CONN_RADIO_GPS_L5);

VOID MtkConnAttachGpsLna(MTK_CONN_BOOTSTRAP *Owner, const MTK_GPS_LNA_INTERFACE *Lna)
{
    if (!Owner || !Lna || !(Owner->RadioAvailable & (1UL << MTK_CONN_RADIO_FM)) ||
        !Owner->GpsEmiProtected || Owner->GpsLna.Header.InterfaceDereference ||
        !ValidInterface(&Lna->Header, sizeof(*Lna), MTK_GPS_LNA_INTERFACE_VERSION) ||
        !Lna->Acquire || !Lna->Set || !Lna->Release)
        return;
    Owner->GpsLna = *Lna;
    Owner->GpsLna.Header.InterfaceReference(Owner->GpsLna.Header.Context);
    Owner->RadioAvailable |= GpsFunctions;
}

VOID MtkConnInitRadioHardware(MTK_CONN_BOOTSTRAP *Owner, const MTK_GPS_LNA_INTERFACE *Lna)
{
    if (Owner->Adie != 0x6631U && Owner->Adie != 0x6635U) return;
    /* The MT6635 bypasses VCN28. MT6631 must have a PRM broker that owns
       the stock mode/enable fields and exposes the status register. */
    unsigned Status;
    if (Owner->Adie == 0x6631U && Vcn28Read(Owner, MTK_VCN28_STATUS, &Status) != MtkVcn28Ok)
        return;
    const MTK_VCN28_IO Io = {Owner, Vcn28Read, Vcn28Write, Vcn28Delay, Vcn28Authorized};
    if (MtkVcn28Initialize(&Owner->Vcn28, &Io, Owner->Adie) != MtkVcn28Ok) return;
    Owner->RadioAvailable = 1UL << MTK_CONN_RADIO_FM;
    MtkConnAttachGpsLna(Owner, Lna);
}

NTSTATUS MtkConnSetGpsLna(MTK_CONN_BOOTSTRAP *Owner, ULONG Function, BOOLEAN On)
{
    if (Function != MTK_CONN_RADIO_GPS && Function != MTK_CONN_RADIO_GPS_L5)
        return STATUS_INVALID_PARAMETER;
    const ULONGLONG Token = Owner->GpsLnaTokens[Function == MTK_CONN_RADIO_GPS_L5];
    if (!Token) return STATUS_DEVICE_NOT_READY;
    return ExactSuccess(Owner->GpsLna.Set(Owner->GpsLna.Header.Context, Token,
                                         On ? MtkGpsLnaOn : MtkGpsLnaOff));
}

NTSTATUS MtkConnSuspendRadioFunction(MTK_CONN_BOOTSTRAP *Owner, ULONG Function, BOOLEAN Suspend)
{
    if (Function != MTK_CONN_RADIO_GPS && Function != MTK_CONN_RADIO_GPS_L5)
        return STATUS_INVALID_PARAMETER;
    const ULONG Bit = 1UL << Function;
    if (!(Owner->RadioUsers & Bit)) return STATUS_DEVICE_NOT_READY;
    if (Owner->Vcn28.Faulted) return STATUS_IO_DEVICE_ERROR;
    if (Suspend) {
        /* Keep the session and WMT function running. Stock GPS suspend only
         * moves the host LNA and its shared VCN28 vote. */
        if (!(Owner->RadioSuspended & Bit)) {
            NTSTATUS Status = MtkConnSetGpsLna(Owner, Function, FALSE);
            if (Status != STATUS_SUCCESS) return Status;
            Owner->RadioSuspended |= Bit;
        }
        const ULONG OtherActive = Owner->RadioUsers & GpsFunctions &
                                  ~Owner->RadioSuspended;
        if (!OtherActive && (Owner->Vcn28.Users & MTK_VCN28_GPS) &&
            MtkVcn28Set(&Owner->Vcn28, MTK_VCN28_GPS, 0) != MtkVcn28Ok)
            return STATUS_IO_DEVICE_ERROR;
        return STATUS_SUCCESS;
    }
    if (!(Owner->RadioSuspended & Bit)) return STATUS_SUCCESS;
    if (!(Owner->Vcn28.Users & MTK_VCN28_GPS) &&
        MtkVcn28Set(&Owner->Vcn28, MTK_VCN28_GPS, 1) != MtkVcn28Ok)
        return STATUS_IO_DEVICE_ERROR;
    NTSTATUS Status = MtkConnSetGpsLna(Owner, Function, TRUE);
    if (Status == STATUS_SUCCESS) Owner->RadioSuspended &= ~Bit;
    return Status;
}

NTSTATUS MtkConnReleaseRadioFunction(MTK_CONN_BOOTSTRAP *Owner, ULONG Function)
{
    if (Function != MTK_CONN_RADIO_FM && Function != MTK_CONN_RADIO_GPS &&
        Function != MTK_CONN_RADIO_GPS_L5) return STATUS_INVALID_PARAMETER;
    const ULONG Bit = 1UL << Function;
    if (!(Owner->RadioUsers & Bit)) return STATUS_SUCCESS;
    if (Bit & GpsFunctions) {
        ULONGLONG *Token = &Owner->GpsLnaTokens[Function == MTK_CONN_RADIO_GPS_L5];
        if (*Token) {
            NTSTATUS Status = Owner->GpsLna.Release(Owner->GpsLna.Header.Context, *Token);
            if (Status != STATUS_SUCCESS && Status != STATUS_DEVICE_REMOVED) return ExactSuccess(Status);
            *Token = 0;
        }
    }
    const ULONG Rail = (Bit & GpsFunctions) ? MTK_VCN28_GPS : MTK_VCN28_FM;
    const BOOLEAN Last = Rail == MTK_VCN28_FM ||
                         !(Owner->RadioUsers & GpsFunctions & ~Owner->RadioSuspended & ~Bit);
    if (Last && (Owner->Vcn28.Users & Rail) &&
        MtkVcn28Set(&Owner->Vcn28, Rail, 0) != MtkVcn28Ok)
        return STATUS_IO_DEVICE_ERROR;
    Owner->RadioUsers &= ~Bit;
    Owner->RadioSuspended &= ~Bit;
    return STATUS_SUCCESS;
}

NTSTATUS MtkConnPrepareRadioFunction(MTK_CONN_BOOTSTRAP *Owner, ULONG Function)
{
    if (Function >= 32 || !(Owner->RadioAvailable & (1UL << Function)))
        return STATUS_NOT_SUPPORTED;
    const ULONG Bit = 1UL << Function;
    if (Owner->RadioUsers & Bit) return STATUS_DEVICE_BUSY;
    Owner->RadioUsers |= Bit;
    Owner->RadioSuspended &= ~Bit;

    const BOOLEAN Gps = (Bit & GpsFunctions) != 0;
    NTSTATUS Status = STATUS_IO_DEVICE_ERROR;
    if (MtkVcn28Set(&Owner->Vcn28, Gps ? MTK_VCN28_GPS : MTK_VCN28_FM, 1) == MtkVcn28Ok) {
        Status = STATUS_SUCCESS;
        if (Gps) {
            unsigned Link = Function == MTK_CONN_RADIO_GPS_L5;
            Status = ExactSuccess(Owner->GpsLna.Acquire(Owner->GpsLna.Header.Context,
                Link ? MTK_GPS_LNA_L5_PIN : MTK_GPS_LNA_L1_PIN, &Owner->GpsLnaTokens[Link]));
            if (Status == STATUS_SUCCESS) Status = MtkConnSetGpsLna(Owner, Function, TRUE);
        }
    }
    if (Status != STATUS_SUCCESS) {
        NTSTATUS Cleanup = MtkConnReleaseRadioFunction(Owner, Function);
        if (Cleanup != STATUS_SUCCESS) return Cleanup;
    }
    return Status;
}

static NTSTATUS StopRadioHardware(MTK_CONN_BOOTSTRAP *Owner)
{
    const ULONG Functions[] = {MTK_CONN_RADIO_GPS_L5, MTK_CONN_RADIO_GPS, MTK_CONN_RADIO_FM};
    Owner->RadioAvailable = 0;
    for (ULONG Index = 0; Index < RTL_NUMBER_OF(Functions); ++Index) {
        NTSTATUS Status = MtkConnReleaseRadioFunction(Owner, Functions[Index]);
        if (Status != STATUS_SUCCESS) return Status;
    }
    Owner->RadioSuspended = 0;
    if (Owner->GpsLna.Header.InterfaceDereference)
        Owner->GpsLna.Header.InterfaceDereference(Owner->GpsLna.Header.Context);
    RtlZeroMemory(&Owner->GpsLna, sizeof(Owner->GpsLna));
    RtlZeroMemory(&Owner->Vcn28, sizeof(Owner->Vcn28));
    return STATUS_SUCCESS;
}

static BOOLEAN ValidImages(const MTK_CONN_ROM_SET Images[2])
{
    for (unsigned Variant = 0; Variant < 2; ++Variant) {
        for (unsigned Part = 0; Part < MtkConnRomPartCount; ++Part) {
            const MTK_CONN_ROM_IMAGE *Image = &Images[Variant].Image[Part];
            if (!Image->Data || !Image->Bytes || Image->Bytes > MTK_CONN_EMI_SIZE) {
                return FALSE;
            }
        }
    }
    return TRUE;
}

static NTSTATUS ExactSuccess(NTSTATUS Status)
{
    return Status != STATUS_SUCCESS && NT_SUCCESS(Status) ? STATUS_IO_DEVICE_ERROR : Status;
}

NTSTATUS MtkConnStart(MTK_CONN_BOOTSTRAP *Owner, const MTK_CONN_POWER_INTERFACE *Power,
    const MTK_CONN_PINS_INTERFACE *Pins, const MTK_CONN_ROM_SET Images[2])
{
    T70_TRACE_ENTRY();
    if (!Owner || !Power || !Pins || !Images || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !ValidInterface(&Power->Header, sizeof(*Power), MTK_CONN_POWER_INTERFACE_VERSION) ||
        !ValidInterface(&Pins->Header, sizeof(*Pins), MTK_CONN_PINS_INTERFACE_VERSION) ||
        !Power->Acquire || !Power->Read || !Power->Write || !Power->Release ||
        !Pins->Acquire || !Pins->Read || !Pins->Write || !Pins->Release || !ValidImages(Images)) {
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_INVALID_PARAMETER);
    }
    if (!Owner->Window || !Owner->Reset || Owner->Emi) {
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_INVALID_DEVICE_STATE);
    }
    Owner->StartAdie = 0;
    Owner->StartPmicFailed = Owner->StartPmicUnwound = Owner->StartPmicBusyNotRun = FALSE;
    Owner->StartPmicStep = MtkPmicLeaseStepNone;
    Owner->StartPmicStatus = Owner->StartPmicUnlockStatus = Owner->StartPmicLockRawStatus = STATUS_SUCCESS;
    Owner->ProgressSet = NULL;
    Progress(Owner, MtkConnStageEmi);
    NTSTATUS Status = ReserveEmi(Owner);
    if (Status != STATUS_SUCCESS) {
        return (NTSTATUS)T70_TRACE_RESULT(Status);
    }
    Owner->Power = *Power;
    Owner->Pins = *Pins;
    Power->Header.InterfaceReference(Power->Header.Context);
    Pins->Header.InterfaceReference(Pins->Header.Context);
    /* The paired broker's CONN lease is metadata only. Resolve PRM
     * admission before touching SoC power, GPIO or the SCO IRQ mask.
     * In particular a refused LockModule now leaves just the mapping and
     * interface references to unwind, not a partially started island. */
    Progress(Owner, MtkConnStagePmicAdmission);
    Status = MtkPmicLeaseAcquire(&Owner->Pmic, MtkPmicLeaseConnRails, MTK_PMIC_LEASE_TRY);
    if (Status != STATUS_SUCCESS) {
        Owner->StartPmicFailed = TRUE;
        Owner->StartPmicStep = Owner->Pmic.LastAcquireStep;
        Owner->StartPmicStatus = Owner->Pmic.LastAcquireFailure != STATUS_SUCCESS ?
            Owner->Pmic.LastAcquireFailure : Status;
        Owner->StartPmicUnlockStatus = Owner->Pmic.LastAcquireUnlock;
        Owner->StartPmicLockRawStatus = Owner->Pmic.LastAcquireLockRaw;
        /* ConnPmic returns busy before accepting work; a lost accepted
         * response becomes uncertain or times out instead. Do not infer
         * that guarantee from the returned status or cleaned state alone. */
        Owner->StartPmicBusyNotRun = Status == STATUS_DEVICE_BUSY &&
            Owner->Pmic.LastAcquireFailure == STATUS_DEVICE_BUSY &&
            Owner->StartPmicStep >= MtkPmicLeaseStepGetInterface &&
            Owner->StartPmicStep <= MtkPmicLeaseStepDrainModule &&
            !Owner->Pmic.Lease && !Owner->Pmic.Uncertain;
        goto Fail;
    }

    Progress(Owner, MtkConnStageSocLease);
    Status = Power->Acquire(Power->Header.Context, Owner->EmiBase, &Owner->PowerToken);
    if (Status != STATUS_SUCCESS || !Owner->PowerToken) {
        goto Fail;
    }
    Status = CaptureAndMaskScoIrq(Owner);
    if (Status != STATUS_SUCCESS) {
        goto Fail;
    }
    Progress(Owner, MtkConnStagePinLease);
    Status = Pins->Acquire(Pins->Header.Context, &Owner->PinsToken);
    if (Status != STATUS_SUCCESS || !Owner->PinsToken) {
        goto Fail;
    }
    const MTK_CONN_POWER_IO PowerIo = {Owner, ReadPower, WritePower, WaitUs, OrderIo};
    const MTK_CONN_BOOT_IO BootIo = {
        {Owner, ReadRegister, Digest, WriteEmi, ReadEmi}, WriteRegister
    };
    const MTK_CONN_RAIL_IO RailsIo = {
        Owner, ReadRail, WriteRail, ReadRailPin, WriteRailPin, WaitUs, RailAuthorized
    };
    const MTK_CONN_PROBE_IO ProbeIo = {&Owner->Rails, MtkConnRailsSetProbeRail};
    unsigned Adie;
    Progress(Owner, MtkConnStageAdieProbe);
    MTK_CONN_POWER_STATUS Result = MtkConnRailsInit(&Owner->Rails, &RailsIo);
    if (Result == MtkConnPowerOk) {
        Result = MtkConnBootInit(&Owner->Boot, &PowerIo, &BootIo);
    }
    if (Result == MtkConnPowerOk) {
        ULONGLONG Counter;
        Owner->WaitDeadline = KeQueryInterruptTimePrecise(&Counter) + CONN_ADIE_PROBE_BUDGET_100NS;
        Result = MtkConnBootProbeAdie(&Owner->Boot, Owner->EmiBase, MTK_CONN_EMI_SIZE, &ProbeIo, &Adie);
        Owner->WaitDeadline = 0;
    }
    if (Result == MtkConnPowerOk) {
        Owner->StartAdie = Adie;
        Owner->ProgressSet = &Images[Adie == 0x6635U];
        Progress(Owner, MtkConnStagePowerOn);
        // A successful probe returned with CONN off. Reset stock scratch
        // before runtime power-up, with all leases still held.
        ResetCoredumpEmi(Owner);
        Result = MtkConnBootStartPowered(&Owner->Boot, Owner->EmiBase, MTK_CONN_EMI_SIZE, Adie,
                                        &Images[Adie == 0x6635U], &Owner->Rails);
        Owner->ProgressSet = NULL;
    }
    if (Result == MtkConnPowerOk) {
        Progress(Owner, MtkConnStageCheck);
        Result = MtkConnBootCheck(&Owner->Boot);
    }
    Status = ConnStatus(Result);
    if (Status == STATUS_SUCCESS) {
        Owner->Adie = Adie;
        return (NTSTATUS)T70_TRACE_RESULT(Status);
    }

Fail:
    if (NT_SUCCESS(Status)) {
        Status = STATUS_IO_DEVICE_ERROR;
    }
    // The unwind polls the same acknowledgements as power-on and can hang
    // the same way; report it apart from the stage that failed.
    Progress(Owner, MtkConnStageStop);
    NTSTATUS Cleanup = MtkConnStop(Owner);
    Owner->StartPmicUnwound = Owner->StartPmicFailed && Cleanup == STATUS_SUCCESS;
    return (NTSTATUS)T70_TRACE_RESULT(Cleanup == STATUS_SUCCESS ? Status : Cleanup);
}

NTSTATUS MtkConnCheck(const MTK_CONN_BOOTSTRAP *Owner)
{
    if (!Owner || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    return Owner->Adie ? ConnStatus(MtkConnBootCheck(&Owner->Boot)) : STATUS_DEVICE_NOT_READY;
}

NTSTATUS MtkConnRestoreBtifClock(MTK_CONN_BOOTSTRAP *Owner)
{
    if (!Owner || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!Owner->BtifRestore) {
        return STATUS_SUCCESS;
    }
    if (!Owner->Window || !Owner->Reset || !Owner->PowerToken) {
        return STATUS_DEVICE_NOT_READY;
    }
    NTSTATUS Status = WritePower(Owner, MtkConnInfra, MTK_CONN_BTIF_GATE_SET, MTK_CONN_BTIF_GATE_MASK);
    if (Status == STATUS_SUCCESS) {
        Owner->BtifRestore = FALSE;
    }
    return ExactSuccess(Status);
}

NTSTATUS MtkConnEnableBtifClock(MTK_CONN_BOOTSTRAP *Owner)
{
    NTSTATUS Status = MtkConnCheck(Owner);
    if (Status != STATUS_SUCCESS) {
        return Status;
    }
    Status = MtkConnRestoreBtifClock(Owner);
    if (Status != STATUS_SUCCESS) {
        return Status;
    }

    unsigned Gate;
    Status = ReadPower(Owner, MtkConnInfra, MTK_CONN_BTIF_GATE_STATUS, &Gate);
    if (Status != STATUS_SUCCESS) {
        return ExactSuccess(Status);
    }
    if (Gate & ~MTK_CONN_BTIF_GATE_MASK) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Owner->BtifRestore = Gate != 0;
    // Always ask the SoC provider to verify the parents, including a borrowed clock.
    Status = WritePower(Owner, MtkConnInfra, MTK_CONN_BTIF_GATE_CLEAR, MTK_CONN_BTIF_GATE_MASK);
    if (Status != STATUS_SUCCESS) {
        NTSTATUS Cleanup = MtkConnRestoreBtifClock(Owner);
        return Cleanup == STATUS_SUCCESS ? ExactSuccess(Status) : Cleanup;
    }
    return STATUS_SUCCESS;
}

NTSTATUS MtkConnStop(MTK_CONN_BOOTSTRAP *Owner)
{
    T70_TRACE_ENTRY();
    if (!Owner || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_INVALID_PARAMETER);
    }
    if (!Owner->Emi) {
        (void)MtkPmicLeaseDrainModule(&Owner->Pmic);
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
    }
    /* Early stop failure must not strand a safely releasable OS pin.
       Releasing that pin does not release the firmware rail lease. */
    if (!Owner->Window || !Owner->Reset) {
        (void)MtkPmicLeaseDrainModule(&Owner->Pmic);
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_NOT_READY);
    }
    Owner->Adie = 0;
    if (Owner->Boot.Io.Write32) {
        NTSTATUS Status = ConnStatus(MtkConnBootStop(&Owner->Boot));
        if (Status != STATUS_SUCCESS) {
            (void)MtkPmicLeaseDrainModule(&Owner->Pmic);
            return (NTSTATUS)T70_TRACE_RESULT(Status);
        }
        RtlZeroMemory(&Owner->Boot, sizeof(Owner->Boot));
        RtlZeroMemory(&Owner->Rails, sizeof(Owner->Rails));
    }
    // The SCO IRQ mask is shared through the SoC owner's lease. Restore it
    // after CONN stops; retain the lease if the write/readback is uncertain.
    NTSTATUS Status = RestoreScoIrqMask(Owner);
    if (Status != STATUS_SUCCESS) {
        (void)MtkPmicLeaseDrainModule(&Owner->Pmic);
        return (NTSTATUS)T70_TRACE_RESULT(Status);
    }
    // A lost BTIF client may have left the peer active. Isolate CONN before
    // restoring the peripheral gate when the client could not prove idle.
    Status = MtkConnRestoreBtifClock(Owner);
    if (Status != STATUS_SUCCESS) {
        (void)MtkPmicLeaseDrainModule(&Owner->Pmic);
        return (NTSTATUS)T70_TRACE_RESULT(Status);
    }
    Status = StopRadioHardware(Owner);
    if (Status != STATUS_SUCCESS) {
        (void)MtkPmicLeaseDrainModule(&Owner->Pmic);
        return (NTSTATUS)T70_TRACE_RESULT(Status);
    }
    Status = MtkPmicLeaseRelease(&Owner->Pmic);
    if (Status != STATUS_SUCCESS) {
        return (NTSTATUS)T70_TRACE_RESULT(ExactSuccess(Status));
    }
    if (Owner->PinsToken) {
        Status = Owner->Pins.Release(Owner->Pins.Header.Context, Owner->PinsToken);
        if (Status != STATUS_SUCCESS) {
            return (NTSTATUS)T70_TRACE_RESULT(ExactSuccess(Status));
        }
        Owner->PinsToken = 0;
    }
    if (Owner->PowerToken) {
        Status = Owner->Power.Release(Owner->Power.Header.Context, Owner->PowerToken);
        if (Status != STATUS_SUCCESS) {
            return (NTSTATUS)T70_TRACE_RESULT(ExactSuccess(Status));
        }
        Owner->PowerToken = 0;
    }
    Owner->Pins.Header.InterfaceDereference(Owner->Pins.Header.Context);
    Owner->Power.Header.InterfaceDereference(Owner->Power.Header.Context);
    RtlZeroMemory(&Owner->Pins, sizeof(Owner->Pins));
    RtlZeroMemory(&Owner->Power, sizeof(Owner->Power));
    RtlZeroMemory(&Owner->Pmic, sizeof(Owner->Pmic));
    MmUnmapIoSpace(Owner->Emi, MTK_CONN_EMI_SIZE);
    Owner->Emi = NULL;
    Owner->EmiBase = 0;
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

NTSTATUS MtkConnReleaseHardware(MTK_CONN_BOOTSTRAP *Owner)
{
    T70_TRACE_ENTRY();
    if (!Owner || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_INVALID_PARAMETER);
    }
    Owner->Adie = 0;
    Owner->Boot.Ready = 0;
    Owner->EmiHandoffValid = FALSE;
    Owner->EmiHandoffBase = 0;
    Owner->GpsEmiProtected = FALSE;
    if (Owner->Reset) {
        MmUnmapIoSpace(Owner->Reset, sizeof(ULONG));
        Owner->Reset = NULL;
    }
    if (Owner->Window) {
        MmUnmapIoSpace(Owner->Window, CONN_WINDOW_SIZE);
        Owner->Window = NULL;
    }
    return (NTSTATUS)T70_TRACE_RESULT(Owner->Emi ? STATUS_DEVICE_BUSY : STATUS_SUCCESS);
}

#undef T70_TRACE_DRIVER
