/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "MdmControl.h"
#include "MdmPrmStart.h"
#include "MdmPowerLease.h"
#include "MdRpc.h"
#include <Library/MtkMdPrm.h>
#include <bcrypt.h>
#include "AtEngine.h"
#include "../MtkSpm/PmicInterface.h"

#define MDM_TAG 'mDkM'
#define MDM_AT_QUEUE 5U
#define MDM_FS_QUEUE 4U
#define MDM_CCCI_AT_RX 10U
#define MDM_CCCI_AT_TX 12U
#define MDM_CCCI_FS_RX 14U
#define MDM_CCCI_RPC_RX 32U

static GUID PrmHandler = MTK_MD_PRM_HANDLER_GUID;

/* LK tags and modem shared memory are DRAM. Stock ccci_util_lib_fo.c maps
 * them with ioremap_wc (or vmap with pgprot_writecombine): Normal
 * non-cacheable memory. PAGE_NOCACHE would make them Device memory, where the
 * unaligned tail of a generic memcpy/memset (the HS1 feature-record reply,
 * the CCISM and ring clears) raises an alignment fault. */
static void *Map(uint64_t Address, uint32_t Bytes, ULONG Access)
{
    PHYSICAL_ADDRESS Physical = {.QuadPart = (LONGLONG)Address};
    return MmMapIoSpaceEx(Physical, Bytes, Access | PAGE_WRITECOMBINE);
}

static int ReadCcif(void *Context, uint32_t Offset, uint32_t *Value)
{
    *Value = READ_REGISTER_ULONG((volatile ULONG *)((uint8_t *)Context + Offset));
    return Offset < MTK_CCIF_SRAM_OFFSET && *Value == UINT32_MAX ? -1 : 0;
}

static int WriteCcif(void *Context, uint32_t Offset, uint32_t Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)((uint8_t *)Context + Offset), Value);
    return 0;
}

static int ReadPower(void *Context, uint32_t Region, uint32_t Offset, uint32_t *Value)
{
    MDM_CONTROL *Control = Context;
    ULONG Read;
    NTSTATUS Status = Control->Power.Read(Control->Power.Header.Context, Control->PowerToken,
                                          (MTK_MD_POWER_REGION)Region, Offset, &Read);
    if (NT_SUCCESS(Status))
        *Value = Read;
    return NT_SUCCESS(Status) ? 0 : -1;
}

static int WritePower(void *Context, uint32_t Region, uint32_t Offset, uint32_t Value)
{
    MDM_CONTROL *Control = Context;
    return NT_SUCCESS(Control->Power.Write(Control->Power.Header.Context, Control->PowerToken,
                          (MTK_MD_POWER_REGION)Region, Offset, Value)) ? 0 : -1;
}

static void DelayUs(void *Context, uint32_t Microseconds)
{
    UNREFERENCED_PARAMETER(Context);
    if (Microseconds <= 20U)
        KeStallExecutionProcessor(Microseconds);
    else {
        LARGE_INTEGER Interval = {.QuadPart = -(LONGLONG)Microseconds * 10};
        KeDelayExecutionThread(KernelMode, FALSE, &Interval);
    }
}

static int InvokeModem(void *Context, const uint64_t In[4], uint64_t Out[4])
{
    MDM_CONTROL *Control = Context;
    if (In[0] != MTK_MD_PRM_SIP_ID || !MtkMdPrmOperationValid(In[1], In[2], In[3]))
        return -1;
    MTK_MD_PRM_REQUEST Request = {
        .Signature = MTK_MD_PRM_SIGNATURE, .Version = MTK_MD_PRM_VERSION, .Bytes = sizeof(Request),
        .Request = In[1], .Argument = In[2], .Value = In[3],
    };
    ULONGLONG EfiStatus = MAXULONGLONG;
    NTSTATUS Status;
    for (unsigned Attempt = 0;; ++Attempt) {
        Status = Control->Prm.InvokeHandler(&PrmHandler, &Request, 0, &EfiStatus);
        if ((Status != STATUS_PRM_CONCURRENT_OPERATION &&
             Status != (NTSTATUS)MDM_PRM_MODULE_ALREADY_LOCKED) || Attempt == 49)
            break;
        DelayUs(Context, 1000);
    }
    Control->Diag.PrmStatus = (uint32_t)Status;
    Control->Diag.PrmEfiStatus = EfiStatus;
    Control->Diag.PrmCompleted = Request.Completed;
    Control->Diag.PrmRequest = (uint32_t)In[1];
    Control->Diag.PrmArgument = (uint32_t)In[2];
    if (Status != STATUS_SUCCESS || EfiStatus != 0 || Request.Completed != 1)
        return -1;
    RtlCopyMemory(Out, Request.Reply, sizeof(Request.Reply));
    return 0;
}

