/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "MdmControl.h"
#include "MdCcb.h"
#include "MdmPowerLease.h"
#include "MdmBattery.h"
#include "MdmDisk.h"
#include <Library/MtkMdPrm.h>
#include <bcrypt.h>
#include <ntddstor.h>
#include "AtEngine.h"
#include "../MtkSpm/PmicInterface.h"
#include "../Tools/T70Delay.h"

#define MDM_TAG 'mDkM'
#define MDM_AT_QUEUE 5U
#define MDM_FS_QUEUE 4U
#define MDM_FS_EXCEPTION_QUEUE 1U /* port_cfg.c: FS and RPC share it in an exception */
#define MDM_RPC_QUEUE 1U
#define MDM_CONTROL_QUEUE 0U
#define MDM_CCCI_SYSTEM_RX 2U
#define MDM_CCCI_SYSTEM_TX 3U
#define MDM_CCCI_AT_RX 10U
#define MDM_NOTIFY_WINDOW_MS 250U
#define MDM_DRAIN_ROUNDS 16U
#define MDM_CCCI_FS_RX 14U
#define MDM_CCCI_RPC_RX 32U
/* mtk_ccci_common.h, system channel */
#define MDM_GET_BATTERY_INFO 0x105U
#define MDM_SW_TX_POWER 0x10EU
#define MDM_SW_TX_POWER_REQ 0x110U
#define MDM_TEST_MD2AP 0x114U
#define MDM_TEST_L1CORE_MD2AP 0x116U
#define MDM_ASSERT_SEQUENCE 0x200U /* MD_FORCE_ASSERT_BY_MD_SEQ_ERROR */
#define MDM_ASSERT_USER 0x400U     /* MD_FORCE_ASSERT_BY_USER_TRIGGER */
/* EMI_CEN: stock DT emimpu@10226000 dump and clear-md. */
#define MDM_EMI_MPU UINT64_C(0x10219000)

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

static int ReadPhysical(void *Context, uint64_t Address, uint32_t *Value)
{
    return MdmPlatformRead(&((MDM_CONTROL *)Context)->Platform, Address, Value);
}

static int WritePhysical(void *Context, uint64_t Address, uint32_t Value)
{
    return MdmPlatformWrite(&((MDM_CONTROL *)Context)->Platform, Address, Value);
}

static void DelayUs(void *Context, uint32_t Microseconds)
{
    UNREFERENCED_PARAMETER(Context);
    if (Microseconds <= 20U)
        KeStallExecutionProcessor(Microseconds);
    else {
        LARGE_INTEGER Interval = {.QuadPart = -(LONGLONG)Microseconds * 10};
        T70DelayThread(KernelMode, FALSE, &Interval);
    }
}

