/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CameraDma.h"
#include "../CameraMainIsp.h"

#define MTK_CAMERA_DMA_SIGNATURE 0x43444d41u

C_ASSERT(sizeof(MTK_CAM_MAIN_CQ_ENTRY)==8);
#define CAMERA_DMA_CQ_ENTRIES_BYTES     ((ULONG)(MTK_CAM_MAIN_CQ_ENTRIES * sizeof(MTK_CAM_MAIN_CQ_ENTRY)))

static NTSTATUS CameraDmaLock(PMTK_CAMERA_DMA Dma)
{
    if (!Dma || Dma->Signature != MTK_CAMERA_DMA_SIGNATURE || !Dma->Initialized)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    return KeWaitForSingleObject(&Dma->Mutex, Executive, KernelMode, FALSE, NULL);
}

static VOID CameraDmaUnlock(PMTK_CAMERA_DMA Dma)
{
    KeReleaseMutex(&Dma->Mutex, FALSE);
}

static VOID CameraDmaCloseTarget(PMTK_CAMERA_DMA Dma)
{
    if (Dma->Target) {
        WdfIoTargetClose(Dma->Target);
        WdfObjectDelete(Dma->Target);
        Dma->Target = NULL;
    }
}

NTSTATUS MtkCameraDmaOpen(WDFDEVICE Parent, PMTK_CAMERA_DMA Dma)
{
    PWSTR Paths = NULL;
    UNICODE_STRING Name;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_IO_TARGET_OPEN_PARAMS Params;
    WDFIOTARGET Target = NULL;
    BOOLEAN TargetOpened = FALSE;
    NTSTATUS Status;

    if (!Parent || !Dma) return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    if (Dma->Signature == MTK_CAMERA_DMA_SIGNATURE && Dma->Initialized)
        return STATUS_DEVICE_BUSY;
    RtlZeroMemory(Dma, sizeof(*Dma));
    KeInitializeMutex(&Dma->Mutex, 0);
    Dma->Signature = MTK_CAMERA_DMA_SIGNATURE;
    Dma->Parent = Parent;

    Status = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_MTK_MM_IOMMU, NULL, 0, &Paths);
    if (!NT_SUCCESS(Status)) goto Fail;
    if (!Paths || !*Paths) {
        Status = STATUS_DEVICE_NOT_READY;
        goto Fail;
    }

    RtlInitUnicodeString(&Name, Paths);
    if (Paths[Name.Length / sizeof(WCHAR) + 1] != UNICODE_NULL) {
        Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Fail;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = Parent;
    Status = WdfIoTargetCreate(Parent, &Attributes, &Target);
    if (!NT_SUCCESS(Status)) goto Fail;

    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Params, &Name, FILE_READ_ATTRIBUTES);
    Params.ShareAccess = FILE_SHARE_READ | FILE_SHARE_WRITE;
    Params.CreateDisposition = FILE_OPEN;
    Params.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    Status = WdfIoTargetOpen(Target, &Params);
    if (!NT_SUCCESS(Status)) goto Fail;
    TargetOpened = TRUE;

    RtlZeroMemory(&Dma->Lease, sizeof(Dma->Lease));
    Status = WdfIoTargetQueryForInterface(Target,
        &GUID_MTK_MM_IOMMU_CAMERA_INTERFACE_V1, &Dma->Lease.Header,
        sizeof(Dma->Lease), MTK_MM_IOMMU_CAMERA_VERSION, NULL);
    if (!NT_SUCCESS(Status)) goto Fail;
    Dma->InterfaceQueried = TRUE;

    if (!Dma->Lease.Header.InterfaceDereference || !Dma->Lease.Acquire ||
        !Dma->Lease.Map || !Dma->Lease.Unmap || !Dma->Lease.Recover ||
        !Dma->Lease.Release) {
        Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Fail;
    }

    Dma->Target = Target;
    Dma->Initialized = TRUE;
    ExFreePool(Paths);
    return STATUS_SUCCESS;

