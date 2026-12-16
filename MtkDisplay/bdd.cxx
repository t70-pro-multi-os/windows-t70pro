/******************************Module*Header*******************************\
* Module Name: bdd.cxx
*
* Basic Display Driver functions implementation
*
*
* Copyright (c) 2010 Microsoft Corporation
\**************************************************************************/


#include "bdd.hxx"

#pragma code_seg("PAGE")

// DxgkCbAcquirePostDisplayOwnership leaves TargetId as D3DDDI_ID_UNINITIALIZED
// after a system boot, and a reported D3DDDIFMT_R8G8B8 must be ignored (WDK).
// The firmware DFBI fixes BGRX8 with a 32-bit pitch, so only base, geometry and
// pitch have to agree with it.
static BOOLEAN MtkPostMatchesHandoff(DXGK_DISPLAY_INFORMATION *d, const MTK_FB_HANDOFF *h)
{
    PAGED_CODE();
    if (d->TargetId == D3DDDI_ID_UNINITIALIZED) d->TargetId = 0;
    if (d->ColorFormat == D3DDDIFMT_R8G8B8) d->ColorFormat = D3DDDIFMT_X8R8G8B8;
    return (ULONGLONG)d->PhysicAddress.QuadPart == h->Base && d->Width == h->Width &&
        d->Height == h->Height && d->Pitch == h->Pitch && d->TargetId == 0 &&
        (d->ColorFormat == D3DDDIFMT_X8R8G8B8 || d->ColorFormat == D3DDDIFMT_A8R8G8B8);
}

BASIC_DISPLAY_DRIVER::BASIC_DISPLAY_DRIVER(_In_ DEVICE_OBJECT* pPhysicalDeviceObject) : m_pPhysicalDevice(pPhysicalDeviceObject),
                                                                                        m_MonitorPowerState(PowerDeviceD0),
                                                                                        m_AdapterPowerState(PowerDeviceD0)
{
    PAGED_CODE();
    *((UINT*)&m_Flags) = 0;
    m_Flags._LastFlag = TRUE;
    RtlZeroMemory(&m_DxgkInterface, sizeof(m_DxgkInterface));
    RtlZeroMemory(&m_StartInfo, sizeof(m_StartInfo));
    RtlZeroMemory(m_CurrentModes, sizeof(m_CurrentModes));
    RtlZeroMemory(&m_DeviceInfo, sizeof(m_DeviceInfo));
    RtlZeroMemory(&m_Handoff, sizeof(m_Handoff));
    RtlZeroMemory(&m_LastDfbi, sizeof(m_LastDfbi));
    m_CheckStep = 0;
    m_CheckStatus = STATUS_SUCCESS;
    m_Starts = 0;
    m_PowerSequence = 0;
    RtlZeroMemory(&m_PowerLog,sizeof(m_PowerLog));
    m_Shadow = NULL;
    m_ShadowValid = m_PathBound = FALSE;
    m_Deferred = m_Dropped = m_Restored = m_Presents = 0;
    KeInitializeMutex(&m_PresentMutex,0);
    m_References = 1;
    m_Backlight = NULL;
    m_BacklightLevels = m_BacklightDefault = m_BacklightSavedLevel = 0;
    m_BacklightLevelSaved = m_BacklightInhibited = FALSE;
    m_SmoothBrightness = TRUE;
    m_BrightnessGeneration = 0;
    m_BacklightState = {};
    m_SystemDisplaySourceId = D3DDDI_ID_UNINITIALIZED;
    m_PowerTransition = 1;
    m_LastResumeStatus = STATUS_DEVICE_NOT_READY;


    for (UINT i=0;i<MAX_VIEWS;i++)
    {
        m_HardwareBlt[i].Initialize(this,i);
    }
}

NTSTATUS BASIC_DISPLAY_DRIVER::StartDevice(_In_  DXGK_START_INFO*   pDxgkStartInfo,
                                           _In_  DXGKRNL_INTERFACE* pDxgkInterface,
                                           _Out_ ULONG*             pNumberOfViews,
                                           _Out_ ULONG*             pNumberOfChildren)
{
    PAGED_CODE();
    ULONG step = MTK_START_BUSY;
    DXGK_DISPLAY_INFORMATION post = {};
    NTSTATUS status = StartDeviceGuarded(pDxgkStartInfo,pDxgkInterface,pNumberOfViews,
        pNumberOfChildren,&step,&post);
    // Every return path is recorded, after the present mutex is released.
    WriteStartRecord(step,status,&post);
    return status;
}

// PASSIVE_LEVEL (StartDevice is paged code). The CheckHardware fields are read
// after the present mutex is released; no other DDI runs CheckHardware before
// StartDevice has returned.
VOID BASIC_DISPLAY_DRIVER::WriteStartRecord(ULONG Step, NTSTATUS Status, const DXGK_DISPLAY_INFORMATION* pPost)
{
    PAGED_CODE();
    MTK_DISPLAY_START_RECORD r = {};
    r.Version = MTK_DISPLAY_START_RECORD_VERSION;
    r.Size = sizeof(r);
    r.Step = Step;
    r.Status = Status;
    if (Step >= MTK_START_CHECK_FIRST) {
        r.CheckStep = m_CheckStep;
        r.CheckStatus = m_CheckStatus;
        r.Dfbi = m_LastDfbi;
    }
    r.PostWidth = pPost->Width;
    r.PostHeight = pPost->Height;
    r.PostPitch = pPost->Pitch;
    r.PostColorFormat = (ULONG)pPost->ColorFormat;
    r.PostPhysicAddress = (ULONGLONG)pPost->PhysicAddress.QuadPart;
    r.PostTargetId = pPost->TargetId;
    r.PostAcpiId = pPost->AcpiId;
    r.Starts = ++m_Starts;
    (VOID)RtlWriteRegistryValue(RTL_REGISTRY_SERVICES,L"MtkDisplay",L"MtkDisplayStart",
        REG_BINARY,&r,sizeof(r));
}