static int InvokeModem(void *Context, const uint64_t In[4], uint64_t Out[4])
{
    MDM_CONTROL *Control = Context;
    if (In[0] != MTK_MD_PRM_SIP_ID || !MtkMdPrmOperationValid(In[1], In[2], In[3]))
        return -1;
    MTK_MD_PRM_REQUEST Request = {.Signature = MTK_MD_PRM_SIGNATURE, .Version = MTK_MD_PRM_VERSION,
        .Bytes = sizeof(Request), .Request = In[1], .Argument = In[2], .Value = In[3]};
    ULONGLONG EfiStatus = MAXULONGLONG;
    NTSTATUS Status = Control->Prm.InvokeHandler(&PrmHandler, &Request, 0, &EfiStatus);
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

/* mtk_clear_md_violation. */
static void ClearViolation(void *Context)
{
    (void)WritePhysical(Context, MDM_EMI_MPU + 0x1fc, 0x80000000U);
}

/* prm.sys can start after this driver. The kernel connects to it in its own
 * arrival callback for GUID_PRM_DEVICE (prminterface.h), registered at boot;
 * a call before that returns STATUS_PRM_INTERFACE_INACCESSIBLE. */
static NTSTATUS DiscoverPrm(MDM_CONTROL *Control)
{
    PRM_INTERFACE Interface = {0};
    BOOLEAN Found = FALSE;
    NTSTATUS Status = ExGetPrmInterface(PRM_INTERFACE_V1, &Interface);
    if (NT_SUCCESS(Status))
        Status = Interface.Version == PRM_INTERFACE_V1 && Interface.QueryHandler && Interface.InvokeHandler ?
                 Interface.QueryHandler(&PrmHandler, &Found) : STATUS_NOT_SUPPORTED;
    if (NT_SUCCESS(Status) && !Found)
        Status = STATUS_NOT_FOUND;
    if (NT_SUCCESS(Status))
        Control->Prm = Interface;
    Control->Diag.PrmStatus = (uint32_t)Status;
    return Status == STATUS_PRM_INTERFACE_INACCESSIBLE ? STATUS_PENDING : Status;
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
    Control->Ops = (MTK_MD_POWER_OPS){Control, ReadPower, WritePower, InvokeModem, ReadPhysical, WritePhysical,
                                      DelayUs};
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
        const void *Check = NT_SUCCESS(Status) ?
                            MtkLkTagsData(View, "md1_chk", &Control->CheckHeaderBytes) : NULL;
        if (Check && Control->CheckHeaderBytes <= sizeof(Control->CheckHeader))
            RtlCopyMemory(Control->CheckHeader, Check, Control->CheckHeaderBytes);
        else
            Control->CheckHeaderBytes = 0;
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

/* True once the ring owns the frame; stock md_ccif_op_send_skb does not
 * look at the doorbell result either. */
static bool QueueCcif(MDM_CONTROL *C, uint32_t Queue, uint8_t *Packet, uint32_t Bytes)
{
    MTK_CCIF_HIF_STATUS Status = MtkCcifHifSend(&C->Hif, &C->Ap, Queue, Packet, Bytes,
                                                C->Boot.State == MtkMdBootWaitHs2);
    return Status == MtkCcifHifOk || Status == MtkCcifHifPosted;
}

static void RecordBootReply(MDM_CONTROL *C)
{
    if (C->Boot.State == MtkMdBootWaitHs2 && !C->Hif.UseException)
        C->LastBootReplyTime = KeQueryInterruptTime() / 10000U;
}

static bool FsSend(void *Context, uint8_t *Packet, uint32_t Bytes)
{
    MDM_CONTROL *C = Context;
    const bool Queued = QueueCcif(C, C->Hif.UseException ? MDM_FS_EXCEPTION_QUEUE : MDM_FS_QUEUE,
                                 Packet, Bytes);
    if (Queued)
        RecordBootReply(C);
    return Queued;
}

static void FsDispatch(void *Context, uint32_t Op, const MDM_FS_ARG *Args, uint32_t Count,
                       MDM_FS_RESULT *Result)
{
    MDM_CONTROL *C = Context;
    /* This thread alone owns the file server and the transport slot. Let
     * executor and power callbacks take the AT lock during filesystem I/O. */
    WDFWAITLOCK Lock = C->ServingRuntime ? C->RuntimeLock : NULL;
    if (Lock)
        WdfWaitLockRelease(Lock);
    if (!InterlockedCompareExchange(&C->Stopping, 0, 0)) {
        const BOOLEAN Boot = C->Boot.State == MtkMdBootWaitHs2;
        const uint64_t Start = Boot ? KeQueryInterruptTime() / 10000U : 0;
        MdmFsServe(&C->Files.Server, Op, Args, Count, Result);
        if (Boot)
            C->Diag.BootFsServiceMs += (uint32_t)(KeQueryInterruptTime() / 10000U - Start);
    } else {
        (void)MdmFsAppendWord(Result, (uint32_t)MtkFsErrDevice);
    }
    if (Lock)
        WdfWaitLockAcquire(Lock, NULL);
}

static bool RpcRandom(uint32_t *Value)
{
    return NT_SUCCESS(BCryptGenRandom(NULL, (PUCHAR)Value, sizeof(*Value), BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

static uint32_t RpcGpioInput(void *Context, uint32_t Pin)
{
    return MdmPlatformGpioInput(&((MDM_CONTROL *)Context)->Platform, Pin);
}

NTSTATUS MdmControlPrepare(MDM_CONTROL *Control, WDFDEVICE Device, MDM_VIEW Ap, MDM_VIEW Md,
                           const MDM_VIEW *Handoff, const MDM_VIEW *Runtime)
{
    RtlZeroMemory(&Control->Diag, sizeof(Control->Diag));
    Control->Diag.Stage = MdmDiagStagePrepareHandoff;
    NTSTATUS Status = ParseHandoff(Control, Handoff, Runtime);
    if (NT_SUCCESS(Status))
        Status = MdmPlatformMap(&Control->Platform);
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
    Control->Rpc.Context = Control;
    Control->Rpc.Random = RpcRandom;
    Control->Rpc.GpioInput = RpcGpioInput;
    Control->Rpc.DrdiShared = Region(Control, MTK_SMEM_USER_MD_DRDI, &Control->Rpc.DrdiSharedBytes);
    if (!Control->Rpc.DrdiShared)
        Control->Rpc.DrdiSharedBytes = 0;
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
    MdmPlatformUnmap(&Control->Platform);
    if (Control->Rpc.Drdi)
        ExFreePool((void *)Control->Rpc.Drdi);
    Control->Rpc.Drdi = NULL;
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

static void SyncPowerTrace(MDM_CONTROL *C, MTK_MD_POWER_STATUS PowerStatus)
{
    C->Diag.PowerStatus = (uint32_t)PowerStatus;
    C->Diag.PowerStep = C->Trace.FailedStep ? C->Trace.FailedStep : C->Trace.Step;
    C->Diag.LastValue = C->Trace.LastValue;
    C->Diag.BromResult = C->Trace.BromResult;
    C->Diag.BootStatus0 = C->Trace.ColdStatus[0];
    C->Diag.BootStatus1 = C->Trace.ColdStatus[1];
    C->Diag.ColdOffStep = C->Trace.ColdOffStep;
    C->Diag.ReleaseStatus0 = C->Trace.ReleaseStatus[0];
    C->Diag.ReleaseStatus1 = C->Trace.ReleaseStatus[1];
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

static bool ResetSram(MDM_CONTROL *C)
{
    const MTK_MD_SMEM_REGION *Debug = MtkMdSmemFind(&C->Layout, MTK_SMEM_USER_RAW_MDSS_DBG);
    return Debug && MtkCcifHifResetSram(&C->Ap, &C->Md, Debug->MdView, Debug->Size) == MtkCcifHifOk;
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
        C->CcifPowered = TRUE;
        C->Diag.Substep = MdmDiagSubHifCcifReset;
        Status = MtkMdPowerCcifReset(&C->Ops, &C->Trace);
    }
    if (Status == MtkMdPowerOk) {
        C->Diag.Substep = MdmDiagSubHifDpmaifWakeup;
        Status = MtkMdPowerDpmaifWakeup(&C->Ops, &C->Trace);
    }
    if (Status == MtkMdPowerOk) {
        C->Diag.Substep = MdmDiagSubHifDpmaifClocks;
        Status = MtkMdPowerDpmaifClocksOn(&C->Ops, &C->Trace);
    }
    SyncPowerTrace(C, Status);
    NTSTATUS Lease = Release(C);
    if (Status != MtkMdPowerOk)
        return -1;
    if (Lease != STATUS_SUCCESS) {
        C->Diag.Substep = MdmDiagSubHifRelease;
        return (int)Lease;
    }

    C->Diag.Substep = MdmDiagSubHifSramReset;
    if (!ResetSram(C))
        return -1;
    /* ccif_start initializes both queue sets before ccci_hif_state_notification
     * starts DPMAIF. md_cd_start runs the platform cold-start after HIF. */
    uint32_t NormalBytes = 0, ExceptionBytes = 0;
    C->Diag.Substep = MdmDiagSubHifSmemPlan;
    void *Normal = Region(C, MTK_SMEM_USER_CCISM_MCU, &NormalBytes);
    void *Exception = Region(C, MTK_SMEM_USER_CCISM_MCU_EXP, &ExceptionBytes);
    C->Diag.SmemRegion = UINT32_MAX;
    if (!Normal || !Exception) {
        RecordSmemRingFailure(C, !Normal ? MdmDiagSmemNormal : MdmDiagSmemException,
                              !Normal ? MTK_SMEM_USER_CCISM_MCU : MTK_SMEM_USER_CCISM_MCU_EXP);
        return -1;
    }
    /* ccci_mdinit writes these blocks before every start; the modem asserts
     * before HS2 when they are missing (MdCcb.h). */
    const MTK_MD_SMEM_REGION *CcbRegion = MtkMdSmemFind(&C->Layout, MTK_SMEM_USER_RAW_CCB_CTRL);
    uint32_t CcbBytes = 0;
    if (CcbRegion && CcbRegion->Size) {
        void *Ccb = Region(C, MTK_SMEM_USER_RAW_CCB_CTRL, &CcbBytes);
        if (MtkMdCcbWriteControl(Ccb, CcbBytes) != 0) {
            RecordSmemRingFailure(C, MdmDiagSmemCcb, MTK_SMEM_USER_RAW_CCB_CTRL);
            return -1;
        }
        KeMemoryBarrier();
    }
    C->Diag.Substep = MdmDiagSubHifCcifInit;
    if (MtkCcifHifInitialize(&C->Hif, Normal, NormalBytes, Exception, ExceptionBytes) != MtkCcifHifOk)
        return -1;
    /* Runtime record 2 reports what the rings use (ccci_hif_ccif.c:1396). */
    ((MTK_MD_SMEM_REGION *)MtkMdSmemFind(&C->Layout, MTK_SMEM_USER_CCISM_MCU))->Size =
        (uint32_t)C->Hif.Normal.UsedBytes;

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

static int StartPower(void *Context)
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
    /* md_cd_start runs md_start_platform once after the firmware, which leaves the
     * modem running (MD_SETTING_FIRST_BOOT). A resume from hibernation passes the
     * firmware as well: the domain that our stop switched off is on again. */
    uint32_t Domain = 0;
    C->Diag.Substep = MdmDiagSubPowerStartPlatform;
    MTK_MD_POWER_STATUS Status = ReadPower(C, MTK_MD_REGION_SPM, MTK_MD_SPM_PWR_STATUS, &Domain) ?
                                 MtkMdPowerIoError : MtkMdPowerOk;
    if (Status == MtkMdPowerOk && (C->Cold || (Domain & MTK_MD_PWR_STATUS_MD))) {
        C->NeedsPowerOff = TRUE;
        Status = MtkMdPowerStartPlatform(&C->Ops, &C->Trace);
        if (Status == MtkMdPowerOk) {
            C->NeedsPowerOff = FALSE;
            C->Cold = FALSE;
        }
    }
    if (Status == MtkMdPowerOk) {
        C->Diag.Substep = MdmDiagSubPowerBootRails;
        /* md1_pmic_setting_on logs a regulator failure and goes on. */
        C->Diag.BootRailsStatus = (uint32_t)ConfigureModemBootRails(C);
        C->NeedsPowerOff = TRUE;
        C->Diag.Substep = MdmDiagSubPowerOn;
        Status = MtkMdPowerOn(&C->Ops, &C->Trace);
    }
    if (Status == MtkMdPowerOk) {
        (void)MtkCcciCcifRestoreLines(&C->Ap, C->CcifLines);
        KeMemoryBarrier();
        InterlockedExchange(&C->Interrupts, 1);
        C->Diag.Substep = MdmDiagSubPowerLetGo;
        Status = MtkMdPowerLetGo(&C->Ops, &C->Trace);
    }
    SyncPowerTrace(C, Status);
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
 * Servicing does not depend on the adapter being active: the stop path resets
 * the CCIF before it clears Interrupts. GSIV 142 (MD WDT) is edge. */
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

/* ccci_md_force_assert. */
static void ForceAssert(MDM_CONTROL *C, uint32_t Type, uint32_t P0, uint32_t P1, uint32_t P2)
{
    uint32_t Bytes = 0;
    volatile uint32_t *Shared = Region(C, MTK_SMEM_USER_RAW_FORCE_ASSERT, &Bytes);
    if (!Shared || Bytes < 16U || C->ForceAsserted)
        return;
    Shared[0] = Type;
    Shared[1] = P0;
    Shared[2] = P1;
    Shared[3] = P2;
    KeMemoryBarrier();
    (void)MtkCcciCcifSend(&C->Ap, MTK_CCIF_CH_SEQ_ERROR);
    C->ForceAsserted = TRUE;
    C->Diag.ForceAssertReason = Type;
}

/* port_send_msg_to_md on the control and system channels. */
static bool SendMessage(MDM_CONTROL *C, uint32_t Channel, uint32_t Message, uint32_t Value)
{
    uint8_t Packet[16];
    MdmFsPut32(Packet, 0xffffffffU);
    MdmFsPut32(Packet + 4, Message);
    MdmFsPut32(Packet + 8, Channel);
    MdmFsPut32(Packet + 12, Value);
    return QueueCcif(C, MDM_CONTROL_QUEUE, Packet, sizeof(Packet));
}

/* sys_msg_handler. The messages for other stock drivers (thermal, SCP, display)
 * have no receiver here; stock sends this channel nothing before READY
 * (port_proxy.c:1364). */
static void SystemMessage(MDM_CONTROL *C, uint32_t Message, uint32_t Value)
{
    switch (Message) {
    case MDM_GET_BATTERY_INFO:
        Value = MdmBatteryMilliVolts();
        break;
    case MDM_TEST_MD2AP:
    case MDM_TEST_L1CORE_MD2AP: /* port_sys_echo_test: the next number answers */
        ++Message;
        break;
    case MDM_SW_TX_POWER_REQ:
        C->TxPowerRequested = TRUE;
        return;
    default:
        C->Diag.SystemMessageDetail = Message;
        return;
    }
    if (C->Boot.State == MtkMdBootReady)
        (void)SendMessage(C, MDM_CCCI_SYSTEM_TX, Message, Value);
}

/* The stock port table finds the port by channel; the queue does not matter. */
static MTK_MD_EVENT_ID Deliver(MDM_CONTROL *C, const MTK_CCIF_PACKET *Packet)
{
    switch (Packet->Channel) {
    case MTK_CCCI_CONTROL_RX:
        if (Packet->Data1 == 0)
            return MtkMdBootClassifyControl(Packet->Data1, Packet->Reserved);
        /* fsm_ee_message_handler */
        if (MtkMdExceptionMessage(&C->Exception, C->CcifPacket, Packet->Bytes))
            (void)SendMessage(C, MTK_CCCI_CONTROL_TX, MTK_MD_EX, MTK_MD_EX_CHK_ID);
        break;
    case MDM_CCCI_SYSTEM_RX:
        SystemMessage(C, Packet->Data1, Packet->Reserved);
        break;
    case MD_VOICE_RX:
        if (!C->Hif.UseException && !C->ForceAsserted && C->Boot.State == MtkMdBootReady)
            MdmVoiceReceive(&C->Voice, C->CcifPacket, Packet->Bytes, KeQueryInterruptTime() / 10000U);
        break;
    case MDM_CCCI_AT_RX:
        /* Boot and exception drains do not own the MBIM control lock.
         * A channel can arrive on a queue other than MDM_AT_QUEUE. */
        if (C->ServingRuntime && C->Boot.State == MtkMdBootReady &&
            !C->Stopping && !C->Hif.UseException && !C->ForceAsserted)
            C->AtReceive(C->Context, C->CcifPacket + 16, Packet->Bytes - 16);
        break;
    case MDM_CCCI_FS_RX:
        if (!MdmFsIngest(&C->Fs, C->CcifPacket, Packet->Bytes))
            ForceAssert(C, MDM_ASSERT_USER, 0, 0, 0);
        MdmFsPump(&C->Fs);
        break;
    case MDM_CCCI_RPC_RX:
        C->RpcReplyBytes = MdmRpcReply(&C->Rpc, C->CcifPacket, Packet->Bytes);
        break;
    default:
        break;
    }
    return MtkMdEventNone;
}

/* A blocked port leaves its packets in the ring. The RPC thread sleeps until
 * its answer fits (port_send_skb_to_md blocking, port_rpc.c), which an exception
 * ends with -ETXTBSY. Nobody has the AT port open before READY, and it keeps
 * what comes (port_cfg.c PORT_F_CLOSE_NO_DROP_PKT). */
static bool PortBlocked(MDM_CONTROL *C, uint32_t Queue)
{
    if (Queue == MDM_AT_QUEUE)
        return C->Boot.State != MtkMdBootReady;
    if (Queue != MDM_RPC_QUEUE || !C->RpcReplyBytes)
        return false;
    if (C->Fault == MtkMdEeNone) {
        const MTK_CCIF_HIF_STATUS Status = MtkCcifHifSend(&C->Hif, &C->Ap, MDM_RPC_QUEUE,
            C->Rpc.Reply, C->RpcReplyBytes, C->Boot.State == MtkMdBootWaitHs2);
        if (Status == MtkCcifHifFull)
            return true;
        if (Status == MtkCcifHifOk || Status == MtkCcifHifPosted)
            RecordBootReply(C);
    }
    C->RpcReplyBytes = 0;
    return false;
}

/* One doorbell can cover several packets. Take one packet per queue in each
 * round so a hot queue cannot starve the others. Runtime callers yield after
 * this bounded pass; boot callers also return after traffic to check deadlines. */
static int Drain(MDM_CONTROL *C, MTK_MD_EVENT *Event)
{
    for (;;) {
        BOOLEAN More = FALSE, BudgetExhausted = FALSE;
        for (unsigned Round = 0; Round < MDM_DRAIN_ROUNDS && !C->Stopping; ++Round) {
            BOOLEAN RoundMore = FALSE;
            for (uint32_t Queue = 0; Queue < MTK_CCIF_QUEUES && !C->Stopping; ++Queue) {
                if (PortBlocked(C, Queue))
                    continue;
                MTK_CCIF_PACKET Packet;
                MTK_CCIF_HIF_STATUS Status = MtkCcifHifReceive(&C->Hif, Queue, C->CcifPacket,
                                                               sizeof(C->CcifPacket), &Packet);
                if (Status == MtkCcifHifEmpty)
                    continue;
                if (Status != MtkCcifHifOk && Status != MtkCcifHifSequenceGap) {
                    /* ccif_rx_collect leaves the ring on a read error. */
                    C->Diag.RingErrorStatus = (Queue << 16) | (uint32_t)Status;
                    continue;
                }
                More = RoundMore = TRUE;
                /* Never admit an audio ACK from a discontinuous stream. */
                Event->Id = Status == MtkCcifHifSequenceGap && Packet.Channel == MD_VOICE_RX ?
                            MtkMdEventNone : Deliver(C, &Packet);
                Event->Bytes = Packet.Bytes;
                Event->Data = C->CcifPacket;
                if (Status == MtkCcifHifSequenceGap) {
                    C->Diag.SequenceGapDetail = ((uint32_t)Packet.Channel << 16) | C->Hif.LastGapPrevious;
                    ForceAssert(C, MDM_ASSERT_SEQUENCE, Packet.Channel, C->Hif.LastGapPrevious, Packet.Sequence);
                }
                if (Event->Id != MtkMdEventNone)
                    return 1;
            }
            if (!RoundMore)
                break;
            if (Round + 1U == MDM_DRAIN_ROUNDS)
                BudgetExhausted = TRUE;
        }
        if (!More || InterlockedCompareExchange(&C->Stopping, 0, 0))
            return 0;
        if (C->ServingRuntime) {
            /* The caller will tick MBIM, SIM mux and voice before waiting. Keep
             * a wake for the next pass when the bounded ring budget ran out. */
            if (BudgetExhausted)
                KeSetEvent(&C->Wake, IO_NO_INCREMENT, FALSE);
            return 0;
        }
        /* Give the boot loop a chance to check its deadline even while
         * the modem has more service requests queued. */
        if (More && (C->Boot.State == MtkMdBootWaitHs1 || C->Boot.State == MtkMdBootWaitHs2))
            return 1; /* Event->Id is MtkMdEventNone */
    }
    return 0;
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
    MtkCcifHifRetryNotify(&C->Hif, &C->Ap);
    MdmFsPump(&C->Fs);
    const uint32_t Pending = (uint32_t)InterlockedExchange(&C->Pending, 0);
    /* md_fsm_exp_info starts the exception flow on D2H_EXCEPTION_INIT
     * and logs AP_MD_SEQ_ERROR without treating it as an exception. */
    if (Pending & (1U << MTK_CCIF_CH_D2H_EXCEPTION_INIT)) {
        C->Diag.ExceptionChannels = Pending;
        Event->Id = MtkMdEventException;
        return 1;
    }
    if (Pending & (1U << MTK_CCIF_CH_SRAM)) {
        MTK_CCIF_PACKET Packet;
        MTK_CCIF_HIF_STATUS Status = MtkCcifHifReadHandshake1(&C->Hif, &C->Ap, MTK_MD_RT_MD_QUERY_BYTES,
                                                              C->Handshake, sizeof(C->Handshake), &Packet);
        if (Status == MtkCcifHifSequenceGap)
            ForceAssert(C, MDM_ASSERT_SEQUENCE, Packet.Channel, C->Hif.LastGapPrevious, Packet.Sequence);
        if ((Status == MtkCcifHifOk || Status == MtkCcifHifSequenceGap) && Packet.Channel == MTK_CCCI_CONTROL_RX &&
            MtkMdBootClassifyControl(Packet.Data1, Packet.Reserved) == MtkMdEventHs1) {
            Event->Id = MtkMdEventHs1;
            Event->Bytes = Packet.Bytes;
            Event->Data = C->Handshake;
            return 1;
        }
    }
    return Drain(C, Event);
}

static int SendRuntime(void *Context, const uint8_t *Message, uint32_t Bytes, int QueryValid)
{
    MDM_CONTROL *C = Context;
    MTK_MD_HS1 Hs1;
    MTK_MD_HS2 Hs2;
    MTK_MD_RT_RESULT Result = {0};
    MTK_MD_BOOT_ENV Env;
    uint8_t Payload[256];
    uint32_t RegionBytes = 0;
    void *Destination = Region(C, MTK_SMEM_USER_RAW_RUNTIME_DATA, &RegionBytes);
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
    /* This modem asserts on the short reply that stock would send without the
     * feature data (its ccci_hs.c:651). Send none, so that the start ends with
     * the real reason in RuntimeBuildStatus. */
    C->Diag.RuntimeBuildStatus = UINT32_MAX;
    if (!QueryValid || !Destination || !RpcRandom(&Env.RandomSeed))
        return -1;
    MTK_MD_RT_STATUS Built = MtkMdRuntimeParseHs1(Message, Bytes, &Hs1);
    if (Built == MtkMdRtOk)
        Built = MtkMdRuntimeBuild(&C->Layout, &Env, &Hs1, C->FeatureRecords, sizeof(C->FeatureRecords), &Result);
    if (Built == MtkMdRtOk && Result.Bytes > RegionBytes)
        Built = MtkMdRtTooSmall;
    if (Built == MtkMdRtOk)
        Built = MtkMdRuntimeBuildHs2(&C->Layout, Result.MultiMdMpu, Payload, sizeof(Payload), &Hs2);
    C->Diag.RuntimeBuildStatus = (uint32_t)Built;
    if (Built != MtkMdRtOk)
        return -1;
    RtlCopyMemory(Destination, C->FeatureRecords, Result.Bytes);
    KeMemoryBarrier();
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
    /* A busy doorbell is only logged by md_ccif_send; it stays in RuntimeStatus. */
    return (int)MtkCcifHifWriteHandshake2(&C->Hif, &C->Ap, MTK_MD_RT_MD_QUERY_BYTES, Payload, Hs2.PayloadBytes,
                                          MTK_CCCI_CONTROL_TX);
}

static uint64_t NowMs(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
    return KeQueryInterruptTime() / 10000U;
}

static void WaitMs(void *Context, uint32_t Milliseconds)
{
    LARGE_INTEGER Interval = {.QuadPart = -(LONGLONG)Milliseconds * 10000};
    (void)KeWaitForSingleObject(&((MDM_CONTROL *)Context)->Wake, Executive, KernelMode, FALSE, &Interval);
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

static int StopRequested(void *Context)
{
    return IsStopping(Context);
}

static NTSTATUS InterfaceArrived(PVOID Notification, PVOID Context)
{
    UNREFERENCED_PARAMETER(Notification);
    KeSetEvent(Context, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

/* Calls Try again for every device of the class, present or arriving, while it
 * returns STATUS_PENDING, or after the recheck interval. */
static NTSTATUS WaitFor(MDM_CONTROL *C, const GUID *Interface, NTSTATUS (*Try)(MDM_CONTROL *C),
                        PLARGE_INTEGER Recheck)
{
    PVOID Notification = NULL;
    NTSTATUS Status;
    while ((Status = IsStopping(C) ? STATUS_CANCELLED : Try(C)) == STATUS_PENDING) {
        if (IsStopping(C)) {
            Status = STATUS_CANCELLED;
            break;
        }
        if (!Notification) {
            Status = IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange,
                PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES, (PVOID)Interface,
                WdfDriverWdmGetDriverObject(WdfGetDriver()), InterfaceArrived, &C->Wake, &Notification);
            if (!NT_SUCCESS(Status))
                break;
            C->Diag.Status = (uint32_t)STATUS_PENDING;
            C->Report(C->Context);
        }
        (void)KeWaitForSingleObject(&C->Wake, Executive, KernelMode, FALSE, Recheck);
    }
    if (Notification)
        (void)IoUnregisterPlugPlayNotificationEx(Notification);
    C->Diag.Status = (uint32_t)Status;
    return Status;
}

/* ccci_rpcd has md1drdi before it takes a request (0x9238-0x9338); without it
 * the modem can assert (dmmgr_amms_v2.c:574). Wait for storage to become
 * readable, and stop the start if neither available image can supply it. */
static NTSTATUS LoadDrdi(MDM_CONTROL *C)
{
    uint8_t *Image = NULL;
    if (C->Rpc.Drdi)
        return STATUS_SUCCESS;
    const uint64_t Start = NowMs(C);
    const NTSTATUS Status = MdmDiskLoadDrdi(C->CheckHeader, C->CheckHeaderBytes, StopRequested, C,
                                           &Image, &C->Rpc.DrdiBytes);
    C->Diag.DrdiLoadMs += (uint32_t)(NowMs(C) - Start);
    C->Rpc.Drdi = Image;
    C->Diag.DrdiLoadStatus = (uint32_t)Status;
    return MdmDiskNotReady(Status) ? STATUS_PENDING : Status;
}

/* ccci_mdinit waits without a limit for its NVRAM before it starts the modem
 * (check_nvram_ready, 0x2d5b0). The internal disk may arrive after this
 * driver; a drive that cannot be read ends the start. */
static NTSTATUS ImportNvram(MDM_CONTROL *C)
{
    C->Diag.Stage = MdmDiagStageBootImport;
    C->Diag.NvImportStatus = MdmDiskImportNvram(&C->Files, StopRequested, C, &C->Diag.NvImportCount);
    if (IsStopping(C))
        return STATUS_CANCELLED;
    if (!C->Diag.NvImportStatus)
        return STATUS_SUCCESS;
    return MdmDiskMissing(C->Diag.NvImportStatus) ? STATUS_PENDING : STATUS_DEVICE_DATA_ERROR;
}

static uint64_t LastBootReply(void *Context)
{
    return ((const MDM_CONTROL *)Context)->LastBootReplyTime;
}

NTSTATUS MdmControlStart(MDM_CONTROL *C)
{
    /* On the modem thread: a PnP callback must not wait for prm.sys or a disk. */
    RtlZeroMemory(&C->Prm, sizeof(C->Prm));
    RtlZeroMemory(&C->Trace, sizeof(C->Trace));
    RtlZeroMemory(&C->Diag, sizeof(C->Diag));
    RtlZeroMemory(&C->Exception, sizeof(C->Exception));
    C->Fault = MtkMdEeNone;
    RtlZeroMemory(C->FaultStatus, sizeof(C->FaultStatus));
    RtlZeroMemory(C->FaultMpu, sizeof(C->FaultMpu));
    C->FaultSequence = C->RpcReplyBytes = 0;
    C->LastBootReplyTime = 0;
    C->NotifyRetryUntil = 0;
    C->ForceAsserted = C->TxPowerRequested = FALSE;
    C->Fs.Requests = C->Fs.Rejected = 0;
    C->Files.Server.Operations = 0;
    C->Files.Server.Failures = C->Files.Server.LastOp = C->Files.Server.FailedOp = 0;
    C->Files.Server.FailedStatus = 0;
    C->Rpc.Operations = C->Rpc.LastOp = C->Rpc.RefusedOp = C->Rpc.DrdiPairs = C->Rpc.DrdiStatus = 0;
    C->Diag.Stage = MdmDiagStageBootPrmWait;
    /* PnP can announce the device before ExGetPrmInterface is callable.
       Recheck readiness on this passive thread even without another arrival. */
    LARGE_INTEGER PrmRecheck = {.QuadPart = -1000000LL}; /* 100 ms, or wake sooner on arrival/stop. */
    NTSTATUS Status = WaitFor(C, &GUID_PRM_DEVICE, DiscoverPrm, &PrmRecheck);
    /* Disk arrival can precede a readable GPT or firmware sector. */
    LARGE_INTEGER DiskRecheck = {.QuadPart = -2500000LL}; /* 250 ms. */
    if (NT_SUCCESS(Status))
        Status = WaitFor(C, &GUID_DEVINTERFACE_DISK, ImportNvram, &DiskRecheck);
    if (NT_SUCCESS(Status))
        Status = WaitFor(C, &GUID_DEVINTERFACE_DISK, LoadDrdi, &DiskRecheck);
    if (IsStopping(C))
        return STATUS_CANCELLED;
    if (!NT_SUCCESS(Status))
        return Status;
    const MTK_MD_BOOT_OPS Ops = {C, StartHif, ClearViolation, StartPower, NextEvent, DropEvents,
                                 SendRuntime, NowMs, WaitMs, BootStage, LastBootReply};
    MTK_MD_BOOT_RESULT Result = MtkMdBootStart(&C->Boot, &Ops);
    Status = Result == MtkMdBootOk ? STATUS_SUCCESS :
             Result == MtkMdBootStopped ? STATUS_CANCELLED : STATUS_DEVICE_HARDWARE_ERROR;
    switch (Result) {
    case MtkMdBootStartFailed: /* stock reports it as a handshake 1 timeout */
    case MtkMdBootHs1Timeout: C->Fault = MtkMdEeHs1Timeout; break;
    case MtkMdBootHs2Timeout: C->Fault = MtkMdEeHs2Timeout; break;
    case MtkMdBootWatchdog: C->Fault = MtkMdEeWatchdog; break;
    case MtkMdBootEarlyException: C->Fault = MtkMdEeException; break;
    default: break;
    }
    C->Diag.BootResult = (uint32_t)Result;
    C->Diag.RuntimeStatus = (uint32_t)C->Boot.RuntimeStatus;
    C->Diag.Hs1Bytes = C->Boot.Hs1Bytes;
    C->Diag.Hs1TimeDetail = C->Boot.Hs1Ms;
    C->Diag.WaitTimeDetail = C->Boot.WaitMs;
    C->Diag.BootLastReplyMs = C->Boot.LastReplyMs;
    C->Diag.BootNotifyPending = C->Hif.NotifyPending;
    C->Diag.BootNotifyDeferred = C->Hif.NotifyDeferred;
    C->Diag.BootNotifyKicks = C->Hif.NotifyKicks;
    if (C->Hif.NotifyPending)
        C->NotifyRetryUntil = NowMs(C) + MDM_NOTIFY_WINDOW_MS;
    C->Diag.BootState = (uint32_t)C->Boot.State;
    C->Diag.Status = (uint32_t)Status;
    if (Result == MtkMdBootOk)
        C->Diag.Stage = MdmDiagStageReady;
    return Status;
}

static uint32_t ServiceException(void *Context)
{
    MDM_CONTROL *C = Context;
    MTK_MD_EVENT Ignored;
    const uint32_t Pending = (uint32_t)InterlockedExchange(&C->Pending, 0);
    MdmFsPump(&C->Fs);
    while (Drain(C, &Ignored)) {
    }
    return Pending;
}

static void SendException(void *Context, uint32_t Channel)
{
    MDM_CONTROL *C = Context;
    if (Channel == MTK_CCIF_CH_H2D_EXCEPTION_CLEARQ_ACK)
        (void)MtkCcifHifEnterException(&C->Hif);
    (void)MtkCcciCcifSend(&C->Ap, Channel);
}

static uint32_t ReadExceptionRecord(void *Context, uint8_t *Record, uint32_t Bytes)
{
    uint32_t RegionBytes = 0;
    const void *Shared = Region(Context, MTK_SMEM_USER_RAW_MDSS_DBG, &RegionBytes);
    if (!Shared)
        return 0;
    Bytes = min(Bytes, RegionBytes);
    RtlCopyMemory(Record, Shared, Bytes);
    return Bytes;
}

C_ASSERT(MTK_MD_EE_SRAM_WORDS == MTK_CCIF_SRAM_DUMP_WORDS);
static void ReadExceptionSram(void *Context, uint32_t Words[MTK_MD_EE_SRAM_WORDS])
{
    (void)MtkCcifHifDumpSram(&((MDM_CONTROL *)Context)->Ap, Words);
}

void MdmControlException(MDM_CONTROL *C)
{
    static const uint16_t Mpu[] = {0x1f0, 0x1f8, 0x1fc};
    const MTK_MD_EXCEPTION_OPS Ops = {C, ServiceException, SendException, ClearViolation, ReadExceptionRecord,
                                      ReadExceptionSram, StopRequested, NowMs, WaitMs};
    if (C->Fault == MtkMdEeNone || !C->CcifReady)
        return;
    /* Before mtk_clear_md_violation. */
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(Mpu); ++Index)
        (void)ReadPhysical(C, MDM_EMI_MPU + Mpu[Index], &C->FaultMpu[Index]);
    uint32_t Bytes = 0;
    const uint32_t *Ccci = Region(C, MTK_SMEM_USER_RAW_MDCCCI_DBG, &Bytes);
    C->FaultSequence = Ccci && Bytes >= 0x38U ? Ccci[0x34 / 4] : 0; /* CCCI_SMEM_OFFSET_SEQERR */
    MtkMdExceptionRun(&C->Exception, &Ops, C->Fault, C->Diag.ExceptionChannels, !C->Boot.Hs1Got);
    (void)MtkMdPowerBootStatus(&C->Ops, C->FaultStatus);
}

void MdmControlCancel(MDM_CONTROL *C)
{
    InterlockedExchange(&C->Stopping, 1);
    KeSetEvent(&C->Wake, IO_NO_INCREMENT, FALSE);
}

const MDM_DIAG *MdmControlDiag(MDM_CONTROL *C)
{
    MDM_DIAG *Diag = &C->Diag;
    Diag->FsRequestFlags = C->Files.Server.Operations;
    Diag->FsRequestCount = C->Fs.Requests;
    Diag->FsRejectedCount = C->Fs.Rejected;
    Diag->FsLastRequest = C->Files.Server.LastOp;
    Diag->FsFailedRequest = C->Files.Server.FailedOp;
    Diag->FsFailedStatus = (uint32_t)C->Files.Server.FailedStatus;
    Diag->RpcRequestFlags = C->Rpc.Operations;
    Diag->RpcLastRequest = C->Rpc.LastOp;
    Diag->RpcRefusedRequest = C->Rpc.RefusedOp;
    Diag->DrdiStatus = C->Rpc.DrdiStatus;
    return Diag;
}

NTSTATUS MdmControlResetData(MDM_CONTROL *C)
{
    NTSTATUS Status = Release(C); /* what MdmControlStop could not return */
    if (NT_SUCCESS(Status))
        Status = Acquire(C);
    if (!NT_SUCCESS(Status))
        return Status;
    MTK_MD_POWER_STATUS Reset = MtkMdPowerDpmaifClocksOff(&C->Ops, &C->Trace);
    if (Reset == MtkMdPowerOk)
        Reset = MtkMdPowerDpmaifReset(&C->Ops, &C->Trace);
    if (C->Trace.FailedStep)
        C->StopStep = C->Trace.FailedStep;
    NTSTATUS Lease = Release(C);
    return Reset == MtkMdPowerOk ? Lease : STATUS_DEVICE_HARDWARE_ERROR;
}

/* ccif_stop: ccci_reset_ccif_hw drops busy, channel and interrupt state, then
 * the clocks go off. A CCIF that is not reset can still raise its level lines,
 * so it stays clocked and serviced. */
static void StopCcif(MDM_CONTROL *C)
{
    if (MtkMdPowerCcifReset(&C->Ops, &C->Trace) != MtkMdPowerOk)
        return;
    (void)ResetSram(C);
    InterlockedExchange(&C->Interrupts, 0);
    C->FenceInterrupts(C->Context);
    (void)MtkMdPowerCcifClocksOff(&C->Ops, &C->Trace);
    C->CcifPowered = FALSE;
}

NTSTATUS MdmControlStop(MDM_CONTROL *C)
{
    C->CcifReady = FALSE;
    C->StopStep = 0;
    MdmFsCloseAll(&C->Files.Server);
    MdmFsReset(&C->Fs);
    /* Recover a previous failed return before attempting a new lease. */
    NTSTATUS Status = Release(C);
    if (Status == STATUS_SUCCESS && (C->NeedsPowerOff || C->CcifPowered)) {
        Status = Acquire(C);
        if (NT_SUCCESS(Status)) {
            C->Trace.FailedStep = 0;
            if (C->NeedsPowerOff && MtkMdPowerOff(&C->Ops, &C->Trace) == MtkMdPowerOk)
                C->NeedsPowerOff = FALSE;
            C->StopStep = C->Trace.FailedStep;
            if (!C->NeedsPowerOff && C->CcifPowered)
                StopCcif(C);
            if (C->Trace.FailedStep)
                C->StopStep = C->Trace.FailedStep;
            Status = Release(C);
        }
    }
    if (C->NeedsPowerOff)
        return NT_SUCCESS(Status) ? STATUS_DEVICE_HARDWARE_ERROR : Status;
    MtkMdBootSetStopped(&C->Boot);
    return Status;
}

VOICE_WRITE MdmControlVoiceSend(void *Context, uint8_t *Frame, uint32_t Bytes)
{
    MDM_CONTROL *C = Context;
    if (C->Stopping || C->ForceAsserted || C->Hif.UseException || C->Boot.State != MtkMdBootReady ||
        C->Fault != MtkMdEeNone || (Bytes != MD_VOICE_ON_BYTES && Bytes != MD_VOICE_OFF_BYTES))
        return VoiceIoFailed;
    MTK_CCIF_HIF_STATUS Result = MtkCcifHifSend(&C->Hif, &C->Ap, MD_VOICE_QUEUE, Frame, Bytes, 0);
    if (Result == MtkCcifHifFull) return VoiceNoSpace;
    if (Result == MtkCcifHifPosted) C->VoiceNotify = TRUE;
    return Result == MtkCcifHifOk || Result == MtkCcifHifPosted ? VoicePosted : VoiceIoFailed;
}

BOOLEAN MdmControlService(MDM_CONTROL *C)
{
    /* Once enqueued, only retry the doorbell. Reposting SpeechOn would
     * invalidate the one outstanding ACK rule. */
    if (C->VoiceNotify && !C->Stopping && !C->Hif.UseException && C->Boot.State == MtkMdBootReady) {
        MTK_CCCI_CCIF_STATUS Bell = MtkCcciCcifSend(&C->Ap, MD_VOICE_QUEUE);
        if (Bell == MtkCcciCcifSuccess || Bell == MtkCcciCcifBusy) C->VoiceNotify = FALSE;
    }
    MTK_MD_EVENT Event;
    C->ServingRuntime = TRUE;
    /* A repeated handshake message is dropped: stock takes one only while it
     * starts the modem. */
    while (C->Boot.State == MtkMdBootReady && NextEvent(C, &Event)) {
        if (Event.Id == MtkMdEventStop)
            break;
        if (Event.Id == MtkMdEventException || Event.Id == MtkMdEventWatchdog) {
            C->Fault = Event.Id == MtkMdEventException ? MtkMdEeException : MtkMdEeWatchdog;
            MtkMdBootSetException(&C->Boot);
        }
    }
    C->ServingRuntime = FALSE;
    /* ccci_swtp.c repeats its answer until the modem is READY. The stock device
     * tree has no swtp node: SWTP_NO_TX_POWER. */
    if (C->Boot.State == MtkMdBootReady && !C->Stopping && C->TxPowerRequested &&
        SendMessage(C, MDM_CCCI_SYSTEM_TX, MDM_SW_TX_POWER, 1))
        C->TxPowerRequested = FALSE;
    return C->Boot.State == MtkMdBootReady;
}

bool MdmControlSendAt(MDM_CONTROL *C, const uint8_t *Data, size_t Length)
{
    uint8_t Packet[16 + AT_ENGINE_MAX_COMMAND + AT_ENGINE_MAX_PAYLOAD];
    if (!Data || !Length || Length > sizeof(Packet) - 16 || C->Stopping || C->Boot.State != MtkMdBootReady)
        return false;
    RtlZeroMemory(Packet, 16);
    MdmFsPut32(Packet + 4, (uint32_t)Length + 16U);
    MdmFsPut32(Packet + 8, MTK_CCCI_AT_TX);
    RtlCopyMemory(Packet + 16, Data, Length);
    bool Sent = QueueCcif(C, MDM_AT_QUEUE, Packet, (uint32_t)Length + 16);
    /* Both SIMs share this ring. A busy doorbell can strand the second
     * frame if the peer has just drained the first. Only retry the signal. */
    if (Sent && (C->Hif.NotifyPending & (1U << MDM_AT_QUEUE)))
        C->NotifyRetryUntil = NowMs(C) + MDM_NOTIFY_WINDOW_MS;
    RtlSecureZeroMemory(Packet, Length + 16);
    return Sent;
}
