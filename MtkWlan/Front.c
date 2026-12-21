/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Front.h"

#define ATTEMPT_MARK 0x100U

static void Zero(void *Data, size_t Bytes)
{
    volatile uint8_t *P = Data;
    for (size_t Index = 0; Index < Bytes; ++Index) {
        P[Index] = 0;
    }
}

static void Copy(void *Out, const void *In, size_t Bytes)
{
    uint8_t *O = Out;
    const uint8_t *I = In;
    for (size_t Index = 0; Index < Bytes; ++Index) {
        O[Index] = I[Index];
    }
}

static int32_t CoreStatus(MTK_WLAN_STATUS Status)
{
    switch (Status) {
    case MtkWlanOk:
    case MtkWlanPending:
        return FRONT_STATUS_SUCCESS;
    case MtkWlanInvalid:
        return FRONT_STATUS_INVALID_PARAMETER;
    case MtkWlanBusy:
        return FRONT_STATUS_DEVICE_BUSY;
    case MtkWlanNoResources:
        return FRONT_STATUS_INSUFFICIENT_RESOURCES;
    case MtkWlanTimeout:
        return FRONT_STATUS_IO_TIMEOUT;
    case MtkWlanUnsupported:
        return FRONT_STATUS_NOT_SUPPORTED;
    case MtkWlanNotReady:
        return FRONT_STATUS_DEVICE_NOT_READY;
    case MtkWlanRemoved:
        return FRONT_STATUS_DEVICE_REMOVED;
    default:
        return FRONT_STATUS_IO_DEVICE_ERROR;
    }
}

/* ---- Start attempt marker (same convention as MtkBtif) ------------------ */

static void Mark(FRONT *Front, uint32_t Stage)
{
    Front->Stage = Stage;
    if (Front->Attempt) {
        Front->Os->MarkerWrite(Front->Os->Context, ATTEMPT_MARK | Stage);
    }
}

static void AttemptOpen(FRONT *Front, uint32_t Stage)
{
    Front->Attempt = true;
    Mark(Front, Stage);
}

/* Record how the attempt ended, then delete its marker. A failure records
 * the stage it failed in; Done records a completed start. */
static void AttemptClose(FRONT *Front, int32_t Status, uint32_t Detail, bool Done)
{
    if (!Front->Attempt) {
        return;
    }
    if (Status != FRONT_STATUS_SUCCESS) {
        Front->Os->RecordStart(Front->Os->Context, Front->Stage, Status, Detail);
    } else if (Done) {
        Front->Os->RecordStart(Front->Os->Context, MtkWlanFrontStarted, Status, Detail);
    }
    Front->Attempt = false;
    Front->Os->MarkerDelete(Front->Os->Context);
}

/* ---- Addresses ---------------------------------------------------------- */

bool FrontAddressUsable(const uint8_t Address[MTK_WLAN_ETH_ALEN])
{
    uint8_t Any = 0;
    for (uint32_t Index = 0; Index < MTK_WLAN_ETH_ALEN; ++Index) {
        Any |= Address[Index];
    }
    return Any != 0 && !(Address[0] & 0x01U);
}

void FrontMakeLocalAddress(uint8_t Address[MTK_WLAN_ETH_ALEN])
{
    Address[0] = (uint8_t)((Address[0] & 0xfcU) | 0x02U);
    uint8_t Rest = 0;
    for (uint32_t Index = 1; Index < MTK_WLAN_ETH_ALEN; ++Index) {
        Rest |= Address[Index];
    }
    if (!Rest) {
        Address[MTK_WLAN_ETH_ALEN - 1] = 1;
    }
}

