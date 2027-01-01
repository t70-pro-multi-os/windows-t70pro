/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The start sequence, its records, and the CONN lease around a station core
 * that fails to start, to stop or to run. */
#include "../Front.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(Condition) do { if (!(Condition)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #Condition); exit(1); } } while (0)

struct MTK_WLAN_CORE {
    bool Touched;
    bool DmaRunning, ResetRequested;
};

/* What the core, CONN and the registry do and saw. */
static struct {
    int32_t Open, Query, Dma, Acquire, Load;
    uint32_t DmaDetail;
    MTK_WLAN_STATUS Init, Start, Stop, Address;
    bool DmaStuck, StopResets, Faulted;
    unsigned Records, Leases, Releases, CoreStops, StationStarts, StationStops;
    unsigned Services, Advances, CoreTicks, Ticks, Recoveries, Cancellations;
    uint32_t Stage, Detail;
    int32_t Status;
    bool Quiesced, Reset, Locked;
} M;

static struct MTK_WLAN_CORE Core;
static FRONT Front;
static uint8_t Memory[4096];

size_t MtkWlanCoreBytes(void) { return sizeof(Core); }
uint32_t MtkWlanCoreDmaBytes(void) { return sizeof(Memory); }

MTK_WLAN_STATUS MtkWlanCoreInit(MTK_WLAN_CORE *This, const MTK_WLAN_PLATFORM *Platform,
                                const MTK_WLAN_EVENTS *Events, const MTK_WLAN_DMA_REGION *Dma)
{
    (void)Platform, (void)Events;
    CHECK(!This->Touched && Dma->Va == Memory && !M.Locked);    /* a fresh core for every lease */
    This->Touched = true;
    return M.Init;
}

MTK_WLAN_STATUS MtkWlanCoreStart(MTK_WLAN_CORE *This, uint32_t Adie, const uint8_t *Image, size_t Bytes,
                                 MTK_WLAN_CAPABILITIES *Caps, uint32_t *Stage, uint32_t *Detail)
{
    CHECK(Adie == 0x6631 && Image && Bytes && !M.Locked);
    This->DmaRunning = true;
    This->ResetRequested = M.Start != MtkWlanOk;
    Caps->PermanentAddress[5] = 7;
    *Stage = MtkWlanStageFirmwareDownload;
    *Detail = 0x1234;
    return M.Start;
}

MTK_WLAN_STATUS MtkWlanCoreStop(MTK_WLAN_CORE *This)
{
    CHECK(This->Touched && !M.Locked && !Front.Running);
    ++M.CoreStops;
    This->DmaRunning = M.DmaStuck;
    This->ResetRequested |= M.StopResets;
    return M.Stop;
}

bool MtkWlanCoreDmaQuiesced(const MTK_WLAN_CORE *This) { return !This->DmaRunning; }
bool MtkWlanCoreResetRequested(const MTK_WLAN_CORE *This) { return This->ResetRequested; }
/* The station acts on what the core reported: after it, never before. */
MTK_WLAN_STATUS MtkWlanCoreService(MTK_WLAN_CORE *This, uint32_t Status)
{
    (void)This, (void)Status;
    CHECK(M.Services++ == M.Advances);
    return MtkWlanOk;
}
void MtkWlanCoreTick(MTK_WLAN_CORE *This) { (void)This; CHECK(M.CoreTicks++ == M.Ticks); }
uint64_t MtkWlanCoreNextTickDueUs(MTK_WLAN_CORE *This) { (void)This; return 0; }

MTK_WLAN_STATUS MtkWlanSetAddress(MTK_WLAN_CORE *This, const uint8_t Address[MTK_WLAN_ETH_ALEN])
{
    (void)This;
    CHECK(M.Locked && Address[5] == 7);
    return M.Address;
}

