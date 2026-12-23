/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ConnModel.h"
#include "ModelFirmware.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* WLAN bus ranges of the stock bus2chip table (soc2_1x1.c). */
static const struct { uint32_t Bus, Range; } Ranges[] = {
    {0x2000, 0x1000}, {0x4000, 0x4000}, {0x5000, 0x1000}, {0x6000, 0x1000}, {0x7000, 0x1000},
    {0x8000, 0x4000}, {0xc000, 0x2000}, {0xe000, 0x2000}, {0x10000, 0x10000},
    {0x20000, 0x10000}, {0x30000, 0x10000}, {0x70000, 0x10000}, {0x80000, 0x10000},
    {0xae000, 0x1000}, {0xb0000, 0x10000}, {0xc0000, 0x10000},
};

static void CheckRange(CONN_MODEL *Model, uint32_t Offset)
{
    bool Ok = (Offset & 3) == 0;
    bool Found = false;
    for (size_t Index = 0; Index < sizeof(Ranges) / sizeof(Ranges[0]); ++Index)
        if (Offset >= Ranges[Index].Bus && Offset < Ranges[Index].Bus + Ranges[Index].Range)
            Found = true;
    if (!Ok || !Found)
        ++Model->RangeViolations;
    /* Everything but LPCTL and the always-on sync word needs driver own. */
    if (Model->FwOwn && Offset != 0x7000 && Offset != 0xc1140)
        ++Model->OwnViolations;
}

static volatile uint32_t *Word(CONN_MODEL *Model, uint64_t Bus)
{
    if (Bus < Model->DmaBus || Bus + 4 > Model->DmaBus + Model->DmaBytes || (Bus & 3)) {
        fprintf(stderr, "model: DMA access outside the region: %#llx\n", (unsigned long long)Bus);
        abort();
    }
    return (volatile uint32_t *)(Model->DmaVa + (Bus - Model->DmaBus));
}

void ModelDmaRead(CONN_MODEL *Model, uint64_t Bus, uint8_t *Out, uint32_t Bytes)
{
    for (uint32_t Index = 0; Index < Bytes; Index += 4) {
        const uint32_t Value = *Word(Model, Bus + Index);
        for (uint32_t Byte = 0; Byte < 4 && Index + Byte < Bytes; ++Byte)
            Out[Index + Byte] = (uint8_t)(Value >> (8 * Byte));
    }
}

static void DmaWrite(CONN_MODEL *Model, uint64_t Bus, const uint8_t *In, uint32_t Bytes)
{
    for (uint32_t Index = 0; Index < Bytes; Index += 4) {
        uint32_t Value = 0;
        for (uint32_t Byte = 0; Byte < 4 && Index + Byte < Bytes; ++Byte)
            Value |= (uint32_t)In[Index + Byte] << (8 * Byte);
        *Word(Model, Bus + Index) = Value;
    }
}

static uint32_t Reg(CONN_MODEL *Model, uint32_t Offset)
{
    return Model->Regs[Offset / 4];
}

/* WPDMA_INT_STA: latched WFDMA bits plus bit 29, a level that follows
 * MCU2HOST_SW_INT_STA & MCU2HOST_SW_INT_ENA. */
static uint32_t IntStatus(CONN_MODEL *Model)
{
    return Model->InterruptPending | ((Model->SoftwareStatus & Reg(Model, 0x41f4)) ? 1U << 29 : 0);
}

static bool DmaOn(CONN_MODEL *Model, uint32_t Bit)
{
    return (Reg(Model, 0x4208) & Bit) != 0;
}

/* Consume TX descriptors up to CIDX. */
static void ConsumeTx(CONN_MODEL *Model, uint32_t Ring)
{
    const uint32_t Base = 0x4300 + 0x10 * Ring;
    const uint32_t Count = Reg(Model, Base + 4);
    const uint32_t Cidx = Reg(Model, Base + 8);
    if (!DmaOn(Model, 1) || Count == 0 || Count > 1024 || Cidx >= Count)
        return;
    while (Model->TxDidx[Ring] != Cidx) {
        const uint64_t Desc = Reg(Model, Base) + (uint64_t)Model->TxDidx[Ring] * 16;
        const uint32_t Control = *Word(Model, Desc + 4);
        const uint64_t Buffer = *Word(Model, Desc) | ((uint64_t)(*Word(Model, Desc + 12) & 0xf) << 32);
        const uint32_t Bytes = (Control >> 16) & 0x3fff;
        static uint8_t Frame[0x4000];
        if ((Control & (1U << 30)) == 0 || (Control & (1U << 31))) {
            fprintf(stderr, "model: ring %u bad TX descriptor %#x\n", Ring, Control);
            abort();
        }
        ModelDmaRead(Model, Buffer, Frame, Bytes);
        *Word(Model, Desc + 4) = Control | (1U << 31);
        Model->TxDidx[Ring] = (Model->TxDidx[Ring] + 1) % Count;
        Model->Regs[(Base + 12) / 4] = Model->TxDidx[Ring];
        Model->InterruptPending |= 1U << (4 + Ring);
        ModelFirmwareTx(Model, Ring, Frame, Bytes, Buffer);
    }
}

