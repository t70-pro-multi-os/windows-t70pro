// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "bdd.hxx"
#include "BacklightPwm.h"
#include "../MtkSpm/ResourceList.h"
#include "../Tools/T70Delay.h"

VOID BASIC_DISPLAY_DRIVER::Reference()
{
    InterlockedIncrement(&m_References);
}

VOID BASIC_DISPLAY_DRIVER::Dereference()
{
    if (InterlockedDecrement(&m_References) == 0) {
        // RemoveDevice stops the adapter before releasing its reference.
        this->~BASIC_DISPLAY_DRIVER();
        ExFreePoolWithTag(this,BDDTAG);
    }
}

static VOID ReferenceBrightness(PVOID Context)
{
    static_cast<BASIC_DISPLAY_DRIVER*>(Context)->Reference();
}

static VOID DereferenceBrightness(PVOID Context)
{
    static_cast<BASIC_DISPLAY_DRIVER*>(Context)->Dereference();
}

#pragma code_seg(push)
#pragma code_seg("PAGE")

static NTSTATUS GetPossibleBrightness(PVOID Context,ULONG BufferSize,PUCHAR LevelCount,PUCHAR Levels)
{
    PAGED_CODE();
    return static_cast<BASIC_DISPLAY_DRIVER*>(Context)->GetPossibleBrightness(BufferSize,LevelCount,Levels);
}

static NTSTATUS GetBrightness(PVOID Context,PUCHAR Level)
{
    PAGED_CODE();
    return static_cast<BASIC_DISPLAY_DRIVER*>(Context)->GetBrightness(Level);
}

static NTSTATUS SetBrightness(PVOID Context,UCHAR Level)
{
    PAGED_CODE();
    return static_cast<BASIC_DISPLAY_DRIVER*>(Context)->SetBrightness(Level);
}

static NTSTATUS GetBrightnessCaps(PVOID Context,DXGK_BRIGHTNESS_CAPS *Caps)
{
    PAGED_CODE();
    return static_cast<BASIC_DISPLAY_DRIVER*>(Context)->GetBrightnessCaps(Caps);
}

static NTSTATUS SetBrightnessState(PVOID Context,DXGK_BRIGHTNESS_STATE *State)
{
    PAGED_CODE();
    return static_cast<BASIC_DISPLAY_DRIVER*>(Context)->SetBrightnessState(State);
}

static NTSTATUS SetBacklightOptimization(PVOID Context,DXGK_BACKLIGHT_OPTIMIZATION_LEVEL Level)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(Context);
    return Level==DxgkBacklightOptimizationDisable ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
}

static NTSTATUS GetBacklightReduction(PVOID Context,DXGK_BACKLIGHT_INFO *Info)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Info);
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS BddDdiQueryInterface(IN_CONST_PVOID Context,IN_PQUERY_INTERFACE Request)
{
    PAGED_CODE();
    if (!Context || !Request) return STATUS_INVALID_PARAMETER;
    auto Display=const_cast<BASIC_DISPLAY_DRIVER*>(static_cast<const BASIC_DISPLAY_DRIVER*>(Context));
    return Display->QueryBrightnessInterface(Request);
}

static int ReadPwm(void *Context,uint32_t Offset,uint32_t *Value)
{
    *Value=READ_REGISTER_ULONG(static_cast<PULONG>(Context)+Offset/sizeof(ULONG));
    return 0;
}

static int WritePwm(void *Context,uint32_t Offset,uint32_t Value)
{
    WRITE_REGISTER_ULONG(static_cast<PULONG>(Context)+Offset/sizeof(ULONG),Value);
    return 0;
}

static NTSTATUS BacklightStatus(MTK_BACKLIGHT_STATUS Status)
{
    switch (Status) {
    case MtkBacklightOk: return STATUS_SUCCESS;
    case MtkBacklightInvalid: return STATUS_INVALID_PARAMETER;
    case MtkBacklightNotReady: return STATUS_DEVICE_NOT_READY;
    default: return STATUS_IO_DEVICE_ERROR;
    }
}

