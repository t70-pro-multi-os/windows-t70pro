/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MDM_DATA_H
#define MTK_MDM_DATA_H
#include <ntddk.h>
#include "DpmaifHwCore.h"
#include "DpmaifWdmDma.h"

#define MDM_IP_MTU 1500U
#define MDM_MAX_SESSIONS 8U
#define MDM_RX_SLOTS 32U

typedef struct {
    uint16_t Length;
    uint8_t Bytes[MDM_IP_MTU];
} MDM_DATAGRAM;

typedef struct {
    uint8_t Read, Write;
    MDM_DATAGRAM Packets[MDM_RX_SLOTS];
} MDM_RX_QUEUE;

/* Registry identifiers: append, never renumber. */
enum {
    MdmDataDiagNone = 0, MdmDataDiagAlreadyArmed = 1, MdmDataDiagEncodeBat = 2,
    MdmDataDiagBuildPlan = 3, MdmDataDiagApplyPlan = 4, MdmDataDiagComplete = 5,
    MdmDataDiagNotArmed = 6
};

typedef struct {
    uint32_t Step, Result, BatKind, BatIndex, PlanCount;
    MTK_DPMAIF_HW_EXEC_DIAG Exec;
    MTK_DPMAIF_HW_OP Operation;
} MDM_DATA_DIAG;

typedef struct {
    MDM_DATA_DIAG StartDiag, StopDiag;
    MTK_DPMAIF_WDM_DMA Dma;
    MTK_DPMAIF_COMMON_BUFFER Pit, Bat[2], Rx[2], Drb[MTK_DPMAIF_HW_TX_QUEUES], Tx;
    MTK_DPMAIF_HW_IO Io;
    volatile ULONG *Registers[4];
    MTK_DPMAIF_V1_IRQ_STATE Interrupt;
    volatile LONG Online, PendingUl, PendingDl, Failed;
    BOOLEAN Armed;
    KSPIN_LOCK Lock;
    uint32_t Polls, PitRead, TxWrite, TxRead, BatWrite[2], BatRead[2], Credit[3];
    uint32_t AssembleBytes;
    uint8_t Assemble[MDM_IP_MTU];
    BOOLEAN HaveMessage, DropPacket;
    uint8_t Session;
    BOOLEAN Connected[MDM_MAX_SESSIONS];
    MDM_RX_QUEUE *Queues;
    ULONGLONG RxPackets, RxOctets, TxPackets, TxOctets;
    ULONG RxDrops, TxDrops;
} MDM_DATA;

NTSTATUS MdmDataPrepare(MDM_DATA *Data, PDEVICE_OBJECT Pdo);
int MdmDataStart(MDM_DATA *Data);
NTSTATUS MdmDataStop(MDM_DATA *Data);
void MdmDataRelease(MDM_DATA *Data);
BOOLEAN MdmDataInterrupt(MDM_DATA *Data);
ULONG MdmDataService(MDM_DATA *Data, BOOLEAN *TxAvailable);
void MdmDataSetSession(MDM_DATA *Data, ULONG Session, BOOLEAN Connected);
BOOLEAN MdmDataSend(MDM_DATA *Data, ULONG Session, const uint8_t *Packet, ULONG Bytes);
ULONG MdmDataReceive(MDM_DATA *Data, ULONG Session, uint8_t *Packet, ULONG Capacity);
#endif
