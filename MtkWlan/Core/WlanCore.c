/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Station core lifecycle: Init, Start (stock wlanAdapterStart order), Stop
 * (stock halHifPowerOffWifi then firmware own), interrupt service and the
 * periodic tick.
 */
#include "WlanInternal.h"

size_t MtkWlanCoreBytes(void)
{
    return sizeof(MTK_WLAN_CORE);
}

uint32_t MtkWlanCoreDmaBytes(void)
{
    return WlanLayout(NULL);
}

static void CaptureFwdlFailure(MTK_WLAN_CORE *Core, uint32_t Stage,
                               MTK_WLAN_STATUS Status, uint32_t Detail)
{
    MTK_WLAN_FWDL_DIAG *Diag = &Core->FwdlDiag;
    const WLAN_RING *Tx = &Core->Rings[WlanRingTxFwdl];
    const WLAN_RING *Rx = &Core->Rings[WlanRingRxEvent];
    uint32_t RxNext = Rx->Cpu + 1U == Rx->Count ? 0U : Rx->Cpu + 1U;

    memset(Diag, 0, sizeof(*Diag));
    Diag->Magic = MTK_WLAN_FWDL_DIAG_MAGIC;
    Diag->Version = MTK_WLAN_FWDL_DIAG_VERSION;
    Diag->Bytes = (uint16_t)sizeof(*Diag);
    Diag->Valid = 1U;
    Diag->Stage = Stage;
    Diag->Status = (uint32_t)Status;
    Diag->Detail = Detail;
    Diag->GloCfg = WlanRead(Core, WLAN_REG_GLO_CFG);
    Diag->IntSta = WlanRead(Core, WLAN_REG_INT_STA);
    Diag->IntMsk = WlanRead(Core, WLAN_REG_INT_MSK);
    Diag->DmaRunning = Core->DmaRunning ? 1U : 0U;
    Diag->DriverOwn = Core->DriverOwn ? 1U : 0U;
    Diag->InterruptOn = Core->InterruptOn ? 1U : 0U;
    Diag->CapturedUs = WlanNow(Core);

    Diag->TxBase = WlanRead(Core, Tx->Register + WLAN_RING_BASE);
    Diag->TxCount = WlanRead(Core, Tx->Register + WLAN_RING_CNT);
    Diag->TxCidx = WlanRead(Core, Tx->Register + WLAN_RING_CIDX);
    Diag->TxDidx = WlanRead(Core, Tx->Register + WLAN_RING_DIDX);
    Diag->TxCpu = Tx->Cpu;
    Diag->TxRetire = Tx->Retire;
    if (Tx->Count != 0 && Tx->Retire < Tx->Count && Tx->Retire != Tx->Cpu) {
        const uint32_t Desc = Tx->DescOffset + Tx->Retire * WLAN_DESC_BYTES;
        WlanBarrier(Core);
        Diag->TxDescValid = 1U;
        Diag->TxDescIndex = Tx->Retire;
        Diag->TxDescControl = WlanDmaGet32(Core, Desc + 4U);
    }

    Diag->RxBase = WlanRead(Core, Rx->Register + WLAN_RING_BASE);
    Diag->RxCount = WlanRead(Core, Rx->Register + WLAN_RING_CNT);
    Diag->RxCidx = WlanRead(Core, Rx->Register + WLAN_RING_CIDX);
    Diag->RxDidx = WlanRead(Core, Rx->Register + WLAN_RING_DIDX);
    Diag->RxCpu = Rx->Cpu;
    Diag->RxNext = RxNext;
    if (Rx->Count != 0 && RxNext < Rx->Count) {
        const uint32_t Desc = Rx->DescOffset + RxNext * WLAN_DESC_BYTES;
        WlanBarrier(Core);
        Diag->RxDescValid = 1U;
        Diag->RxDescIndex = RxNext;
        /* One aligned, uncached status-word read; the descriptor remains DMA-owned. */
        Diag->RxDescControl = WlanDmaGet32(Core, Desc + 4U);
    }
}

