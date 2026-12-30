/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CameraMainIsp.h"

/* MT6789 ISP 6s: cam_regs.h and the stock ISP_DRV_CAM CQ_SetContent /
 * CQ_Allocate_method1. Each register write fetches data from the
 * register shadow at its own device address. */
#define CQ_END 0x06000000u
#define CAM_DMA_EN 0x0014u
#define CAM_DMA2_EN 0x0018u
#define CAM_SEL 0x0040u
#define CAM_SEL2 0x0044u
#define CAM_FMT_SEL 0x0048u
#define CAM_FMT2_SEL 0x004Cu
#define CAM_FH_EN 0x0060u
#define CAM_FBC_RCNT_INC 0x0064u
#define CAM_START 0x0074u
#define CAM_START_STATUS 0x0078u
#define CAM_SW_CTL 0x007Cu
#define CAM_SIGNAL_ENABLE 0x0100u
#define CAM_SIGNAL_STATUS 0x0104u
#define CAM_DMA_ENABLE 0x0110u
#define CAM_DMA_STATUS 0x0114u
#define CAM_INPUT_ENABLE 0x0120u
#define CAM_INPUT_STATUS 0x0124u
#define CAM_DROP_ENABLE 0x0130u
#define CAM_DROP_STATUS 0x0134u
#define CAM_WARN_ENABLE 0x0140u
#define CAM_WARN_STATUS 0x0144u
#define CAM_CQ_ENABLE 0x0150u
#define CAM_CQ_STATUS 0x0154u
#define CAM_CQ0_CTL 0x0210u
#define CAM_CQ0_BASE 0x0214u
#define CAM_IMGO_FBC_CONTROL 0x0E00u
#define CAM_IMGO_FBC_STATUS 0x0E04u
#define CAM_TG_SENSOR_MODE 0x1F00u
#define CAM_TG_VF_CON 0x1F04u
#define CAM_TG_GRAB_PXL 0x1F08u
#define CAM_TG_GRAB_LIN 0x1F0Cu
#define CAM_TG_PATH 0x1F10u
#define CAM_TG_SYNC 0x1F2Cu
#define CAM_TG_SUB_PERIOD 0x1F74u
#define CAM_IMGO_BASE 0x4820u
#define CAM_IMGO_OFFSET 0x4824u
#define CAM_IMGO_DRS 0x4828u
#define CAM_IMGO_XSIZE 0x482Cu
#define CAM_IMGO_YSIZE 0x4830u
#define CAM_IMGO_STRIDE 0x4834u
#define CAM_IMGO_CON 0x4838u
#define CAM_IMGO_CON2 0x483Cu
#define CAM_IMGO_CON3 0x4840u
#define CAM_IMGO_HEADER_BASE 0x484Cu
#define CAM_CQI_R1_DRS 0x5448u
#define CAM_CQI_R1_CON 0x5458u
#define CAM_CQI_R2_DRS 0x5478u
#define CAM_CQI_R2_CON 0x5488u

#define CQ0_ENABLE 1u
#define CQ0_MODE_MASK (3u << 4)
#define CQ0_IMMEDIATE (1u << 4)
#define CQ0_DONE 1u
#define CQ0_SIGNAL_ERROR ((1u << 10) | (1u << 11) | (1u << 12))
#define CAM_SIGNAL_DMA_ERROR (1u << 23)
#define CAM_SIGNAL_SOF MTK_CAM_MAIN_IRQ_SOF
#define CAM_SIGNAL_TG_ERROR ((1u << 4) | (1u << 5))
#define CAM_SIGNAL_P1_DONE (1u << 14)
#define CAM_IMGO_DONE 1u
#define CAM_DMA_IMGO 1u
#define CAM_DMA_CQI ((1u << 8) | (1u << 9))
#define CAM_IMGO_FBC_RESET (1u << 8)
#define CAM_IMGO_FBC_MODE (1u << 11)
#define CAM_IMGO_FBC_ENABLE (1u << 15)
#define CAM_TG_ENABLE 1u
#define CAM_TG_VIEW_ENABLE 1u
#define CAM_RESET_REQUEST 1u
#define CAM_RESET_IDLE 2u
#define CAM_RESET_PULSE 4u
#define CAM_WAIT_STEP_US 10u
#define CAM_WAIT_LIMIT_US 3000u

_Static_assert(sizeof(MTK_CAM_MAIN_CQ_ENTRY) == 8, "MT6789 CQ entry size");

static int EngineValid(MTK_CAM_MAIN_ENGINE Engine)
{
    return Engine == MtkCamMainA || Engine == MtkCamMainB;
}

