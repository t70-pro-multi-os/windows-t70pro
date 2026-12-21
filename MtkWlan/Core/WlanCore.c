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
        !Events->TransmitComplete || !Events->LinkQuality || !Events->Fault)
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
    (void)WlanLayout(Core);
    Core->PowerMode = MtkWlanPowerActive;
    Core->Initialized = true;
    return MtkWlanOk;
}

static void Fail(uint32_t *Stage, uint32_t Value)
{
    if (Stage)
        *Stage = Value;
}

/* Firmware already running (a previous driver instance, or a Stop that
 * could not power it off): stock wlanDownloadFW turns it off with
 * wlanPowerOffWifi and re-initialises the HIF before the download. */
static MTK_WLAN_STATUS PowerOffRunning(MTK_WLAN_CORE *Core)
{
    uint32_t Detail = 0;
    MTK_WLAN_STATUS Status = WlanPowerOffFirmware(Core, &Detail);
    if (Status != MtkWlanOk)
        return Status;
    Status = WlanDriverOwn(Core);
    if (Status != MtkWlanOk)
        return Status;
    return WlanDmaInit(Core);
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
    Core->Adie = Adie;
    Core->Touched = true;
    Core->InStart = true;

    At = MtkWlanStageDriverOwn;
    Status = WlanDriverOwn(Core);
    if (Status == MtkWlanOk) {
        At = MtkWlanStageDmaInit;
        Status = WlanDmaInit(Core);
    }
    if (Status == MtkWlanOk && WlanFirmwareReady(Core)) {
        At = MtkWlanStageFirmwareDownload;
        Core->FirmwareRunning = true;
        Status = PowerOffRunning(Core);
    }
    if (Status == MtkWlanOk)
        Status = WlanFirmwareDownload(Core, RamImage, &Plan, &At, &Detail);
    if (Status == MtkWlanOk) {
        Core->FirmwareRunning = true;
        At = MtkWlanStageCapability;
        memset(&Core->Caps, 0, sizeof(Core->Caps));
        memcpy(Core->Caps.FirmwareBuild, Plan.Build, sizeof(Plan.Build));
        Status = WlanQueryCapability(Core, &Core->Caps);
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

bool MtkWlanCoreDmaQuiesced(const MTK_WLAN_CORE *Core)
{
    return Core && Core->Initialized && !Core->DmaRunning;
}

MTK_WLAN_STATUS MtkWlanCoreStop(MTK_WLAN_CORE *Core)
{
    uint32_t Detail = 0;
    MTK_WLAN_STATUS Result = MtkWlanOk;
    if (!Core || !Core->Initialized)
        return MtkWlanInvalid;
    if (!Core->Touched)
        return MtkWlanOk;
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
        if (!WlanDmaDisable(Core, true, true) && Result == MtkWlanOk)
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

void MtkWlanCoreTick(MTK_WLAN_CORE *Core)
{
    if (!Core || !Core->Started || Core->Faulted)
        return;
    const uint64_t Now = WlanNow(Core);
    WlanCommandTick(Core, Now);
    if (!Core->Faulted)
        WlanMlmeTick(Core, Now);
}