NTSTATUS BASIC_DISPLAY_DRIVER::StartDeviceGuarded(_In_  DXGK_START_INFO*   pDxgkStartInfo,
                                                  _In_  DXGKRNL_INTERFACE* pDxgkInterface,
                                                  _Out_ ULONG*             pNumberOfViews,
                                                  _Out_ ULONG*             pNumberOfChildren,
                                                  _Out_ ULONG*             pStep,
                                                  _Out_ DXGK_DISPLAY_INFORMATION* pPost)
{
    PAGED_CODE();
    MTK_DISPLAY_GUARD guard(&m_PresentMutex);
    *pStep = MTK_START_BUSY;
    if (!guard.Acquired) return STATUS_DEVICE_BUSY;
    *pStep = MTK_START_PARAMETERS;
    if (!pDxgkStartInfo || !pDxgkInterface || !pNumberOfViews || !pNumberOfChildren ||
        m_Flags.DriverStarted || !pDxgkInterface->DxgkCbGetDeviceInformation ||
        !pDxgkInterface->DxgkCbEvalAcpiMethod || !pDxgkInterface->DxgkCbAcquirePostDisplayOwnership)
        return STATUS_INVALID_PARAMETER;
    *pNumberOfViews = *pNumberOfChildren = 0;
    RtlCopyMemory(&m_StartInfo,pDxgkStartInfo,sizeof(m_StartInfo));
    RtlCopyMemory(&m_DxgkInterface,pDxgkInterface,sizeof(m_DxgkInterface));
    RtlZeroMemory(m_CurrentModes,sizeof(m_CurrentModes));
    *pStep = MTK_START_DEVICE_INFO;
    NTSTATUS status = m_DxgkInterface.DxgkCbGetDeviceInformation(m_DxgkInterface.DeviceHandle,&m_DeviceInfo);
    if (!NT_SUCCESS(status)) return status;
    m_CheckStep = 0; m_CheckStatus = STATUS_SUCCESS;
    RtlZeroMemory(&m_LastDfbi,sizeof(m_LastDfbi));
    *pStep = MTK_START_CHECK_FIRST;
    status = CheckHardware();
    if (!NT_SUCCESS(status)) return status;
    MTK_FB_HANDOFF first = m_LastDfbi;
    DXGK_DISPLAY_INFORMATION *d = &m_CurrentModes[0].DispInfo;
    *pStep = MTK_START_ACQUIRE_POST;
    status = m_DxgkInterface.DxgkCbAcquirePostDisplayOwnership(m_DxgkInterface.DeviceHandle,d);
    *pPost = *d;
    if (!NT_SUCCESS(status)) return status;
    *pStep = MTK_START_CHECK_SECOND;
    status = CheckHardware();
    if (!NT_SUCCESS(status)) return STATUS_GRAPHICS_DRIVER_MISMATCH;
    *pStep = MTK_START_HANDOFF_CHANGED;
    if (memcmp(&first,&m_LastDfbi,sizeof(first))) return STATUS_GRAPHICS_DRIVER_MISMATCH;
    *pStep = MTK_START_POST_MISMATCH;
    if (!MtkPostMatchesHandoff(d,&m_LastDfbi)) return STATUS_GRAPHICS_DRIVER_MISMATCH;
    m_Handoff = m_LastDfbi;
    *pStep = MTK_START_MAP;
    status = MapFrameBuffer(d->PhysicAddress,(ULONG)((SIZE_T)d->Pitch*d->Height),&m_CurrentModes[0].FrameBuffer.Ptr);
    if (!NT_SUCCESS(status)) return status;
    // Device-memory-safe clear (aligned volatile stores, never CRT memset).
    *pStep = MTK_START_CLEAR;
    if (!MtkFbClear(m_CurrentModes[0].FrameBuffer.Ptr,(SIZE_T)d->Pitch*d->Height)) {
        UnmapFrameBuffer(m_CurrentModes[0].FrameBuffer.Ptr,(ULONG)((SIZE_T)d->Pitch*d->Height));
        m_CurrentModes[0].FrameBuffer.Ptr = NULL;
        return STATUS_DATATYPE_MISALIGNMENT;
    }
    // Optional. Memory pressure must never prevent POST takeover. The
    // validated handoff bounds Width*4*Height by Pitch*Height.
    m_Shadow = (BYTE*)ExAllocatePool2(POOL_FLAG_PAGED,(SIZE_T)d->Width*4*d->Height,BDDTAG);
    m_ShadowValid = m_PathBound = FALSE;
    m_Deferred = m_Dropped = m_Restored = m_Presents = 0;
    *pStep = MTK_START_DONE;
    KeMemoryBarrier();
    m_CurrentModes[0].Flags.FrameBufferIsActive = TRUE;
    m_CurrentModes[0].Flags.SourceNotVisible = TRUE;
    m_CurrentModes[0].Flags.IsInternal = TRUE;
    m_CurrentModes[0].Rotation = D3DKMDT_VPPR_IDENTITY;
    m_CurrentModes[0].Scaling = D3DKMDT_VPPS_IDENTITY;
    m_CurrentModes[0].SrcModeWidth = d->Width;
    m_CurrentModes[0].SrcModeHeight = d->Height;
    m_AdapterPowerState = m_MonitorPowerState = PowerDeviceD0;
    m_Flags.DriverStarted = TRUE;
    m_LastResumeStatus = STATUS_SUCCESS;
    InterlockedExchange(&m_PowerTransition,0);
    *pNumberOfViews = MAX_VIEWS;
    *pNumberOfChildren = MAX_CHILDREN;
    return STATUS_SUCCESS;
}