MTK_WLAN_STATUS MtkWlanCoreInit(MTK_WLAN_CORE *Core, const MTK_WLAN_PLATFORM *Platform,
                                const MTK_WLAN_EVENTS *Events, const MTK_WLAN_DMA_REGION *Dma)
{
    if (!Core || !Platform || !Events || !Dma || ((uintptr_t)Core & 7))
        return MtkWlanInvalid;
    if (!Platform->Read32 || !Platform->Write32 || !Platform->Barrier || !Platform->StallUs ||
        !Platform->NowUs || !Platform->EmiWrite || !Platform->SetInterrupt)
        return MtkWlanInvalid;
    if (!Events->BssReport || !Events->ScanComplete || !Events->AuthenticationReceived ||
        !Events->AssociationComplete || !Events->Disconnected || !Events->Receive ||
        !Events->ReceiveFull || !Events->TransmitComplete || !Events->LinkQuality || !Events->Fault)
        return MtkWlanInvalid;
    /* Descriptors carry 32-bit base registers (extension 0) and the rings
     * are 4 KiB aligned inside the region. */
    if (!Dma->Va || ((uintptr_t)Dma->Va & 0xfff) || (Dma->Bus & 0xfff) ||
        Dma->Bytes < WlanLayout(NULL) || Dma->Bus + Dma->Bytes > (UINT64_C(1) << 32))
        return MtkWlanInvalid;
    memset(Core, 0, sizeof(*Core));
    Core->Platform = *Platform;
    Core->Events = *Events;
    Core->Dma = *Dma;
    /* halInitMsduTokenInfo, represented by a bounded free-index stack. */
    for (uint8_t Index = 0; Index < WLAN_TOKENS; ++Index)
        Core->TokenStack[Index] = Index;
    (void)WlanLayout(Core);
    Core->PowerMode = MtkWlanPowerSaveFast;     /* stock's normal mode */
    Core->Initialized = true;
    return MtkWlanOk;
}

static void Fail(uint32_t *Stage, uint32_t Value)
{
    if (Stage)
        *Stage = Value;
}


MTK_WLAN_STATUS MtkWlanCoreStart(MTK_WLAN_CORE *Core, uint32_t Adie,
                                 const uint8_t *RamImage, size_t RamBytes,
                                 MTK_WLAN_CAPABILITIES *Capabilities, uint32_t *Stage,
                                 uint32_t *DetailOut)
{
    WLAN_FW_PLAN Plan;
    uint32_t Detail = 0, At = MtkWlanStageFirmwarePlan;
    MTK_WLAN_STATUS Status;
    Fail(Stage, MtkWlanStageNone);
    if (DetailOut)
        *DetailOut = 0;
    if (!Core || !Core->Initialized || !RamImage || !Capabilities)
        return MtkWlanInvalid;
    memset(&Core->FwdlDiag, 0, sizeof(Core->FwdlDiag));
    if (Core->Started || Core->Touched)
        return MtkWlanBusy;
    if (Adie != 0x6631 && Adie != 0x6635) {
        Fail(Stage, MtkWlanStageFirmwarePlan);
        return MtkWlanUnsupported;
    }
    /* The whole image, EMI routing included, is checked before any
     * hardware access or EmiWrite. */
    Status = WlanFirmwarePlan(RamImage, RamBytes, Core->Platform.EmiOffset,
                              Core->Platform.EmiBytes, &Plan);
    if (Status != MtkWlanOk) {
        Fail(Stage, MtkWlanStageFirmwarePlan);
        return Status;
    }
    Core->Touched = true;
    Core->InStart = true;
    Core->ResetRequested = false;

    At = MtkWlanStageDriverOwn;
    /* wlanAdapterStart resets the chip when the driver own or the firmware
     * download fails. */
    Status = WlanDriverOwn(Core);
    if (Status == MtkWlanOk) {
        At = MtkWlanStageDmaInit;
        Status = WlanDmaInit(Core);
    } else {
        Core->ResetRequested = true;
    }
    if (Status == MtkWlanOk) {
        Status = WlanFirmwareDownload(Core, RamImage, &Plan, &At, &Detail);
        Core->ResetRequested |= Status != MtkWlanOk;
    }
    if (Status == MtkWlanOk) {
        Core->FirmwareRunning = true;
        // cnmBssInit starts each new BSS in CAM. A prior firmware session
        // may have left our cached applied mode in power save.
        Core->AppliedPowerMode = MtkWlanPowerActive;
        At = MtkWlanStageCapability;
        memset(&Core->Caps, 0, sizeof(Core->Caps));
        memcpy(Core->Caps.FirmwareBuild, Plan.Build, sizeof(Plan.Build));
        Status = WlanQueryCapability(Core);
    }
    if (Status == MtkWlanOk) {
        At = MtkWlanStageConfiguration;
        Status = WlanDefaultConfiguration(Core);
    }
    if (Status == MtkWlanOk) {
        At = MtkWlanStageRunning;
        Status = Core->Platform.SetInterrupt(Core->Platform.Context, true);
        if (Status == MtkWlanOk)
            Core->InterruptOn = true;
        else if (Status != MtkWlanRemoved)
            Status = MtkWlanDeviceError;
    }
    Core->InStart = false;
    if (Status != MtkWlanOk) {
        Fail(Stage, At);
        if (DetailOut)
            *DetailOut = Detail;
        if (At == MtkWlanStageFirmwareDownload) {
            CaptureFwdlFailure(Core, At, Status, Detail);
            if (Core->Platform.FwdlFailureDiag)
                Core->Platform.FwdlFailureDiag(Core->Platform.Context, &Core->FwdlDiag);
        }
        (void)MtkWlanCoreStop(Core);
        return Status;
    }
    Core->Started = true;
    Core->RadioOn = true;
    *Capabilities = Core->Caps;
    if (DetailOut)
        *DetailOut = Detail;
    Fail(Stage, MtkWlanStageRunning);
    return MtkWlanOk;
}