void StationInit(STATION *Station, const STATION_OS *Os, MTK_WLAN_DIAG *Diag) { (void)Station, (void)Os, (void)Diag; }
const MTK_WLAN_EVENTS *StationEvents(STATION *Station) { (void)Station; return NULL; }
void StationStarted(STATION *Station, MTK_WLAN_CORE *This, const MTK_WLAN_CAPABILITIES *Caps,
                    const uint8_t Address[MTK_WLAN_ETH_ALEN])
{
    (void)Station, (void)This, (void)Caps, (void)Address;
    CHECK(M.Locked);
    ++M.StationStarts;
}
void StationStopped(STATION *Station) { (void)Station; CHECK(M.Locked); ++M.StationStops; }
bool StationFaulted(const STATION *Station) { (void)Station; return M.Faulted; }
void StationTick(STATION *Station) { (void)Station; ++M.Ticks; }
uint64_t StationNextTickDueUs(const STATION *Station) { (void)Station; return 0; }
void StationAdvance(STATION *Station) { (void)Station; ++M.Advances; }

static void Record(void *Context, uint32_t Stage, int32_t Status, uint32_t Detail)
{
    (void)Context;
    ++M.Records;
    M.Stage = Stage, M.Status = Status, M.Detail = Detail;
}
static int32_t Open(void *Context) { (void)Context; return M.Open; }
static int32_t Query(void *Context) { (void)Context; return M.Query; }
static int32_t CreateDma(void *Context, uint32_t Bytes, MTK_WLAN_DMA_REGION *Region, uint32_t *Detail)
{
    (void)Context;
    *Region = (MTK_WLAN_DMA_REGION){Memory, 0x7f000000, Bytes};
    *Detail = M.DmaDetail;
    return M.Dma;
}
static int32_t Acquire(void *Context, uint32_t *Adie, bool Recovery)
{
    (void)Context;
    CHECK(!M.Locked && !Front.Leased);
    if (Recovery) ++M.Recoveries;
    *Adie = 0x6631;
    M.Leases += M.Acquire == FRONT_STATUS_SUCCESS;
    return M.Acquire;
}
static void CancelReady(void *Context)
{
    (void)Context;
    CHECK(Front.Revoked && !Front.Leased && !M.Locked);
    ++M.Cancellations;
}
static void Release(void *Context, bool Quiesced, bool Reset)
{
    (void)Context;
    ++M.Releases;
    CHECK(M.Releases == M.Leases);
    M.Quiesced = Quiesced, M.Reset = Reset;
}
static int32_t Load(void *Context, uint32_t Adie, const uint8_t **Image, size_t *Bytes)
{
    (void)Context, (void)Adie;
    *Image = Memory, *Bytes = sizeof(Memory);
    return M.Load;
}
static bool AddressLoad(void *Context, uint8_t *Address) { (void)Context, (void)Address; return false; }
static void AddressStore(void *Context, const uint8_t *Address) { (void)Context, (void)Address; }
static void Random(void *Context, uint8_t *Bytes, uint32_t Count) { (void)Context; memset(Bytes, 7, Count); }
static void Lock(void *Context) { (void)Context; CHECK(!M.Locked); M.Locked = true; }
static void Unlock(void *Context) { (void)Context; CHECK(M.Locked); M.Locked = false; }

static const FRONT_OS Os = {
    .RecordStart = Record, .OpenProvider = Open, .QueryInterface = Query, .CreateDma = CreateDma, .Acquire = Acquire,
    .CancelReady = CancelReady, .ReleaseLease = Release, .LoadFirmware = Load, .AddressLoad = AddressLoad, .AddressStore = AddressStore,
    .Random = Random, .LockCore = Lock, .UnlockCore = Unlock,
};

static void Fresh(void)
{
    memset(&M, 0, sizeof(M));
    FrontInit(&Front, &Os, &Core, NULL, NULL);
}

static void Prepared(void)
{
    Fresh();
    CHECK(FrontPrepare(&Front) == FRONT_STATUS_SUCCESS && Front.Prepared && !M.Records);
}

static void Recorded(uint32_t Stage, int32_t Status, uint32_t Detail)
{
    CHECK(M.Stage == Stage && M.Status == Status && M.Detail == Detail);
}

static void Started(void)
{
    CHECK(FrontD0Entry(&Front, false) == FRONT_STATUS_SUCCESS && FrontRunning(&Front));
    Recorded(MtkWlanFrontStarted, FRONT_STATUS_SUCCESS, 0x6631);
}