NTSTATUS BASIC_DISPLAY_DRIVER::StopDevice(VOID)
{
    PAGED_CODE();
    MTK_DISPLAY_GUARD guard(&m_PresentMutex);
    if (!guard.Acquired) return STATUS_DEVICE_BUSY;

    (VOID)RestoreBacklight();
    InterlockedExchange(&m_PowerTransition,1);
    CleanUp();
    FreeShadow();
    CloseBacklight();
    m_LastResumeStatus = STATUS_DEVICE_NOT_READY;
    m_Flags.DriverStarted = FALSE;

    return STATUS_SUCCESS;
}

VOID BASIC_DISPLAY_DRIVER::FreeShadow()
{
    PAGED_CODE();
    if (m_Shadow) {
        ExFreePool(m_Shadow);
        m_Shadow = NULL;
    }
    m_ShadowValid = FALSE;
}

VOID BASIC_DISPLAY_DRIVER::RestoreVisibleFrame()
{
    PAGED_CODE();
    const auto m = &m_CurrentModes[0];
    if (!IsScanoutReady() || m->Flags.SourceNotVisible || !m_PathBound || !m_ShadowValid) return;
    const auto& d = m->DispInfo;
    const ULONG pitch = d.Width * 4;
    if (MtkFbWrite(m->FrameBuffer.Ptr,d.Width,d.Height,d.Pitch,(SIZE_T)d.Pitch*d.Height,
                   m_Shadow,d.Width,d.Height,pitch,(SIZE_T)pitch*d.Height,0,0)) {
        KeMemoryBarrier();
        ++m_Restored;
    }
}

VOID BASIC_DISPLAY_DRIVER::CleanUp(BOOLEAN PreserveVisibility)
{
    PAGED_CODE();
    if (!PreserveVisibility) m_ShadowValid = m_PathBound = FALSE;

    m_SystemDisplaySourceId = D3DDDI_ID_UNINITIALIZED;
    for (UINT Source = 0; Source < MAX_VIEWS; ++Source)
    {
        m_CurrentModes[Source].Flags.FrameBufferIsActive = FALSE;
        if (!PreserveVisibility) m_CurrentModes[Source].Flags.SourceNotVisible = TRUE;
        if (m_CurrentModes[Source].FrameBuffer.Ptr)
        {
            UnmapFrameBuffer(m_CurrentModes[Source].FrameBuffer.Ptr, m_CurrentModes[Source].DispInfo.Height * m_CurrentModes[Source].DispInfo.Pitch);
            m_CurrentModes[Source].FrameBuffer.Ptr = NULL;
            m_CurrentModes[Source].Flags.FrameBufferIsActive = FALSE;
        }
    }

}


NTSTATUS BASIC_DISPLAY_DRIVER::DispatchIoRequest(_In_  ULONG                 VidPnSourceId,
                                                 _In_  VIDEO_REQUEST_PACKET* pVideoRequestPacket)
{
    PAGED_CODE();

    BDD_ASSERT(pVideoRequestPacket != NULL);
    BDD_ASSERT(VidPnSourceId < MAX_VIEWS);

    return STATUS_NOT_IMPLEMENTED;
}

// Snapshot under the present mutex. Registry calls are best effort, outside
// that mutex, and never on the per-frame or crash paths.
VOID BASIC_DISPLAY_DRIVER::WritePowerRecord(MTK_DISPLAY_GUARD& guard, MTK_DISPLAY_POWER_ENTRY& r)
{
    PAGED_CODE();
    r.Version = 1;
    r.Sequence = ++m_PowerSequence;
    r.Adapter = m_AdapterPowerState;
    r.Monitor = m_MonitorPowerState;
    r.Flags = (IsScanoutReady() ? 1u : 0u) | (m_CurrentModes[0].Flags.SourceNotVisible ? 2u : 0u) |
              (m_Shadow ? 4u : 0u) | (m_ShadowValid ? 8u : 0u) | (m_PathBound ? 16u : 0u);
    r.ResumeStatus = m_LastResumeStatus;
    if (r.Step) {
        r.CheckStep = m_CheckStep;
        r.CheckStatus = m_CheckStatus;
        r.DfbiWidth = m_LastDfbi.Width;
        r.DfbiHeight = m_LastDfbi.Height;
        r.DfbiPitch = m_LastDfbi.Pitch;
        r.DfbiBase = m_LastDfbi.Base;
    }
    r.Presents = m_Presents;
    r.Deferred = m_Deferred;
    r.Dropped = m_Dropped;
    r.Restored = m_Restored;
    m_PowerLog.Entries[(r.Sequence-1)%ARRAYSIZE(m_PowerLog.Entries)] = r;
    MTK_DISPLAY_POWER_LOG snapshot = m_PowerLog;
    guard.Release();
    (VOID)RtlWriteRegistryValue(RTL_REGISTRY_SERVICES,L"MtkDisplay",L"MtkDisplayPower",
        REG_BINARY,&snapshot,sizeof(snapshot));
}