MTK_WLAN_STATUS MtkWlanCoreAcquire(MTK_WLAN_CORE *Core)
{
    if (!Core || !Core->Initialized)
        return MtkWlanInvalid;
    if (!Core->Started || Core->Faulted)
        return MtkWlanNotReady;
    if (Core->DriverOwn)
        return MtkWlanOk;
    const MTK_WLAN_STATUS Status = WlanDriverOwn(Core);
    if (Status != MtkWlanOk)
        WlanFault(Core, Status, MtkWlanStageRunning, WLAN_REG_LPCTL);
    return Status;
}

MTK_WLAN_STATUS MtkWlanCoreRelease(MTK_WLAN_CORE *Core)
{
    static const unsigned RxRings[] = {WlanRingRxData, WlanRingRxEvent};
    if (!Core || !Core->Initialized)
        return MtkWlanInvalid;
    if (!Core->Started || Core->Faulted || !Core->DriverOwn)
        return Core->Faulted ? MtkWlanDeviceError : MtkWlanOk;

    /* Match stock halSetFWOwn: do not hand ownership over while an RX
     * descriptor has completed and still needs host service. */
    for (unsigned Index = 0; Index < sizeof(RxRings) / sizeof(RxRings[0]); ++Index) {
        const WLAN_RING *Ring = &Core->Rings[RxRings[Index]];
        const uint32_t Didx = WlanRead(Core, Ring->Register + WLAN_RING_DIDX);
        if (Didx == UINT32_MAX || Didx >= Ring->Count) {
            WlanFault(Core, MtkWlanDeviceError, MtkWlanStageRunning,
                      Ring->Register + WLAN_RING_DIDX);
            return MtkWlanDeviceError;
        }
        const uint32_t Next = Ring->Cpu + 1U == Ring->Count ? 0U : Ring->Cpu + 1U;
        if (Next != Didx)
            return MtkWlanPending;
    }
    WlanFirmwareOwn(Core);
    return MtkWlanOk;
}

bool MtkWlanCoreDmaQuiesced(const MTK_WLAN_CORE *Core)
{
    return Core && Core->Initialized && !Core->DmaRunning;
}