static void Prepare(void)
{
    Fresh();
    M.Open = FRONT_STATUS_DEVICE_NOT_READY;
    CHECK(FrontPrepare(&Front) == M.Open && !Front.Prepared);
    Recorded(MtkWlanFrontProvider, M.Open, 0);

    Fresh();
    M.Query = FRONT_STATUS_NOT_SUPPORTED;
    CHECK(FrontPrepare(&Front) == FRONT_STATUS_DEVICE_NOT_READY && !Front.Prepared);
    Recorded(MtkWlanFrontInterface, FRONT_STATUS_DEVICE_NOT_READY, (uint32_t)M.Query);

    Fresh();
    M.Dma = FRONT_STATUS_NOT_SUPPORTED, M.DmaDetail = 3;
    CHECK(FrontPrepare(&Front) == M.Dma && !Front.Prepared);
    Recorded(MtkWlanFrontDma, M.Dma, 3);
}

static void PowerCycle(void)
{
    Prepared();
    for (unsigned Cycle = 1; Cycle < 3; ++Cycle) {
        Started();
        CHECK(M.StationStarts == Cycle && M.Records == Cycle);
        FrontService(&Front, 0), FrontTick(&Front);
        CHECK(M.Advances == Cycle && M.Ticks == Cycle);
        CHECK(FrontD0Exit(&Front, 4) == FRONT_STATUS_SUCCESS && !FrontRunning(&Front));
        CHECK(M.Releases == Cycle && M.CoreStops == Cycle && M.Quiesced && !M.Reset);
    }
    FrontService(&Front, 0), FrontTick(&Front);
    CHECK(M.Services == 2 && M.CoreTicks == 2);         /* nothing after the stop */
    CHECK(FrontRelease(&Front) == FRONT_STATUS_SUCCESS && M.Releases == 2 && !Front.Prepared);
}

static void FailedStart(void)
{
    Prepared();
    M.Acquire = FRONT_STATUS_IO_TIMEOUT;
    CHECK(FrontD0Entry(&Front, false) == FRONT_STATUS_IO_TIMEOUT && !M.Releases && !M.CoreStops);
    Recorded(MtkWlanFrontLease, FRONT_STATUS_IO_TIMEOUT, 0);

    M.Acquire = 0, M.Load = FRONT_STATUS_DEVICE_NOT_READY;
    CHECK(FrontD0Entry(&Front, false) == M.Load && M.Releases == 1 && !M.CoreStops && M.Quiesced && !M.Reset);
    Recorded(MtkWlanFrontFirmware, M.Load, 0x6631);

    M.Load = 0, M.Start = MtkWlanTimeout;
    CHECK(FrontD0Entry(&Front, false) == FRONT_STATUS_IO_TIMEOUT);
    CHECK(M.Releases == 2 && M.CoreStops == 1 && M.Quiesced && M.Reset && !Front.StartCleanupStatus);
    Recorded(MtkWlanFrontCoreStart, FRONT_STATUS_IO_TIMEOUT, 0x1234);

    /* CONN reset the chip for the next lease, which starts clean. */
    M.Start = MtkWlanOk;
    Started();
    CHECK(FrontD0Exit(&Front, 4) == FRONT_STATUS_SUCCESS && M.Releases == 3 && !M.Reset);

    M.Address = MtkWlanDeviceError;
    CHECK(FrontD0Entry(&Front, false) == FRONT_STATUS_IO_DEVICE_ERROR && !Front.Running && M.StationStarts == 1);
    Recorded(MtkWlanFrontAddress, FRONT_STATUS_IO_DEVICE_ERROR, MtkWlanDeviceError);
}

