// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_MIC_TOPOLOGY_H
#define MTK_MIC_TOPOLOGY_H
#include <portcls.h>
#include <stddef.h>
/* Microphone topology: the built-in analog microphone (bridge input pin 0,
 * KSNODETYPE_MICROPHONE) straight to the wave filter (bridge output pin 1).
 * One microphone (the stock device tree's single ACC mic on AIN0), so a
 * plain microphone rather than an array. Pin 0 answers
 * KSPROPERTY_JACK_DESCRIPTION: an integrated, always connected device.
 * No volume or mute node: Windows applies software gain on top of the stock
 * fixed PGA gain programmed by the uplink sequence. Holds no port reference. */
class MtkMicTopologyMiniport final:public IMiniportTopology {
public:
 static NTSTATUS Create(PUNKNOWN Parent,MtkMicTopologyMiniport **);
 static NTSTATUS JackProperty(PPCPROPERTY_REQUEST);
 NTSTATUS Close();
 STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID,void **) override;
 STDMETHODIMP_(ULONG) AddRef() override;
 STDMETHODIMP_(ULONG) Release() override;
 STDMETHODIMP_(NTSTATUS) Init(PUNKNOWN,PRESOURCELIST,PPORTTOPOLOGY) override;
 STDMETHODIMP_(NTSTATUS) GetDescription(PPCFILTER_DESCRIPTOR *) override;
 STDMETHODIMP_(NTSTATUS) DataRangeIntersection(ULONG,PKSDATARANGE,PKSDATARANGE,ULONG,void *,PULONG) override;
private:
 MtkMicTopologyMiniport(const MtkMicTopologyMiniport &)=delete;
 MtkMicTopologyMiniport &operator=(const MtkMicTopologyMiniport &)=delete;
 static void *operator new(size_t,void *P)noexcept{return P;}
 explicit MtkMicTopologyMiniport(PUNKNOWN);
 ~MtkMicTopologyMiniport()=default;
 volatile LONG Refs;PUNKNOWN Parent;volatile LONG Closed;bool Initialized;
 KSDATARANGE BridgeRange;PKSDATARANGE RangePointer;
 PCPIN_DESCRIPTOR Pins[2];PCCONNECTION_DESCRIPTOR Connection;
 PCFILTER_DESCRIPTOR Filter;
};
#endif
