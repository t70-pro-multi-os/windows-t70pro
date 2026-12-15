// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_HFP_AUDIO_H
#define MTK_HFP_AUDIO_H
#include <ntddk.h>

struct MTK_HFP_ADAPTER;

// Each paired headset has a WaveRT filter and a topology filter per direction.
constexpr ULONG MTK_HFP_MAX_PEERS = 8;
constexpr ULONG MTK_HFP_MAX_SUBDEVICES = MTK_HFP_MAX_PEERS * 4;

NTSTATUS MtkHfpAudioStart(MTK_HFP_ADAPTER **Slot, PDEVICE_OBJECT Device);
void MtkHfpAudioStop(MTK_HFP_ADAPTER **Slot, BOOLEAN FinalRemoval);
void MtkHfpAudioRelease(MTK_HFP_ADAPTER *Adapter);
NTSTATUS MtkHfpAudioQueryStop(MTK_HFP_ADAPTER *Adapter);

#endif
