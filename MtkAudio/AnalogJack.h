// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_ANALOG_JACK_H
#define MTK_ANALOG_JACK_H
#include <portcls.h>
#include <stddef.h>

/* One shared stream per direction with two physical connectors. The
 * integrated connector stays present while the driver switches its route.
 * Configure and Init run before publishing the PortCls filter. */
class MtkAnalogJack {
public:
 ~MtkAnalogJack();
 void Configure(ULONG TerminalPin,bool Capture);
 bool Enabled() const { return EnabledForPin; }
 void Init(PPORTTOPOLOGY);
 NTSTATUS Close();
 NTSTATUS Property(PPCPROPERTY_REQUEST,const void *Owner,size_t OwnerBytes);
 NTSTATUS Event(PPCEVENT_REQUEST);
 void Connected(bool Present);

private:
 bool Enter();
 void Leave() { InterlockedDecrement(&Calls); }

 // The high bit closes admission. Already admitted PortCls calls own Events
 // until they leave, so Close can safely be retried during rundown.
 volatile LONG Calls=0;
 volatile LONG Present=0;
 IPortEvents * volatile Events=nullptr;
 ULONG Pin=0;
 bool IsCapture=false,EnabledForPin=false;
};

#endif