static uint32_t DiscoverPrm(void *Context)
{
    MDM_CONTROL *Control = Context;
    PRM_INTERFACE Interface = {0};
    BOOLEAN Found = FALSE;
    NTSTATUS Status = ExGetPrmInterface(PRM_INTERFACE_V1, &Interface);
    if (Status != STATUS_SUCCESS) {
        Control->Diag.PrmStatus = (uint32_t)Status;
        return (uint32_t)Status;
    }
    if (Interface.Version != PRM_INTERFACE_V1 || !Interface.QueryHandler || !Interface.InvokeHandler) {
        Control->Diag.PrmStatus = (uint32_t)STATUS_NOT_SUPPORTED;
        return (uint32_t)STATUS_NOT_SUPPORTED;
    }
    Status = Interface.QueryHandler(&PrmHandler, &Found);
    if (Status != STATUS_SUCCESS) {
        Control->Diag.PrmStatus = (uint32_t)Status;
        return (uint32_t)Status;
    }
    if (!Found) {
        Control->Diag.PrmStatus = (uint32_t)STATUS_NOT_FOUND;
        return (uint32_t)STATUS_NOT_FOUND;
    }
    Control->Prm = Interface;
    Control->Diag.PrmStatus = (uint32_t)STATUS_SUCCESS;
    return (uint32_t)STATUS_SUCCESS;
}

static NTSTATUS BindPower(MDM_CONTROL *Control, WDFDEVICE Device)
{
    PWSTR Links = NULL;
    NTSTATUS Status = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_MTK_MD_POWER, NULL, 0, &Links);
    if (!NT_SUCCESS(Status))
        return Status;
    if (!Links || !Links[0]) {
        if (Links)
            ExFreePool(Links);
        return STATUS_DEVICE_NOT_READY;
    }
    UNICODE_STRING Name;
    RtlInitUnicodeString(&Name, Links);
    WDF_IO_TARGET_OPEN_PARAMS Open;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Open, &Name, FILE_READ_DATA | FILE_WRITE_DATA);
    Open.ShareAccess = FILE_SHARE_READ | FILE_SHARE_WRITE;
    Status = WdfIoTargetCreate(Device, WDF_NO_OBJECT_ATTRIBUTES, &Control->PowerTarget);
    if (NT_SUCCESS(Status))
        Status = WdfIoTargetOpen(Control->PowerTarget, &Open);
    ExFreePool(Links);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = WdfIoTargetQueryForInterface(Control->PowerTarget, &GUID_MTK_MD_POWER_INTERFACE_V1,
                (PINTERFACE)&Control->Power, sizeof(Control->Power), MTK_MD_POWER_INTERFACE_VERSION, NULL);
    if (!NT_SUCCESS(Status))
        return Status;
    if (!Control->Power.Header.InterfaceDereference || !Control->Power.Acquire ||
        !Control->Power.Release || !Control->Power.Read || !Control->Power.Write)
        return STATUS_INVALID_DEVICE_STATE;
    Control->Ops = (MTK_MD_POWER_OPS){Control, ReadPower, WritePower, InvokeModem, DelayUs};
    return STATUS_SUCCESS;
}

static void *SharedAddress(const MDM_CONTROL *Control, uint64_t Start, uint32_t Bytes)
{
    const MTK_CCCI_RUNTIME_HANDOFF *H = &Control->Runtime;
    if (Bytes && Start >= H->SharedBase && Start - H->SharedBase < H->SharedBytes &&
        Bytes <= H->SharedBytes - (Start - H->SharedBase))
        return Control->Shared.Va + (size_t)(Start - H->SharedBase);
    if (Control->Cached.Va && Bytes && Start >= H->CachedBase && Start - H->CachedBase < H->CachedBytes &&
        Bytes <= H->CachedBytes - (Start - H->CachedBase))
        return Control->Cached.Va + (size_t)(Start - H->CachedBase);
    return NULL;
}

static void *Region(const MDM_CONTROL *Control, uint32_t Id, uint32_t *Bytes)
{
    const MTK_MD_SMEM_REGION *R = MtkMdSmemFind(&Control->Layout, Id);
    if (!R || !R->Mapped)
        return NULL;
    *Bytes = R->Size;
    return SharedAddress(Control, R->ApAccess, R->Size);
}