Fail:
    if (Dma->InterfaceQueried && Dma->Lease.Header.InterfaceDereference) {
        Dma->Lease.Header.InterfaceDereference(Dma->Lease.Header.Context);
        Dma->InterfaceQueried = FALSE;
    }
    if (Target) {
        if (TargetOpened) WdfIoTargetClose(Target);
        WdfObjectDelete(Target);
    }
    if (Paths) ExFreePool(Paths);
    Dma->Signature = 0;
    return Status;
}

NTSTATUS MtkCameraDmaAcquire(PMTK_CAMERA_DMA Dma)
{
    NTSTATUS Status = CameraDmaLock(Dma);
    ULONGLONG Token = 0, WindowBase = 0;
    ULONG WindowBytes = 0;
    ULONGLONG WindowEnd;
    if (!NT_SUCCESS(Status)) return Status;

    if (!Dma->InterfaceQueried || !Dma->Target) {
        Status = STATUS_DEVICE_NOT_READY;
        goto Exit;
    }
    if (Dma->LeaseAcquired) {
        Status = STATUS_DEVICE_BUSY;
        goto Exit;
    }

    Status = Dma->Lease.Acquire(Dma->Lease.Header.Context, &Token,
        &WindowBase, &WindowBytes);
    if (!NT_SUCCESS(Status)) {
        /* Preserve a token even if a faulty/partial provider reports failure;
         * Close can retry Release, while no mapping is allowed. */
        if (Token) {
            Dma->Token = Token;
            Dma->WindowBase = WindowBase;
            Dma->WindowBytes = WindowBytes;
            Dma->LeaseAcquired = TRUE;
            Dma->WindowValid = FALSE;
            Dma->Quarantined = TRUE;
        }
        goto Exit;
    }

    if (!Token || WindowBase != MTK_MM_IOMMU_CAMERA_WINDOW_BASE ||
        WindowBytes != MTK_MM_IOMMU_CAMERA_WINDOW_BYTES ||
        WindowBase > MAXULONGLONG - WindowBytes) {
        if (Token) {
            NTSTATUS ReleaseStatus = Dma->Lease.Release(
                Dma->Lease.Header.Context, Token);
            if (!NT_SUCCESS(ReleaseStatus)) {
                Dma->Token = Token;
                Dma->WindowBase = WindowBase;
                Dma->WindowBytes = WindowBytes;
                Dma->LeaseAcquired = TRUE;
                Dma->WindowValid = FALSE;
                Dma->Quarantined = TRUE;
                Status = ReleaseStatus;
                goto Exit;
            }
        }
        Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

    WindowEnd = WindowBase + WindowBytes;
    if (WindowEnd > (1ull << 34)) {
        NTSTATUS ReleaseStatus = Dma->Lease.Release(
            Dma->Lease.Header.Context, Token);
        if (!NT_SUCCESS(ReleaseStatus)) {
            Dma->Token = Token;
            Dma->WindowBase = WindowBase;
            Dma->WindowBytes = WindowBytes;
            Dma->LeaseAcquired = TRUE;
            Dma->WindowValid = FALSE;
            Dma->Quarantined = TRUE;
            Status = ReleaseStatus;
            goto Exit;
        }
        Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

    Dma->Token = Token;
    Dma->WindowBase = WindowBase;
    Dma->WindowBytes = WindowBytes;
    Dma->LeaseAcquired = TRUE;
    Dma->WindowValid = TRUE;
    Dma->Quarantined = FALSE;
    Status = STATUS_SUCCESS;

Exit:
    CameraDmaUnlock(Dma);
    return Status;
}

static ULONG CameraDmaKindLimit(ULONG Kind)
{
    switch (Kind) {
    case MtkCameraDmaFrame: return MTK_CAMERA_DMA_FRAME_BUFFER_MAX;
    case MtkCameraDmaCqShadow:
    case MtkCameraDmaCqEntries: return MTK_CAMERA_DMA_STREAM_MAX;
    default: return 0;
    }
}

static ULONG *CameraDmaKindCount(PMTK_CAMERA_DMA Dma, ULONG Kind)
{
    switch (Kind) {
    case MtkCameraDmaFrame: return &Dma->FrameCount;
    case MtkCameraDmaCqShadow: return &Dma->CqShadowCount;
    case MtkCameraDmaCqEntries: return &Dma->CqEntriesCount;
    default: return NULL;
    }
}

static VOID CameraDmaFreeBacking(PMTK_CAMERA_DMA Dma,
                                 MTK_CAMERA_DMA_RECORD *Record)
{
    ULONG Generation = Record->Generation;
    ULONG Kind = Record->Kind;

    if (Record->SystemVa && Record->Mdl)
        MmUnmapLockedPages(Record->SystemVa, Record->Mdl);
    if (Record->Mdl) {
        MmFreePagesFromMdl(Record->Mdl);
        ExFreePool(Record->Mdl);
    }

    if (Dma->CommittedBytes >= Record->Bytes)
        Dma->CommittedBytes -= Record->Bytes;
    else
        Dma->CommittedBytes = 0;

    ULONG *Count = CameraDmaKindCount(Dma, Kind);
    if (Count && *Count) --*Count;
    if (Dma->LiveBufferCount) --Dma->LiveBufferCount;

    RtlZeroMemory(Record, sizeof(*Record));
    Record->Generation = Generation;
    Record->Kind = Kind;
    Record->State = MtkCameraDmaRecordFree;
}

static NTSTATUS CameraDmaUnmapRecord(PMTK_CAMERA_DMA Dma,
                                     MTK_CAMERA_DMA_RECORD *Record)
{
    NTSTATUS Status = Dma->Lease.Unmap(Dma->Lease.Header.Context,
        Dma->Token, Record->Mdl, Record->Iova);
    if (NT_SUCCESS(Status)) {
        CameraDmaFreeBacking(Dma, Record);
        return STATUS_SUCCESS;
    }

    /* Any failed unmap is uncertain. Recover is the only operation that can
     * prove that the device no longer has this translation. */
    Record->State = MtkCameraDmaRecordUnmapTimedOut;
    Dma->Quarantined = TRUE;
    return Status;
}

static BOOLEAN CameraDmaIovaValid(PMTK_CAMERA_DMA Dma, ULONGLONG Iova,
                                  ULONG Bytes)
{
    ULONGLONG WindowEnd = Dma->WindowBase + Dma->WindowBytes;
    ULONGLONG IovaEnd;
    if ((Iova & (PAGE_SIZE - 1u)) || Iova < Dma->WindowBase ||
        Iova > MAXULONGLONG - Bytes)
        return FALSE;
    IovaEnd = Iova + Bytes;
    return IovaEnd <= WindowEnd && IovaEnd <= (1ull << 34);
}

static VOID CameraDmaSetHandle(PMTK_CAMERA_DMA_BUFFER Handle, ULONG Slot,
                               const MTK_CAMERA_DMA_RECORD *Record)
{
    Handle->Slot = Slot;
    Handle->Generation = Record->Generation;
    Handle->Bytes = Record->Bytes;
    Handle->Kind = Record->Kind;
    Handle->VirtualAddress = Record->SystemVa;
    Handle->Iova = Record->Iova;
}

static NTSTATUS CameraDmaAllocateLocked(PMTK_CAMERA_DMA Dma, ULONG Kind,
                                        ULONG RequestedBytes,
                                        PMTK_CAMERA_DMA_BUFFER Handle)
{
    PHYSICAL_ADDRESS Low = {0}, High = {0}, Skip = {0};
    MTK_CAMERA_DMA_RECORD *Record = NULL;
    ULONG *KindCount, RoundedBytes, Slot, Generation;
    PVOID SystemVa;
    NTSTATUS Status;
    ULONGLONG Iova = 0;

    RtlZeroMemory(Handle, sizeof(*Handle));
    if (!Dma->LeaseAcquired || !Dma->WindowValid)
        return STATUS_DEVICE_NOT_READY;
    if (Dma->Quarantined) return STATUS_DEVICE_NOT_READY;
    if (!RequestedBytes || !CameraDmaKindLimit(Kind))
        return STATUS_INVALID_PARAMETER;
    if (Kind == MtkCameraDmaCqShadow &&
        RequestedBytes != MTK_CAM_MAIN_REGISTER_BYTES)
        return STATUS_INVALID_BUFFER_SIZE;
    if (Kind == MtkCameraDmaCqEntries &&
        RequestedBytes != CAMERA_DMA_CQ_ENTRIES_BYTES)
        return STATUS_INVALID_BUFFER_SIZE;
    if (RequestedBytes > MAXULONG - (PAGE_SIZE - 1u))
        return STATUS_INVALID_BUFFER_SIZE;

    RoundedBytes = (RequestedBytes + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u);
    if (!RoundedBytes || RoundedBytes > Dma->WindowBytes ||
        Dma->CommittedBytes > Dma->WindowBytes - RoundedBytes)
        return STATUS_INSUFFICIENT_RESOURCES;

    KindCount = CameraDmaKindCount(Dma, Kind);
    if (!KindCount || *KindCount >= CameraDmaKindLimit(Kind) ||
        Dma->LiveBufferCount >= MTK_CAMERA_DMA_BUFFER_MAX)
        return STATUS_DEVICE_BUSY;

    for (Slot = 0; Slot < MTK_CAMERA_DMA_BUFFER_MAX; ++Slot) {
        if (Dma->Buffer[Slot].State == MtkCameraDmaRecordFree) {
            Record = &Dma->Buffer[Slot];
            break;
        }
    }
    if (!Record) return STATUS_INSUFFICIENT_RESOURCES;
    if (Record->Generation == MAXULONG) return STATUS_INSUFFICIENT_RESOURCES;
    Generation = Record->Generation + 1u;

    RtlZeroMemory(Record, sizeof(*Record));
    Record->Generation = Generation;
    Record->Kind = Kind;
    Record->Bytes = RoundedBytes;
    Record->State = MtkCameraDmaRecordBacking;
    ++*KindCount;
    ++Dma->LiveBufferCount;
    Dma->CommittedBytes += RoundedBytes;

    Low.QuadPart = 0;
    High.QuadPart = MAXLONGLONG;
    Skip.QuadPart = 0;
    Record->Mdl = MmAllocatePagesForMdlEx(Low, High, Skip, RoundedBytes,
        MmCached, MM_ALLOCATE_FULLY_REQUIRED);
    if (!Record->Mdl ||
        Record->Mdl->ByteOffset != 0 ||
        MmGetMdlByteCount(Record->Mdl) != RoundedBytes) {
        CameraDmaFreeBacking(Dma, Record);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    SystemVa = MmMapLockedPagesSpecifyCache(Record->Mdl, KernelMode,
        MmCached, NULL, FALSE, NormalPagePriority);
    if (!SystemVa) {
        CameraDmaFreeBacking(Dma, Record);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Record->SystemVa = SystemVa;
    RtlZeroMemory(SystemVa, RoundedBytes);

    Status = Dma->Lease.Map(Dma->Lease.Header.Context, Dma->Token,
        Record->Mdl, &Iova);
    if (Status == STATUS_IO_TIMEOUT) {
        Record->Iova = Iova;
        Record->State = MtkCameraDmaRecordMapTimedOut;
        Dma->Quarantined = TRUE;
        return Status;
    }
    if (!NT_SUCCESS(Status)) {
        CameraDmaFreeBacking(Dma, Record);
        return Status;
    }

    Record->Iova = Iova;
    Record->State = MtkCameraDmaRecordMapped;
    if (!CameraDmaIovaValid(Dma, Iova, RoundedBytes)) {
        Status = CameraDmaUnmapRecord(Dma, Record);
        return NT_SUCCESS(Status) ? STATUS_DEVICE_CONFIGURATION_ERROR : Status;
    }

    CameraDmaSetHandle(Handle, Slot, Record);
    return STATUS_SUCCESS;
}

static NTSTATUS CameraDmaRecoverLocked(PMTK_CAMERA_DMA Dma)
{
    BOOLEAN Pending = FALSE;
    NTSTATUS Status;

    if (!Dma->LeaseAcquired) return STATUS_DEVICE_NOT_READY;
    if (!Dma->WindowValid) return STATUS_DEVICE_CONFIGURATION_ERROR;
    for (ULONG I = 0; I < MTK_CAMERA_DMA_BUFFER_MAX; ++I) {
        ULONG State = Dma->Buffer[I].State;
        if (State == MtkCameraDmaRecordMapTimedOut ||
            State == MtkCameraDmaRecordUnmapTimedOut) {
            Pending = TRUE;
            break;
        }
    }
    if (!Pending && !Dma->Quarantined) return STATUS_SUCCESS;

    Status = Dma->Lease.Recover(Dma->Lease.Header.Context, Dma->Token);
    if (!NT_SUCCESS(Status)) {
        Dma->Quarantined = TRUE;
        return Status;
    }
    Dma->Quarantined = FALSE;

    for (ULONG I = 0; I < MTK_CAMERA_DMA_BUFFER_MAX; ++I) {
        MTK_CAMERA_DMA_RECORD *Record = &Dma->Buffer[I];
        if (Record->State == MtkCameraDmaRecordUnmapTimedOut) {
            /* Recover confirmed that the old translation is gone. */
            CameraDmaFreeBacking(Dma, Record);
        } else if (Record->State == MtkCameraDmaRecordMapTimedOut) {
            /* A timed-out Map leaves its PTE installed after Recover. */
            Status = Dma->Lease.Unmap(Dma->Lease.Header.Context,
                Dma->Token, Record->Mdl, Record->Iova);
            if (NT_SUCCESS(Status)) {
                CameraDmaFreeBacking(Dma, Record);
            } else {
                Record->State = MtkCameraDmaRecordUnmapTimedOut;
                Dma->Quarantined = TRUE;
                return Status;
            }
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS MtkCameraDmaAllocateFrame(PMTK_CAMERA_DMA Dma, ULONG DmaBytes,
                                   PMTK_CAMERA_DMA_BUFFER Buffer)
{
    NTSTATUS Status = CameraDmaLock(Dma);
    if (!NT_SUCCESS(Status)) return Status;
    if (!Buffer) {
        Status = STATUS_INVALID_PARAMETER;
    } else {
        Status = CameraDmaAllocateLocked(Dma, MtkCameraDmaFrame,
            DmaBytes, Buffer);
    }
    CameraDmaUnlock(Dma);
    return Status;
}

NTSTATUS MtkCameraDmaAllocateCq(PMTK_CAMERA_DMA Dma,
                                PMTK_CAMERA_DMA_BUFFER Shadow,
                                PMTK_CAMERA_DMA_BUFFER Entries)
{
    NTSTATUS Status = CameraDmaLock(Dma);
    if (!NT_SUCCESS(Status)) return Status;
    if (!Shadow || !Entries || Shadow == Entries) {
        Status = STATUS_INVALID_PARAMETER;
    } else {
        RtlZeroMemory(Shadow, sizeof(*Shadow));
        RtlZeroMemory(Entries, sizeof(*Entries));
        Status = CameraDmaAllocateLocked(Dma, MtkCameraDmaCqShadow,
            MTK_CAM_MAIN_REGISTER_BYTES, Shadow);
        if (NT_SUCCESS(Status))
            Status = CameraDmaAllocateLocked(Dma, MtkCameraDmaCqEntries,
                CAMERA_DMA_CQ_ENTRIES_BYTES, Entries);
    }
    CameraDmaUnlock(Dma);
    return Status;
}

NTSTATUS MtkCameraDmaFree(PMTK_CAMERA_DMA Dma, PMTK_CAMERA_DMA_BUFFER Buffer)
{
    NTSTATUS Status = CameraDmaLock(Dma);
    MTK_CAMERA_DMA_RECORD *Record;
    if (!NT_SUCCESS(Status)) return Status;
    if (!Buffer || Buffer->Slot >= MTK_CAMERA_DMA_BUFFER_MAX) {
        Status = STATUS_INVALID_PARAMETER;
        goto Exit;
    }

    Record = &Dma->Buffer[Buffer->Slot];
    if (Record->Generation != Buffer->Generation ||
        Record->Kind != Buffer->Kind) {
        Status = STATUS_INVALID_PARAMETER;
        goto Exit;
    }
    if (Record->State == MtkCameraDmaRecordFree) {
        RtlZeroMemory(Buffer, sizeof(*Buffer));
        Status = STATUS_SUCCESS;
        goto Exit;
    }
    if (Record->State == MtkCameraDmaRecordBacking) {
        Status = STATUS_DEVICE_BUSY;
        goto Exit;
    }

    if (Dma->Quarantined) {
        Status = CameraDmaRecoverLocked(Dma);
        if (!NT_SUCCESS(Status)) goto Exit;
        if (Record->State == MtkCameraDmaRecordFree) {
            RtlZeroMemory(Buffer, sizeof(*Buffer));
            Status = STATUS_SUCCESS;
            goto Exit;
        }
    }

    if (Record->State == MtkCameraDmaRecordMapped) {
        Status = CameraDmaUnmapRecord(Dma, Record);
        if (NT_SUCCESS(Status)) {
            RtlZeroMemory(Buffer, sizeof(*Buffer));
            goto Exit;
        }
        NTSTATUS RecoverStatus = CameraDmaRecoverLocked(Dma);
        if (NT_SUCCESS(RecoverStatus) &&
            Record->State == MtkCameraDmaRecordFree) {
            RtlZeroMemory(Buffer, sizeof(*Buffer));
            Status = STATUS_SUCCESS;
        }
        goto Exit;
    }

    if (Record->State == MtkCameraDmaRecordMapTimedOut ||
        Record->State == MtkCameraDmaRecordUnmapTimedOut) {
        Status = CameraDmaRecoverLocked(Dma);
        if (NT_SUCCESS(Status) && Record->State == MtkCameraDmaRecordFree)
            RtlZeroMemory(Buffer, sizeof(*Buffer));
        goto Exit;
    }

    Status = STATUS_DEVICE_CONFIGURATION_ERROR;

Exit:
    CameraDmaUnlock(Dma);
    return Status;
}

NTSTATUS MtkCameraDmaRecover(PMTK_CAMERA_DMA Dma)
{
    NTSTATUS Status = CameraDmaLock(Dma);
    if (!NT_SUCCESS(Status)) return Status;
    Status = CameraDmaRecoverLocked(Dma);
    CameraDmaUnlock(Dma);
    return Status;
}

NTSTATUS MtkCameraDmaClose(PMTK_CAMERA_DMA Dma)
{
    NTSTATUS Status = CameraDmaLock(Dma);
    if (!NT_SUCCESS(Status)) return Status;

    if (Dma->LiveBufferCount) {
        Status = STATUS_DEVICE_BUSY;
        goto Exit;
    }
    if (Dma->Quarantined && Dma->WindowValid) {
        Status = CameraDmaRecoverLocked(Dma);
        if (!NT_SUCCESS(Status)) goto Exit;
    }
    if (Dma->LeaseAcquired) {
        Status = Dma->Lease.Release(Dma->Lease.Header.Context, Dma->Token);
        if (!NT_SUCCESS(Status)) goto Exit;
        Dma->LeaseAcquired = FALSE;
        Dma->Token = 0;
        Dma->WindowBase = 0;
        Dma->WindowBytes = 0;
        Dma->WindowValid = FALSE;
    }
    if (Dma->InterfaceQueried) {
        Dma->Lease.Header.InterfaceDereference(Dma->Lease.Header.Context);
        Dma->InterfaceQueried = FALSE;
    }
    CameraDmaCloseTarget(Dma);
    Dma->Initialized = FALSE;
    Dma->Signature = 0;
    Status = STATUS_SUCCESS;

Exit:
    CameraDmaUnlock(Dma);
    return Status;
}