static void ChooseAddress(FRONT *Front)
{
    if (Front->AddressValid) {
        return;
    }
    const FRONT_OS *Os = Front->Os;
    if (Front->CapsValid && FrontAddressUsable(Front->Caps.PermanentAddress)) {
        Copy(Front->Address, Front->Caps.PermanentAddress, MTK_WLAN_ETH_ALEN);
    } else if (!Os->AddressLoad(Os->Context, Front->Address) || !FrontAddressUsable(Front->Address) ||
               (Front->Address[0] & 0x03U) != 0x02U) {
        /* No firmware address: one locally administered address, stored in
         * the device key so it stays the same across boots. */
        Os->Random(Os->Context, Front->Address, MTK_WLAN_ETH_ALEN);
        FrontMakeLocalAddress(Front->Address);
        Os->AddressStore(Os->Context, Front->Address);
    }
    Front->AddressValid = true;
}

void FrontAdapterAddress(FRONT *Front, uint8_t Address[MTK_WLAN_ETH_ALEN])
{
    ChooseAddress(Front);
    Front->AddressFixed = true;
    Copy(Address, Front->Address, MTK_WLAN_ETH_ALEN);
}

/* ---- Life cycle ----------------------------------------------------------- */

void FrontInit(FRONT *Front, const FRONT_OS *Os, MTK_WLAN_CORE *Core,
               const MTK_WLAN_PLATFORM *Platform, const STATION_OS *StationOs)
{
    Zero(Front, sizeof(*Front));
    Front->Os = Os;
    Front->Core = Core;
    Front->Platform = Platform;
    Front->DmaQuiesced = true;
    Front->Diag.InterfaceStatus = (uint32_t)FRONT_STATUS_DEVICE_NOT_READY;
    Front->Diag.LeaseStatus = (uint32_t)FRONT_STATUS_DEVICE_NOT_READY;
    StationInit(&Front->Station, StationOs, &Front->Diag);
}

bool FrontRunning(const FRONT *Front)
{
    return Front->Running && !StationFaulted(&Front->Station);
}

