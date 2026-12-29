/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MDM_DATA_H
#define MTK_MDM_DATA_H
#include <ntddk.h>
#include "DpmaifHwCore.h"
#include "DpmaifWdmDma.h"
#include "MdmControl.h"

#define MDM_IP_MTU 1500U
#define MDM_MAX_SESSIONS 8U
#define MDM_RX_SLOTS MTK_DPMAIF_V1_BAT_ENTRIES
#define MDM_RX_BUFFERS_PER_CHUNK 32U
#define MDM_RX_CHUNKS (MDM_RX_SLOTS / MDM_RX_BUFFERS_PER_CHUNK)
C_ASSERT(MDM_RX_SLOTS % MDM_RX_BUFFERS_PER_CHUNK == 0);
#define MDM_RX_PACKETS (MDM_RX_SLOTS - 1U) /* one full request BAT; no queue can overflow */

typedef struct {
    uint16_t Length;
    uint8_t Bytes[MDM_IP_MTU];
} MDM_DATAGRAM;

typedef struct {
    uint16_t Read, Write;
    uint16_t Packets[MDM_RX_SLOTS]; /* indices into MDM_RX_POOL.Packets */
} MDM_RX_QUEUE;

typedef struct {
    MDM_RX_QUEUE Queues[MDM_MAX_SESSIONS];
    uint16_t Free[MDM_RX_PACKETS];
    MDM_DATAGRAM Packets[MDM_RX_PACKETS];
} MDM_RX_POOL;

/* ccci_dpmaif_v1_6789.[ch]: the MT6789 modem reads uplink descriptors and
 * data from SMEM_USER_MD_DATA; the DPMAIF UL queues are set up but unused.
 * dpmaif_alloc_smem_to_drb lays the region out like this. */
#define MDM_UL_QUEUES 3U     /* DPMA_UL_QUEUE_NUM */
#define MDM_UL_ENTRIES 1024U /* DPMA_UL_Q0..2_SIZE */
#define MDM_UL_BUFFER 1600U  /* DPMA_SKB_DATA_LEN */
#define MDM_UL_STALL 10000000ULL /* CCMNI_NETDEV_WDT_TO, 1 s in KeQueryInterruptTime units */

typedef struct {
    volatile uint32_t Read, Write, Release, Size; /* drb_queue_info; the modem moves Read */
} MDM_UL_INFO;

typedef struct {
    MDM_UL_INFO Info[MDM_UL_QUEUES];
    uint8_t Drb[MDM_UL_QUEUES][MDM_UL_ENTRIES * 2][MTK_DPMAIF_V1_DRB_ENTRY_BYTES];
    uint8_t Buffer[MDM_UL_QUEUES][MDM_UL_ENTRIES][MDM_UL_BUFFER];
} MDM_UL_SHARED;
C_ASSERT(FIELD_OFFSET(MDM_UL_SHARED, Drb) == 0x30 && FIELD_OFFSET(MDM_UL_SHARED, Buffer) == 0xc030);

/* Registry identifiers: append, never renumber. */
enum {
    MdmDataDiagNone = 0, MdmDataDiagAlreadyArmed = 1, MdmDataDiagEncodeBat = 2,
    MdmDataDiagBuildPlan = 3, MdmDataDiagApplyPlan = 4, MdmDataDiagComplete = 5,
    MdmDataDiagNotArmed = 6,
    /* No usable SMEM_USER_MD_DATA; Result = its size. The stock LK reserves
     * 5 MiB unless its md_data_en is "disable" (get_dpma_md_data_size). */
    MdmDataDiagUplink = 7
};

/* What set Failed. The stop record carries it in BatKind, with the offending
 * value in BatIndex. Registry identifiers: append, never renumber. */
enum {
    MdmDataFaultNone = 0,
    MdmDataFaultInterrupt = 1, /* register access failed, or the empty guard masked the line */
    MdmDataFaultUplink = 2,    /* modem read index outside the posted DRBs: queue << 16 | index */
    MdmDataFaultProducer = 3,  /* PIT write index */
    MdmDataFaultPit = 4,       /* PIT entry unreadable: its index */
    MdmDataFaultBuffer = 5,    /* buffer the engine does not own: table << 16 | id */
    MdmDataFaultCredit = 6,    /* PIT or BAT add register stuck: its offset */
    MdmDataFaultMask = 7       /* interrupt mask registers */
};

