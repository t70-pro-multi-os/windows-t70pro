// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_FM_TOPOLOGY_H
#define MTK_FM_TOPOLOGY_H
#include <portcls.h>
#include <stddef.h>
/* FM receiver topology: the FM receiver's audio (bridge input pin 0,
 * KSNODETYPE_FM_RX) straight to the wave filter (bridge output pin 1). Pin 0
 * carries the name GUID whose MediaCategories entry (INF) is the endpoint
 * description, and answers KSPROPERTY_JACK_DESCRIPTION: stereo, an
 * integrated, always connected device. The endpoint is present whether or
 * not the receiver is powered: the app powers and tunes it through MtkFm and
 * reads silence while it is off. No volume or mute node and no FMRX
 * property set: the receiver belongs to MtkFm. Holds no port reference. */
class MtkFmTopologyMiniport final:public IMiniportTopology {
public:
 static NTSTATUS Create(PUNKNOWN Parent,MtkFmTopologyMiniport **);
 static NTSTATUS JackProperty(PPCPROPERTY_REQUEST);
 NTSTATUS Close();
 STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID,void **) override;
 STDMETHODIMP_(ULONG) AddRef() override;
 STDMETHODIMP_(ULONG) Release() override;
 STDMETHODIMP_(NTSTATUS) Init(PUNKNOWN,PRESOURCELIST,PPORTTOPOLOGY) override;
 STDMETHODIMP_(NTSTATUS) GetDescription(PPCFILTER_DESCRIPTOR *) override;
 STDMETHODIMP_(NTSTATUS) DataRangeIntersection(ULONG,PKSDATARANGE,PKSDATARANGE,ULONG,void *,PULONG) override;
private:
 MtkFmTopologyMiniport(const MtkFmTopologyMiniport &)=delete;
 MtkFmTopologyMiniport &operator=(const MtkFmTopologyMiniport &)=delete;
 static void *operator new(size_t,void *P)noexcept{return P;}
 explicit MtkFmTopologyMiniport(PUNKNOWN);
 ~MtkFmTopologyMiniport()=default;
 volatile LONG Refs;PUNKNOWN Parent;volatile LONG Closed;bool Initialized;
 KSDATARANGE BridgeRange;PKSDATARANGE RangePointer;
 PCPIN_DESCRIPTOR Pins[2];PCCONNECTION_DESCRIPTOR Connection;
 PCFILTER_DESCRIPTOR Filter;
};
#endif