static void StuckDma(void)
{
    Prepared();
    Started();
    M.DmaStuck = M.StopResets = true, M.Stop = MtkWlanTimeout;
    CHECK(FrontD0Exit(&Front, 4) == FRONT_STATUS_IO_TIMEOUT && M.Releases == 1 && !M.Quiesced && M.Reset);
    /* CONN decides when WLAN may run again. */
    M.Acquire = FRONT_STATUS_DEVICE_NOT_READY;
    CHECK(FrontD0Entry(&Front, false) == FRONT_STATUS_DEVICE_NOT_READY);
    Recorded(MtkWlanFrontLease, FRONT_STATUS_DEVICE_NOT_READY, 0);
    M.Acquire = 0, M.DmaStuck = M.StopResets = false, M.Stop = MtkWlanOk;
    Started();
    CHECK(FrontD0Exit(&Front, 4) == FRONT_STATUS_SUCCESS && M.Quiesced && !M.Reset);
}

static void Fault(void)
{
    Prepared();
    Started();
    CHECK(!FrontFailed(&Front) && !M.CoreStops);
    M.Faulted = Core.ResetRequested = true;
    CHECK(FrontFailed(&Front) && M.CoreStops == 1 && !Front.Running);
    CHECK(!M.Releases);                                 /* the lease stays until D0 exit */
    CHECK(FrontD0Exit(&Front, 4) == FRONT_STATUS_SUCCESS && M.CoreStops == 1 && M.Quiesced && M.Reset);
    CHECK(!FrontFailed(&Front));                        /* the next D0 entry starts anew */
}

static void Revoke(void)
{
    Prepared();
    Started();
    CHECK(FrontRevoke(&Front, true) == FRONT_STATUS_SUCCESS && M.CoreStops == 1 && !M.Releases);
    CHECK(FrontRevoke(&Front, true) == FRONT_STATUS_SUCCESS && M.CoreStops == 1);
    CHECK(FrontFailed(&Front) && M.CoreStops == 1);
    CHECK(FrontD0Exit(&Front, 4) == FRONT_STATUS_SUCCESS && M.CoreStops == 1 && M.Releases == 1 && M.Quiesced);

    /* No registers: the stop cannot be verified, and CONN learns so. */
    Started();
    CHECK(FrontRevoke(&Front, false) == FRONT_STATUS_DEVICE_NOT_READY && M.CoreStops == 1);
    CHECK(FrontD0Exit(&Front, 4) == FRONT_STATUS_DEVICE_NOT_READY && M.CoreStops == 1);
    CHECK(M.Releases == 2 && !M.Quiesced && FrontRelease(&Front) == FRONT_STATUS_SUCCESS);
}

static void RecoverRevoked(void)
{
    Prepared();
    Started();
    CHECK(FrontRevoke(&Front, true) == FRONT_STATUS_SUCCESS);
    CHECK(FrontRecoverRevoked(&Front) == FRONT_STATUS_SUCCESS && FrontRunning(&Front));
    CHECK(M.Leases == 2 && M.Releases == 1 && M.CoreStops == 1 && M.StationStarts == 2);
    CHECK(M.Quiesced && !Front.Revoked && Front.Diag.Revokes == 1);
    CHECK(FrontD0Exit(&Front, 4) == FRONT_STATUS_SUCCESS && M.Releases == 2);

    Started();
    CHECK(FrontRevoke(&Front, false) == FRONT_STATUS_DEVICE_NOT_READY);
    CHECK(FrontRecoverRevoked(&Front) == FRONT_STATUS_INVALID_DEVICE_STATE);
    CHECK(M.Leases == 3 && M.Releases == 2 && !FrontRunning(&Front));
    (void)FrontD0Exit(&Front, 4);
    CHECK(M.Releases == 3 && !M.Quiesced);
    CHECK(FrontRelease(&Front) == FRONT_STATUS_SUCCESS);

    Prepared();
    Started();
    CHECK(FrontRevoke(&Front, true) == FRONT_STATUS_SUCCESS);
    M.Acquire = FRONT_STATUS_DEVICE_NOT_READY;
    CHECK(FrontRecoverRevoked(&Front) == FRONT_STATUS_DEVICE_NOT_READY);
    CHECK(!Front.Leased && !FrontRunning(&Front) && M.Releases == 1 && M.StationStarts == 1);
    CHECK(FrontRelease(&Front) == FRONT_STATUS_SUCCESS);
}