static NTSTATUS ParseHandoff(MDM_CONTROL *Control, const MDM_VIEW *Handoff, const MDM_VIEW *Runtime)
{
    MTK_CCCI_MEMORY_HANDOFF Image;
    if (Handoff->Bytes != sizeof(Image) || Runtime->Bytes != sizeof(Control->Runtime))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    READ_REGISTER_BUFFER_UCHAR((volatile UCHAR *)Handoff->Va, (PUCHAR)&Image, sizeof(Image));
    READ_REGISTER_BUFFER_UCHAR((volatile UCHAR *)Runtime->Va, (PUCHAR)&Control->Runtime,
                               sizeof(Control->Runtime));
    const MTK_CCCI_RUNTIME_HANDOFF *H = &Control->Runtime;
    if (!MtkCcciRuntimeHandoffIsValid(H, &Image))
        return STATUS_DEVICE_NOT_READY;

    MDM_VIEW Tags = {Map(H->TagsBase, H->TagsBytes, PAGE_READONLY), H->TagsBytes};
    if (!Tags.Va)
        return STATUS_INSUFFICIENT_RESOURCES;
    uint8_t *Snapshot = ExAllocatePool2(POOL_FLAG_NON_PAGED, Tags.Bytes, MDM_TAG);
    MTK_LK_TAGS *View = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*View), MDM_TAG);
    NTSTATUS Status = STATUS_INSUFFICIENT_RESOURCES;
    if (Snapshot && View) {
        READ_REGISTER_BUFFER_UCHAR(Tags.Va, Snapshot, Tags.Bytes);
        const MTK_MD_SMEM_PARAMS Params = {6295, 6789, Image.ModemBase,
                                         (uint32_t)Image.ModemBytes, MTK_SMEM_CCB_CTRL_2M};
        Status = MtkLkTagsInit(View, Snapshot, Tags.Bytes, H->TagVersion, H->TagCount) == MtkLkTagsOk &&
                 MtkMdSmemInit(&Control->Layout, View, &Params) == MtkMdSmemOk &&
                 MtkMdRuntimeLkModemReady(&Control->Layout, Image.Flags) == MtkMdRtOk &&
                 Control->Layout.ResvSmemAddr == H->SharedBase &&
                 Control->Layout.ResvSmemSize == H->SharedBytes &&
                 Control->Layout.CsmemAddr == H->CachedBase &&
                 Control->Layout.CsmemSize == H->CachedBytes ?
                 STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (View)
        ExFreePoolWithTag(View, MDM_TAG);
    if (Snapshot) {
        RtlSecureZeroMemory(Snapshot, Tags.Bytes);
        ExFreePoolWithTag(Snapshot, MDM_TAG);
    }
    MmUnmapIoSpace(Tags.Va, Tags.Bytes);
    if (!NT_SUCCESS(Status))
        return Status;
    Control->Shared = (MDM_VIEW){Map(H->SharedBase, H->SharedBytes, PAGE_READWRITE), H->SharedBytes};
    if (H->CachedBytes)
        Control->Cached = (MDM_VIEW){Map(H->CachedBase, H->CachedBytes, PAGE_READWRITE), H->CachedBytes};
    return Control->Shared.Va && (!H->CachedBytes || Control->Cached.Va) ?
           STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

/* Return ownership of the caller buffer, not doorbell success. In
 * particular FsTransport must advance ReplyOffset once the ring owns it. */
static bool QueueCcif(MDM_CONTROL *C, uint32_t Queue, uint8_t *Packet,
                      uint32_t Bytes, bool WaitingForHs2)
{
    MTK_CCIF_HIF_STATUS Status = MtkCcifHifSend(&C->Hif, &C->Ap, Queue,
                                                Packet, Bytes, WaitingForHs2);
    if (Status == MtkCcifHifPosted) {
        MTK_CCIF_HIF_STATUS Notify = MtkCcifHifRetryPosted(&C->Hif, &C->Ap, Queue);
        if (Notify != MtkCcifHifOk)
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                       "MtkMdm: CCIF ring owns frame; notification still failed queue=%lu status=%lu\n",
                       (ULONG)Queue, (ULONG)Notify);
        return true;
    }
    return Status == MtkCcifHifOk;
}

static bool FsSend(void *Context, uint8_t *Packet, uint32_t Bytes)
{
    MDM_CONTROL *C = Context;
    return QueueCcif(C, MDM_FS_QUEUE, Packet, Bytes, C->Boot.State == MtkMdBootWaitHs2);
}

static int32_t FsDispatch(void *Context, uint32_t Op, const MDM_FS_ARG *Args,
                          uint32_t Count, MDM_FS_RESULT *Result)
{
    return MdmFsDispatch(&((MDM_CONTROL *)Context)->Files, Op, Args, Count, Result);
}

NTSTATUS MdmControlPrepare(MDM_CONTROL *Control, WDFDEVICE Device, MDM_VIEW Ap, MDM_VIEW Md,
                           const MDM_VIEW *Handoff, const MDM_VIEW *Runtime)
{
    RtlZeroMemory(&Control->Diag, sizeof(Control->Diag));
    Control->Diag.Stage = MdmDiagStagePrepareHandoff;
    NTSTATUS Status = ParseHandoff(Control, Handoff, Runtime);
    if (NT_SUCCESS(Status)) {
        Control->Diag.Stage = MdmDiagStagePreparePowerBind;
        Status = BindPower(Control, Device);
    }
    if (NT_SUCCESS(Status)) {
        Control->Diag.Stage = MdmDiagStagePrepareFs;
        Status = MdmFsInitialize(&Control->Files, WdfDeviceWdmGetPhysicalDevice(Device));
    }
    if (!NT_SUCCESS(Status)) {
        Control->Diag.Status = (uint32_t)Status;
        return Status;
    }
    Control->Ap = (MTK_CCCI_CCIF_IO){Ap.Va, ReadCcif, WriteCcif};
    Control->Md = (MTK_CCCI_CCIF_IO){Md.Va, ReadCcif, WriteCcif};
    Control->Fs.Context = Control;
    Control->Fs.Send = FsSend;
    Control->Fs.Dispatch = FsDispatch;
    Control->Cold = TRUE;
    MtkMdBootInitialize(&Control->Boot, MTK_MD_RT_MD_QUERY_BYTES);
    return STATUS_SUCCESS;
}

static NTSTATUS Release(MDM_CONTROL *Control);