// Reacquire POST on every adapter D0 notification, including hibernate resume.
// Never use a stale mapping or silently change an established VidPN geometry.
NTSTATUS BASIC_DISPLAY_DRIVER::ReacquireFrameBuffer(BOOLEAN MapBuffer, MTK_DISPLAY_POWER_ENTRY& r)
{
    if (!IsDriverActive() || !m_DxgkInterface.DxgkCbAcquirePostDisplayOwnership)
        return STATUS_DEVICE_NOT_READY;
    r.Step=MTK_START_CHECK_FIRST;
    RtlZeroMemory(&m_LastDfbi,sizeof(m_LastDfbi));
    NTSTATUS status=CheckHardware();
    if (!NT_SUCCESS(status)) return status;
    MTK_FB_HANDOFF first=m_LastDfbi;
    DXGK_DISPLAY_INFORMATION d={};
    NTSTATUS post=m_DxgkInterface.DxgkCbAcquirePostDisplayOwnership(m_DxgkInterface.DeviceHandle,&d);
    r.PostStatus=post;
    r.PostBase=d.PhysicAddress.QuadPart;
    r.PostWidth=d.Width; r.PostHeight=d.Height; r.PostPitch=d.Pitch; r.PostFormat=d.ColorFormat;
    r.Step=MTK_START_CHECK_SECOND;
    status=CheckHardware();
    if (!NT_SUCCESS(status)) return status;
    auto m=&m_CurrentModes[0];
    if (!NT_SUCCESS(post) || !d.Width) {
        // Outside a hibernate resume Dxgk usually has no current POST mode
        // (failure or Width 0). The inherited scanout is then described only by
        // the firmware DFBI, read identically on both sides of the callback.
        d=m->DispInfo;
        d.PhysicAddress.QuadPart=(LONGLONG)m_LastDfbi.Base;
        d.Pitch=m_LastDfbi.Pitch;
    }
    r.Step=MTK_START_HANDOFF_CHANGED;
    if (memcmp(&first,&m_LastDfbi,sizeof(first))) return STATUS_GRAPHICS_DRIVER_MISMATCH;
    r.Step=MTK_START_POST_MISMATCH;
    if (!MtkPostMatchesHandoff(&d,&m_LastDfbi) ||
        d.Width!=m->DispInfo.Width || d.Height!=m->DispInfo.Height)
        return STATUS_GRAPHICS_DRIVER_MISMATCH;
    if (!MapBuffer) { r.Step=MTK_START_DONE; return STATUS_SUCCESS; }
    r.Step=MTK_START_MAP;
    PVOID mapped=NULL;
    status=MapFrameBuffer(d.PhysicAddress,(ULONG)((SIZE_T)d.Pitch*d.Height),&mapped);
    if (!NT_SUCCESS(status)) return status;
    r.Step=MTK_START_CLEAR;
    if (!MtkFbClear(mapped,(SIZE_T)d.Pitch*d.Height)) {
        UnmapFrameBuffer(mapped,(ULONG)((SIZE_T)d.Pitch*d.Height));
        return STATUS_DATATYPE_MISALIGNMENT;
    }
    r.Step=MTK_START_DONE;
    m_Handoff=m_LastDfbi;
    m->DispInfo=d; m->FrameBuffer.Ptr=mapped;
    m->Flags.FullscreenPresent=TRUE;
    KeMemoryBarrier(); m->Flags.FrameBufferIsActive=TRUE;
    return STATUS_SUCCESS;
}
NTSTATUS BASIC_DISPLAY_DRIVER::SetPowerState(_In_ ULONG HardwareUid,
                                             _In_ DEVICE_POWER_STATE DevicePowerState,
                                             _In_ POWER_ACTION ActionType)
{
    PAGED_CODE();
    MTK_DISPLAY_POWER_ENTRY r = {};
    r.Event = HardwareUid==DISPLAY_ADAPTER_HW_ID ? MTK_ADAPTER : MTK_CHILD;
    r.Requested = DevicePowerState;
    r.Action = ActionType;
    if ((HardwareUid!=DISPLAY_ADAPTER_HW_ID && HardwareUid!=0) ||
        DevicePowerState<PowerDeviceD0 || DevicePowerState>PowerDeviceD3)
        return STATUS_INVALID_PARAMETER;
    MTK_DISPLAY_GUARD guard(&m_PresentMutex);
    if (!guard.Acquired) {
        InterlockedExchange(&m_PowerTransition,1);
        m_LastResumeStatus=STATUS_DEVICE_BUSY;
        return STATUS_SUCCESS;
    }
    // D0 to D0 (for example the monitor notification at boot) changes nothing;
    // do not unmap and blank a desktop that may not be presented again soon.
    if (DevicePowerState==PowerDeviceD0 && IsScanoutReady() &&
        (HardwareUid==DISPLAY_ADAPTER_HW_ID ? m_AdapterPowerState : m_MonitorPowerState)==PowerDeviceD0) {
        if (!m_CurrentModes[0].Flags.SourceNotVisible) (VOID)RestoreBacklight();
        WritePowerRecord(guard,r);
        return STATUS_SUCCESS;
    }
    // Save the brightness and turn off the owned PWM while its clocks are
    // still available. Panel and clock rails remain under platform control.
    if (DevicePowerState!=PowerDeviceD0) {
        if (IsScanoutReady()) BlackOutScreen(0);
        BlankBacklight();
    }
    InterlockedExchange(&m_PowerTransition,1);
    ++m_BrightnessGeneration;
    if (HardwareUid==DISPLAY_ADAPTER_HW_ID) m_AdapterPowerState=DevicePowerState;
    else m_MonitorPowerState=DevicePowerState;
    CleanUp(TRUE);
    m_LastResumeStatus=STATUS_DEVICE_NOT_READY;
    if (DevicePowerState==PowerDeviceD0 && m_AdapterPowerState==PowerDeviceD0 && IsDriverActive()) {
        m_LastResumeStatus=ReacquireFrameBuffer(m_MonitorPowerState==PowerDeviceD0,r);
        if (NT_SUCCESS(m_LastResumeStatus) && m_MonitorPowerState==PowerDeviceD0) {
            InterlockedExchange(&m_PowerTransition,0);
            RestoreVisibleFrame();
            if (!m_CurrentModes[0].Flags.SourceNotVisible) (VOID)RestoreBacklight();
        } else if (!NT_SUCCESS(m_LastResumeStatus))
            DbgPrintEx(DPFLTR_IHVVIDEO_ID,DPFLTR_ERROR_LEVEL,
                "MtkDisplay: D0 scanout revalidation failed: 0x%08x\n",m_LastResumeStatus);
    }
    // WDDM requires power notifications to succeed. Failed D0 validation keeps
    // all display writes gated and records the actual error separately.
    WritePowerRecord(guard,r);
    return STATUS_SUCCESS;
}