NTSTATUS BASIC_DISPLAY_DRIVER::BacklightClockReady() const
{
    PAGED_CODE();
    ACPI_EVAL_INPUT_BUFFER_COMPLEX Input={};
    Input.Signature=ACPI_EVAL_INPUT_BUFFER_COMPLEX_SIGNATURE;
    Input.Size=sizeof(Input);
    Input.MethodNameAsUlong='DRLB'; // GPU0.BLRD
    union {
        ULONG64 Align;
        UCHAR Bytes[FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER,Argument[0].Data)+sizeof(ULONG64)];
    } Storage={};
    auto Output=reinterpret_cast<ACPI_EVAL_OUTPUT_BUFFER*>(Storage.Bytes);
    NTSTATUS Status=m_DxgkInterface.DxgkCbEvalAcpiMethod(m_DxgkInterface.DeviceHandle,
        DISPLAY_ADAPTER_HW_ID,&Input,sizeof(Input),Output,sizeof(Storage));
    if (!NT_SUCCESS(Status)) return Status;

    const auto& Argument=Output->Argument[0];
    const ULONG Used=FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER,Argument[0].Data)+Argument.DataLength;
    if (Output->Signature!=ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || Output->Count!=1 ||
        Output->Length>sizeof(Storage) || Output->Length<Used ||
        Argument.Type!=ACPI_METHOD_ARGUMENT_INTEGER ||
        (Argument.DataLength!=sizeof(ULONG) && Argument.DataLength!=sizeof(ULONG64)))
        return STATUS_ACPI_INVALID_DATA;
    ULONG64 Ready=0;
    RtlCopyMemory(&Ready,Argument.Data,Argument.DataLength);
    return Ready==1 ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

static bool HasBacklightResource(const CM_RESOURCE_LIST *Resources)
{
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *Items[MALI_RESOURCE_MAX_PARTIAL];
    const ULONG Count=MaliResourceFlatten(Resources,Items,ARRAYSIZE(Items));
    bool Found=false;
    for (ULONG Index=0;Index<Count;Index++) {
        const auto *Descriptor=Items[Index];
        if (Descriptor->Type!=CmResourceTypeMemory ||
            Descriptor->u.Memory.Start.QuadPart!=MTK_BACKLIGHT_PWM_BASE)
            continue;
        if (Found || Descriptor->u.Memory.Length!=MTK_BACKLIGHT_PWM_BYTES ||
            Descriptor->ShareDisposition==CmResourceShareShared ||
            (Descriptor->Flags&CM_RESOURCE_MEMORY_WRITEABILITY_MASK)!=CM_RESOURCE_MEMORY_READ_WRITE)
            return false;
        Found=true;
    }
    return Found;
}

// Called with the present mutex held. Older firmware can still start the
// display adapter. Publish brightness only after verifying GPU0 owns PWM.
NTSTATUS BASIC_DISPLAY_DRIVER::OpenBacklight()
{
    PAGED_CODE();
    if (m_Backlight) return STATUS_SUCCESS;
    if (m_DeviceInfo.PhysicalDeviceObject!=m_pPhysicalDevice ||
        !HasBacklightResource(m_DeviceInfo.TranslatedResourceList))
        return STATUS_NOT_SUPPORTED;
    if (!IsScanoutReady()) return STATUS_DEVICE_NOT_READY;
    NTSTATUS Status=BacklightClockReady();
    if (!NT_SUCCESS(Status)) return Status;

    PHYSICAL_ADDRESS Address={};
    Address.QuadPart=MTK_BACKLIGHT_PWM_BASE;
    PVOID Mapping=MmMapIoSpaceEx(Address,MTK_BACKLIGHT_PWM_BYTES,PAGE_READWRITE|PAGE_NOCACHE);
    if (!Mapping) return STATUS_INSUFFICIENT_RESOURCES;

    const MTK_BACKLIGHT_PWM_IO Io={Mapping,ReadPwm,WritePwm,&m_BacklightState};
    uint32_t Levels=0,Default=0;
    Status=BacklightStatus(MtkBacklightRecover(&Io));
    if (NT_SUCCESS(Status)) Status=BacklightStatus(MtkBacklightGetLevelCount(&Io,&Levels));
    if (NT_SUCCESS(Status)) Status=BacklightStatus(MtkBacklightGetLevel(&Io,&Default));
    if (!NT_SUCCESS(Status)) {
        MmUnmapIoSpace(Mapping,MTK_BACKLIGHT_PWM_BYTES);
        return Status;
    }

    m_Backlight=Mapping;
    m_BacklightLevels=static_cast<UCHAR>(Levels);
    m_BacklightDefault=static_cast<UCHAR>(Default);
    return STATUS_SUCCESS;
}