static uint32_t TargetBank(MTK_CAM_MAIN_ENGINE Engine)
{
    return (1u + (uint32_t)Engine) << 27;
}

static int AddressInAperture(uint64_t Start, size_t Bytes, uint64_t Aperture)
{
    return (Aperture & UINT32_MAX) == 0 && Start >= Aperture && Bytes != 0 &&
        Start - Aperture <= UINT32_MAX && Bytes - 1u <= UINT32_MAX - (Start - Aperture);
}

static int Overlaps(uint64_t First, size_t FirstBytes, uint64_t Second, size_t SecondBytes)
{
    return First <= Second ? Second - First < FirstBytes : First - Second < SecondBytes;
}

MTK_CAM_STATUS MtkCamMainRaw10Layout(uint32_t Width, uint32_t Height, MTK_CAM_MAIN_LAYOUT *Layout)
{
    if (!Layout || Width < 64u || Width > 8192u || (Width & 7u) ||
        Height < 64u || Height > 8192u)
        return MtkCamInvalid;
    uint32_t Row = Width / 4u * 5u;
    uint32_t Pitch = (Row + MTK_CAM_MAIN_FRAME_ALIGN - 1u) & ~(MTK_CAM_MAIN_FRAME_ALIGN - 1u);
    *Layout = (MTK_CAM_MAIN_LAYOUT){Width, Height, Row, Pitch, Pitch * Height};
    return MtkCamOk;
}

MTK_CAM_STATUS MtkCamMainImgoLayout(const MTK_CAM_MAIN_LAYOUT *Layout, uint64_t Aperture,
    uint64_t Image, size_t ImageBytes, uint64_t Header, size_t HeaderBytes,
    MTK_CAM_MAIN_WRITE Writes[MTK_CAM_MAIN_IMGO_LAYOUT_WRITES])
{
    MTK_CAM_MAIN_LAYOUT Expected;
    if (!Layout || !Writes || Aperture != MTK_CAM_MAIN_APERTURE ||
        MtkCamMainRaw10Layout(Layout->Width, Layout->Height, &Expected) != MtkCamOk ||
        Layout->RowBytes != Expected.RowBytes || Layout->Pitch != Expected.Pitch ||
        Layout->FrameBytes != Expected.FrameBytes || ImageBytes < Layout->FrameBytes ||
        HeaderBytes < MTK_CAM_FRAME_HEADER_BYTES ||
        ((Image | Header) & (MTK_CAM_MAIN_FRAME_ALIGN - 1u)) ||
        !AddressInAperture(Image, Layout->FrameBytes, Aperture) ||
        !AddressInAperture(Header, MTK_CAM_FRAME_HEADER_BYTES, Aperture) ||
        Overlaps(Image, Layout->FrameBytes, Header, MTK_CAM_FRAME_HEADER_BYTES))
        return MtkCamInvalid;

    /* Stock CAM_TG_CTRL::configReg uses exclusive grab ends. DMAO_B
     * writes byte geometry while the CAM timing generator counts pixels. */
    Writes[0] = (MTK_CAM_MAIN_WRITE){CAM_TG_GRAB_PXL, Layout->Width << 16};
    Writes[1] = (MTK_CAM_MAIN_WRITE){CAM_TG_GRAB_LIN, Layout->Height << 16};
    Writes[2] = (MTK_CAM_MAIN_WRITE){CAM_IMGO_BASE, (uint32_t)(Image - Aperture)};
    Writes[3] = (MTK_CAM_MAIN_WRITE){CAM_IMGO_OFFSET, 0};
    Writes[4] = (MTK_CAM_MAIN_WRITE){CAM_IMGO_XSIZE, Layout->RowBytes - 1u};
    Writes[5] = (MTK_CAM_MAIN_WRITE){CAM_IMGO_YSIZE, Layout->Height - 1u};
    Writes[6] = (MTK_CAM_MAIN_WRITE){CAM_IMGO_STRIDE, Layout->Pitch};
    Writes[7] = (MTK_CAM_MAIN_WRITE){CAM_IMGO_HEADER_BASE, (uint32_t)(Header - Aperture)};
    return MtkCamOk;
}

