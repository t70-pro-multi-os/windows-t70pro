/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "MdmControl.h"
#include <Library/MtkMdPrm.h>
#include <bcrypt.h>
#include "AtEngine.h"

#define MDM_TAG 'mDkM'
#define MDM_AT_QUEUE 5U
#define MDM_FS_QUEUE 4U
#define MDM_CCCI_AT_RX 10U
#define MDM_CCCI_AT_TX 12U
#define MDM_CCCI_FS_RX 14U
#define MDM_CCCI_RPC_RX 32U

static GUID PrmHandler = MTK_MD_PRM_HANDLER_GUID;

static void Put32(uint8_t *At, uint32_t Value)
{
    At[0] = (uint8_t)Value;
    At[1] = (uint8_t)(Value >> 8);
    At[2] = (uint8_t)(Value >> 16);
    At[3] = (uint8_t)(Value >> 24);
}

static uint32_t Get32(const uint8_t *At)
{
    return (uint32_t)At[0] | (uint32_t)At[1] << 8 | (uint32_t)At[2] << 16 | (uint32_t)At[3] << 24;
}

static void *Map(uint64_t Address, uint32_t Bytes, ULONG Access)
{
    PHYSICAL_ADDRESS Physical = {.QuadPart = (LONGLONG)Address};
    return MmMapIoSpaceEx(Physical, Bytes, Access | PAGE_NOCACHE);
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
        if (Status != STATUS_PRM_CONCURRENT_OPERATION || Attempt == 49)
            break;
        DelayUs(Context, 1000);
    }
    if (Status != STATUS_SUCCESS || EfiStatus != 0 || Request.Completed != 1)
        return -1;
    RtlCopyMemory(Out, Request.Reply, sizeof(Request.Reply));
    return 0;
}

static NTSTATUS BindPower(MDM_CONTROL *Control, WDFDEVICE Device)
{
    PWSTR Links = NULL;
    BOOLEAN Found = FALSE;
    NTSTATUS Status = ExGetPrmInterface(PRM_INTERFACE_V1, &Control->Prm);
    if (!NT_SUCCESS(Status) || !Control->Prm.QueryHandler || !Control->Prm.InvokeHandler)
        return STATUS_NOT_SUPPORTED;
    Status = Control->Prm.QueryHandler(&PrmHandler, &Found);
    if (!NT_SUCCESS(Status) || !Found)
        return STATUS_NOT_SUPPORTED;

    Status = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_MTK_MD_POWER, NULL, 0, &Links);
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

static bool FsSend(void *Context, uint8_t *Packet, uint32_t Bytes)
{
    MDM_CONTROL *C = Context;
    return MtkCcifHifSend(&C->Hif, &C->Ap, MDM_FS_QUEUE, Packet, Bytes,
                          C->Boot.State == MtkMdBootWaitHs2) == MtkCcifHifOk;
}

static int32_t FsDispatch(void *Context, uint32_t Op, const MDM_FS_ARG *Args,
                          uint32_t Count, MDM_FS_RESULT *Result)
{
    return MdmFsDispatch(&((MDM_CONTROL *)Context)->Files, Op, Args, Count, Result);
}

NTSTATUS MdmControlPrepare(MDM_CONTROL *Control, WDFDEVICE Device, MDM_VIEW Ap, MDM_VIEW Md,
                           const MDM_VIEW *Handoff, const MDM_VIEW *Runtime)
{
    NTSTATUS Status = ParseHandoff(Control, Handoff, Runtime);
    if (NT_SUCCESS(Status))
        Status = BindPower(Control, Device);
    if (NT_SUCCESS(Status))
        Status = MdmFsInitialize(&Control->Files, WdfDeviceWdmGetPhysicalDevice(Device));
    if (!NT_SUCCESS(Status))
        return Status;
    Control->Ap = (MTK_CCCI_CCIF_IO){Ap.Va, ReadCcif, WriteCcif};
    Control->Md = (MTK_CCCI_CCIF_IO){Md.Va, ReadCcif, WriteCcif};
    Control->Fs.Context = Control;
    Control->Fs.Send = FsSend;
    Control->Fs.Dispatch = FsDispatch;
    Control->Cold = TRUE;
    MtkMdBootInitialize(&Control->Boot, MTK_MD_RT_MD_QUERY_BYTES);
    return STATUS_SUCCESS;
}