/* Deliver queued RX frames whose time has come into free RX slots. */
static void FillRx(CONN_MODEL *Model)
{
    for (uint32_t Index = 0; Index < Model->RxCount;) {
        MODEL_RX *Rx = &Model->Rx[Index];
        const uint32_t Base = 0x4400 + 0x10 * Rx->Ring;
        const uint32_t Count = Reg(Model, Base + 4);
        const uint32_t Cidx = Reg(Model, Base + 8);
        if (Rx->DueUs > Model->NowUs || !DmaOn(Model, 4) || Count == 0 ||
            Model->RxDidx[Rx->Ring] == Cidx) {
            ++Index;
            continue;
        }
        const uint64_t Desc = Reg(Model, Base) + (uint64_t)Model->RxDidx[Rx->Ring] * 16;
        const uint32_t Arm = *Word(Model, Desc + 4);
        const uint64_t Buffer = *Word(Model, Desc) | ((uint64_t)(*Word(Model, Desc + 8) & 0xf) << 32);
        const uint32_t Room = (Arm >> 16) & 0x3fff;
        if (Arm & (1U << 31)) {
            fprintf(stderr, "model: RX slot not re-armed\n");
            abort();
        }
        DmaWrite(Model, Buffer, Rx->Data, Rx->Bytes < Room ? Rx->Bytes : Room);
        const uint32_t Control = Rx->Control ? Rx->Control :
                                 ((Rx->Bytes & 0x3fff) << 16) | (1U << 30) | (1U << 31);
        *Word(Model, Desc + 4) = Model->DoneLagUs ? Control & ~(1U << 31) : Control;
        if (Model->DoneLagUs) {
            Model->DoneDesc = Desc + 4;
            Model->DoneDueUs = Model->NowUs + Model->DoneLagUs;
            Model->DoneLagUs = 0;
        }
        Model->RxDidx[Rx->Ring] = (Model->RxDidx[Rx->Ring] + 1) % Count;
        Model->Regs[(Base + 12) / 4] = Model->RxDidx[Rx->Ring];
        Model->InterruptPending |= 1U << Rx->Ring;
        memmove(Rx, Rx + 1, (Model->RxCount - Index - 1) * sizeof(*Rx));
        --Model->RxCount;
    }
}

static uint32_t Read32(void *Context, uint32_t Offset)
{
    CONN_MODEL *Model = Context;
    CheckRange(Model, Offset);
    if (Offset >= 0x100000)
        return UINT32_MAX;
    if (Offset == 0x7000)
        return Model->FwOwn;
    if (Offset == 0x4200)
        return IntStatus(Model);
    if (Offset == 0x41f0)
        return Model->SoftwareStatus;
    if (Offset == 0x4208)
        return Reg(Model, Offset) | (Model->DmaStuckBusy ? 0xaU : 0);
    if (Offset == 0x4154) {
        const uint32_t Protect = Reg(Model, Offset) & ~(1U << 16);
        return (Protect & 1U) && !Model->SleepProtectStuck ? Protect | (1U << 16) : Protect;
    }
    return Reg(Model, Offset);
}

static void Write32(void *Context, uint32_t Offset, uint32_t Value)
{
    CONN_MODEL *Model = Context;
    CheckRange(Model, Offset);
    if (Offset >= 0x100000)
        return;
    if (Offset == 0x7000) {
        if (Value & 2)
            Model->FwOwn = Model->FwOwn && Model->OwnStuck;
        else if (Value & 1)
            Model->FwOwn = true;
        return;
    }
    if (Offset == 0x4200) {
        Model->InterruptPending &= ~Value;
        return;
    }
    if (Offset == 0x41f0) {
        Model->SoftwareStatus &= ~Value;
        return;
    }
    Model->Regs[Offset / 4] = Value;
    if (Offset == 0x4100) {
        assert(Reg(Model, 0x4154) & 1U);
        ++Model->HifResetWrites;
    }
    /* BASE_PTR_EXT of the software TX rings data 0, cmd 6 and fwdl 7. */
    if (Offset >= 0x4500 && Offset < 0x4580)
        assert((Offset == 0x4500 || Offset == 0x4518 || Offset == 0x451c) && Value == 0);
    if (Offset == 0x420c) {
        for (unsigned Ring = 0; Ring < 16; ++Ring) {
            Model->TxDidx[Ring] = 0;
            Model->Regs[(0x430c + 0x10 * Ring) / 4] = 0;
        }
        for (unsigned Ring = 0; Ring < 2; ++Ring) {
            Model->RxDidx[Ring] = 0;
            Model->Regs[(0x440c + 0x10 * Ring) / 4] = 0;
        }
    } else if (Offset >= 0x4300 && Offset < 0x4400 && (Offset & 0xf) == 8) {
        ConsumeTx(Model, (Offset - 0x4300) / 0x10);
    } else if (Offset == 0x4208) {
        for (unsigned Ring = 0; Ring < 16; ++Ring)
            ConsumeTx(Model, Ring);
    }
    FillRx(Model);
}

static void Barrier(void *Context)
{
    (void)Context;
}