static int QueueStorageValid(const MTK_CAM_MAIN_CQ *Queue, size_t Used)
{
    if (!Queue || !Queue->Entries || !Queue->Shadow || Used < 2 || Used > MTK_CAM_MAIN_CQ_ENTRIES ||
        Used > Queue->Capacity || Queue->ShadowBytes < MTK_CAM_MAIN_REGISTER_BYTES ||
        (Queue->ShadowDma & 3u) || (Queue->QueueDma & 7u))
        return 0;
    size_t Bytes = Used * sizeof(*Queue->Entries);
    return AddressInAperture(Queue->QueueDma, Bytes, Queue->Aperture) &&
        AddressInAperture(Queue->ShadowDma, MTK_CAM_MAIN_REGISTER_BYTES, Queue->Aperture) &&
        !Overlaps(Queue->QueueDma, Bytes, Queue->ShadowDma, MTK_CAM_MAIN_REGISTER_BYTES) &&
        !Overlaps((uintptr_t)Queue->Entries, Bytes, (uintptr_t)Queue->Shadow, MTK_CAM_MAIN_REGISTER_BYTES);
}

MTK_CAM_STATUS MtkCamMainBuildCq(MTK_CAM_MAIN_ENGINE Engine, const MTK_CAM_MAIN_WRITE *Writes,
    size_t Count, MTK_CAM_MAIN_CQ *Queue)
{
    uint32_t Seen[MTK_CAM_MAIN_REGISTER_BYTES / 128u] = {0};
    if (!EngineValid(Engine) || !Writes || Count == 0 || Count >= MTK_CAM_MAIN_CQ_ENTRIES ||
        !QueueStorageValid(Queue, Count + 1u))
        return MtkCamInvalid;
    if (Overlaps((uintptr_t)Writes, Count * sizeof(*Writes),
            (uintptr_t)Queue->Entries, (Count + 1u) * sizeof(*Queue->Entries)) ||
        Overlaps((uintptr_t)Writes, Count * sizeof(*Writes),
            (uintptr_t)Queue->Shadow, MTK_CAM_MAIN_REGISTER_BYTES))
        return MtkCamInvalid;
    for (size_t I = 0; I < Count; ++I) {
        uint32_t Offset = Writes[I].Offset;
        if ((Offset & 3u) || Offset >= MTK_CAM_MAIN_REGISTER_BYTES)
            return MtkCamInvalid;
        uint32_t Mask = 1u << ((Offset >> 2) & 31u);
        if (Seen[Offset >> 7] & Mask) return MtkCamInvalid;
        Seen[Offset >> 7] |= Mask;
    }

    uint32_t Bank = TargetBank(Engine);
    uint32_t Shadow = (uint32_t)(Queue->ShadowDma - Queue->Aperture);
    for (size_t I = 0; I < Count; ++I) {
        uint32_t Offset = Writes[I].Offset;
        Queue->Shadow[Offset >> 2] = Writes[I].Value;
        Queue->Entries[I] = (MTK_CAM_MAIN_CQ_ENTRY){Bank | Offset, Shadow + Offset};
    }
    Queue->Entries[Count] = (MTK_CAM_MAIN_CQ_ENTRY){CQ_END, Shadow};
    Queue->Used = Count + 1u;
    return MtkCamOk;
}

static int QueueProgramValid(MTK_CAM_MAIN_ENGINE Engine, const MTK_CAM_MAIN_CQ *Queue)
{
    if (!Queue || !QueueStorageValid(Queue, Queue->Used)) return 0;
    uint32_t Bank = TargetBank(Engine);
    uint32_t Shadow = (uint32_t)(Queue->ShadowDma - Queue->Aperture);
    for (size_t I = 0; I + 1u < Queue->Used; ++I) {
        const MTK_CAM_MAIN_CQ_ENTRY *Entry = &Queue->Entries[I];
        uint32_t Offset = Entry->Instruction & 0xffffu;
        if ((Offset & 3u) || Offset >= MTK_CAM_MAIN_REGISTER_BYTES ||
            Entry->Instruction != (Bank | Offset) || Entry->Address != Shadow + Offset)
            return 0;
    }
    const MTK_CAM_MAIN_CQ_ENTRY *End = &Queue->Entries[Queue->Used - 1u];
    return End->Instruction == CQ_END && End->Address == Shadow;
}

static MTK_CAM_STATUS ReadRegister(const MTK_CAM_MAIN_ISP *Isp, uint32_t Offset, uint32_t *Value)
{
    if (Isp->Io.Read(Isp->Io.Context, Offset, Value) || *Value == UINT32_MAX)
        return MtkCamIoError;
    return MtkCamOk;
}

static MTK_CAM_STATUS WriteRegister(const MTK_CAM_MAIN_ISP *Isp, uint32_t Offset, uint32_t Value)
{
    return Isp->Io.Write(Isp->Io.Context, Offset, Value) ? MtkCamIoError : MtkCamOk;
}

