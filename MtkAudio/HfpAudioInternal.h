// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_HFP_AUDIO_INTERNAL_H
#define MTK_HFP_AUDIO_INTERNAL_H
#include <portcls.h>
#include "HfpAudio.h"
#include "HfpPeer.h"
#include "../MtkConn/ScoInterface.h"

constexpr ULONG MTK_HFP_TAG = 'pfhT';
constexpr ULONG MTK_HFP_RENDER = 0;
constexpr ULONG MTK_HFP_CAPTURE = 1;
constexpr ULONG MTK_HFP_STREAM_PIN = 0;
constexpr ULONG MTK_HFP_BRIDGE_PIN = 1;
constexpr ULONG MTK_HFP_TX_LEAD_BLOCKS = 4;
constexpr ULONG MTK_HFP_TOPO_BRIDGE[2] = {0, 1};

struct MTK_HFP_HEADSET;
struct MTK_HFP_NAMES;
class MtkHfpStream;

struct MTK_HFP_FILTERS {
    PMINIPORTTOPOLOGY Miniport;
    PPORT Wave, Topology;
    PUNREGISTERSUBDEVICE UnregisterWave, UnregisterTopology;
    PUNREGISTERPHYSICALCONNECTION Unlink;
    bool WaveRegistered, TopologyRegistered, Linked;
};

struct MTK_HFP_ADAPTER {
    volatile LONG References;
    PDEVICE_OBJECT Device;
    KMUTEX Gate;
    KEVENT Wake, PumpWake;
    KSPIN_LOCK NoticesLock;
    LIST_ENTRY Notices;
    HANDLE Worker, PumpWorker;
    PEX_TIMER PumpTimer;
    PVOID Notification;
    volatile LONG Stopping;
    BOOLEAN FinalRemoval;
    LIST_ENTRY Peers;
    LIST_ENTRY Names;
    MTK_HFP_HEADSET *Owner;
    MTK_CONN_SCO_PCM_INTERFACE_V2 Pcm;
    ULONGLONG Token;
    bool UsedSlots[MTK_HFP_MAX_PEERS];
};

struct MTK_HFP_HEADSET {
    LIST_ENTRY Entry;
    MTK_HFP_ADAPTER *Adapter;
    volatile LONG References;
    volatile LONG Published;
    volatile LONG Connected;
    volatile LONG Refresh;
    volatile LONG ConnectionUpdate;
    volatile LONG WatchDisabled;
    MTK_HFP_NAMES *Names;
    ULONG Slot;
    UNICODE_STRING Link;
    MTK_HFP_PEER Target;
    MTK_HFP_FILTERS Filters[2];
    MtkHfpStream *Streams[2]; // guarded by Gate even during revocation
};

class MtkHfpGuard {
public:
    explicit MtkHfpGuard(MTK_HFP_ADAPTER *Adapter) : Gate(&Adapter->Gate) {
        KeWaitForSingleObject(Gate, Executive, KernelMode, FALSE, nullptr);
    }
    ~MtkHfpGuard() { KeReleaseMutex(Gate, FALSE); }
    MtkHfpGuard(const MtkHfpGuard &) = delete;
    MtkHfpGuard &operator=(const MtkHfpGuard &) = delete;
private:
    PKMUTEX Gate;
};

VOID MtkHfpHeadsetReference(PVOID Headset);
VOID MtkHfpHeadsetDereference(PVOID Headset);

// The caller holds Adapter->Gate across PCM IO and state transitions.
NTSTATUS MtkHfpAttachStream(MTK_HFP_HEADSET *, ULONG Direction, MtkHfpStream *);
VOID MtkHfpDetachStream(MTK_HFP_HEADSET *, ULONG Direction, MtkHfpStream *);
NTSTATUS MtkHfpResetStream(MTK_HFP_HEADSET *, ULONG Direction);
bool MtkHfpIsRunning(const MtkHfpStream *);
NTSTATUS MtkHfpPumpStream(MtkHfpStream *);
VOID MtkHfpRevokeStream(MtkHfpStream *);
NTSTATUS MtkHfpCreateWave(MTK_HFP_HEADSET *, ULONG Direction, PMINIPORTWAVERT *);

#endif