NTSTATUS MdmControlRelease(MDM_CONTROL *Control)
{
    NTSTATUS Lease = Release(Control);
    MdmFsRelease(&Control->Files);
    MdmFsReset(&Control->Fs);
    if (Control->Power.Header.InterfaceDereference)
        Control->Power.Header.InterfaceDereference(Control->Power.Header.Context);
    RtlZeroMemory(&Control->Power, sizeof(Control->Power));
    if (Control->PowerTarget) {
        WdfObjectDelete(Control->PowerTarget);
        Control->PowerTarget = NULL;
    }
    if (Control->Shared.Va)
        MmUnmapIoSpace(Control->Shared.Va, Control->Shared.Bytes);
    if (Control->Cached.Va)
        MmUnmapIoSpace(Control->Cached.Va, Control->Cached.Bytes);
    Control->Shared.Va = Control->Cached.Va = NULL;
    return Lease;
}

static NTSTATUS Acquire(MDM_CONTROL *Control)
{
    return MdmLeaseAcquire(&Control->Power, &Control->PowerToken);
}

static NTSTATUS Release(MDM_CONTROL *Control)
{
    if (!Control->PowerToken)
        return STATUS_SUCCESS;
    NTSTATUS Status = MdmLeaseRelease(&Control->Power, &Control->PowerToken);
    ++Control->Diag.PowerReleaseCount;
    Control->Diag.PowerReleaseStatus = (uint32_t)Status;
    if (!NT_SUCCESS(Status) && !Control->Diag.FirstPowerReleaseFailureStatus)
        Control->Diag.FirstPowerReleaseFailureStatus = (uint32_t)Status;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, NT_SUCCESS(Status) ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
               "MtkMdm: power-provider release stage=%lu substep=%lu count=%lu status=%08lx\n",
               (ULONG)Control->Diag.Stage, (ULONG)Control->Diag.Substep,
               (ULONG)Control->Diag.PowerReleaseCount, (ULONG)Status);
    return Status;
}

static void SyncPowerTrace(MDM_CONTROL *C, MTK_MD_POWER_STATUS PowerStatus, BOOLEAN PreserveBrom)
{
    C->Diag.PowerStatus = (uint32_t)PowerStatus;
    C->Diag.PowerStep = C->Trace.FailedStep ? C->Trace.FailedStep : C->Trace.Step;
    C->Diag.LastValue = C->Trace.LastValue;
    if (!PreserveBrom || C->Trace.BromPolls) {
        C->Diag.BromResult = (uint32_t)C->Trace.BromResult;
        C->Diag.BootStatus0 = C->Trace.BootStatus0;
    }
}

static void RecordSmemRingFailure(MDM_CONTROL *C, MDM_DIAG_SMEM_REASON Reason, uint32_t Id)
{
    const MTK_MD_SMEM_REGION *R = MtkMdSmemFind(&C->Layout, Id);
    C->Diag.SmemReason = Reason;
    C->Diag.SmemRegion = Id;
    if (R) {
        C->Diag.SmemBase = R->ApAccess ? R->ApAccess : R->ApPhys;
        C->Diag.SmemBytes = R->Size;
    }
}

static int StartHif(void *Context)
{
    MDM_CONTROL *C = Context;
    C->Diag.Substep = MdmDiagSubHifAcquire;
    NTSTATUS Acq = Acquire(C);
    C->Diag.AcquireStatus = (uint32_t)Acq;
    if (!NT_SUCCESS(Acq))
        return -1;
    C->Diag.Substep = MdmDiagSubHifCcifClocks;
    MTK_MD_POWER_STATUS Status = MtkMdPowerCcifClocksOn(&C->Ops, &C->Trace);
    if (Status == MtkMdPowerOk) {
        C->Diag.Substep = MdmDiagSubHifCcifReset;
        Status = MtkMdPowerCcifReset(&C->Ops, &C->Trace);
    }
    if (Status == MtkMdPowerOk) {
        C->Diag.Substep = MdmDiagSubHifDpmaifClocks;
        Status = MtkMdPowerDpmaifClocksOn(&C->Ops, &C->Trace);
    }
    if (Status == MtkMdPowerOk) {
        C->Diag.Substep = MdmDiagSubHifDpmaifReset;
        Status = MtkMdPowerDpmaifReset(&C->Ops, &C->Trace);
    }
    if (Status == MtkMdPowerOk) {
        C->Diag.Substep = MdmDiagSubHifDpmaifWakeup;
        Status = MtkMdPowerDpmaifWakeup(&C->Ops, &C->Trace);
    }
    SyncPowerTrace(C, Status, TRUE);
    NTSTATUS Lease = Release(C);
    if (Status != MtkMdPowerOk)
        return -1;
    if (Lease != STATUS_SUCCESS) {
        C->Diag.Substep = MdmDiagSubHifRelease;
        return (int)Lease;
    }

    C->Diag.Substep = MdmDiagSubHifSramReset;
    const MTK_MD_SMEM_REGION *Debug = MtkMdSmemFind(&C->Layout, MTK_SMEM_USER_RAW_MDSS_DBG);
    if (!Debug || MtkCcifHifResetSram(&C->Ap, &C->Md, Debug->MdView, Debug->Size) != MtkCcifHifOk)
        return -1;
    /* ccif_start initializes both queue sets before ccci_hif_state_notification
     * starts DPMAIF. md_cd_start runs the platform cold-start after HIF. */
    uint32_t NormalBytes = 0, ExceptionBytes = 0;
    C->Diag.Substep = MdmDiagSubHifSmemPlan;
    void *Normal = Region(C, MTK_SMEM_USER_CCISM_MCU, &NormalBytes);
    void *Exception = Region(C, MTK_SMEM_USER_CCISM_MCU_EXP, &ExceptionBytes);
    C->Diag.SmemIndex = UINT32_MAX;
    C->Diag.SmemRegion = UINT32_MAX;
    if (!Normal || !Exception) {
        RecordSmemRingFailure(C, !Normal ? MdmDiagSmemNormal : MdmDiagSmemException,
                              !Normal ? MTK_SMEM_USER_CCISM_MCU : MTK_SMEM_USER_CCISM_MCU_EXP);
        return -1;
    }
    C->Diag.Substep = MdmDiagSubHifCcifInit;
    if (MtkCcifHifInitialize(&C->Hif, Normal, NormalBytes, Exception, ExceptionBytes) != MtkCcifHifOk)
        return -1;

    C->CcifReady = TRUE;
    C->Diag.Substep = MdmDiagSubHifStartData;
    int DataRes = C->StartData(C->Context);
    if (DataRes == 0)
        C->Diag.Substep = MdmDiagSubNone;
    return DataRes;
}