void MdmControlRelease(MDM_CONTROL *Control)
{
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
}

static NTSTATUS Acquire(MDM_CONTROL *Control)
{
    if (!Control->Power.Acquire)
        return STATUS_DEVICE_NOT_READY;
    return Control->Power.Acquire(Control->Power.Header.Context, &Control->PowerToken);
}

static void Release(MDM_CONTROL *Control)
{
    (void)Control->Power.Release(Control->Power.Header.Context, Control->PowerToken);
    Control->PowerToken = 0;
}

static int StartHif(void *Context)
{
    MDM_CONTROL *C = Context;
    if (!NT_SUCCESS(Acquire(C)))
        return -1;
    MTK_MD_POWER_STATUS Status = MtkMdPowerOk;
    if (C->Cold) {
        C->NeedsPowerOff = TRUE;
        Status = MtkMdPowerStartPlatform(&C->Ops, &C->Trace);
        if (Status == MtkMdPowerOk) {
            C->NeedsPowerOff = FALSE;
            C->Cold = FALSE;
        }
    }
    if (Status == MtkMdPowerOk)
        Status = MtkMdPowerCcifClocksOn(&C->Ops, &C->Trace);
    if (Status == MtkMdPowerOk)
        Status = MtkMdPowerCcifReset(&C->Ops, &C->Trace);
    if (Status == MtkMdPowerOk)
        Status = MtkMdPowerDpmaifClocksOn(&C->Ops, &C->Trace);
    if (Status == MtkMdPowerOk)
        Status = MtkMdPowerDpmaifReset(&C->Ops, &C->Trace);
    if (Status == MtkMdPowerOk)
        Status = MtkMdPowerDpmaifWakeup(&C->Ops, &C->Trace);
    Release(C);
    if (Status != MtkMdPowerOk)
        return -1;

    const MTK_MD_SMEM_REGION *Debug = MtkMdSmemFind(&C->Layout, MTK_SMEM_USER_RAW_MDSS_DBG);
    if (!Debug || MtkCcifHifResetSram(&C->Ap, &C->Md, Debug->MdView, Debug->Size) != MtkCcifHifOk)
        return -1;
    C->CcifReady = TRUE;
    return C->StartData(C->Context);
}

static int StartPower(void *Context, int FirstBoot)
{
    MDM_CONTROL *C = Context;
    MTK_MD_SMEM_RANGE Ranges[MTK_MD_SMEM_NC_REGIONS + MTK_MD_SMEM_C_REGIONS];
    uint32_t Count = 0, NormalBytes = 0, ExceptionBytes = 0;
    void *Normal = Region(C, MTK_SMEM_USER_CCISM_MCU, &NormalBytes);
    void *Exception = Region(C, MTK_SMEM_USER_CCISM_MCU_EXP, &ExceptionBytes);
    if (!Normal || !Exception || MtkMdSmemClearPlan(&C->Layout, FirstBoot, Ranges,
        RTL_NUMBER_OF(Ranges), &Count) != MtkMdSmemOk)
        return -1;
    for (uint32_t Index = 0; Index < Count; ++Index)
        if (!SharedAddress(C, Ranges[Index].ApPhys, Ranges[Index].Bytes))
            return -1;
    for (uint32_t Index = 0; Index < Count; ++Index)
        RtlZeroMemory(SharedAddress(C, Ranges[Index].ApPhys, Ranges[Index].Bytes), Ranges[Index].Bytes);
    if (MtkCcifHifInitialize(&C->Hif, Normal, NormalBytes, Exception, ExceptionBytes) != MtkCcifHifOk)
        return -1;

    uint64_t DbmPa = 0;
    uint8_t Dbm[MTK_MD_RT_DBM_BYTES];
    if (MtkMdRuntimeBuildDbm(&C->Layout, Dbm, sizeof(Dbm), &DbmPa) == MtkMdRtOk) {
        void *DbmVa = SharedAddress(C, DbmPa, sizeof(Dbm));
        if (!DbmVa)
            return -1;
        RtlCopyMemory(DbmVa, Dbm, sizeof(Dbm));
    }
    if (!NT_SUCCESS(Acquire(C)))
        return -1;
    C->NeedsPowerOff = TRUE;
    MTK_MD_POWER_STATUS Status = MtkMdPowerOn(&C->Ops, &C->Trace);
    if (Status == MtkMdPowerOk) {
        KeMemoryBarrier();
        InterlockedExchange(&C->Interrupts, 1);
        Status = MtkMdPowerLetGo(&C->Ops, &C->Trace);
    }
    Release(C);
    return Status == MtkMdPowerOk ? 0 : -1;
}