int32_t FrontPrepare(FRONT *Front)
{
    const FRONT_OS *Os = Front->Os;
    uint32_t Previous = 0, Detail = 0;
    if (Os->MarkerRead(Os->Context, &Previous) && Previous != 0) {
        /* Preserve the previous attempt for diagnostics and start a new
         * attempt. A marker can survive an ordinary reset or power loss. */
        Os->RecordStart(Os->Context, MtkWlanFrontInterrupted, FRONT_STATUS_REQUEST_ABORTED, Previous);
    }
    AttemptOpen(Front, MtkWlanFrontProvider);
    int32_t Status = Front->Prepared || !Front->DmaQuiesced ?
        FRONT_STATUS_INVALID_DEVICE_STATE : Os->OpenProvider(Os->Context);
    if (Status == FRONT_STATUS_SUCCESS) {
        Mark(Front, MtkWlanFrontInterface);
        Status = Os->QueryInterface(Os->Context);
        Front->Diag.InterfaceStatus = (uint32_t)Status;
        if (Status != FRONT_STATUS_SUCCESS) {
            /* "CONN WLAN interface missing": WCN0 runs a driver without
             * the WLAN lease. Detail keeps the query status. */
            Detail = (uint32_t)Status;
            Status = FRONT_STATUS_DEVICE_NOT_READY;
        }
    }
    if (Status == FRONT_STATUS_SUCCESS) {
        Mark(Front, MtkWlanFrontDma);
        Detail = MtkWlanCoreDmaBytes();
        Status = Os->CreateDma(Os->Context, Detail, &Front->Dma);
        if (Status == FRONT_STATUS_SUCCESS && (!Front->Dma.Va || Front->Dma.Bytes < Detail ||
                                               Front->Dma.Bus + Front->Dma.Bytes > 0x100000000ULL)) {
            Status = FRONT_STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    Front->Prepared = Status == FRONT_STATUS_SUCCESS;
    AttemptClose(Front, Status, Detail, false);
    return Status;
}

/* Gate every DISPATCH caller off the core, abort the station's work, then
 * stop the core at PASSIVE with no other core call in progress. */
static int32_t StopCore(FRONT *Front, bool RegistersAccessible)
{
    const FRONT_OS *Os = Front->Os;
    Os->LockCore(Os->Context);
    Front->Running = false;
    StationStopped(&Front->Station);
    Os->UnlockCore(Os->Context);
    if (!Front->CoreInitialized || !RegistersAccessible) {
        return Front->DmaQuiesced ? FRONT_STATUS_SUCCESS : FRONT_STATUS_DEVICE_NOT_READY;
    }
    MTK_WLAN_STATUS Status = MtkWlanCoreStop(Front->Core);
    Front->DmaQuiesced = MtkWlanCoreDmaQuiesced(Front->Core);
    if (Front->DmaQuiesced) {
        Front->CoreInitialized = false;
    }
    return CoreStatus(Status);
}

static void EndLease(FRONT *Front, bool FirmwareReset)
{
    if (Front->Leased) {
        Front->Os->ReleaseLease(Front->Os->Context, Front->DmaQuiesced, FirmwareReset);
        Front->Leased = false;
        Front->CoreInitialized = false;
        Front->Revoked = false;
    }
}

int32_t FrontD0Entry(FRONT *Front)
{
    const FRONT_OS *Os = Front->Os;
    uint32_t Detail = 0, Adie = 0;
    const uint8_t *Image = NULL;
    size_t ImageBytes = 0;
    Front->StartCleanupStatus = FRONT_STATUS_PENDING; /* no start unwind ran */
    Front->CoreDetail = 0;
    Front->Diag.CoreStage = MtkWlanStageNone;
    AttemptOpen(Front, MtkWlanFrontLease);
    int32_t Status = !Front->Prepared || Front->Leased || Front->Running || !Front->DmaQuiesced ?
        FRONT_STATUS_INVALID_DEVICE_STATE : Os->Acquire(Os->Context, &Adie);
    Front->Diag.LeaseStatus = (uint32_t)Status;
    if (Status == FRONT_STATUS_SUCCESS) {
        Front->Leased = true;
        Front->Revoked = false;
        Front->Adie = Front->Diag.Adie = Adie;
        Mark(Front, MtkWlanFrontFirmware);
        Detail = Adie;
        Status = Adie == 0x6631U || Adie == 0x6635U ?
            Os->LoadFirmware(Os->Context, Adie, &Image, &ImageBytes) : FRONT_STATUS_DEVICE_NOT_READY;
        if (Status == FRONT_STATUS_SUCCESS && (!Image || !ImageBytes)) {
            Status = FRONT_STATUS_INVALID_IMAGE_FORMAT;
        }
    }
    if (Status == FRONT_STATUS_SUCCESS) {
        /* The aperture comes from this lease: start from a fresh core. */
        Mark(Front, MtkWlanFrontCoreInit);
        Detail = 0;
        Zero(Front->Core, MtkWlanCoreBytes());
        MTK_WLAN_STATUS Core = MtkWlanCoreInit(Front->Core, Front->Platform,
                                               StationEvents(&Front->Station), &Front->Dma);
        Detail = (uint32_t)Core;
        Status = CoreStatus(Core);
        Front->CoreInitialized = Status == FRONT_STATUS_SUCCESS;
    }
    if (Status == FRONT_STATUS_SUCCESS) {
        Mark(Front, MtkWlanFrontCoreStart);
        uint32_t Stage = MtkWlanStageNone, CoreDetail = 0;
        MTK_WLAN_CAPABILITIES Caps;
        Zero(&Caps, sizeof(Caps));
        MTK_WLAN_STATUS Core = MtkWlanCoreStart(Front->Core, Adie, Image, ImageBytes, &Caps,
                                               &Stage, &CoreDetail);
        Front->DmaQuiesced = MtkWlanCoreDmaQuiesced(Front->Core);
        Front->CoreDetail = CoreDetail;
        Front->Diag.CoreStage = Stage;
        Detail = CoreDetail;
        Status = CoreStatus(Core);
        if (Status == FRONT_STATUS_SUCCESS) {
            if (Caps.ChannelCount > MTK_WLAN_MAX_CHANNELS) {
                Caps.ChannelCount = MTK_WLAN_MAX_CHANNELS;
            }
            Front->Caps = Caps;
            Front->CapsValid = true;
            Front->Diag.FirmwareVersion = Caps.FirmwareVersion;
            Copy(Front->Diag.FirmwareBuild, Caps.FirmwareBuild, sizeof(Front->Diag.FirmwareBuild));
        }
    }
    if (Status == FRONT_STATUS_SUCCESS) {
        Mark(Front, MtkWlanFrontAddress);
        ChooseAddress(Front);
        Os->LockCore(Os->Context);
        Front->Running = true;
        MTK_WLAN_STATUS Core = MtkWlanSetAddress(Front->Core, Front->Address);
        Detail = (uint32_t)Core;
        Status = CoreStatus(Core);
        if (Status == FRONT_STATUS_SUCCESS) {
            StationStarted(&Front->Station, Front->Core, &Front->Caps, Front->Address);
        } else {
            Front->Running = false;
        }
        Os->UnlockCore(Os->Context);
    }
    if (Status == FRONT_STATUS_SUCCESS) {
        Front->Diag.Starts++;
        Front->Diag.DState = 1;
        Front->Diag.DStatus = 0;
        AttemptClose(Front, Status, Adie, true);
        return Status;
    }
    Front->Diag.StartFailures++;
    Front->Diag.DState = 1;
    Front->Diag.DStatus = (uint32_t)Status;
    /* wlanAdapterStart requests chip reset on driver-own and FWDL failure.
     * CONN performs it before the next WLAN lease once all clients stop. */
    const uint32_t Stage = Front->Diag.CoreStage;
    const bool FirmwareReset = !Front->Revoked && Status != FRONT_STATUS_DEVICE_REMOVED &&
        (Stage == MtkWlanStageDriverOwn || Stage == MtkWlanStageDmaInit ||
         (Stage >= MtkWlanStageFirmwareDownload && Stage <= MtkWlanStageFirmwareReady));
    Front->StartCleanupStatus = StopCore(Front, !Front->Revoked);
    EndLease(Front, FirmwareReset);
    AttemptClose(Front, Status, Detail, false);
    return Status;
}

int32_t FrontD0Exit(FRONT *Front, uint32_t TargetState)
{
    AttemptClose(Front, FRONT_STATUS_REQUEST_ABORTED, TargetState, false);
    int32_t Status = StopCore(Front, !Front->Revoked);
    EndLease(Front, false);
    Front->Faulted = false;
    Front->Diag.DState = (uint8_t)TargetState;
    Front->Diag.DStatus = (uint32_t)Status;
    return Status;
}

int32_t FrontRevoke(FRONT *Front, bool RegistersAccessible)
{
    if (!Front->Leased || Front->Revoked) {
        return Front->DmaQuiesced ? FRONT_STATUS_SUCCESS : FRONT_STATUS_DEVICE_NOT_READY;
    }
    Front->Diag.Revokes++;
    int32_t Status = StopCore(Front, RegistersAccessible);
    /* The supplier will unmap the window as soon as this callback returns. */
    Front->CoreInitialized = false;
    Front->Revoked = true;
    Front->Diag.DStatus = (uint32_t)Status;
    return Front->DmaQuiesced ? FRONT_STATUS_SUCCESS : Status;
}

void FrontStopFaulted(FRONT *Front)
{
    Front->Faulted = true;
    (void)StopCore(Front, !Front->Revoked);
}

int32_t FrontRelease(FRONT *Front)
{
    AttemptClose(Front, FRONT_STATUS_REQUEST_ABORTED, 0, false);
    int32_t Status = StopCore(Front, !Front->Revoked);
    EndLease(Front, false);
    Front->Prepared = false;
    return Status;
}

void FrontService(FRONT *Front, uint32_t InterruptStatus)
{
    if (FrontRunning(Front)) {
        Front->Diag.Services++;
        (void)MtkWlanCoreService(Front->Core, InterruptStatus);
    }
}

void FrontTick(FRONT *Front, uint64_t NowUs)
{
    if (FrontRunning(Front)) {
        MtkWlanCoreTick(Front->Core);
        StationTick(&Front->Station, NowUs);
    }
}