void ModelAdvance(CONN_MODEL *Model, uint64_t Microseconds)
{
    Model->NowUs += Microseconds;
    if (Model->DoneDesc && Model->NowUs >= Model->DoneDueUs) {
        *Word(Model, Model->DoneDesc) |= 1U << 31;
        Model->DoneDesc = 0;
    }
    FillRx(Model);
}

static void StallUs(void *Context, uint32_t Microseconds)
{
    ModelAdvance(Context, Microseconds);
}

static uint64_t NowUs(void *Context)
{
    return ((CONN_MODEL *)Context)->NowUs;
}

static MTK_WLAN_STATUS EmiWrite(void *Context, uint32_t Offset, const void *Data, uint32_t Bytes)
{
    CONN_MODEL *Model = Context;
    if (Model->RevokeSetInterrupt)
        return MtkWlanRemoved;
    if (Offset < Model->EmiOffset || Bytes > Model->EmiBytes ||
        Offset - Model->EmiOffset > Model->EmiBytes - Bytes) {
        Model->EmiOutOfRange = true;
        return MtkWlanInvalid;
    }
    memcpy(Model->Emi + (Offset - Model->EmiOffset), Data, Bytes);
    ++Model->EmiWrites;
    return MtkWlanOk;
}

static MTK_WLAN_STATUS SetInterrupt(void *Context, bool Enable)
{
    CONN_MODEL *Model = Context;
    ++Model->SetInterruptCalls;
    if (Model->RevokeSetInterrupt)
        return MtkWlanRemoved;
    /* The line must already be masked at WFDMA when the owner disconnects. */
    if (!Enable && Reg(Model, 0x4204))
        Model->DisabledArmed = true;
    Model->InterruptEnabled = Enable;
    return MtkWlanOk;
}

static void FwdlFailureDiag(void *Context, const MTK_WLAN_FWDL_DIAG *Diag)
{
    CONN_MODEL *Model = Context;
    assert(Diag != NULL);
    Model->FwdlFailureDiag = *Diag;
    ++Model->FwdlFailureDiagCalls;
}

void ModelPlatform(CONN_MODEL *Model, MTK_WLAN_PLATFORM *Platform)
{
    memset(Platform, 0, sizeof(*Platform));
    Platform->Context = Model;
    Platform->Read32 = Read32;
    Platform->Write32 = Write32;
    Platform->Barrier = Barrier;
    Platform->StallUs = StallUs;
    Platform->NowUs = NowUs;
    Platform->EmiWrite = EmiWrite;
    Platform->SetInterrupt = SetInterrupt;
    Platform->FwdlFailureDiag = FwdlFailureDiag;
    Platform->EmiOffset = Model->EmiOffset;
    Platform->EmiBytes = Model->EmiBytes;
}

void ModelInit(CONN_MODEL *Model, volatile uint8_t *DmaVa, uint64_t DmaBus, uint32_t DmaBytes,
               uint8_t *Emi, uint32_t EmiOffset, uint32_t EmiBytes)
{
    memset(Model, 0, sizeof(*Model));
    Model->FwOwn = true;
    Model->DmaVa = DmaVa;
    Model->DmaBus = DmaBus;
    Model->DmaBytes = DmaBytes;
    Model->Emi = Emi;
    Model->EmiOffset = EmiOffset;
    Model->EmiBytes = EmiBytes;
    Model->Fw = ModelRom;
    Model->NowUs = 1000000;
    Model->MaxWidth = 2;          /* CAP_PHY_MAX_BW80 on this G100 WLAN */
    Model->HwHt = Model->HwVht = true;
    ModelFirmwareInit(Model);
}

bool ModelLineAsserted(CONN_MODEL *Model)
{
    return Model->InterruptEnabled && (IntStatus(Model) & Reg(Model, 0x4204)) != 0;
}

uint32_t ModelTakeInterrupt(CONN_MODEL *Model)
{
    FillRx(Model);
    if (!ModelLineAsserted(Model))
        return 0;
    /* MtkConn ConnWlanInterrupt: clear WPDMA_INT_MSK, write the WPDMA_INT_STA
     * bits back and claim. Bit 29 stays set until MCU2HOST_SW_INT_STA is
     * cleared; only the mask keeps the line low until the client re-arms. */
    const uint32_t Status = IntStatus(Model);
    ++Model->IsrClaims;
    Model->Regs[0x4204 / 4] = 0;
    Model->InterruptPending &= ~Status;
    return Status;
}

void ModelQueueRaw(CONN_MODEL *Model, uint32_t Ring, const uint8_t *Data, uint32_t Bytes,
                   uint32_t Control)
{
    if (Model->RxCount == MODEL_MAX_FRAMES || Bytes > MODEL_FRAME_BYTES) {
        fprintf(stderr, "model: RX queue overflow\n");
        abort();
    }
    MODEL_RX *Rx = &Model->Rx[Model->RxCount++];
    Rx->Ring = Ring;
    Rx->Bytes = Bytes;
    Rx->Control = Control;
    Rx->DueUs = Model->NowUs;
    memcpy(Rx->Data, Data, Bytes);
    FillRx(Model);
}