/* How far traffic got since the start. Registry identifiers and record: append only. */
enum {
    MdmDataSent = 1,    /* put in the uplink ring */
    MdmDataTaken = 2,   /* the modem read uplink descriptors */
    MdmDataStalled = 4, /* it left some unread for MDM_UL_STALL; ccmni_tx_timeout also only logs it */
    MdmDataReceived = 8,
    MdmDataTxDropped = 16,
    MdmDataRxDropped = 32,
    MdmDataLateRx = 64 /* producer advanced while completing the RX batch */
};
typedef struct {
    uint32_t Reached;
    uint32_t TxPackets, TxDrops, RxPackets, RxDrops;
    uint32_t UlWrite[MDM_UL_QUEUES], UlRead[MDM_UL_QUEUES]; /* descriptor indices */
    uint32_t Channel;                    /* of the last downlink packet */
    uint32_t Connected;                  /* bit per session */
    uint8_t Interface[MDM_MAX_SESSIONS]; /* the channel of each session */
} MDM_DATA_SNAPSHOT;

typedef struct {
    uint32_t Step, Result, BatKind, BatIndex, PlanCount;
    MTK_DPMAIF_HW_EXEC_DIAG Exec;
    MTK_DPMAIF_HW_OP Operation;
} MDM_DATA_DIAG;

/* PrepareHardware allocation stages reported under Device Parameters. */
enum {
    MdmDataAllocatePool = 1,
    MdmDataAllocateAdapter,
    MdmDataAllocatePit,
    MdmDataAllocateBat,
    MdmDataAllocateRx,
    MdmDataAllocateDrb
};

typedef struct {
    MDM_DATA_DIAG StartDiag, StopDiag;
    uint32_t AllocationStage, AllocationIndex, AllocationBytes;
    MTK_DPMAIF_WDM_DMA Dma;
    MTK_DPMAIF_COMMON_BUFFER Pit, Bat[2], Drb[MTK_DPMAIF_HW_TX_QUEUES];
    MTK_DPMAIF_COMMON_BUFFER Rx[2][MDM_RX_CHUNKS];
    MDM_CONTROL *Control; /* set by the owner, like Registers */
    MTK_DPMAIF_HW_IO Io;
    volatile ULONG *Registers[4];
    MTK_DPMAIF_V1_IRQ_STATE Interrupt;
    volatile LONG Online, PendingUl, PendingDl, Failed, MoreRx;
    BOOLEAN Armed;
    FAST_MUTEX Service; /* one service pass or the stop at a time */
    KSPIN_LOCK Lock;
    uint32_t FaultStep, FaultDetail, Reached;
    uint8_t UplinkQueue[MDM_CCMNI_INTERFACES]; /* automatic until the modem directs an interface */
    MDM_UL_SHARED *Uplink;
    uint64_t UplinkBus; /* modem view */
    struct { uint32_t Write, Release, Buffer; uint64_t Since; } Ul[MDM_UL_QUEUES]; /* Since: last progress */
    uint32_t PitRead, BatWrite[2], Credit[3];
    BOOLEAN Taken[2][MTK_DPMAIF_V1_BAT_ENTRIES]; /* BAT slot not handed to the engine */
    uint16_t Packet, FreePackets; /* datagram being assembled */
    BOOLEAN DropPacket;
    uint8_t Channel; /* of the last message entry */
    BOOLEAN Connected[MDM_MAX_SESSIONS];
    uint8_t Interface[MDM_MAX_SESSIONS]; /* ccmni index, the channel of a session both ways */
    MDM_RX_POOL *Pool;
    MDM_RX_QUEUE *Queues; /* Pool->Queues */
    ULONGLONG RxPackets, RxOctets, TxPackets, TxOctets;
    ULONG RxDrops, TxDrops;
} MDM_DATA;

NTSTATUS MdmDataPrepare(MDM_DATA *Data, PDEVICE_OBJECT Pdo);
int MdmDataStart(MDM_DATA *Data);
NTSTATUS MdmDataStop(MDM_DATA *Data);
void MdmDataRelease(MDM_DATA *Data);
BOOLEAN MdmDataInterrupt(MDM_DATA *Data);
ULONG MdmDataService(MDM_DATA *Data, BOOLEAN *TxAvailable); /* PASSIVE_LEVEL */
/* The modem picks the ccmni index: set it before the session is connected. */
void MdmDataSetInterface(MDM_DATA *Data, ULONG Session, ULONG Interface);
void MdmDataSetSession(MDM_DATA *Data, ULONG Session, BOOLEAN Connected);
typedef enum { MdmTxBusy, MdmTxPosted, MdmTxDiscarded } MDM_TX_RESULT;
MDM_TX_RESULT MdmDataSend(MDM_DATA *Data, ULONG Session, const uint8_t *Packet, ULONG Bytes);
ULONG MdmDataReceive(MDM_DATA *Data, ULONG Session, uint8_t *Packet, ULONG Capacity);
void MdmDataGetSnapshot(MDM_DATA *Data, MDM_DATA_SNAPSHOT *Snapshot);
#endif
