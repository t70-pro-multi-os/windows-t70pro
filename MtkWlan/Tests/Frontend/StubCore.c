/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * BUILD PROOF ONLY - NOT A STATION CORE.
 *
 * build.py links this file only while the tree has no station core sources
 * (Windows/MtkWlan/Wlan*.c, Windows/MtkWlan/Core/*.c), so the front end can
 * be compiled and linked against WlanCore.h. Every operation reports
 * MtkWlanNotReady: a driver linked with it fails its D0 start at the
 * CoreStart stage and never touches the CONN aperture.
 */
#include "WlanCore.h"

struct MTK_WLAN_CORE {
    uint64_t Unused;
};

size_t MtkWlanCoreBytes(void) { return sizeof(struct MTK_WLAN_CORE); }
uint32_t MtkWlanCoreDmaBytes(void) { return 4096U; }

MTK_WLAN_STATUS MtkWlanCoreInit(MTK_WLAN_CORE *Core, const MTK_WLAN_PLATFORM *Platform,
                                const MTK_WLAN_EVENTS *Events, const MTK_WLAN_DMA_REGION *Dma)
{
    (void)Core; (void)Platform; (void)Events; (void)Dma;
    return MtkWlanOk;
}

MTK_WLAN_STATUS MtkWlanCoreStart(MTK_WLAN_CORE *Core, uint32_t Adie, const uint8_t *RamImage,
                                 size_t RamBytes, MTK_WLAN_CAPABILITIES *Capabilities,
                                 uint32_t *Stage, uint32_t *Detail)
{
    (void)Core; (void)Adie; (void)RamImage; (void)RamBytes; (void)Capabilities;
    if (Stage) {
        *Stage = MtkWlanStageNone;
    }
    if (Detail) *Detail = 0;
    return MtkWlanNotReady;
}

bool MtkWlanCoreDmaQuiesced(const MTK_WLAN_CORE *Core) { (void)Core; return true; }

MTK_WLAN_STATUS MtkWlanCoreStop(MTK_WLAN_CORE *Core) { (void)Core; return MtkWlanOk; }
MTK_WLAN_STATUS MtkWlanCoreService(MTK_WLAN_CORE *Core, uint32_t InterruptStatus)
{
    (void)Core; (void)InterruptStatus;
    return MtkWlanNotReady;
}
void MtkWlanCoreTick(MTK_WLAN_CORE *Core) { (void)Core; }
MTK_WLAN_STATUS MtkWlanSetAddress(MTK_WLAN_CORE *Core, const uint8_t Address[MTK_WLAN_ETH_ALEN])
{
    (void)Core; (void)Address;
    return MtkWlanNotReady;
}
MTK_WLAN_STATUS MtkWlanSetRadio(MTK_WLAN_CORE *Core, bool On) { (void)Core; (void)On; return MtkWlanNotReady; }
MTK_WLAN_STATUS MtkWlanSetPowerMode(MTK_WLAN_CORE *Core, MTK_WLAN_POWER_MODE Mode)
{
    (void)Core; (void)Mode;
    return MtkWlanNotReady;
}
MTK_WLAN_STATUS MtkWlanSetCountry(MTK_WLAN_CORE *Core, const char Code[2])
{
    (void)Core; (void)Code;
    return MtkWlanNotReady;
}
MTK_WLAN_STATUS MtkWlanScan(MTK_WLAN_CORE *Core, const MTK_WLAN_SCAN_REQUEST *Request)
{
    (void)Core; (void)Request;
    return MtkWlanNotReady;
}
MTK_WLAN_STATUS MtkWlanScanAbort(MTK_WLAN_CORE *Core) { (void)Core; return MtkWlanNotReady; }
MTK_WLAN_STATUS MtkWlanConnect(MTK_WLAN_CORE *Core, const MTK_WLAN_CONNECT_REQUEST *Request)
{
    (void)Core; (void)Request;
    return MtkWlanNotReady;
}
MTK_WLAN_STATUS MtkWlanSendAuthentication(MTK_WLAN_CORE *Core, uint16_t Algorithm, uint16_t Transaction,
                                          uint16_t StatusCode, const uint8_t *Body, uint16_t BodyBytes)
{
    (void)Core; (void)Algorithm; (void)Transaction; (void)StatusCode; (void)Body; (void)BodyBytes;
    return MtkWlanNotReady;
}
MTK_WLAN_STATUS MtkWlanAssociate(MTK_WLAN_CORE *Core) { (void)Core; return MtkWlanNotReady; }
MTK_WLAN_STATUS MtkWlanDisconnect(MTK_WLAN_CORE *Core, uint16_t ReasonCode)
{
    (void)Core; (void)ReasonCode;
    return MtkWlanNotReady;
}
MTK_WLAN_STATUS MtkWlanSetKey(MTK_WLAN_CORE *Core, const MTK_WLAN_KEY *Key)
{
    (void)Core; (void)Key;
    return MtkWlanNotReady;
}
MTK_WLAN_STATUS MtkWlanDeleteKey(MTK_WLAN_CORE *Core, MTK_WLAN_KEY_TYPE Type, uint8_t Index,
                                 const uint8_t Peer[MTK_WLAN_ETH_ALEN])
{
    (void)Core; (void)Type; (void)Index; (void)Peer;
    return MtkWlanNotReady;
}
MTK_WLAN_STATUS MtkWlanSetPortOpen(MTK_WLAN_CORE *Core, bool Open) { (void)Core; (void)Open; return MtkWlanNotReady; }
MTK_WLAN_STATUS MtkWlanTransmit(MTK_WLAN_CORE *Core, const uint8_t *Frame, uint32_t Bytes, uint32_t Flags,
                                uint32_t Cookie)
{
    (void)Core; (void)Frame; (void)Bytes; (void)Flags; (void)Cookie;
    return MtkWlanNotReady;
}
uint32_t MtkWlanTransmitSlots(const MTK_WLAN_CORE *Core) { (void)Core; return 0; }
