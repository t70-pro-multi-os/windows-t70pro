// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CAPTURE_MINIPORT_H
#define MTK_CAPTURE_MINIPORT_H
#include "WaveCyclicBuffer.h"
#include "WaveCyclicService.h"
#include <stddef.h>
/* Microphone WaveCyclic filter: host pin 0 (capture, 48 kHz stereo S16, the
 * stock VUL12 format: mt6789-afe-pcm.c record memif with the HAL's 2-channel
 * builtin mic route), bridge pin 1 from the microphone topology, one ADC node.
 *
 * One stream at a time. The stream owns its DMA ring and service group from
 * NewStream until PortCls releases it (pin close); that final release stops
 * the hardware if it still runs, releases the group, returns the ring to the
 * host and reopens admission, so every later open works like the first. The
 * host (AudioCapture, FmCapture) owns the hardware, its lock, the admission
 * state and the ring between streams. */
class MtkCaptureStream;
class MtkCaptureHost:public IUnknown {
public:
 // PASSIVE_LEVEL kernel mutex serializing admission, state and hardware.
 virtual void Lock()=0;
 virtual void Unlock()=0;
 // Locked. Admission of a new stream, with the ring an earlier one left;
 // anything but success refuses it.
 virtual NTSTATUS Admit(MtkCaptureStream *)=0;
 // Locked. PAUSE->RUN: power the uplink and start VUL12/IRQ13. Failure
 // leaves the hardware rolled back (or the stream pinned and faulted).
 virtual NTSTATUS Start(MtkCaptureStream *)=0;
 // Locked. RUN->PAUSE: stop VUL12/IRQ13 and power the uplink down. Clears
 // Hardware even on failure; Pinned marks references that remain.
 virtual NTSTATUS Stop(MtkCaptureStream *)=0;
 // PortCls released the stream. At PASSIVE_LEVEL the host stops, releases
 // and frees it (or keeps a pinned stream until the board is gone); above
 // PASSIVE_LEVEL it is reaped by the next PASSIVE host call.
 virtual void Finished(MtkCaptureStream *)=0;
 // <= DISPATCH_LEVEL. Current VUL12 write offset within the ring.
 virtual NTSTATUS Position(MtkCaptureStream *,ULONG *)=0;
};
class MtkCaptureStream final:public IMiniportWaveCyclicStream {
public:
 static constexpr ULONG Rate=48000,FrameBytes=4,AllocationBytes=192000;
 static NTSTATUS Create(MtkCaptureHost *,MtkCaptureStream **);
 // Destroys a stream whose references and resources are gone (host only).
 void Destroy();
 // The ring kept by the host becomes this stream's, whole and silent.
 void TakeRing(MTK_WAVECYCLIC_BUFFER *Kept);
 // Picks the notification period: an integral divisor (2..256) of the ring,
 // 16-byte aligned and at least 96 bytes, closest to the interval.
 static bool Plan(ULONG Ring,ULONG IntervalMs,ULONG *Period);
 static bool FormatSupported(const KSDATAFORMAT *);
 STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID,void **) override;
 STDMETHODIMP_(ULONG) AddRef() override;
 STDMETHODIMP_(ULONG) Release() override;
 STDMETHODIMP_(NTSTATUS) SetFormat(PKSDATAFORMAT) override;
 STDMETHODIMP_(ULONG) SetNotificationFreq(ULONG,PULONG) override;
 STDMETHODIMP_(NTSTATUS) SetState(KSSTATE) override;
 STDMETHODIMP_(NTSTATUS) GetPosition(PULONG) override;
 STDMETHODIMP_(NTSTATUS) NormalizePhysicalPosition(PLONGLONG) override;
 STDMETHODIMP_(void) Silence(void *,ULONG) override;
 // State shared with the host; written under the host lock.
 MtkCaptureHost *Host;
 MTK_WAVECYCLIC_BUFFER Buffer;
 MTK_WAVECYCLIC_SERVICE Service;
 uint64_t DmaBase;            // plan of the current RUN
 ULONG Ring,Period,Interval;
 KSSTATE State;
 bool Hardware;               // codec/uplink/VUL12 may be on: Stop owed
 bool Pinned;                 // DMA or the ISR may still reference the stream
 bool Faulted;                // a stop failed: RUN refused until closed
 // PortCls released its last reference. Set under the host lock at
 // PASSIVE_LEVEL (the stream is then finished at once), otherwise left for
 // the next PASSIVE host call; no other path finishes a stream before it.
 volatile LONG Released;
 volatile LONG Running;       // VUL12 live; Last/Frozen under the IRQ lock
 volatile LONG Frozen;        // position while not running
 volatile LONG Last;          // last live position read
private:
 MtkCaptureStream(const MtkCaptureStream &)=delete;
 MtkCaptureStream &operator=(const MtkCaptureStream &)=delete;
 static void *operator new(size_t,void *P) noexcept{return P;}
 explicit MtkCaptureStream(MtkCaptureHost *);
 ~MtkCaptureStream()=default;
 volatile LONG Refs;
};
class MtkCaptureMiniport final:public IMiniportWaveCyclic {
public:
 static NTSTATUS Create(MtkCaptureHost *,MtkCaptureMiniport **);
 // Permanently closes admission and drops the port reference (breaks the
 // port/miniport cycle). NOT_READY while a method runs; retry.
 NTSTATUS Close();
 STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID,void **) override;
 STDMETHODIMP_(ULONG) AddRef() override;
 STDMETHODIMP_(ULONG) Release() override;
 STDMETHODIMP_(NTSTATUS) GetDescription(PPCFILTER_DESCRIPTOR *) override;
 STDMETHODIMP_(NTSTATUS) DataRangeIntersection(ULONG,PKSDATARANGE,PKSDATARANGE,ULONG,void *,PULONG) override;
 STDMETHODIMP_(NTSTATUS) Init(PUNKNOWN,PRESOURCELIST,PPORTWAVECYCLIC) override;
 STDMETHODIMP_(NTSTATUS) NewStream(PMINIPORTWAVECYCLICSTREAM *,PUNKNOWN,POOL_TYPE,ULONG,BOOLEAN,PKSDATAFORMAT,PDMACHANNEL *,PSERVICEGROUP *) override;
private:
 MtkCaptureMiniport(const MtkCaptureMiniport &)=delete;
 MtkCaptureMiniport &operator=(const MtkCaptureMiniport &)=delete;
 static void *operator new(size_t,void *P) noexcept{return P;}
 explicit MtkCaptureMiniport(MtkCaptureHost *);
 ~MtkCaptureMiniport()=default;
 // Calls: active method count; bit 30 admission closed.
 volatile LONG Calls=0;
 bool Enter();
 void Leave();
 volatile LONG Refs;
 MtkCaptureHost *Host;
 IPortWaveCyclic *Port;
 bool Initialized;
 KSDATARANGE_AUDIO Range;PKSDATARANGE RangePointer;
 KSDATARANGE Bridge;PKSDATARANGE BridgePointer;
 PCPIN_DESCRIPTOR Pins[2];PCNODE_DESCRIPTOR Adc;
 PCCONNECTION_DESCRIPTOR Connections[2];PCFILTER_DESCRIPTOR Filter;
};
#endif