static void ResumeWithWmtPending(void)
{
    Prepared();
    Started();
    CHECK(FrontD0Exit(&Front, 3) == FRONT_STATUS_SUCCESS);
    M.Acquire = FRONT_STATUS_PENDING;
    CHECK(FrontD0Entry(&Front, true) == FRONT_STATUS_PENDING);
    CHECK(!Front.Leased && Front.Revoked && !FrontRunning(&Front) && M.StationStarts == 1);
    M.Acquire = FRONT_STATUS_SUCCESS;
    CHECK(FrontRecoverRevoked(&Front) == FRONT_STATUS_SUCCESS && FrontRunning(&Front) &&
          M.StationStarts == 2);
    CHECK(FrontD0Exit(&Front, 3) == FRONT_STATUS_SUCCESS);
    M.Acquire = FRONT_STATUS_PENDING;
    CHECK(FrontD0Entry(&Front, true) == FRONT_STATUS_PENDING);
    CHECK(FrontD0Exit(&Front, 3) == FRONT_STATUS_SUCCESS && M.Cancellations == 1);
    CHECK(FrontRecoverRevoked(&Front) == FRONT_STATUS_INVALID_DEVICE_STATE);
}

static void RecoverAfterWmt(void)
{
    Prepared();
    Started();
    CHECK(FrontRevoke(&Front, true) == FRONT_STATUS_SUCCESS);
    M.Acquire = FRONT_STATUS_PENDING;
    CHECK(FrontRecoverRevoked(&Front) == FRONT_STATUS_PENDING);
    CHECK(!Front.Leased && Front.Revoked && !FrontRunning(&Front));
    CHECK(M.Leases == 1 && M.Releases == 1 && M.Recoveries == 1 && M.Records == 1);
    CHECK(Front.Diag.StartFailures == 0 && !FrontFailed(&Front));
    /* WMT went away again before the queued notification ran. */
    CHECK(FrontRecoverRevoked(&Front) == FRONT_STATUS_PENDING);
    CHECK(M.Releases == 1 && !M.Cancellations && M.StationStarts == 1);
    M.Acquire = FRONT_STATUS_SUCCESS;
    CHECK(FrontRecoverRevoked(&Front) == FRONT_STATUS_SUCCESS && FrontRunning(&Front));
    CHECK(M.Leases == 2 && M.Releases == 1 && M.Recoveries == 3 && M.Records == 2);
    CHECK(FrontRecoverRevoked(&Front) == FRONT_STATUS_INVALID_DEVICE_STATE && FrontRunning(&Front));
    CHECK(FrontD0Entry(&Front, false) == FRONT_STATUS_INVALID_DEVICE_STATE && FrontRunning(&Front));

    CHECK(FrontRevoke(&Front, true) == FRONT_STATUS_SUCCESS);
    M.Acquire = FRONT_STATUS_PENDING;
    CHECK(FrontRecoverRevoked(&Front) == FRONT_STATUS_PENDING);
    CHECK(FrontD0Exit(&Front, 4) == FRONT_STATUS_SUCCESS && M.Cancellations == 1);
    CHECK(!Front.Revoked && !Front.Leased && M.Releases == 2);
    CHECK(FrontRecoverRevoked(&Front) == FRONT_STATUS_INVALID_DEVICE_STATE);
    M.Acquire = FRONT_STATUS_SUCCESS;
    Started();
    CHECK(FrontRevoke(&Front, true) == FRONT_STATUS_SUCCESS);
    M.Acquire = FRONT_STATUS_PENDING;
    CHECK(FrontRecoverRevoked(&Front) == FRONT_STATUS_PENDING);
    CHECK(FrontRelease(&Front) == FRONT_STATUS_SUCCESS && M.Cancellations == 2);
    CHECK(M.Leases == 3 && M.Releases == 3 && !Front.Revoked && !Front.Prepared);
}

int main(void)
{
    Prepare();
    PowerCycle();
    FailedStart();
    StuckDma();
    Fault();
    Revoke();
    RecoverRevoked();
    ResumeWithWmtPending();
    RecoverAfterWmt();
    puts("Front end start, stop, reset and revoke sequences passed");
    return 0;
}