static NTSTATUS ConfigureModemBootRails(MDM_CONTROL *C)
{
    MTK_PMIC_INTERFACE Pmic = {0};
    NTSTATUS Status = WdfIoTargetQueryForInterface(C->PowerTarget, &GUID_MTK_PMIC_INTERFACE_V1,
        &Pmic.Header, sizeof(Pmic), MTK_PMIC_INTERFACE_VERSION, NULL);
    if (Status != STATUS_SUCCESS)
        return Status;
    if (!Pmic.Header.InterfaceDereference)
        return STATUS_INVALID_DEVICE_STATE;
    MALI_RESULT Result = MaliInvalid;
    if (Pmic.Header.Size == sizeof(Pmic) && Pmic.Header.Version == MTK_PMIC_INTERFACE_VERSION &&
        Pmic.Header.Context && Pmic.Execute) {
        MTK_PMIC_REQUEST Request = {.Operation = MtkPmicSetModemBootRails};
        Result = Pmic.Execute(Pmic.Header.Context, &Request);
    }
    Pmic.Header.InterfaceDereference(Pmic.Header.Context);
    switch (Result) {
    case MaliOk: return STATUS_SUCCESS;
    case MaliBusy: return STATUS_DEVICE_BUSY;
    case MaliOffline: return STATUS_DEVICE_NOT_READY;
    case MaliUnsupported:
    case MaliInvalid: return STATUS_NOT_SUPPORTED;
    default: return STATUS_DEVICE_HARDWARE_ERROR;
    }
}

static int StartPower(void *Context, int FirstBoot)
{
    MDM_CONTROL *C = Context;
    /* No SMEM clear: the stock 6.12 md_cd_start does none, and nothing in
     * the stock modules calls ccci_md_clear_smem. LK marks RAW_DFD
     * SMEM_ATTR_NO_MAP, so a clear would also write through no mapping. */

    C->Diag.Substep = MdmDiagSubPowerAcquire;
    NTSTATUS Acq = Acquire(C);
    C->Diag.AcquireStatus = (uint32_t)Acq;
    if (!NT_SUCCESS(Acq))
        return -1;
    MTK_MD_POWER_STATUS Status = MtkMdPowerOk;
    if (FirstBoot && C->Cold) {
        C->Diag.Substep = MdmDiagSubPowerStartPlatform;
        C->NeedsPowerOff = TRUE;
        Status = MtkMdPowerStartPlatform(&C->Ops, &C->Trace);
        if (Status == MtkMdPowerOk) {
            C->NeedsPowerOff = FALSE;
            C->Cold = FALSE;
        }
    }
    if (Status == MtkMdPowerOk) {
        C->Diag.Substep = MdmDiagSubPowerBootRails;
        NTSTATUS Rails = ConfigureModemBootRails(C);
        C->Diag.BootRailsStatus = (uint32_t)Rails;
        if (Rails != STATUS_SUCCESS) {
            SyncPowerTrace(C, Status, TRUE);
            (void)Release(C);
            return (int)Rails;
        }
        C->NeedsPowerOff = TRUE;
        C->Diag.Substep = MdmDiagSubPowerOn;
        Status = MtkMdPowerOn(&C->Ops, &C->Trace);
    }
    if (Status == MtkMdPowerOk) {
        RtlZeroMemory(C->CcifLines, sizeof(C->CcifLines));
        KeMemoryBarrier();
        InterlockedExchange(&C->Interrupts, 1);
        C->Diag.Substep = MdmDiagSubPowerLetGo;
        Status = MtkMdPowerLetGo(&C->Ops, &C->Trace);
    }
    SyncPowerTrace(C, Status, TRUE);
    NTSTATUS Lease = Release(C);
    if (Status != MtkMdPowerOk)
        return -1;
    if (Lease != STATUS_SUCCESS) {
        C->Diag.Substep = MdmDiagSubPowerRelease;
        return (int)Lease;
    }
    C->Diag.Substep = MdmDiagSubNone;
    return 0;
}

/* GSIV 258/259 are exclusive level lines driven by RCHNUM & IRQn_MASK: an
 * unclaimed return is re-delivered at once and pins the CPU at DIRQL. While
 * CCIF is routed, every pending bit is acked as stock md_cd_ccif_isr does,
 * the other line's channels included (an MD exception sets channel 16 on
 * both lines), and a run of empty interrupts masks the route at the device.
 * Servicing does not depend on the adapter being active: the stop path
 * masks the routes before it clears Interrupts. GSIV 142 (MD WDT) is edge. */