MTK_CAM_STATUS MtkCamMainInitialize(MTK_CAM_MAIN_ISP *Isp, MTK_CAM_MAIN_ENGINE Engine,
    const MTK_CAM_MAIN_IO *Io)
{
    if (!Isp || !EngineValid(Engine) || !Io || !Io->Read || !Io->Write || !Io->SyncForDevice || !Io->DelayUs)
        return MtkCamInvalid;
    *Isp = (MTK_CAM_MAIN_ISP){.Io = *Io, .Engine = Engine, .State = MtkCamMainNeedsReset};
    return MtkCamOk;
}

MTK_CAM_STATUS MtkCamMainReadInterrupt(const MTK_CAM_MAIN_ISP *Isp, MTK_CAM_MAIN_IRQ *Irq)
{
    MTK_CAM_MAIN_IRQ Report = {0};
    if (!Isp || !Isp->Io.Read || !Irq) return MtkCamInvalid;
    /* RAW, output DMA and CQ completion are separate read-to-clear
     * banks. Follow the stock ISR order and keep the sample indivisible. */
    if (ReadRegister(Isp, CAM_SIGNAL_STATUS, &Report.Signal) != MtkCamOk ||
        ReadRegister(Isp, CAM_DMA_STATUS, &Report.DmaDone) != MtkCamOk ||
        ReadRegister(Isp, CAM_CQ_STATUS, &Report.CqDone) != MtkCamOk ||
        ReadRegister(Isp, CAM_INPUT_STATUS, &Report.InputDone) != MtkCamOk ||
        ReadRegister(Isp, CAM_DROP_STATUS, &Report.Drops) != MtkCamOk ||
        ReadRegister(Isp, CAM_WARN_STATUS, &Report.Warnings) != MtkCamOk)
        return MtkCamIoError;
    *Irq = Report;
    return MtkCamOk;
}

MTK_CAM_STATUS MtkCamMainReadProgress(const MTK_CAM_MAIN_ISP *Isp, MTK_CAM_MAIN_PROGRESS *Progress)
{
    if (!Progress) return MtkCamInvalid;
    MTK_CAM_MAIN_PROGRESS Result;
    MTK_CAM_STATUS Status = MtkCamMainReadInterrupt(Isp, &Result.Interrupt);
    if (Status != MtkCamOk) return Status;
    Status = ReadRegister(Isp, CAM_IMGO_FBC_STATUS, &Result.Fbc);
    if (Status == MtkCamOk) *Progress = Result;
    return Status;
}

MTK_CAM_STATUS MtkCamMainBeginFrame(MTK_CAM_MAIN_FRAME *Frame, uint32_t Fbc)
{
    if (!Frame || (Frame->State != MtkCamMainFrameIdle && Frame->State != MtkCamMainFrameComplete) ||
        Fbc == UINT32_MAX || MtkCamFbcQueued(Fbc) ||
        MtkCamFbcReadCount(Fbc) != MtkCamFbcWriteCount(Fbc))
        return MtkCamInvalid;
    *Frame = (MTK_CAM_MAIN_FRAME){
        .State = MtkCamMainFramePending,
        .ReadBefore = MtkCamFbcReadCount(Fbc),
        .WriteBefore = MtkCamFbcWriteCount(Fbc),
        .DropsBefore = (uint8_t)(Fbc >> 25)
    };
    return MtkCamOk;
}

MTK_CAM_MAIN_FRAME_STATE MtkCamMainAdvanceFrame(MTK_CAM_MAIN_FRAME *Frame,
    const MTK_CAM_MAIN_PROGRESS *Progress)
{
    if (!Frame) return MtkCamMainFrameFault;
    if (Frame->State != MtkCamMainFramePending) return Frame->State;
    if (!Progress) return Frame->State = MtkCamMainFrameFault;
    const MTK_CAM_MAIN_IRQ *Irq = &Progress->Interrupt;
    const uint32_t Fbc = Progress->Fbc;
    uint8_t Submitted = (uint8_t)(MtkCamFbcReadCount(Fbc) - Frame->ReadBefore);
    uint8_t Retired = (uint8_t)(MtkCamFbcWriteCount(Fbc) - Frame->WriteBefore);
    const int Sof = (Irq->Signal & CAM_SIGNAL_SOF) != 0;
    const int Imgo = (Irq->DmaDone & CAM_IMGO_DONE) != 0;
    const int Pass1 = (Irq->Signal & CAM_SIGNAL_P1_DONE) != 0;

    /* Require individually attributed start and completion records.
     * A late or collapsed interrupt must not publish the previous frame.
     * FBC_CNT can lag the read/write counters, so it is only a bound
     * until the final empty observation. */
    if (Fbc == UINT32_MAX || (Fbc >> 25) != Frame->DropsBefore ||
        Submitted > 1u || Submitted < Frame->Submitted ||
        Retired > Submitted || Retired < Frame->Retired || MtkCamFbcQueued(Fbc) > Submitted ||
        (Irq->Signal & (CAM_SIGNAL_TG_ERROR | CQ0_SIGNAL_ERROR | CAM_SIGNAL_DMA_ERROR)) ||
        Irq->Drops || Irq->Warnings || Irq->CqDone || (Irq->DmaDone & ~CAM_IMGO_DONE) ||
        (Sof && Frame->Sof) || ((Imgo || Pass1 || Retired) && !Frame->Sof) ||
        (Imgo && Frame->Imgo) || (Pass1 && Frame->Pass1))
        return Frame->State = MtkCamMainFrameFault;

    Frame->Submitted = Submitted;
    Frame->Retired = Retired;
    Frame->Sof |= Sof && Submitted;
    Frame->Imgo |= Imgo;
    Frame->Pass1 |= Pass1;
    if (Frame->Imgo && Frame->Pass1 && Retired == 1u && !MtkCamFbcQueued(Fbc))
        Frame->State = MtkCamMainFrameComplete;
    return Frame->State;
}