BOOLEAN MdmControlInterrupt(MDM_CONTROL *C, unsigned Line)
{
    if (!InterlockedCompareExchange(&C->Interrupts, 0, 0))
        return FALSE;
    if (Line == 3) {
        InterlockedExchange(&C->Watchdog, 1);
        return TRUE;
    }
    MTK_CCCI_CCIF_RX Rx;
    if (MtkCcciCcifReadAndAcknowledge(&C->Ap, Line ? MtkCcciCcifExceptionInterrupt :
                                                   MtkCcciCcifDataInterrupt, &Rx) != MtkCcciCcifSuccess)
        return FALSE;
    if (!Rx.AckMask)
        return FALSE;
    InterlockedOr(&C->Pending, (LONG)Rx.AckMask);
    return TRUE;
}

static void ReplyRpc(MDM_CONTROL *C, const MTK_CCIF_PACKET *Pkt)
{
    if (Pkt->Bytes < 24 || Pkt->Bytes > 2048 || Pkt->Bytes != Pkt->Data1 || Pkt->Reserved >= 2)
        return;
    const uint32_t Code = Get32(C->CcifPacket + 16);
    const uint32_t Count = Get32(C->CcifPacket + 20);
    uint32_t Offset = 24;
    bool Valid = Count <= 6;
    for (uint32_t I = 0; Valid && I < Count; ++I) {
        Valid = Offset <= Pkt->Bytes - 4;
        if (Valid) {
            const uint32_t Length = Get32(C->CcifPacket + Offset);
            Offset += 4;
            const uint32_t Padded = (Length + 3U) & ~3U;
            Valid = Length <= Pkt->Bytes - Offset && Padded <= Pkt->Bytes - Offset;
            if (Valid)
                Offset += Padded;
        }
    }
    Valid &= Offset == Pkt->Bytes;
    uint8_t Reply[128] = {0};
    MDM_FS_RESULT Out = {Reply, 24, sizeof(Reply), 0};
    if (Valid && Count == 1 && Code == 0x4012U) { /* IPC_RPC_TRNG */
        uint32_t Random = 0;
        NTSTATUS Nt = BCryptGenRandom(NULL, (PUCHAR)&Random, sizeof(Random), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        uint32_t Status = NT_SUCCESS(Nt) ? 0 : UINT32_C(0xfffffffb);
        (void)MdmFsAppendWord(&Out, Status);
        (void)MdmFsAppendWord(&Out, Status ? Status : Random);
    } else if (Valid && Count == 1 && Code == 0x400eU &&
               Get32(C->CcifPacket + 24) == 66) { /* IPC_RPC_DTSI_QUERY_OP */
        // The stock tablet DT has no mediatek,md_attr_node.
        uint8_t Missing[68];
        RtlFillMemory(Missing, sizeof(Missing), 0x0f);
        (void)MdmFsAppendWord(&Out, 0);
        (void)MdmFsAppend(&Out, Missing, sizeof(Missing));
    } else {
        const uint32_t Error = Valid ? UINT32_MAX : UINT32_C(0xfffffffe);
        (void)MdmFsAppendWord(&Out, Error);
        if (Code == 0x400eU || Code == 0x400dU || Code == 0x4012U)
            (void)MdmFsAppendWord(&Out, Error);
    }
    Put32(Reply + 4, Out.Bytes);
    Put32(Reply + 8, MTK_CCCI_RPC_TX);
    Put32(Reply + 12, Pkt->Reserved);
    Put32(Reply + 16, Code | 0xffff0000U);
    Put32(Reply + 20, Out.Count);
    (void)MtkCcifHifSend(&C->Hif, &C->Ap, 1, Reply, Out.Bytes,
                         C->Boot.State == MtkMdBootWaitHs2);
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
    if (Pending & ((1U << MTK_CCIF_CH_D2H_EXCEPTION_INIT) | (1U << MTK_CCIF_CH_SEQ_ERROR))) {
        Event->Id = MtkMdEventException;
        return 1;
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
                Event->Id = MtkMdEventException;
                return 1;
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
        LARGE_INTEGER Now, Counter = KeQueryPerformanceCounter(NULL);
        KeQuerySystemTimePrecise(&Now);
        uint64_t Unix100ns = (uint64_t)Now.QuadPart - UINT64_C(116444736000000000);
        Env.UnixSeconds = (int64_t)(Unix100ns / 10000000);
        Env.Microseconds = (uint32_t)(Unix100ns % 10000000) / 10;
        Env.ArchCounter = (uint64_t)Counter.QuadPart;
        uint32_t RegionBytes = 0;
        void *Destination = Region(C, MTK_SMEM_USER_RAW_RUNTIME_DATA, &RegionBytes);
        if (!Destination || !NT_SUCCESS(BCryptGenRandom(NULL, (PUCHAR)&Env.RandomSeed,
            sizeof(Env.RandomSeed), BCRYPT_USE_SYSTEM_PREFERRED_RNG)) ||
            MtkMdRuntimeParseHs1(Message, Bytes, &Hs1) != MtkMdRtOk ||
            MtkMdRuntimeBuild(&C->Layout, &Env, &Hs1, C->FeatureRecords,
                              sizeof(C->FeatureRecords), &Result) != MtkMdRtOk ||
            Result.Bytes > RegionBytes)
            return -1;
        RtlCopyMemory(Destination, C->FeatureRecords, Result.Bytes);
        KeMemoryBarrier();
    }
    if (MtkMdRuntimeBuildHs2(&C->Layout, Result.MultiMdMpu, Payload, sizeof(Payload), &Hs2) != MtkMdRtOk ||
        MtkCcifHifWriteHandshake2(&C->Hif, &C->Ap, MTK_MD_RT_MD_QUERY_BYTES, Payload,
                                  Hs2.PayloadBytes, MTK_CCCI_CONTROL_TX) != MtkCcifHifOk)
        return -1;
    return 0;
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
    const MDM_CONTROL *C = Context;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "MtkWwan: boot state %u detail %lu power step %lu\n",
               (unsigned)State, (ULONG)Detail, (ULONG)C->Trace.FailedStep);
}