BOOLEAN MdmControlInterrupt(MDM_CONTROL *C, unsigned Line)
{
    const BOOLEAN Routed = InterlockedCompareExchange(&C->Interrupts, 0, 0) != 0;
    if (Line == 3) {
        if (Routed)
            InterlockedExchange(&C->Watchdog, 1);
        return TRUE;
    }
    if (!Routed || Line > 1)
        return FALSE;
    MTK_CCCI_CCIF_LINE_RESULT Rx;
    if (MtkCcciCcifServiceLine(&C->Ap, Line ? MtkCcciCcifExceptionInterrupt : MtkCcciCcifDataInterrupt,
                               &C->CcifLines[Line], &Rx) != MtkCcciCcifSuccess)
        return FALSE;
    if (Rx.Claimed && Rx.ReceivedChannels)
        InterlockedOr(&C->Pending, (LONG)(Rx.AckMask & Rx.ReceivedChannels));
    return Rx.Claimed || Rx.Masked;
}

void MdmControlQuiesceInterrupts(MDM_CONTROL *C)
{
    if (!InterlockedCompareExchange(&C->Interrupts, 0, 0))
        return;
    (void)MtkCcciCcifQuiesce(&C->Ap);
    KeMemoryBarrier();
    InterlockedExchange(&C->Interrupts, 0);
}