MTK_CAM_STATUS MtkCamMainMaskInterrupts(const MTK_CAM_MAIN_ISP *Isp)
{
    if (!Isp || !Isp->Io.Write) return MtkCamInvalid;
    const uint32_t Enables[] = {
        CAM_SIGNAL_ENABLE, CAM_DMA_ENABLE, CAM_INPUT_ENABLE,
        CAM_DROP_ENABLE, CAM_WARN_ENABLE, CAM_CQ_ENABLE
    };
    MTK_CAM_STATUS Status = MtkCamOk;
    for (unsigned I = 0; I < sizeof(Enables) / sizeof(Enables[0]); ++I)
        if (WriteRegister(Isp, Enables[I], 0) != MtkCamOk) Status = MtkCamIoError;
    return Status;
}

MTK_CAM_STATUS MtkCamMainReset(MTK_CAM_MAIN_ISP *Isp)
{
    if (!Isp || !Isp->Io.Read || !Isp->Io.Write || !Isp->Io.DelayUs) return MtkCamInvalid;
    Isp->State = MtkCamMainNeedsReset;
    Isp->ImgoConfigured = 0;
    if (MtkCamMainMaskInterrupts(Isp) != MtkCamOk) return MtkCamIoError;
    if (Isp->Io.ArmInterrupt) Isp->Io.ArmInterrupt(Isp->Io.Context, 0);
    uint32_t View;
    if (ReadRegister(Isp, CAM_TG_VF_CON, &View) != MtkCamOk ||
        WriteRegister(Isp, CAM_TG_VF_CON, View & ~CAM_TG_VIEW_ENABLE) != MtkCamOk ||
        WriteRegister(Isp, CAM_SW_CTL, 0) != MtkCamOk ||
        WriteRegister(Isp, CAM_SW_CTL, CAM_RESET_REQUEST) != MtkCamOk)
        return MtkCamIoError;
    for (unsigned Wait = 0; ; Wait += CAM_WAIT_STEP_US) {
        uint32_t Control;
        if (ReadRegister(Isp, CAM_SW_CTL, &Control) != MtkCamOk) return MtkCamIoError;
        if (Control & CAM_RESET_IDLE) break;
        if (Wait >= CAM_WAIT_LIMIT_US) return MtkCamTimeout;
        Isp->Io.DelayUs(Isp->Io.Context, CAM_WAIT_STEP_US);
    }
    if (WriteRegister(Isp, CAM_SW_CTL, CAM_RESET_PULSE) != MtkCamOk ||
        WriteRegister(Isp, CAM_SW_CTL, 0) != MtkCamOk ||
        WriteRegister(Isp, CAM_DMA_EN, 0) != MtkCamOk ||
        WriteRegister(Isp, CAM_DMA2_EN, 0) != MtkCamOk)
        return MtkCamIoError;
    uint32_t Start, Mode, Dma, Dma2;
    if (ReadRegister(Isp, CAM_START_STATUS, &Start) != MtkCamOk || Start ||
        ReadRegister(Isp, CAM_DMA_EN, &Dma) != MtkCamOk || Dma ||
        ReadRegister(Isp, CAM_DMA2_EN, &Dma2) != MtkCamOk || Dma2 ||
        ReadRegister(Isp, CAM_TG_SENSOR_MODE, &Mode) != MtkCamOk ||
        WriteRegister(Isp, CAM_TG_SENSOR_MODE, Mode & ~CAM_TG_ENABLE) != MtkCamOk)
        return MtkCamIoError;
    MTK_CAM_MAIN_IRQ Irq;
    if (MtkCamMainReadInterrupt(Isp, &Irq) != MtkCamOk) return MtkCamIoError;
    Isp->State = MtkCamMainIdle;
    return MtkCamOk;
}

