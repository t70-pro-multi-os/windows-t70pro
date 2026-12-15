// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AnalogJack.h"
#include <ksmedia.h>
#include <stdint.h>
#include <string.h>

namespace {
const GUID PortEventsId = {0xa80f29c4,0x5498,0x11d2,{0x95,0xd9,0,0xc0,0x4f,0xb9,0x25,0xd3}};
const GUID JackSet = {0x4509f757,0x2d46,0x4637,{0x8e,0x62,0xce,0x7d,0xb9,0x44,0xf5,0x7b}};
const GUID General = {0x97e99ba0,0xbdea,0x11cf,{0xa5,0xd6,0x28,0xdb,4,0xc1,0,0}};
GUID PinCaps = {0xdd4f192e,0x3b78,0x49ad,{0xa5,0x34,0x2c,0x31,0x5b,0x82,0x20,0x00}};

constexpr LONG Closing = (-2147483647L-1L);
constexpr ULONG Get=1,Basic=0x200,Topology=0x10000000;
constexpr ULONG Description=1,Description2=2;
constexpr ULONG PresenceDetect=1;
struct Multiple {ULONG Size,Count;};
struct JackInfo {ULONG Channels,Color,Type,Geometry,Location,Connection,Connected;};
struct JackCaps {ULONG State,Capabilities;};
struct Support {ULONG Access,Size;GUID Type;ULONG TypeId,TypeFlags,Lists,Reserved;};

#ifdef _NTDDK_
static_assert(sizeof(Multiple)==sizeof(KSMULTIPLE_ITEM) &&
              sizeof(JackInfo)==sizeof(KSJACK_DESCRIPTION) &&
              sizeof(JackCaps)==sizeof(KSJACK_DESCRIPTION2) &&
              sizeof(Support)==sizeof(KSPROPERTY_DESCRIPTION),"PortCls jack ABI");
static_assert(Description==KSPROPERTY_JACK_DESCRIPTION &&
              Description2==KSPROPERTY_JACK_DESCRIPTION2 &&
              PresenceDetect==JACKDESC2_PRESENCE_DETECT_CAPABILITY,"PortCls jack identifiers");
static_assert(eConnTypeUnknown==0 && eConnTypeOtherAnalog==7 &&
              eGeoLocNotApplicable==14 && eGenLocPrimaryBox==0 && eGenLocInternal==1 &&
              ePortConnJack==0 && ePortConnIntegratedDevice==1,"PortCls jack values");
#endif

bool Overlap(const void *A,size_t N,const void *B,size_t M)
{
    const uintptr_t X=reinterpret_cast<uintptr_t>(A),Y=reinterpret_cast<uintptr_t>(B);
    return N>UINTPTR_MAX-X || M>UINTPTR_MAX-Y || (N&&M&&X<Y+M&&Y<X+N);
}

NTSTATUS Write(PPCPROPERTY_REQUEST R,const void *Data,ULONG Required,const void *Owner,size_t OwnerBytes)
{
    if (!R->ValueSize) {
        R->ValueSize=Required;
        return STATUS_BUFFER_OVERFLOW;
    }
    if (R->ValueSize<Required)
        return STATUS_BUFFER_TOO_SMALL;
    if (!R->Value || Overlap(R->Value,Required,R,sizeof(*R)) ||
        Overlap(R->Value,Required,R->Instance,sizeof(ULONG)) ||
        Overlap(R->Value,Required,Owner,OwnerBytes))
        return STATUS_INVALID_PARAMETER;
    memcpy(R->Value,Data,Required);
    R->ValueSize=Required;
    return STATUS_SUCCESS;
}
}

MtkAnalogJack::~MtkAnalogJack()
{
    if (Events)
        Events->Release();
}

void MtkAnalogJack::Configure(ULONG TerminalPin,bool Capture)
{
    Pin=TerminalPin;
    IsCapture=Capture;
    EnabledForPin=true;
}

bool MtkAnalogJack::Enter()
{
    if (!EnabledForPin)
        return false;
    LONG Count=InterlockedCompareExchange(&Calls,0,0);
    while (Count>=0 && Count<2147483647L) {
        const LONG Seen=InterlockedCompareExchange(&Calls,Count+1,Count);
        if (Seen==Count)
            return true;
        Count=Seen;
    }
    return false;
}

void MtkAnalogJack::Init(PPORTTOPOLOGY Port)
{
    if (!EnabledForPin)
        return;
    IPortEvents *P=nullptr;
    if (Port->QueryInterface(PortEventsId,reinterpret_cast<void **>(&P))==STATUS_SUCCESS)
        Events=P;
    else if (P)
        P->Release();
}