static bool RpcRandom(uint32_t *Value)
{
    return NT_SUCCESS(BCryptGenRandom(NULL, (PUCHAR)Value, sizeof(*Value),
                                     BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

static void ReplyRpc(MDM_CONTROL *C, const MTK_CCIF_PACKET *Pkt)
{
    uint8_t Reply[MDM_RPC_REPLY_BYTES];
    uint32_t Bytes = MdmRpcReply(C->CcifPacket, Pkt->Bytes, Reply, RpcRandom);
    if (Bytes)
        (void)QueueCcif(C, 1, Reply, Bytes, C->Boot.State == MtkMdBootWaitHs2);
}

static int NextEvent(void *Context, MTK_MD_EVENT *Event)
{
    MDM_CONTROL *C = Context;
    if (InterlockedCompareExchange(&C->Stopping, 0, 0)) {
        Event->Id = MtkMdEventStop;
        return 1;
    }
    if (InterlockedExchange(&C->Watchdog, 0)) {
        Event->Id = MtkMdEventWatchdog;
        return 1;
    }
    MdmFsPump(&C->Fs);
    const uint32_t Pending = (uint32_t)InterlockedExchange(&C->Pending, 0);
    /* md_fsm_exp_info starts the exception flow on D2H_EXCEPTION_INIT
     * and logs AP_MD_SEQ_ERROR without treating it as an exception. */
    if (Pending & (1U << MTK_CCIF_CH_D2H_EXCEPTION_INIT)) {
        C->Diag.ExceptionChannels = Pending;
        Event->Id = MtkMdEventException;
        return 1;
    }
    if (Pending & (1U << MTK_CCIF_CH_SEQ_ERROR)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL, "MtkMdm: CCIF sequence error\n");
    }
    MTK_CCIF_PACKET Packet;
    if (Pending & (1U << MTK_CCIF_CH_SRAM)) {
        if (MtkCcifHifReadHandshake1(&C->Hif, &C->Ap, MTK_MD_RT_MD_QUERY_BYTES, C->Handshake,
                                    sizeof(C->Handshake), &Packet) == MtkCcifHifOk &&
            Packet.Channel == MTK_CCCI_CONTROL_RX &&
            MtkMdBootClassifyControl(Packet.Data1, Packet.Reserved) == MtkMdEventHs1) {
            Event->Id = MtkMdEventHs1;
            Event->Bytes = Packet.Bytes;
            Event->Data = C->Handshake;
            return 1;
        }
    }
    /* A notification can cover several packets. Drain across all queues
     * even when the bit was consumed in the handshake poll. */
    for (uint32_t Queue = 0; Queue < MTK_CCIF_QUEUES; ++Queue) {
        for (unsigned Budget = 0; Budget < 16; ++Budget) {
            MTK_CCIF_HIF_STATUS Status = MtkCcifHifReceive(&C->Hif, Queue, C->CcifPacket,
                                                           sizeof(C->CcifPacket), &Packet);
            if (Status == MtkCcifHifEmpty)
                break;
            if (Status != MtkCcifHifOk) {
                /* ccif_rx_collect exits the affected ring on a read error. */
                DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                           "MtkMdm: CCIF RX queue %u returned %u\n",
                           (unsigned)Queue, (unsigned)Status);
                break;
            }
            if (Packet.Channel == MTK_CCCI_CONTROL_RX) {
                Event->Id = MtkMdBootClassifyControl(Packet.Data1, Packet.Reserved);
                if (Event->Id != MtkMdEventNone) {
                    Event->Bytes = Packet.Bytes;
                    Event->Data = C->CcifPacket;
                    return 1;
                }
            } else if (Packet.Channel == MDM_CCCI_AT_RX && Packet.Bytes >= 16 &&
                       Packet.Data1 == Packet.Bytes && C->Boot.State == MtkMdBootReady) {
                C->AtReceive(C->Context, C->CcifPacket + 16, Packet.Bytes - 16);
            } else if (Packet.Channel == MDM_CCCI_FS_RX && Queue == MDM_FS_QUEUE) {
                MdmFsIngest(&C->Fs, C->CcifPacket, Packet.Bytes);
                MdmFsPump(&C->Fs);
            } else if (Packet.Channel == MDM_CCCI_RPC_RX && Queue == 1) {
                ReplyRpc(C, &Packet);
            }
        }
    }
    return 0;
}

static int SendRuntime(void *Context, const uint8_t *Message, uint32_t Bytes, int QueryValid)
{
    MDM_CONTROL *C = Context;
    MTK_MD_HS1 Hs1;
    MTK_MD_HS2 Hs2;
    MTK_MD_RT_RESULT Result = {0};
    uint8_t Payload[256];
    if (QueryValid) {
        MTK_MD_BOOT_ENV Env;
        MtkMdBootEnvDefaults(&Env);
        LARGE_INTEGER Now, Local;
        KeQuerySystemTimePrecise(&Now);
        /* ccci_md_get_time_info uses the raw ARM timer counter for the
         * high-resolution feature. QPC's origin and scale are OS-defined. */
        _InstructionSynchronizationBarrier();
        Env.ArchCounter = (uint64_t)_ReadStatusReg(ARM64_CNTVCT);
        ExSystemTimeToLocalTime(&Now, &Local);
        Env.TimeZone = (int32_t)((Now.QuadPart - Local.QuadPart) / INT64_C(600000000));
        uint64_t Unix100ns = (uint64_t)Now.QuadPart - UINT64_C(116444736000000000);
        Env.UnixSeconds = (int64_t)(Unix100ns / 10000000);
        Env.Microseconds = (uint32_t)(Unix100ns % 10000000) / 10;
        uint32_t RegionBytes = 0;
        void *Destination = Region(C, MTK_SMEM_USER_RAW_RUNTIME_DATA, &RegionBytes);
        if (Destination && NT_SUCCESS(BCryptGenRandom(NULL, (PUCHAR)&Env.RandomSeed,
            sizeof(Env.RandomSeed), BCRYPT_USE_SYSTEM_PREFERRED_RNG)) &&
            MtkMdRuntimeParseHs1(Message, Bytes, &Hs1) == MtkMdRtOk &&
            MtkMdRuntimeBuild(&C->Layout, &Env, &Hs1, C->FeatureRecords,
                              sizeof(C->FeatureRecords), &Result) == MtkMdRtOk &&
            Result.Bytes <= RegionBytes) {
            RtlCopyMemory(Destination, C->FeatureRecords, Result.Bytes);
            KeMemoryBarrier();
        } else {
            /* fsm_routine_start sends the runtime reply even when preparing
             * the shared feature data failed. */
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                       "MtkMdm: HS1 runtime features unavailable\n");
            Result.MultiMdMpu = 0;
        }
    }
    if (MtkMdRuntimeBuildHs2(&C->Layout, Result.MultiMdMpu, Payload, sizeof(Payload), &Hs2) != MtkMdRtOk)
        return -1;
    /* md_cd_send_runtime_data_v2 calls md_cd_smem_sub_region_init_old
     * during the HS1 reply, before notifying the running modem. */
    uint64_t DbmPa = 0;
    uint8_t Dbm[MTK_MD_RT_DBM_BYTES];
    if (MtkMdRuntimeBuildDbm(&C->Layout, Dbm, sizeof(Dbm), &DbmPa) == MtkMdRtOk) {
        void *DbmVa = SharedAddress(C, DbmPa, sizeof(Dbm));
        if (DbmVa) {
            RtlCopyMemory(DbmVa, Dbm, sizeof(Dbm));
            KeMemoryBarrier();
        } else {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                       "MtkMdm: DBM region unavailable during HS1 reply\n");
        }
    }
    /* Only the pre-write Busy result is safe to retry. Never respin a
       partial SRAM write or a failed doorbell. */
    for (unsigned Attempt = 0; Attempt < 20; ++Attempt) {
        if (InterlockedCompareExchange(&C->Stopping, 0, 0))
            return (int)STATUS_CANCELLED;
        MTK_CCIF_HIF_STATUS Tx = MtkCcifHifWriteHandshake2(&C->Hif, &C->Ap,
            MTK_MD_RT_MD_QUERY_BYTES, Payload, Hs2.PayloadBytes, MTK_CCCI_CONTROL_TX);
        if (Tx != MtkCcifHifBusy)
            return (int)Tx;
        if (Attempt + 1 < 20)
            DelayUs(C, 1000);
    }
    return (int)MtkCcifHifBusy;
}

static void SleepMs(void *Context, uint32_t Milliseconds)
{
    DelayUs(Context, Milliseconds * 1000);
}

static void DropEvents(void *Context)
{
    MDM_CONTROL *C = Context;
    InterlockedExchange(&C->Watchdog, 0);
    InterlockedExchange(&C->Pending, 0);
}