MTK_CAM_STATUS MtkCamMainApplyStoppedCq(MTK_CAM_MAIN_ISP *Isp, const MTK_CAM_MAIN_CQ *Queue)
{
    if (!Isp || Isp->State != MtkCamMainIdle || !QueueProgramValid(Isp->Engine, Queue))
        return MtkCamInvalid;
    uint32_t View, Start, Control;
    if (ReadRegister(Isp, CAM_TG_VF_CON, &View) != MtkCamOk ||
        ReadRegister(Isp, CAM_START_STATUS, &Start) != MtkCamOk ||
        ReadRegister(Isp, CAM_CQ0_CTL, &Control) != MtkCamOk)
        return MtkCamIoError;
    if ((View & 1u) || Start || (Control & CQ0_ENABLE)) return MtkCamInvalid;
    MTK_CAM_MAIN_IRQ Irq;
    if (MtkCamMainReadInterrupt(Isp, &Irq) != MtkCamOk ||
        Isp->Io.SyncForDevice(Isp->Io.Context, Queue->Shadow, MTK_CAM_MAIN_REGISTER_BYTES) ||
        Isp->Io.SyncForDevice(Isp->Io.Context, Queue->Entries, Queue->Used * sizeof(*Queue->Entries)))
        return MtkCamIoError;

    /* CQ thread 0 in immediate mode applies the setup registers with
     * the viewfinder closed. Preserve ownership if triggering or the
     * subsequent wait leaves device progress uncertain. */
    uint32_t Base = (uint32_t)(Queue->QueueDma - Queue->Aperture);
    uint32_t Seen;
    Isp->State = MtkCamMainCqOwned;
    if (WriteRegister(Isp, CAM_CQ0_BASE, Base) != MtkCamOk ||
        ReadRegister(Isp, CAM_CQ0_BASE, &Seen) != MtkCamOk || Seen != Base ||
        WriteRegister(Isp, CAM_CQ0_CTL, (Control & ~CQ0_MODE_MASK) | CQ0_IMMEDIATE | CQ0_ENABLE) != MtkCamOk ||
        WriteRegister(Isp, CAM_START, 1) != MtkCamOk)
        return MtkCamIoError;
    for (unsigned Wait = 0; ; Wait += CAM_WAIT_STEP_US) {
        if (MtkCamMainReadInterrupt(Isp, &Irq) != MtkCamOk ||
            (Irq.Signal & (CQ0_SIGNAL_ERROR | CAM_SIGNAL_DMA_ERROR | CAM_SIGNAL_SOF)))
            return MtkCamIoError;
        if (Irq.CqDone & CQ0_DONE) break;
        if (Wait >= CAM_WAIT_LIMIT_US) return MtkCamTimeout;
        Isp->Io.DelayUs(Isp->Io.Context, CAM_WAIT_STEP_US);
    }
    if (WriteRegister(Isp, CAM_CQ0_CTL, Control) != MtkCamOk ||
        ReadRegister(Isp, CAM_TG_VF_CON, &View) != MtkCamOk || (View & 1u))
        return MtkCamIoError;
    Isp->State = MtkCamMainConfigured;
    return MtkCamOk;
}

static MTK_CAM_STATUS WriteCheck(const MTK_CAM_MAIN_ISP *Isp, uint32_t Offset,
    uint32_t Value, uint32_t Mask)
{
    uint32_t Actual;
    if (WriteRegister(Isp, Offset, Value) != MtkCamOk ||
        ReadRegister(Isp, Offset, &Actual) != MtkCamOk || (Actual & Mask) != (Value & Mask))
        return MtkCamIoError;
    return MtkCamOk;
}

static MTK_CAM_STATUS ConfigureCqi(const MTK_CAM_MAIN_ISP *Isp)
{
    /* MT6789 belongs to isp6s_v3 and uses ISP_ConfigDMAControl's
     * non-new-MMQoS thresholds. Both CQI readers share the CQI LARB port. */
    const MTK_CAM_MAIN_WRITE Writes[] = {
        {CAM_CQI_R1_DRS, 0x802A0022u},
        {CAM_CQI_R1_CON, 0x80000040u},
        {CAM_CQI_R1_CON + 4u, 0x00200018u},
        {CAM_CQI_R1_CON + 8u, 0x00100008u},
        {CAM_CQI_R2_DRS, 0x802A0022u},
        {CAM_CQI_R2_CON, 0x80000040u},
        {CAM_CQI_R2_CON + 4u, 0x00200018u},
        {CAM_CQI_R2_CON + 8u, 0x00100008u}
    };
    for (size_t I = 0; I < sizeof(Writes) / sizeof(Writes[0]); ++I)
        if (WriteCheck(Isp, Writes[I].Offset, Writes[I].Value, UINT32_MAX) != MtkCamOk)
            return MtkCamIoError;
    return WriteCheck(Isp, CAM_DMA2_EN, CAM_DMA_CQI, CAM_DMA_CQI);
}

