/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Front.h"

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
    uint32_t Detail = 0;
    Front->Stage = MtkWlanFrontProvider;
    int32_t Status = Front->Prepared ? FRONT_STATUS_INVALID_DEVICE_STATE : Os->OpenProvider(Os->Context);
    if (Status == FRONT_STATUS_SUCCESS) {
        Front->Stage = MtkWlanFrontInterface;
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
        Front->Stage = MtkWlanFrontDma;
        Status = Os->CreateDma(Os->Context, MtkWlanCoreDmaBytes(), &Front->Dma, &Detail);
    }
    Front->Prepared = Status == FRONT_STATUS_SUCCESS;
    if (!Front->Prepared) {
        Os->RecordStart(Os->Context, Front->Stage, Status, Detail);
    }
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
    Front->ResetRequested |= MtkWlanCoreResetRequested(Front->Core);
    if (Front->DmaQuiesced) {
        Front->CoreInitialized = false;
    }
    return CoreStatus(Status);
}

/* Stock resets the chip after a failed start, run or stop. CONN does it
 * before the next WLAN lease, also when the DMA stop was not verified, so
 * nothing of a lease outlives it here. */
static void EndLease(FRONT *Front)
{
    if (Front->Leased) {
        Front->Os->ReleaseLease(Front->Os->Context, Front->DmaQuiesced, Front->ResetRequested);
    } else if (Front->Revoked) {
        Front->Os->CancelReady(Front->Os->Context);
    }
    Front->Leased = Front->CoreInitialized = Front->Revoked = Front->ResetRequested = false;
    Front->DmaQuiesced = true;
}

static int32_t Start(FRONT *Front, bool Recovery)
{
    const FRONT_OS *Os = Front->Os;
    uint32_t Detail = 0, Adie = 0;
    const uint8_t *Image = NULL;
    size_t ImageBytes = 0;
    Front->StartCleanupStatus = FRONT_STATUS_PENDING; /* no start unwind ran */
    Front->CoreDetail = 0;
    Front->Diag.CoreStage = MtkWlanStageNone;
    Front->Stage = MtkWlanFrontLease;
    int32_t Status = Os->Acquire(Os->Context, &Adie, Recovery);
    Front->Diag.LeaseStatus = (uint32_t)Status;
    Front->Revoked = Recovery && Status == FRONT_STATUS_PENDING;
    if (Front->Revoked) {
        /* No DMA resources are live. A ready notification resumes this start. */
        return Status;
    }
    if (Status == FRONT_STATUS_SUCCESS) {
        Front->Leased = true;
        Front->Diag.Adie = Adie;
        Front->Stage = MtkWlanFrontFirmware;
        Detail = Adie;
        Status = Adie == 0x6631U || Adie == 0x6635U ?
            Os->LoadFirmware(Os->Context, Adie, &Image, &ImageBytes) : FRONT_STATUS_DEVICE_NOT_READY;
        if (Status == FRONT_STATUS_SUCCESS && (!Image || !ImageBytes)) {
            Status = FRONT_STATUS_INVALID_IMAGE_FORMAT;
        }
    }
    if (Status == FRONT_STATUS_SUCCESS) {
        /* The aperture comes from this lease: start from a fresh core. */
        Front->Stage = MtkWlanFrontCoreInit;
        Detail = 0;
        Zero(Front->Core, MtkWlanCoreBytes());
        MTK_WLAN_STATUS Core = MtkWlanCoreInit(Front->Core, Front->Platform,
                                               StationEvents(&Front->Station), &Front->Dma);
        Detail = (uint32_t)Core;
        Status = CoreStatus(Core);
        Front->CoreInitialized = Status == FRONT_STATUS_SUCCESS;
    }
    if (Status == FRONT_STATUS_SUCCESS) {
        Front->Stage = MtkWlanFrontCoreStart;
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
        Front->Stage = MtkWlanFrontAddress;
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
        Os->RecordStart(Os->Context, MtkWlanFrontStarted, Status, Adie);
        return Status;
    }
    Front->Diag.StartFailures++;
    Front->Diag.DState = 1;
    Front->Diag.DStatus = (uint32_t)Status;
    Front->StartCleanupStatus = StopCore(Front, !Front->Revoked);
    EndLease(Front);
    Os->RecordStart(Os->Context, Front->Stage, Status, Detail);
    return Status;
}

int32_t FrontD0Entry(FRONT *Front, bool WaitAsynchronously)
{
    if (!Front->Prepared || Front->Leased || Front->Running || Front->Revoked)
        return FRONT_STATUS_INVALID_DEVICE_STATE;
    return Start(Front, WaitAsynchronously);
}

int32_t FrontD0Exit(FRONT *Front, uint32_t TargetState)
{
    int32_t Status = StopCore(Front, !Front->Revoked);
    EndLease(Front);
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

int32_t FrontRecoverRevoked(FRONT *Front)
{
    if (!Front->Prepared || !Front->Revoked || !Front->DmaQuiesced || Front->Running)
        return FRONT_STATUS_INVALID_DEVICE_STATE;

    /* Consume the old lease once. If another reset wins the race with a
     * ready notification, Acquire can arm a new notification without waiting. */
    if (Front->Leased)
        EndLease(Front);
    return Start(Front, true);
}

bool FrontFailed(FRONT *Front)
{
    if (!Front->Leased) {               /* D0 exit came first */
        return false;
    }
    const bool Faulted = StationFaulted(&Front->Station);
    if (Faulted) {
        (void)StopCore(Front, !Front->Revoked);
    }
    return Faulted || Front->Revoked;
}

int32_t FrontRelease(FRONT *Front)
{
    int32_t Status = StopCore(Front, !Front->Revoked);
    EndLease(Front);
    Front->Prepared = false;
    return Status;
}

void FrontService(FRONT *Front, uint32_t InterruptStatus)
{
    if (FrontRunning(Front)) {
        Front->Diag.Services++;
        (void)MtkWlanCoreService(Front->Core, InterruptStatus);
        StationAdvance(&Front->Station);
    }
}

void FrontTick(FRONT *Front)
{
    if (FrontRunning(Front)) {
        MtkWlanCoreTick(Front->Core);
        StationTick(&Front->Station);
    }
}

uint64_t FrontNextTickDueUs(FRONT *Front)
{
    if (!FrontRunning(Front))
        return 0;
    const uint64_t Core = MtkWlanCoreNextTickDueUs(Front->Core);
    const uint64_t Station = StationNextTickDueUs(&Front->Station);
    if (!Core)
        return Station;
    if (!Station)
        return Core;
    return Core < Station ? Core : Station;
}