// Called with the present mutex held. A repeated blank keeps the brightness
// saved before the first blank, even if the earlier PWM write failed.
VOID BASIC_DISPLAY_DRIVER::BlankBacklight()
{
    PAGED_CODE();
    m_BacklightInhibited=TRUE;
    if (!IsScanoutReady() || !NT_SUCCESS(OpenBacklight()) ||
        !NT_SUCCESS(BacklightClockReady()))
        return;

    const MTK_BACKLIGHT_PWM_IO Io={m_Backlight,ReadPwm,WritePwm,&m_BacklightState};
    if (!m_BacklightLevelSaved) {
        uint32_t Level=0;
        if (MtkBacklightRecover(&Io)!=MtkBacklightOk ||
            MtkBacklightGetLevel(&Io,&Level)!=MtkBacklightOk)
            return;
        m_BacklightSavedLevel=static_cast<UCHAR>(Level);
        m_BacklightLevelSaved=TRUE;
    }
    (VOID)MtkBacklightSetLevel(&Io,0);
}

NTSTATUS BASIC_DISPLAY_DRIVER::RestoreBacklight()
{
    PAGED_CODE();
    m_BacklightInhibited=FALSE;
    if (!m_BacklightLevelSaved) return STATUS_SUCCESS;
    if (!m_Backlight || !IsScanoutReady()) return STATUS_DEVICE_NOT_READY;
    NTSTATUS Status=BacklightClockReady();
    if (!NT_SUCCESS(Status)) return Status;
    const MTK_BACKLIGHT_PWM_IO Io={m_Backlight,ReadPwm,WritePwm,&m_BacklightState};
    Status=BacklightStatus(MtkBacklightSetLevel(&Io,m_BacklightSavedLevel));
    if (NT_SUCCESS(Status)) m_BacklightLevelSaved=FALSE;
    return Status;
}

VOID BASIC_DISPLAY_DRIVER::CloseBacklight()
{
    PAGED_CODE();
    ++m_BrightnessGeneration;
    if (m_Backlight) {
        MmUnmapIoSpace(m_Backlight,MTK_BACKLIGHT_PWM_BYTES);
        m_Backlight=NULL;
    }
    m_BacklightLevels=m_BacklightDefault=m_BacklightSavedLevel=0;
    m_BacklightLevelSaved=m_BacklightInhibited=FALSE;
    m_SmoothBrightness=TRUE;
}

NTSTATUS BASIC_DISPLAY_DRIVER::QueryBrightnessInterface(IN_PQUERY_INTERFACE Request)
{
    PAGED_CODE();
    static_assert(FIELD_OFFSET(DXGK_BRIGHTNESS_INTERFACE_2,GetBrightnessCaps)==
                  sizeof(DXGK_BRIGHTNESS_INTERFACE),"Brightness ABI prefix");
    if (!Request->InterfaceType) return STATUS_INVALID_PARAMETER;
    USHORT Version,Bytes;
    if (RtlEqualMemory(Request->InterfaceType,&GUID_DEVINTERFACE_BRIGHTNESS_2,sizeof(GUID))) {
        Version=DXGK_BRIGHTNESS_INTERFACE_VERSION_2;
        Bytes=sizeof(DXGK_BRIGHTNESS_INTERFACE_2);
    } else if (RtlEqualMemory(Request->InterfaceType,&GUID_DEVINTERFACE_BRIGHTNESS,sizeof(GUID))) {
        Version=DXGK_BRIGHTNESS_INTERFACE_VERSION_1;
        Bytes=sizeof(DXGK_BRIGHTNESS_INTERFACE);
    } else return STATUS_NOT_SUPPORTED;
    if (Request->Version!=Version) return STATUS_NOT_SUPPORTED;
    if (!Request->Interface) return STATUS_INVALID_PARAMETER;
    if (Request->Size<Bytes) return STATUS_BUFFER_TOO_SMALL;

    MTK_DISPLAY_GUARD Guard(&m_PresentMutex);
    if (!Guard.Acquired) return STATUS_DEVICE_BUSY;
    if (!IsDriverActive()) return STATUS_DEVICE_NOT_READY;
    NTSTATUS Status=OpenBacklight();
    if (!NT_SUCCESS(Status)) return Status;

    DXGK_BRIGHTNESS_INTERFACE_2 Interface={};
    Interface.Size=Bytes;
    Interface.Version=Version;
    Interface.Context=this;
    Interface.InterfaceReference=ReferenceBrightness;
    Interface.InterfaceDereference=DereferenceBrightness;
    Interface.GetPossibleBrightness=::GetPossibleBrightness;
    Interface.GetBrightness=::GetBrightness;
    Interface.SetBrightness=::SetBrightness;
    Interface.GetBrightnessCaps=::GetBrightnessCaps;
    Interface.SetBrightnessState=::SetBrightnessState;
    Interface.SetBacklightOptimization=::SetBacklightOptimization;
    Interface.GetBacklightReduction=::GetBacklightReduction;
    Reference();
    RtlCopyMemory(Request->Interface,&Interface,Bytes);
    return STATUS_SUCCESS;
}