bool MtkWlanCoreResetRequested(const MTK_WLAN_CORE *Core)
{
    return Core && Core->ResetRequested;
}

MTK_WLAN_STATUS MtkWlanCoreStop(MTK_WLAN_CORE *Core)
{
    uint32_t Detail = 0;
    MTK_WLAN_STATUS Result = MtkWlanOk;
    if (!Core || !Core->Initialized)
        return MtkWlanInvalid;
    if (!Core->Touched)
        return MtkWlanOk;
    /* If an explicit runtime handoff occurred, reclaim ownership before
     * touching the device. On timeout, finish software requests and disconnect
     * CONN, then let the lease owner reset the still-running device. */
    if (!Core->DriverOwn && (Core->DmaRunning || Core->FirmwareRunning || Core->InterruptOn)) {
        const MTK_WLAN_STATUS Own = WlanDriverOwn(Core);
        if (Own != MtkWlanOk) {
            WlanFault(Core, Own, MtkWlanStageRunning, WLAN_REG_LPCTL);
            WlanMlmeStop(Core);
            WlanDataStop(Core);
            WlanCommandFlush(Core);
            (void)Core->Platform.SetInterrupt(Core->Platform.Context, false);
            Core->Started = false;
            Core->Touched = Core->DmaRunning;
            Core->InStart = false;
            return Own;
        }
    }
    /* Complete everything the front end still waits for. */
    WlanMlmeStop(Core);
    WlanDataStop(Core);
    WlanCommandFlush(Core);
    if (Core->InterruptOn) {
        /* Mask at the device first, so GSIV 441 is low when the CONN owner
         * disconnects it. That fails once the lease was revoked; the owner
         * disconnected the line before the revoke then. */
        WlanArmInterrupt(Core, false);
        (void)Core->Platform.SetInterrupt(Core->Platform.Context, false);
        Core->InterruptOn = false;
    }
    if (Core->DriverOwn || WlanIsDriverOwn(Core)) {
        Core->DriverOwn = true;
        /* halHifPowerOffWifi: power-off command, interrupts masked, wait
         * for the ready bits to drop; then the PDMA goes down and the
         * firmware gets the own back (halSetFWOwn). */
        if (Core->FirmwareRunning && Core->DmaRunning && WlanFirmwareReady(Core))
            Result = WlanPowerOffFirmware(Core, &Detail);
        if (Result != MtkWlanOk)
            Core->ResetRequested = true;
        if (!WlanDmaDisable(Core) && Result == MtkWlanOk)
            Result = MtkWlanDeviceError;
        if (!Core->DmaRunning)
            WlanFirmwareOwn(Core);
    }
    if (Core->DmaRunning && Result == MtkWlanOk)
        Result = MtkWlanDeviceError;
    Core->FirmwareRunning = false;
    Core->Started = false;
    Core->Touched = Core->DmaRunning;
    Core->Faulted = false;
    Core->InStart = false;
    return Result;
}

void WlanFault(MTK_WLAN_CORE *Core, MTK_WLAN_STATUS Status, uint32_t Stage, uint32_t Detail)
{
    if (Core->Faulted)
        return;
    Core->Faulted = true;
    Core->ResetRequested = true;
    Core->Events.Fault(Core->Events.Context, Status, Stage, Detail);
}

/* The CONN owner's ISR left WPDMA_INT_MSK clear. Like stock nicProcessIST
 * then halEnableInterrupt, clear the sources first and re-arm last; a fault
 * leaves GSIV 441 masked until the stop disconnects it. */