static void BootStage(void *Context, MTK_MD_BOOT_STATE State, uint32_t Detail)
{
    MDM_CONTROL *C = Context;
    uint32_t Mapped = MdmDiagStageFromBootState((uint32_t)State);
    if (Mapped != MdmDiagStageNone)
        C->Diag.Stage = Mapped;
    C->Diag.BootState = (uint32_t)State;
    C->Diag.BootDetail = Detail;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "MtkWwan: boot state %u detail %lu power step %lu\n",
               (unsigned)State, (ULONG)Detail, (ULONG)C->Trace.FailedStep);
}

static bool IsStopping(void *Context)
{
    MDM_CONTROL *C = Context;
    return InterlockedCompareExchange(&C->Stopping, 0, 0) != 0;
}

NTSTATUS MdmControlStart(MDM_CONTROL *C)
{
    /* BootWork runs after StartDevice can return. Never wait for global
       PRM readiness while synchronous PnP preparation owns this stack. */
    RtlZeroMemory(&C->Prm, sizeof(C->Prm));
    RtlZeroMemory(&C->Trace, sizeof(C->Trace));
    RtlZeroMemory(&C->Diag, sizeof(C->Diag));
    C->Diag.Stage = MdmDiagStageBootPrmWait;
    NTSTATUS PrmStatus = (NTSTATUS)MdmWaitForPrm(C, DiscoverPrm, IsStopping, SleepMs);
    C->Diag.PrmStatus = (uint32_t)PrmStatus;
    if (PrmStatus != STATUS_SUCCESS) {
        NTSTATUS Failed = NT_SUCCESS(PrmStatus) ? STATUS_UNSUCCESSFUL : PrmStatus;
        C->Diag.Status = (uint32_t)Failed;
        return Failed;
    }

    MTK_MD_BOOT_OPS Ops = {C, StartHif, StartPower, NextEvent, DropEvents, NULL, SendRuntime,
                          SleepMs, BootStage};
    MTK_MD_BOOT_RESULT Result = MtkMdBootStart(&C->Boot, &Ops);
    NTSTATUS Status = Result == MtkMdBootOk ? STATUS_SUCCESS :
                      Result == MtkMdBootStopped ? STATUS_CANCELLED : STATUS_DEVICE_HARDWARE_ERROR;
    C->Diag.BootResult = (uint32_t)Result;
    C->Diag.RuntimeStatus = (uint32_t)C->Boot.RuntimeStatus;
    C->Diag.Hs1Bytes = C->Boot.Hs1Bytes;
    C->Diag.BootState = (uint32_t)C->Boot.State;
    C->Diag.Status = (uint32_t)Status;
    if (Result == MtkMdBootOk)
        C->Diag.Stage = MdmDiagStageReady;
    return Status;
}

NTSTATUS MdmControlResetData(MDM_CONTROL *C)
{
    NTSTATUS Status = Acquire(C);
    if (!NT_SUCCESS(Status))
        return Status;
    MTK_MD_POWER_STATUS Reset = MtkMdPowerDpmaifReset(&C->Ops, &C->Trace);
    NTSTATUS Lease = Release(C);
    return Reset == MtkMdPowerOk ? Lease : STATUS_DEVICE_HARDWARE_ERROR;
}

NTSTATUS MdmControlStop(MDM_CONTROL *C)
{
    MdmControlQuiesceInterrupts(C);
    C->CcifReady = FALSE;
    MdmFsCloseFiles(&C->Files);
    MdmFsReset(&C->Fs);
    /* Recover a previous failed return before attempting a new lease. */
    NTSTATUS Lease = Release(C);
    if (Lease != STATUS_SUCCESS)
        return Lease;
    if (!C->NeedsPowerOff) {
        MtkMdBootSetStopped(&C->Boot);
        return STATUS_SUCCESS;
    }
    NTSTATUS Status = Acquire(C);
    if (!NT_SUCCESS(Status))
        return Status;
    MTK_MD_POWER_STATUS Power = MtkMdPowerOff(&C->Ops, &C->Trace);
    Lease = Release(C);
    if (Power != MtkMdPowerOk)
        return STATUS_DEVICE_HARDWARE_ERROR;
    C->NeedsPowerOff = FALSE;
    if (Lease != STATUS_SUCCESS)
        return Lease;
    MtkMdBootSetStopped(&C->Boot);
    return STATUS_SUCCESS;
}

BOOLEAN MdmControlService(MDM_CONTROL *C)
{
    MTK_MD_EVENT Event = {0};
    if (C->Boot.State != MtkMdBootReady)
        return FALSE;
    return !NextEvent(C, &Event) || Event.Id == MtkMdEventHs2;
}

bool MdmControlSendAt(MDM_CONTROL *C, const uint8_t *Data, size_t Length)
{
    uint8_t Packet[16 + AT_ENGINE_MAX_COMMAND + AT_ENGINE_MAX_PAYLOAD];
    if (!Data || !Length || Length > sizeof(Packet) - 16 || C->Boot.State != MtkMdBootReady)
        return false;
    RtlZeroMemory(Packet, 16);
    MdmFsPut32(Packet + 4, (uint32_t)Length + 16U);
    MdmFsPut32(Packet + 8, MDM_CCCI_AT_TX);
    RtlCopyMemory(Packet + 16, Data, Length);
    bool Sent = QueueCcif(C, MDM_AT_QUEUE, Packet, (uint32_t)Length + 16, false);
    RtlSecureZeroMemory(Packet, Length + 16);
    return Sent;
}