NTSTATUS BASIC_DISPLAY_DRIVER::GetPossibleBrightness(ULONG BufferSize,PUCHAR LevelCount,PUCHAR Levels)
{
    PAGED_CODE();
    if (!LevelCount || !Levels) return STATUS_INVALID_PARAMETER;
    MTK_DISPLAY_GUARD Guard(&m_PresentMutex);
    if (!Guard.Acquired) return STATUS_DEVICE_BUSY;
    if (!IsDriverActive() || !m_Backlight) return STATUS_DEVICE_NOT_READY;
    const ULONG Count=m_BacklightLevels;
    if (BufferSize<Count+2) return STATUS_BUFFER_TOO_SMALL;

    // Firmware hands over one startup duty. Use it for both power sources.
    Levels[0]=Levels[1]=m_BacklightDefault;
    const ULONG Steps=Count-1;
    for (ULONG Index=0;Index<Count;Index++)
        Levels[2+Index]=static_cast<UCHAR>((100*Index+Steps/2)/Steps);
    *LevelCount=static_cast<UCHAR>(Count+2);
    return STATUS_SUCCESS;
}

NTSTATUS BASIC_DISPLAY_DRIVER::GetBrightness(PUCHAR Level)
{
    PAGED_CODE();
    if (!Level) return STATUS_INVALID_PARAMETER;
    MTK_DISPLAY_GUARD Guard(&m_PresentMutex);
    if (!Guard.Acquired) return STATUS_DEVICE_BUSY;
    if (!m_Backlight) return STATUS_DEVICE_NOT_READY;
    if (m_BacklightLevelSaved) {
        *Level=m_BacklightSavedLevel;
        return STATUS_SUCCESS;
    }
    if (!IsScanoutReady()) return STATUS_DEVICE_NOT_READY;
    NTSTATUS Status=BacklightClockReady();
    if (!NT_SUCCESS(Status)) return Status;
    const MTK_BACKLIGHT_PWM_IO Io={m_Backlight,ReadPwm,WritePwm,&m_BacklightState};
    uint32_t Value=0;
    Status=BacklightStatus(MtkBacklightRecover(&Io));
    if (NT_SUCCESS(Status)) Status=BacklightStatus(MtkBacklightGetLevel(&Io,&Value));
    if (NT_SUCCESS(Status)) *Level=static_cast<UCHAR>(Value);
    return Status;
}