MTK_CAM_STATUS MtkCamMainPrepareImgo(MTK_CAM_MAIN_ISP *Isp, const MTK_CAM_MAIN_LAYOUT *Layout,
    int TwoPixels, uint8_t Bayer, MTK_CAM_MAIN_CQ *Queue,
    uint64_t Image, size_t ImageBytes, uint64_t Header, size_t HeaderBytes)
{
    if (!Isp || Isp->State != MtkCamMainIdle || !Isp->Io.ArmInterrupt ||
        (TwoPixels != 0 && TwoPixels != 1) || Bayer > 3u || !Queue)
        return MtkCamInvalid;
    /* Stock CamIOPipe selects ordinary packed Bayer10 with code 9.
     * Android's pixel ID order starts with BGGR. The packed software
     * ISP enum starts with RGGB. TG mode constants are from configReg
     * for the non-staggered two and four pixel inputs. */
    MTK_CAM_MAIN_WRITE Writes[16u + MTK_CAM_MAIN_IMGO_LAYOUT_WRITES] = {
        {CAM_SEL, 0x00072D12u}, {CAM_SEL2, 2u},
        {CAM_FMT_SEL, 0x1090u | (3u - Bayer)}, {CAM_FMT2_SEL, 9u},
        {CAM_TG_SENSOR_MODE, TwoPixels ? 0x4002u : 0x6002u},
        {CAM_TG_VF_CON, 0}, {CAM_TG_PATH, 0x8000u}, {CAM_TG_SYNC, 0x20u},
        {CAM_TG_SUB_PERIOD, 0},
        {CAM_IMGO_DRS, 0x84000400u}, {CAM_IMGO_CON, 0x80000600u},
        {CAM_IMGO_CON2, 0x03000300u}, {CAM_IMGO_CON3, 0x01800180u},
        {CAM_FH_EN, 1u}, {CAM_DMA_EN, 0}, {CAM_IMGO_FBC_CONTROL, CAM_IMGO_FBC_MODE}
    };
    MTK_CAM_STATUS Status = MtkCamMainImgoLayout(Layout, Queue->Aperture, Image, ImageBytes,
        Header, HeaderBytes, &Writes[16]);
    if (Status != MtkCamOk) return Status;
    Status = MtkCamMainBuildCq(Isp->Engine, Writes, sizeof(Writes) / sizeof(Writes[0]), Queue);
    if (Status != MtkCamOk) return Status;
    if (Overlaps(Queue->QueueDma, Queue->Used * sizeof(*Queue->Entries), Image, Layout->FrameBytes) ||
        Overlaps(Queue->QueueDma, Queue->Used * sizeof(*Queue->Entries), Header, MTK_CAM_FRAME_HEADER_BYTES) ||
        Overlaps(Queue->ShadowDma, MTK_CAM_MAIN_REGISTER_BYTES, Image, Layout->FrameBytes) ||
        Overlaps(Queue->ShadowDma, MTK_CAM_MAIN_REGISTER_BYTES, Header, MTK_CAM_FRAME_HEADER_BYTES))
        return MtkCamInvalid;

    Status = ConfigureCqi(Isp);
    if (Status != MtkCamOk) return Status;
    Status = MtkCamMainApplyStoppedCq(Isp, Queue);
    if (Status != MtkCamOk) return Status;
    for (size_t I = 0; I < sizeof(Writes) / sizeof(Writes[0]); ++I) {
        uint32_t Actual;
        if (ReadRegister(Isp, Writes[I].Offset, &Actual) != MtkCamOk || Actual != Writes[I].Value)
            return MtkCamIoError;
    }
    uint32_t Counters;
    if (WriteCheck(Isp, CAM_DMA2_EN, 0, CAM_DMA_CQI) != MtkCamOk ||
        WriteRegister(Isp, CAM_IMGO_FBC_CONTROL, CAM_IMGO_FBC_MODE | CAM_IMGO_FBC_RESET) != MtkCamOk ||
        WriteCheck(Isp, CAM_IMGO_FBC_CONTROL, CAM_IMGO_FBC_MODE | CAM_IMGO_FBC_ENABLE,
                   CAM_IMGO_FBC_MODE | CAM_IMGO_FBC_ENABLE) != MtkCamOk ||
        ReadRegister(Isp, CAM_IMGO_FBC_STATUS, &Counters) != MtkCamOk || Counters ||
        WriteCheck(Isp, CAM_DMA_EN, CAM_DMA_IMGO, CAM_DMA_IMGO) != MtkCamOk)
        return MtkCamIoError;
    Isp->Layout = *Layout;
    Isp->ImgoConfigured = 1;
    return MtkCamOk;
}