NTSTATUS MtkAnalogJack::Close()
{
    if (!EnabledForPin)
        return STATUS_SUCCESS;
    LONG Count=InterlockedCompareExchange(&Calls,0,0);
    while (Count>=0) {
        const LONG Seen=InterlockedCompareExchange(&Calls,Count|Closing,Count);
        if (Seen==Count) {
            Count|=Closing;
            break;
        }
        Count=Seen;
    }
    if (Count!=Closing)
        return STATUS_DEVICE_NOT_READY;
    auto Slot=reinterpret_cast<void * volatile *>(&Events);
    auto P=static_cast<IPortEvents *>(InterlockedCompareExchangePointer(Slot,nullptr,nullptr));
    if (P && InterlockedCompareExchangePointer(Slot,nullptr,P)==P)
        P->Release();
    return STATUS_SUCCESS;
}

NTSTATUS MtkAnalogJack::Property(PPCPROPERTY_REQUEST R,const void *Owner,size_t OwnerBytes)
{
    if (!R || !R->PropertyItem || !R->PropertyItem->Set ||
        memcmp(R->PropertyItem->Set,&JackSet,sizeof(JackSet)) ||
        (R->PropertyItem->Id!=Description && R->PropertyItem->Id!=Description2) ||
        !R->Instance || R->InstanceSize<sizeof(ULONG) ||
        KeGetCurrentIrql()!=PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    ULONG PinId;
    memcpy(&PinId,R->Instance,sizeof(PinId));
    if (PinId!=Pin)
        return STATUS_INVALID_PARAMETER;
    if (!Enter())
        return STATUS_DEVICE_NOT_READY;

    NTSTATUS S=STATUS_INVALID_DEVICE_REQUEST;
    const ULONG Verb=R->Verb&~Topology;
    if (Verb==Basic) {
        const Support Value={Get|Basic,sizeof(Support),General,0xffff,0,0,0};
        S=R->ValueSize && R->ValueSize<sizeof(Support) ?
            Write(R,&Value.Access,sizeof(Value.Access),Owner,OwnerBytes) :
            Write(R,&Value,sizeof(Value),Owner,OwnerBytes);
    } else if (Verb==Get && R->PropertyItem->Id==Description) {
        const ULONG Channels=IsCapture?4U:3U;
        const ULONG Connected=InterlockedCompareExchange(&Present,0,0)?1U:0U;
        struct {Multiple Header;JackInfo Connectors[2];} Value={
            {sizeof(Value),2},{{Channels,0,0,14,1,1,1},{Channels,0,7,14,0,0,Connected}}};
        S=Write(R,&Value,sizeof(Value),Owner,OwnerBytes);
    } else if (Verb==Get) {
        struct {Multiple Header;JackCaps Connectors[2];} Value={
            {sizeof(Value),2},{{0,0},{0,Events?PresenceDetect:0U}}};
        S=Write(R,&Value,sizeof(Value),Owner,OwnerBytes);
    }
    Leave();
    return S;
}

NTSTATUS MtkAnalogJack::Event(PPCEVENT_REQUEST R)
{
    if (!R || !R->EventItem || !R->EventItem->Set ||
        memcmp(R->EventItem->Set,&PinCaps,sizeof(PinCaps)) ||
        R->EventItem->Id!=KSEVENT_PINCAPS_JACKINFOCHANGE ||
        KeGetCurrentIrql()!=PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (!Enter())
        return STATUS_DEVICE_NOT_READY;

    NTSTATUS S=STATUS_INVALID_DEVICE_REQUEST;
    switch (R->Verb) {
    case PCEVENT_VERB_SUPPORT:
        S=Events?STATUS_SUCCESS:STATUS_NOT_SUPPORTED;
        break;
    case PCEVENT_VERB_ADD:
        S=STATUS_DEVICE_NOT_READY;
        if (Events && R->EventEntry) {
            Events->AddEventToEventList(R->EventEntry);
            S=STATUS_SUCCESS;
        }
        break;
    case PCEVENT_VERB_REMOVE:
        S=STATUS_SUCCESS;
        break;
    }
    Leave();
    return S;
}

void MtkAnalogJack::Connected(bool Connected)
{
    if (KeGetCurrentIrql()!=PASSIVE_LEVEL || !Enter())
        return;
    const LONG Value=Connected?1:0;
    LONG Previous=InterlockedCompareExchange(&Present,0,0);
    while (Previous!=Value) {
        const LONG Seen=InterlockedCompareExchange(&Present,Value,Previous);
        if (Seen==Previous) {
            if (Events)
                Events->GenerateEventList(&PinCaps,KSEVENT_PINCAPS_JACKINFOCHANGE,TRUE,Pin,FALSE,ULONG(-1));
            break;
        }
        Previous=Seen;
    }
    Leave();
}