NTSTATUS BASIC_DISPLAY_DRIVER::SetBrightness(UCHAR Level)
{
    PAGED_CODE();
    if (Level>100) return STATUS_INVALID_PARAMETER;
    uint32_t From=0;
    ULONG Steps=0;
    ULONGLONG Generation;
    {
        MTK_DISPLAY_GUARD Guard(&m_PresentMutex);
        if (!Guard.Acquired) return STATUS_DEVICE_BUSY;
        if (!m_Backlight || !IsDriverActive()) return STATUS_DEVICE_NOT_READY;
        if (!IsScanoutReady() || m_BacklightInhibited) {
            ++m_BrightnessGeneration;
            m_BacklightSavedLevel=Level;
            m_BacklightLevelSaved=TRUE;
            return STATUS_SUCCESS;
        }
        Generation=++m_BrightnessGeneration;
        if (m_BacklightLevelSaved) {
            m_BacklightSavedLevel=Level;
            return RestoreBacklight();
        }
        NTSTATUS Status=BacklightClockReady();
        if (!NT_SUCCESS(Status)) return Status;
        const MTK_BACKLIGHT_PWM_IO Io={m_Backlight,ReadPwm,WritePwm,&m_BacklightState};
        if (!m_SmoothBrightness) return BacklightStatus(MtkBacklightSetLevel(&Io,Level));
        Status=BacklightStatus(MtkBacklightRecover(&Io));
        if (NT_SUCCESS(Status)) Status=BacklightStatus(MtkBacklightGetLevel(&Io,&From));
        if (!NT_SUCCESS(Status)) return Status;
        const ULONG Distance=Level>=From ? Level-From : From-Level;
        if (Distance<=1) return BacklightStatus(MtkBacklightSetLevel(&Io,Level));
        Steps=Distance>16 ? 16 : Distance;
    }

    // A later request or power transition cancels this ramp. Presents and
    // lifecycle callbacks can take the mutex between each pair of PWM writes.
    ULONGLONG Counter;
    const ULONGLONG Start=KeQueryInterruptTimePrecise(&Counter);
    LARGE_INTEGER Delay={};
    Delay.QuadPart=-80000; // 8 ms, at most fifteen waits
    for (ULONG Step=1;Step<=Steps;Step++) {
        if (Step>1) {
            NTSTATUS Status=T70DelayThread(KernelMode,FALSE,&Delay);
            if (!NT_SUCCESS(Status)) return Status;
        }
        MTK_DISPLAY_GUARD Guard(&m_PresentMutex);
        if (!Guard.Acquired) return STATUS_DEVICE_BUSY;
        if (!m_Backlight || !IsScanoutReady()) return STATUS_DEVICE_NOT_READY;
        if (Generation!=m_BrightnessGeneration) return STATUS_CANCELLED;
        NTSTATUS Status=BacklightClockReady();
        if (!NT_SUCCESS(Status)) return Status;

        if (KeQueryInterruptTimePrecise(&Counter)-Start>=2000000) Step=Steps;
        const uint32_t Next=(From*(Steps-Step)+Level*Step+Steps/2)/Steps;
        const MTK_BACKLIGHT_PWM_IO Io={m_Backlight,ReadPwm,WritePwm,&m_BacklightState};
        Status=BacklightStatus(MtkBacklightSetLevel(&Io,Next));
        if (!NT_SUCCESS(Status)) return Status;
    }
    return STATUS_SUCCESS;
}

NTSTATUS BASIC_DISPLAY_DRIVER::GetBrightnessCaps(DXGK_BRIGHTNESS_CAPS *Caps)
{
    PAGED_CODE();
    if (!Caps) return STATUS_INVALID_PARAMETER;
    MTK_DISPLAY_GUARD Guard(&m_PresentMutex);
    if (!Guard.Acquired) return STATUS_DEVICE_BUSY;
    if (!IsDriverActive() || !m_Backlight) return STATUS_DEVICE_NOT_READY;
    Caps->Value=0;
    Caps->SmoothBrightness=1;
    return STATUS_SUCCESS;
}

NTSTATUS BASIC_DISPLAY_DRIVER::SetBrightnessState(const DXGK_BRIGHTNESS_STATE *State)
{
    PAGED_CODE();
    if (!State || (State->Value&~1U)) return STATUS_INVALID_PARAMETER;
    MTK_DISPLAY_GUARD Guard(&m_PresentMutex);
    if (!Guard.Acquired) return STATUS_DEVICE_BUSY;
    if (!IsDriverActive() || !m_Backlight) return STATUS_DEVICE_NOT_READY;
    m_SmoothBrightness=State->SmoothBrightness!=0;
    return STATUS_SUCCESS;
}

#pragma code_seg(pop)
