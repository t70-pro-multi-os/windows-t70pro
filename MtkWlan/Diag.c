/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Diag.h"

static void Put(uint8_t *Out, uint32_t Offset, uint64_t Value, uint32_t Bytes)
{
    for (uint32_t Index = 0; Index < Bytes; ++Index) {
        Out[Offset + Index] = (uint8_t)(Value >> (8U * Index));
    }
}

#define PUT(Field) Put(Out, (uint32_t)offsetof(MTK_WLAN_DIAG, Field), (uint64_t)Diag->Field, \
                       (uint32_t)sizeof(Diag->Field))

uint32_t MtkWlanDiagSerialize(const MTK_WLAN_DIAG *Diag, uint64_t NowUs, uint8_t *Out, uint32_t Capacity)
{
    if (!Diag || !Out || Capacity < sizeof(MTK_WLAN_DIAG)) {
        return 0;
    }
    for (uint32_t Index = 0; Index < sizeof(MTK_WLAN_DIAG); ++Index) {
        Out[Index] = 0;
    }
    Put(Out, offsetof(MTK_WLAN_DIAG, Magic), MTK_WLAN_DIAG_MAGIC, 4);
    Put(Out, offsetof(MTK_WLAN_DIAG, Version), MTK_WLAN_DIAG_VERSION, 2);
    Put(Out, offsetof(MTK_WLAN_DIAG, Bytes), sizeof(MTK_WLAN_DIAG), 2);
    PUT(Starts); PUT(StartFailures); PUT(Faults); PUT(FaultStage); PUT(FaultStatus); PUT(FaultDetail);
    PUT(InterfaceStatus); PUT(LeaseStatus); PUT(Revokes); PUT(Adie); PUT(FirmwareVersion);
    for (uint32_t Index = 0; Index < sizeof(Diag->FirmwareBuild); ++Index) {
        Out[offsetof(MTK_WLAN_DIAG, FirmwareBuild) + Index] = (uint8_t)Diag->FirmwareBuild[Index];
    }
    PUT(CoreStage); PUT(Scans); PUT(ScanFailures); PUT(Connects); PUT(ConnectFailures);
    PUT(Disconnects); PUT(LastStatusCode); PUT(LastReasonCode); PUT(LastConnectStatus);
    PUT(LastFailedPhase); PUT(SaeSent); PUT(SaeReceived); PUT(Interrupts); PUT(Services);
    PUT(TxPackets); PUT(RxPackets); PUT(TxDrops); PUT(RxDrops); PUT(TxErrors); PUT(RadioOn);
    PUT(PowerMode); PUT(Connected); PUT(DState); PUT(DStatus); PUT(KeysSet); PUT(KeyFailures);
    PUT(Commands);
    Put(Out, offsetof(MTK_WLAN_DIAG, WrittenUs), NowUs, 8);
    return sizeof(MTK_WLAN_DIAG);
}

#define PUT_FWDL(Field) Put(Out, (uint32_t)offsetof(MTK_WLAN_FWDL_DIAG, Field), \
                            (uint64_t)Diag->Field, (uint32_t)sizeof(Diag->Field))

uint32_t MtkWlanFwdlDiagSerialize(const MTK_WLAN_FWDL_DIAG *Diag, uint8_t *Out, uint32_t Capacity)
{
    if (!Diag || !Out || Capacity < sizeof(MTK_WLAN_FWDL_DIAG)) {
        return 0;
    }
    for (uint32_t Index = 0; Index < sizeof(MTK_WLAN_FWDL_DIAG); ++Index) {
        Out[Index] = 0;
    }
    Put(Out, offsetof(MTK_WLAN_FWDL_DIAG, Magic), MTK_WLAN_FWDL_DIAG_MAGIC, 4);
    Put(Out, offsetof(MTK_WLAN_FWDL_DIAG, Version), MTK_WLAN_FWDL_DIAG_VERSION, 2);
    Put(Out, offsetof(MTK_WLAN_FWDL_DIAG, Bytes), sizeof(MTK_WLAN_FWDL_DIAG), 2);
    PUT_FWDL(Valid); PUT_FWDL(Stage); PUT_FWDL(Status); PUT_FWDL(Detail);
    PUT_FWDL(GloCfg); PUT_FWDL(IntSta); PUT_FWDL(IntMsk);
    PUT_FWDL(TxBase); PUT_FWDL(TxCount); PUT_FWDL(TxCidx); PUT_FWDL(TxDidx);
    PUT_FWDL(TxCpu); PUT_FWDL(TxRetire); PUT_FWDL(TxDescValid); PUT_FWDL(TxDescIndex);
    PUT_FWDL(TxDescControl);
    PUT_FWDL(RxBase); PUT_FWDL(RxCount); PUT_FWDL(RxCidx); PUT_FWDL(RxDidx);
    PUT_FWDL(RxCpu); PUT_FWDL(RxNext); PUT_FWDL(RxDescValid); PUT_FWDL(RxDescIndex);
    PUT_FWDL(RxDescControl);
    PUT_FWDL(DmaRunning); PUT_FWDL(DriverOwn); PUT_FWDL(InterruptOn); PUT_FWDL(Attempt);
    PUT_FWDL(CapturedUs);
    return sizeof(MTK_WLAN_FWDL_DIAG);
}

#undef PUT_FWDL