MTK_CAM_STATUS MtkCamMainQueueImgo(MTK_CAM_MAIN_ISP *Isp, MTK_CAM_MAIN_FRAME *Frame,
    uint64_t Image, size_t ImageBytes, uint64_t Header, size_t HeaderBytes)
{
    if (!Isp || !Isp->ImgoConfigured || (Isp->State != MtkCamMainConfigured &&
        Isp->State != MtkCamMainRunning)) return MtkCamInvalid;
    MTK_CAM_MAIN_WRITE Writes[MTK_CAM_MAIN_IMGO_LAYOUT_WRITES];
    MTK_CAM_STATUS Status = MtkCamMainImgoLayout(&Isp->Layout, MTK_CAM_MAIN_APERTURE,
        Image, ImageBytes, Header, HeaderBytes, Writes);
    if (Status != MtkCamOk) return Status;
    uint32_t Control, Fbc;
    if (ReadRegister(Isp, CAM_IMGO_FBC_CONTROL, &Control) != MtkCamOk ||
        !(Control & CAM_IMGO_FBC_ENABLE) ||
        ReadRegister(Isp, CAM_IMGO_FBC_STATUS, &Fbc) != MtkCamOk)
        return MtkCamIoError;
    Status = MtkCamMainBeginFrame(Frame, Fbc);
    if (Status != MtkCamOk) return Status;
    if (WriteCheck(Isp, CAM_IMGO_OFFSET, 0, UINT32_MAX) != MtkCamOk ||
        WriteCheck(Isp, CAM_IMGO_BASE, Writes[2].Value, UINT32_MAX) != MtkCamOk ||
        WriteCheck(Isp, CAM_IMGO_HEADER_BASE, Writes[7].Value, UINT32_MAX) != MtkCamOk ||
        WriteRegister(Isp, CAM_FBC_RCNT_INC, CAM_DMA_IMGO) != MtkCamOk) {
        Frame->State = MtkCamMainFrameFault;
        return MtkCamIoError;
    }
    return MtkCamOk;
}

MTK_CAM_STATUS MtkCamMainEnableImgo(MTK_CAM_MAIN_ISP *Isp, const MTK_CAM_MAIN_FRAME *Frame)
{
    if (!Isp || !Isp->ImgoConfigured || Isp->State != MtkCamMainConfigured ||
        !Frame || Frame->State != MtkCamMainFramePending || !Isp->Io.ArmInterrupt)
        return MtkCamInvalid;
    const uint32_t Signals = CAM_SIGNAL_SOF | CAM_SIGNAL_P1_DONE | CAM_SIGNAL_TG_ERROR |
        CAM_SIGNAL_DMA_ERROR | CQ0_SIGNAL_ERROR;
    uint32_t Mode, View;
    MTK_CAM_MAIN_IRQ Irq;
    if (MtkCamMainReadInterrupt(Isp, &Irq) != MtkCamOk ||
        ReadRegister(Isp, CAM_TG_SENSOR_MODE, &Mode) != MtkCamOk || (Mode & CAM_TG_ENABLE) ||
        ReadRegister(Isp, CAM_TG_VF_CON, &View) != MtkCamOk || (View & CAM_TG_VIEW_ENABLE) ||
        WriteCheck(Isp, CAM_SIGNAL_ENABLE, Signals, Signals) != MtkCamOk ||
        WriteCheck(Isp, CAM_DMA_ENABLE, CAM_IMGO_DONE, CAM_IMGO_DONE) != MtkCamOk ||
        WriteCheck(Isp, CAM_DROP_ENABLE, 1, 1) != MtkCamOk ||
        WriteCheck(Isp, CAM_WARN_ENABLE, 1, 1) != MtkCamOk ||
        WriteCheck(Isp, CAM_TG_SENSOR_MODE, Mode | CAM_TG_ENABLE, CAM_TG_ENABLE) != MtkCamOk)
        return MtkCamIoError;
    Isp->State = MtkCamMainRunning;
    Isp->Io.ArmInterrupt(Isp->Io.Context, 1);
    return WriteCheck(Isp, CAM_TG_VF_CON, View | CAM_TG_VIEW_ENABLE, CAM_TG_VIEW_ENABLE);
}