NTSTATUS BASIC_DISPLAY_DRIVER::QueryChildRelations(_Out_writes_bytes_(ChildRelationsSize) DXGK_CHILD_DESCRIPTOR* pChildRelations,
                                                   _In_                             ULONG                  ChildRelationsSize)
{
    PAGED_CODE();
    if (!pChildRelations || ChildRelationsSize < 2*sizeof(DXGK_CHILD_DESCRIPTOR))
        return STATUS_BUFFER_TOO_SMALL;
    RtlZeroMemory(pChildRelations,ChildRelationsSize);
    pChildRelations[0].ChildDeviceType = TypeVideoOutput;
    pChildRelations[0].ChildCapabilities.HpdAwareness = HpdAwarenessInterruptible;
    pChildRelations[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_INTERNAL;
    pChildRelations[0].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness = D3DKMDT_MOA_NONE;
    pChildRelations[0].ChildUid = 0;
    pChildRelations[0].AcpiUid = 0;
    return STATUS_SUCCESS;
}

NTSTATUS BASIC_DISPLAY_DRIVER::QueryChildStatus(_Inout_ DXGK_CHILD_STATUS* pChildStatus,
                                                _In_    BOOLEAN            NonDestructiveOnly)
{
    PAGED_CODE();

    UNREFERENCED_PARAMETER(NonDestructiveOnly);
    if (!pChildStatus || pChildStatus->ChildUid != 0) return STATUS_INVALID_PARAMETER;

    switch (pChildStatus->Type)
    {
        case StatusConnection:
        {
            // HpdAwarenessInterruptible was reported since HpdAwarenessNone is deprecated.
            // However, BDD has no knowledge of HotPlug events, so just always return connected.
            pChildStatus->HotPlug.Connected = IsDriverActive();
            return STATUS_SUCCESS;
        }

        case StatusRotation:
        {
            // D3DKMDT_MOA_NONE was reported, so this should never be called
            BDD_LOG_ERROR0("Child status being queried for StatusRotation even though D3DKMDT_MOA_NONE was reported");
            return STATUS_INVALID_PARAMETER;
        }

        default:
        {
            BDD_LOG_WARNING1("Unknown pChildStatus->Type (0x%I64x) requested.", pChildStatus->Type);
            return STATUS_NOT_SUPPORTED;
        }
    }
}

// EDID retrieval
NTSTATUS BASIC_DISPLAY_DRIVER::QueryDeviceDescriptor(_In_    ULONG                   ChildUid,
                                                     _Inout_ DXGK_DEVICE_DESCRIPTOR* pDeviceDescriptor)
{
    PAGED_CODE();

    if (!pDeviceDescriptor || ChildUid != 0) return STATUS_INVALID_PARAMETER;

    // If we haven't successfully retrieved an EDID yet (invalid ones are ok, so long as it was retrieved)
    if (!m_Flags.EDID_Attempted)
    {
        GetEdid(ChildUid);
    }

    if (!m_Flags.EDID_Retrieved || !m_Flags.EDID_ValidHeader || !m_Flags.EDID_ValidChecksum)
    {
        // Report no EDID if a valid one wasn't retrieved
        return STATUS_GRAPHICS_CHILD_DESCRIPTOR_NOT_SUPPORTED;
    }
    else if (pDeviceDescriptor->DescriptorOffset == 0)
    {
        // Only the base block is supported
        RtlCopyMemory(pDeviceDescriptor->DescriptorBuffer,
                      m_EDIDs[ChildUid],
                      min(pDeviceDescriptor->DescriptorLength, EDID_V1_BLOCK_SIZE));

        return STATUS_SUCCESS;
    }
    else
    {
        return STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
    }
}

NTSTATUS BASIC_DISPLAY_DRIVER::QueryAdapterInfo(_In_ CONST DXGKARG_QUERYADAPTERINFO* pQueryAdapterInfo)
{
    PAGED_CODE();

    if (!pQueryAdapterInfo || !pQueryAdapterInfo->pOutputData) return STATUS_INVALID_PARAMETER;

    switch (pQueryAdapterInfo->Type)
    {
        case DXGKQAITYPE_DRIVERCAPS:
        {
            if (pQueryAdapterInfo->OutputDataSize < sizeof(DXGK_DRIVERCAPS))
            {
                BDD_LOG_ERROR2("pQueryAdapterInfo->OutputDataSize (0x%I64x) is smaller than sizeof(DXGK_DRIVERCAPS) (0x%I64x)", pQueryAdapterInfo->OutputDataSize, sizeof(DXGK_DRIVERCAPS));
                return STATUS_BUFFER_TOO_SMALL;
            }

            DXGK_DRIVERCAPS* pDriverCaps = (DXGK_DRIVERCAPS*)pQueryAdapterInfo->pOutputData;

            // Nearly all fields must be initialized to zero, so zero out to start and then change those that are non-zero.
            // Fields are zero since BDD is Display-Only and therefore does not support any of the render related fields.
            // It also doesn't support hardware interrupts, gamma ramps, etc.
            RtlZeroMemory(pDriverCaps, sizeof(DXGK_DRIVERCAPS));

            pDriverCaps->WDDMVersion = DXGKDDI_WDDMv1_2;
            pDriverCaps->HighestAcceptableAddress.QuadPart = -1;

            pDriverCaps->SupportNonVGA = TRUE;
            pDriverCaps->SupportSmoothRotation = TRUE;

            return STATUS_SUCCESS;
        }

        case DXGKQAITYPE_DISPLAY_DRIVERCAPS_EXTENSION:
        {
            DXGK_DISPLAY_DRIVERCAPS_EXTENSION* pDriverDisplayCaps;

            if (pQueryAdapterInfo->OutputDataSize < sizeof(*pDriverDisplayCaps))
            {
                BDD_LOG_ERROR2("pQueryAdapterInfo->OutputDataSize (0x%I64x) is smaller than sizeof(DXGK_DISPLAY_DRIVERCAPS_EXTENSION) (0x%I64x)",
                               pQueryAdapterInfo->OutputDataSize,
                               sizeof(DXGK_DISPLAY_DRIVERCAPS_EXTENSION));

                return STATUS_INVALID_PARAMETER;
            }

            pDriverDisplayCaps = (DXGK_DISPLAY_DRIVERCAPS_EXTENSION*)pQueryAdapterInfo->pOutputData;

            // Reset all caps values
            RtlZeroMemory(pDriverDisplayCaps, pQueryAdapterInfo->OutputDataSize);

            // We claim to support virtual display mode.
            pDriverDisplayCaps->VirtualModeSupport = 0;

            return STATUS_SUCCESS;
        }

        default:
        {
            // BDD does not need to support any other adapter information types
            BDD_LOG_WARNING1("Unknown QueryAdapterInfo Type (0x%I64x) requested", pQueryAdapterInfo->Type);
            return STATUS_NOT_SUPPORTED;
        }
    }
}


NTSTATUS BASIC_DISPLAY_DRIVER::CheckHardware()
{
    PAGED_CODE();
    ACPI_EVAL_INPUT_BUFFER_COMPLEX in = {};
    in.Signature = ACPI_EVAL_INPUT_BUFFER_COMPLEX_SIGNATURE;
    in.Size = sizeof(in);
    in.MethodNameAsUlong = ACPI_METHOD_HARDWARE_ID;
    union { ULONG64 Align; BYTE Bytes[128]; } storage = {};
    auto out = reinterpret_cast<ACPI_EVAL_OUTPUT_BUFFER*>(storage.Bytes);
    NTSTATUS status = m_DxgkInterface.DxgkCbEvalAcpiMethod(m_DxgkInterface.DeviceHandle,
        DISPLAY_ADAPTER_HW_ID,&in,sizeof(in),out,sizeof(storage));
    const ULONG head = FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER,Argument[0].Data);
    if (!NT_SUCCESS(status)) return CheckResult(MTK_CHECK_HID_EVAL,status);
    // Validate by content: the first argument must lie inside both the reported
    // Length and our buffer; Length may include ACPI padding.
    ULONG used = head + out->Argument[0].DataLength;
    if (out->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || !out->Count ||
        out->Length > sizeof(storage) || used > out->Length ||
        out->Argument[0].Type != ACPI_METHOD_ARGUMENT_STRING ||
        out->Argument[0].DataLength < 8 || memcmp(out->Argument[0].Data,"HANA678C",8))
        return CheckResult(MTK_CHECK_HID_CONTENT,STATUS_GRAPHICS_DRIVER_MISMATCH);
    for (ULONG i = 8; i < out->Argument[0].DataLength; i++)
        if (out->Argument[0].Data[i]) return CheckResult(MTK_CHECK_HID_CONTENT,STATUS_GRAPHICS_DRIVER_MISMATCH);
    RtlZeroMemory(storage.Bytes,sizeof(storage));
    in.MethodNameAsUlong = 'IBFD';
    status = m_DxgkInterface.DxgkCbEvalAcpiMethod(m_DxgkInterface.DeviceHandle,
        DISPLAY_ADAPTER_HW_ID,&in,sizeof(in),out,sizeof(storage));
    if (!NT_SUCCESS(status)) return CheckResult(MTK_CHECK_DFBI_EVAL,status);
    MTK_FB_HANDOFF h = {};
    used = head + out->Argument[0].DataLength;
    // A longer buffer is accepted; its first 48 bytes are validated by content.
    if (out->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || !out->Count ||
        out->Length > sizeof(storage) || used > out->Length ||
        out->Argument[0].Type != ACPI_METHOD_ARGUMENT_BUFFER ||
        out->Argument[0].DataLength < sizeof(h))
        return CheckResult(MTK_CHECK_DFBI_BUFFER,STATUS_ACPI_INVALID_DATA);
    RtlCopyMemory(&h,out->Argument[0].Data,sizeof(h));
    m_LastDfbi = h;
    if (!MtkFbValidateHandoff(&h)) return CheckResult(MTK_CHECK_HANDOFF,STATUS_DEVICE_NOT_READY);
    return CheckResult(MTK_CHECK_DONE,STATUS_SUCCESS);
}

