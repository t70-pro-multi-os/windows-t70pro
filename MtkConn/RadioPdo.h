// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CONN_RADIO_PDO_H
#define MTK_CONN_RADIO_PDO_H

#include <wdf.h>
#include <MtkConnRadioIo.h>
#include "BtifInterface.h"
#include "Bootstrap.h"

#define MTK_CONN_RADIO_PDO_COUNT 2U
#define MTK_CONN_RADIO_EVENTS 16U

typedef struct {
    WDFWAITLOCK Lock;
    MTK_CONN_RADIO_CHANNELS *Channels;
    MTK_CONN_BOOTSTRAP *Hardware;
    MTK_CONN_BTIF_RADIO_WAKE **Wake;
    PVOID *WakeContext;
    WDFDEVICE Children[MTK_CONN_RADIO_PDO_COUNT];
    WDFWORKITEM Worker;
    ULONGLONG Sequence;
    MTK_RADIO_EVENT Events[MTK_CONN_RADIO_EVENTS];
} MTK_CONN_RADIO_PDOS;

NTSTATUS MtkConnCreateRadioPdos(WDFDEVICE Parent, MTK_CONN_RADIO_PDOS *Pdos);
/* Caller holds the parent lock; event zero also wakes queued READs. */
VOID MtkConnSignalRadioPdos(MTK_CONN_RADIO_PDOS *Pdos, ULONG Event);

#endif