MTK_WLAN_STATUS MtkWlanCoreService(MTK_WLAN_CORE *Core, uint32_t InterruptStatus)
{
    if (!Core || !Core->Started)
        return MtkWlanNotReady;
    if (Core->Faulted)
        return MtkWlanDeviceError;
    if (InterruptStatus & WLAN_INT_MCU2HOST_SW) {
        /* nicProcessSoftwareInterrupt: firmware error report (SER). */
        const uint32_t Software = WlanRead(Core, WLAN_REG_MCU2HOST_SW_STA);
        if (Software & WLAN_SW_INT_ERROR_MASK) {
            WlanWrite(Core, WLAN_REG_MCU2HOST_SW_STA, Software & WLAN_SW_INT_ERROR_MASK);
            WlanFault(Core, MtkWlanDeviceError, MtkWlanStageRunning, Software);
            return MtkWlanDeviceError;
        }
        WlanWrite(Core, WLAN_REG_MCU2HOST_SW_STA, Software);
    }
    /* Every pass drains both RX rings and reclaims every TX ring: the
     * interrupt bits only say that something happened. */
    MTK_WLAN_STATUS Status = WlanServiceRings(Core);
    if (Status != MtkWlanOk) {
        WlanFault(Core, Status, MtkWlanStageRunning, InterruptStatus);
        return Status;
    }
    /* Anything that completed after the ring pass is still latched in
     * WPDMA_INT_STA and raises the line again here. */
    if (!Core->Faulted && Core->InterruptOn && Core->DmaRunning)
        WlanArmInterrupt(Core, true);
    return MtkWlanOk;
}

static void IncludeTickDeadline(uint64_t *Next, uint64_t Candidate)
{
    if (Candidate && (!*Next || Candidate < *Next))
        *Next = Candidate;
}

/* Do not wake the host on a fixed 100 ms cadence when the connected station
 * has no work. All retained timeouts are explicit here. WFDMA completions
 * remain interrupt-driven. A ring whose DONE bit arrived without an IRQ is
 * rechecked within one normal tick period. */
uint64_t MtkWlanCoreNextTickDueUs(MTK_WLAN_CORE *Core)
{
    if (!Core || !Core->Started || Core->Faulted)
        return 0;

    const uint64_t Now = WlanNow(Core);
    uint64_t Next = 0;
    for (unsigned Index = 0; Index < WLAN_PENDING; ++Index) {
        const WLAN_PENDING_CMD *Slot = &Core->Pending[Index];
        if (Slot->Busy)
            IncludeTickDeadline(&Next, Slot->DeadlineUs ? Slot->DeadlineUs : Now);
    }
    if (Core->Scanning)
        IncludeTickDeadline(&Next, Core->ScanDeadlineUs ? Core->ScanDeadlineUs : Now);
    IncludeTickDeadline(&Next, Core->JoinDeadlineUs);
    IncludeTickDeadline(&Next, Core->LinkDeadlineUs);
    if (Core->SaQueries)
        IncludeTickDeadline(&Next, Core->SaQueryDueUs ? Core->SaQueryDueUs : Now);
    if (Core->Link == WlanLinkConnected && Core->PortOpen)
        IncludeTickDeadline(&Next, Core->QualityDueUs ? Core->QualityDueUs : Now);
    for (unsigned Tid = 0; Tid < WLAN_RX_BA_TIDS; ++Tid) {
        const WLAN_RX_BA *Ba = &Core->RxBa[Tid];
        if (Ba->Active)
            IncludeTickDeadline(&Next, Ba->GapDeadlineUs);
    }
    if (Core->Rings[WlanRingRxEvent].LateUs || Core->Rings[WlanRingRxData].LateUs)
        IncludeTickDeadline(&Next, Now + UINT64_C(100000));

    return Next;
}

void MtkWlanCoreTick(MTK_WLAN_CORE *Core)
{
    if (!Core || !Core->Started || Core->Faulted)
        return;
    /* No interrupt follows a DONE bit that came late. */
    const WLAN_RING *Late = &Core->Rings[Core->Rings[WlanRingRxEvent].LateUs ? WlanRingRxEvent : WlanRingRxData];
    if (Late->LateUs) {
        const MTK_WLAN_STATUS Status = WlanServiceRings(Core);
        if (Status != MtkWlanOk)
            WlanFault(Core, Status, MtkWlanStageRunning, Late->Register);
    }
    const uint64_t Now = WlanNow(Core);
    if (!Core->Faulted)
        WlanCommandTick(Core, Now);
    if (!Core->Faulted)
        WlanRxBaDrain(Core, Now);
    if (!Core->Faulted)
        WlanMlmeTick(Core, Now);
}