// Even though Sample Basic Display Driver does not support hardware cursors, and reports such
// in QueryAdapterInfo. This function can still be called to set the pointer to not visible
NTSTATUS BASIC_DISPLAY_DRIVER::SetPointerPosition(_In_ CONST DXGKARG_SETPOINTERPOSITION* pSetPointerPosition)
{
    PAGED_CODE();

    BDD_ASSERT(pSetPointerPosition != NULL);
    BDD_ASSERT(pSetPointerPosition->VidPnSourceId < MAX_VIEWS);

    if (!(pSetPointerPosition->Flags.Visible))
    {
        return STATUS_SUCCESS;
    }
    else
    {
        BDD_LOG_ASSERTION0("SetPointerPosition should never be called to set the pointer to visible since BDD doesn't support hardware cursors.");
        return STATUS_UNSUCCESSFUL;
    }
}

// Basic Sample Display Driver does not support hardware cursors, and reports such
// in QueryAdapterInfo. Therefore this function should never be called.
NTSTATUS BASIC_DISPLAY_DRIVER::SetPointerShape(_In_ CONST DXGKARG_SETPOINTERSHAPE* pSetPointerShape)
{
    PAGED_CODE();

    BDD_ASSERT(pSetPointerShape != NULL);
    BDD_LOG_ASSERTION0("SetPointerShape should never be called since BDD doesn't support hardware cursors.");

    return STATUS_NOT_IMPLEMENTED;
}
NTSTATUS BASIC_DISPLAY_DRIVER::PresentDisplayOnly(_In_ CONST DXGKARG_PRESENT_DISPLAYONLY* pPresentDisplayOnly)
{
    PAGED_CODE();
    MTK_DISPLAY_GUARD guard(&m_PresentMutex);
    if (!guard.Acquired) return STATUS_DEVICE_BUSY;
    if (!pPresentDisplayOnly || pPresentDisplayOnly->VidPnSourceId != 0 ||
        !IsDriverActive() || pPresentDisplayOnly->BytesPerPixel != 4 ||
        pPresentDisplayOnly->Flags.Value & ~1U) return STATUS_INVALID_PARAMETER;
    CURRENT_BDD_MODE *m = &m_CurrentModes[0];
    const bool display = IsScanoutReady() && !m->Flags.SourceNotVisible;
    if (!m_PathBound || (!display && !m_Shadow)) {
        ++m_Dropped;
        return STATUS_SUCCESS;
    }
    auto rotation = pPresentDisplayOnly->Flags.Rotate ? m->Rotation : D3DKMDT_VPPR_IDENTITY;
    NTSTATUS status = m_HardwareBlt[0].ExecutePresentDisplayOnly(
        display ? (BYTE*)m->FrameBuffer.Ptr : NULL,m_Shadow,32,
        (BYTE*)pPresentDisplayOnly->pSource,4,pPresentDisplayOnly->Pitch,
        pPresentDisplayOnly->NumMoves,pPresentDisplayOnly->pMoves,
        pPresentDisplayOnly->NumDirtyRects,pPresentDisplayOnly->pDirtyRect,rotation);
    if (NT_SUCCESS(status)) {
        ++m_Presents;
        if (!display) ++m_Deferred;
        m_ShadowValid = m_Shadow != NULL;
        m->Flags.FullscreenPresent = FALSE;
    }
    return status;
}