NTSTATUS MdmControlStart(MDM_CONTROL *C)
{
    MTK_MD_BOOT_OPS Ops = {C, StartHif, StartPower, NextEvent, DropEvents, NULL, SendRuntime,
                          SleepMs, BootStage};
    MTK_MD_BOOT_RESULT Result = MtkMdBootStart(&C->Boot, &Ops);
    return Result == MtkMdBootOk ? STATUS_SUCCESS :
           Result == MtkMdBootStopped ? STATUS_CANCELLED : STATUS_DEVICE_HARDWARE_ERROR;
}

NTSTATUS MdmControlResetData(MDM_CONTROL *C)
{
    NTSTATUS Status = Acquire(C);
    if (!NT_SUCCESS(Status))
        return Status;
    MTK_MD_POWER_STATUS Reset = MtkMdPowerDpmaifReset(&C->Ops, &C->Trace);
    Release(C);
    return Reset == MtkMdPowerOk ? STATUS_SUCCESS : STATUS_DEVICE_HARDWARE_ERROR;
}

NTSTATUS MdmControlStop(MDM_CONTROL *C)
{
    InterlockedExchange(&C->Interrupts, 0);
    C->CcifReady = FALSE;
    MdmFsCloseFiles(&C->Files);
    MdmFsReset(&C->Fs);
    if (!C->NeedsPowerOff) {
        MtkMdBootSetStopped(&C->Boot);
        return STATUS_SUCCESS;
    }
    NTSTATUS Status = Acquire(C);
    if (!NT_SUCCESS(Status))
        return Status;
    MTK_MD_POWER_STATUS Power = MtkMdPowerOff(&C->Ops, &C->Trace);
    Release(C);
    if (Power != MtkMdPowerOk)
        return STATUS_DEVICE_HARDWARE_ERROR;
    C->NeedsPowerOff = FALSE;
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
    Put32(Packet + 4, (uint32_t)Length + 16U);
    Put32(Packet + 8, MDM_CCCI_AT_TX);
    RtlCopyMemory(Packet + 16, Data, Length);
    bool Sent = MtkCcifHifSend(&C->Hif, &C->Ap, MDM_AT_QUEUE, Packet,
                               (uint32_t)Length + 16, 0) == MtkCcifHifOk;
    RtlSecureZeroMemory(Packet, Length + 16);
    return Sent;
}