NTSTATUS BASIC_DISPLAY_DRIVER::StopDeviceAndReleasePostDisplayOwnership(_In_  D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
                                                                        _Out_ DXGK_DISPLAY_INFORMATION*      pDisplayInfo)
{
    PAGED_CODE();
    MTK_DISPLAY_GUARD guard(&m_PresentMutex);
    if (!guard.Acquired) return STATUS_DEVICE_BUSY;
    if (TargetId != 0 || !pDisplayInfo || !IsDriverActive()) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(pDisplayInfo,sizeof(*pDisplayInfo));
    if (!IsScanoutReady()) return STATUS_DEVICE_NOT_READY;
    BlackOutScreen(0);
    *pDisplayInfo = m_CurrentModes[0].DispInfo;
    return StopDevice();
}

NTSTATUS BASIC_DISPLAY_DRIVER::QueryVidPnHWCapability(_Inout_ DXGKARG_QUERYVIDPNHWCAPABILITY* pVidPnHWCaps)
{
    PAGED_CODE();

    BDD_ASSERT(pVidPnHWCaps != NULL);
    BDD_ASSERT(pVidPnHWCaps->SourceId < MAX_VIEWS);
    BDD_ASSERT(pVidPnHWCaps->TargetId < MAX_CHILDREN);

    pVidPnHWCaps->VidPnHWCaps.DriverRotation             = 1; // BDD does rotation in software
    pVidPnHWCaps->VidPnHWCaps.DriverScaling              = 0; // BDD does not support scaling
    pVidPnHWCaps->VidPnHWCaps.DriverCloning              = 0; // BDD does not support clone
    pVidPnHWCaps->VidPnHWCaps.DriverColorConvert         = 0; // BDD does color conversions in software
    pVidPnHWCaps->VidPnHWCaps.DriverLinkedAdapaterOutput = 0; // BDD does not support linked adapters
    pVidPnHWCaps->VidPnHWCaps.DriverRemoteDisplay        = 0; // BDD does not support remote displays

    return STATUS_SUCCESS;
}

NTSTATUS BASIC_DISPLAY_DRIVER::GetEdid(D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId)
{
    PAGED_CODE();

    BDD_ASSERT_CHK(!m_Flags.EDID_Attempted);

    NTSTATUS Status = STATUS_SUCCESS;
    RtlZeroMemory(m_EDIDs[TargetId], sizeof(m_EDIDs[TargetId]));


    m_Flags.EDID_Attempted = TRUE;

    return Status;
}

VOID BASIC_DISPLAY_DRIVER::BlackOutScreen(D3DDDI_VIDEO_PRESENT_SOURCE_ID SourceId)
{
    PAGED_CODE();
    if (SourceId >= MAX_VIEWS) return;
    auto m = &m_CurrentModes[SourceId];
    if (IsScanoutReady() && m->Flags.FrameBufferIsActive && m->FrameBuffer.Ptr) {
        (void)MtkFbClear(m->FrameBuffer.Ptr,(SIZE_T)m->DispInfo.Pitch*m->DispInfo.Height);
        KeMemoryBarrier();
    }
}

#pragma code_seg(push)
#pragma code_seg()
D3DDDI_VIDEO_PRESENT_SOURCE_ID BASIC_DISPLAY_DRIVER::FindSourceForTarget(D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId, BOOLEAN DefaultToZero)
{
    UNREFERENCED_PARAMETER(TargetId);
    BDD_ASSERT_CHK(TargetId < MAX_CHILDREN);

    for (UINT SourceId = 0; SourceId < MAX_VIEWS; ++SourceId)
    {
        if (m_CurrentModes[SourceId].FrameBuffer.Ptr != NULL)
        {
            return SourceId;
        }
    }

    return DefaultToZero ? 0 : D3DDDI_ID_UNINITIALIZED;
}

VOID BASIC_DISPLAY_DRIVER::DpcRoutine(VOID)
{
    m_DxgkInterface.DxgkCbNotifyDpc((HANDLE)m_DxgkInterface.DeviceHandle);
}

BOOLEAN BASIC_DISPLAY_DRIVER::InterruptRoutine(_In_  ULONG MessageNumber)
{
    UNREFERENCED_PARAMETER(MessageNumber);

    // BDD cannot handle interrupts
    return FALSE;
}

VOID BASIC_DISPLAY_DRIVER::ResetDevice(VOID)
{
}

// Must be Non-Paged, as it sets up the display for a bugcheck
NTSTATUS BASIC_DISPLAY_DRIVER::SystemDisplayEnable(_In_  D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
                                                   _In_  PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS Flags,
                                                   _Out_ UINT* pWidth,
                                                   _Out_ UINT* pHeight,
                                                   _Out_ D3DDDIFORMAT* pColorFormat)
{
    UNREFERENCED_PARAMETER(Flags);
    m_SystemDisplaySourceId = D3DDDI_ID_UNINITIALIZED;
    if (!pWidth || !pHeight || !pColorFormat || (TargetId != 0 && TargetId != D3DDDI_ID_UNINITIALIZED) ||
        !IsScanoutReady()) return STATUS_DEVICE_NOT_READY;
    m_SystemDisplaySourceId = 0;
    *pWidth = m_CurrentModes[0].DispInfo.Width;
    *pHeight = m_CurrentModes[0].DispInfo.Height;
    *pColorFormat = m_CurrentModes[0].DispInfo.ColorFormat;
    return STATUS_SUCCESS;
}

// Must be Non-Paged, as it is called to display the bugcheck screen
VOID BASIC_DISPLAY_DRIVER::SystemDisplayWrite(_In_reads_bytes_(SourceHeight * SourceStride) VOID* pSource,
                                              _In_ UINT SourceWidth,
                                              _In_ UINT SourceHeight,
                                              _In_ UINT SourceStride,
                                              _In_ INT PositionX,
                                              _In_ INT PositionY)
{
    if (m_SystemDisplaySourceId != 0 || !IsScanoutReady()) return;
    const auto m = &m_CurrentModes[0];
    MtkFbWrite(m->FrameBuffer.Ptr,m->DispInfo.Width,m->DispInfo.Height,m->DispInfo.Pitch,
        (SIZE_T)m->DispInfo.Pitch*m->DispInfo.Height,pSource,SourceWidth,SourceHeight,SourceStride,
        (SIZE_T)SourceStride*SourceHeight,PositionX,PositionY);
    KeMemoryBarrier();
}

#pragma code_seg(pop) // End Non-Paged Code

