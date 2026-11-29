/* SPDX-License-Identifier: GPL-2.0-only */
/* DPMAIF register plans: v3 helpers (not used on T70) and the v1 path the
 * T70 stock DT selects (mediatek,dpmaif_ver = <1>). */
#include "DpmaifHwCore.h"
#include "DpmaifDma.h"
#include <limits.h>
#include <string.h>

#define RemapAddressLimit (UINT64_C(1) << 34)

enum {
  RegAoUlChannelArb0 = 0x01cU,
  RegPdDlBase = 0x100U,
  RegPdDlBatInit = RegPdDlBase + 0x000U,
  RegPdDlBatInitCon0 = RegPdDlBase + 0x008U,
  RegPdDlBatInitCon1 = RegPdDlBase + 0x00cU,
  RegPdDlBatAdd = RegPdDlBase + 0x004U,
  RegPdDlPitInit = RegPdDlBase + 0x020U,
  RegPdDlPitInitCon0 = RegPdDlBase + 0x028U,
  RegPdDlPitInitCon1 = RegPdDlBase + 0x02cU,
  RegPdDlPitInitCon3 = RegPdDlBase + 0x034U,
  RegAoDlSram = 0xc00U,
  RegAoUlSram = 0xd00U,
  RegAoDlPktInfoCon0 = RegAoDlSram + 0x000U,
  RegAoDlPktInfoCon1 = RegAoDlSram + 0x004U,
  RegAoDlPktInfoCon2 = RegAoDlSram + 0x008U,
  RegAoDlReadyCheck = RegAoDlSram + 0x00cU,
  RegAoDlFragReadyCheck = RegAoDlSram + 0x010U,
  RegAoUlChannel0Con0 = RegAoUlSram + 0x010U,
  RegAoUlChannel0Con1 = RegAoUlSram + 0x014U,
  RegPdMiscBase = 0x400U,
  RegPdMiscApUlInterruptStatus = RegPdMiscBase + 0x000U,
  RegPdMiscApDlInterruptStatus = RegPdMiscBase + 0x050U,
  RegPdMiscApIpBusy = RegPdMiscBase + 0x060U,
  RegPdMiscClockEnable = RegPdMiscBase + 0x068U,
  RegPdMiscOverwrite = RegPdMiscBase + 0x090U,
  RegPdMiscMemoryClear = RegPdMiscBase + 0x094U,
  RegAoUlInterruptStatus = 0x080U,
  RegAoUlInterruptClear = 0x084U,
  RegAoUlInterruptSet = 0x088U,
  RegAoUlL1Timer = 0x08cU,
  RegAoDlInterruptStatus = 0x090U,
  RegAoDlInterruptClear = 0x094U,
  RegAoDlInterruptSet = 0x098U,
  RegAoUlIpBusyMask = 0x09cU,
  RegAoDlNoSramInitSet = 0x400U,
  RegPdSramMiscBase = 0xe00U,
  RegPdDlReserveRw = RegPdDlBase + 0x0a8U,
  RemapBankBytes = 0x02000000U,
  RemapMaximumBytes = 0x30000000U,
  RemapGroupBytes = 0x06000000U,
  MaskMemoryClear = 1U,
  MaskSramSync = 1U,
  MaskUlInitDone = 1U,
  MaskDlInitDone = 1U,
  MaskBatAddrHigh = 0xff000000U,
  MaskBatSize = 0x0000ffffU,
  MaskBatEnable = 1U << 16,
  MaskPitAddrHigh = 0xff000000U,
  MaskPitSize = 0x0003ffffU,
  MaskPitEnable = 0x01U,
  MaskBatRemainMin = 0x0000ff00U,
  MaskBatBidMaxCount = 0xffff0000U,
  MaskPitCheckCount = 0xff000000U,
  MaskBatBufferSize = 0x0001ff00U,
  MaskBatReserveLength = 0x000000ffU,
  MaskPacketAlignment = 0x00c00000U,
  MaskBatCheckThreshold = 0x003f0000U,
  MaskFragmentFeature = 1U << 28,
  MaskFragmentBufferSize = 0x0000ff00U,
  MaskFragmentCheckThreshold = 0x000000ffU,
  MaskBatCacheEnable = 1U << 22,
  MaskPitBurstEnable = 1U << 13,
  MaskUlReady = 0x0000000fU,
  MaskUlArbitration = 0x00000f00U,
  MaskInitNotReady = 1U << 31,
  MaskBatAddNotReady = 1U << 31,
  MaskBatFragmentAdd = 1U << 16,
  ValueInit = (1U << 31) | 1U,
  ValueInitFragment = (1U << 31) | (1U << 16) | 1U,
  ValueInitEnableOnly = 1U << 31,
  ValueInitFragmentEnableOnly = (1U << 31) | (1U << 16),
  ValueBatAddUpdate = 1U << 31,
  ValuePacketAlignmentEnable = 1U << 23,
  ValueMtu = 3U * 1024U + 8U,
  ValueBatRemain = 64U,
  ValueBatRemainUnit = 16U,
  ValueMaxPacketPerBat = 1U,
  ValueBatPacketBytes = 128U * 28U,
  ValueFragmentPacketBytes = 128U,
  ValueBatReserveBytes = 0U,
  ValueBatCheckThreshold = 62U,
  ValuePitCheckThreshold = 62U * 2U,
  ValueReceiveRingCheck = 64U,
  ValueFragmentCheckThreshold = 62U,
  ValueDmaAlign = 64U,
  ValueDmaAlignBytes = 64U,
  ValueBatBufferUnit = 128U,
  ValuePitCountWords = 4U,
  ValueBatCountWords = 2U,
  ValueTxCountWords = 2U
};

static int
ValidTable (
  uint64_t Address,
  uint32_t Entries,
  uint32_t EntryBytes,
  uint32_t MaxEntries
  )
{
  uint64_t Bytes;
  if (Entries < 2U || Entries > MaxEntries ||
      (Address & (ValueDmaAlignBytes - 1U)) != 0U) {
    return 0;
  }
  Bytes = (uint64_t)Entries * EntryBytes;
  return T70DpmaifDmaRangeValid(Address, Bytes);
}

static int
Append (
  T70_DPMAIF_HW_OP *Plan,
  size_t *Count,
  uint8_t Region,
  uint8_t Kind,
  uint32_t Offset,
  uint32_t Mask,
  uint32_t Value,
  uint32_t PollLimit
  )
{
  T70_DPMAIF_HW_OP *Op;
  if (*Count >= T70_DPMAIF_HW_MAX_PLAN_OPS) {
    return 0;
  }
  Op = &Plan[(*Count)++];
  Op->Region = Region;
  Op->Kind = Kind;
  Op->Reserved = 0U;
  Op->Offset = Offset;
  Op->Mask = Mask;
  Op->Value = Value;
  Op->PollLimit = PollLimit;
  return 1;
}

#define PUSH_WRITE(R,O,V)   do { if (!Append(Plan,&Count,(R),T70DpmaifHwWrite,(O),UINT32_MAX,(V),0U))     return T70DpmaifRingNoSpace; } while (0)
#define PUSH_UPDATE(R,O,M,V)   do { if (!Append(Plan,&Count,(R),T70DpmaifHwUpdate,(O),(M),(V),0U))     return T70DpmaifRingNoSpace; } while (0)
#define PUSH_POLL_CLEAR(R,O,M)   do { if (!Append(Plan,&Count,(R),T70DpmaifHwPollClear,(O),(M),0U,        T70_DPMAIF_HW_POLL_LIMIT)) return T70DpmaifRingNoSpace; } while (0)

T70_DPMAIF_RING_STATUS
T70DpmaifBuildQueueInitPlan (
  const T70_DPMAIF_QUEUE_CONFIG *Config,
  T70_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  T70_DPMAIF_HW_OP Plan[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;
  size_t Index;
  uint32_t EncodedSize;
  uint32_t AddrHigh;

  if (Config == NULL || Operations == NULL || OperationCount == NULL ||
      Config->FragmentEnabled > 1U ||
      !ValidTable(Config->PitAddress, Config->PitEntries,
          16U, MaskPitSize) ||
      !ValidTable(Config->RequestBatAddress, Config->RequestBatEntries,
          8U, MaskBatSize)) {
    return T70DpmaifRingInvalid;
  }
  if (Config->FragmentEnabled) {
    if (!ValidTable(Config->FragmentBatAddress, Config->FragmentBatEntries,
            8U, MaskBatSize)) {
      return T70DpmaifRingInvalid;
    }
  } else if (Config->FragmentBatAddress != 0U ||
      Config->FragmentBatEntries != 0U) {
    return T70DpmaifRingInvalid;
  }
  for (Index = 0U; Index < T70_DPMAIF_HW_TX_QUEUES; ++Index) {
    if (!ValidTable(Config->TxDrbAddress[Index],
            Config->TxDrbEntries[Index], 8U, UINT16_MAX / ValueTxCountWords)) {
      return T70DpmaifRingInvalid;
    }
  }

  /* dpmaif_rx_hw_init: RX thresholds, performance bits, then PIT setup. */
  PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegAoDlPktInfoCon0,
      MaskBatRemainMin,
      ((ValueBatRemain / ValueBatRemainUnit) << 8) & MaskBatRemainMin);
  PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegAoDlPktInfoCon0,
      MaskBatBidMaxCount,
      (ValueMaxPacketPerBat << 16) & MaskBatBidMaxCount);
  PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegAoDlReadyCheck,
      MaskPacketAlignment, ValuePacketAlignmentEnable);
  PUSH_WRITE(T70DpmaifHwRegionPdUl, RegAoDlPktInfoCon1, ValueMtu);
  PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegAoDlPktInfoCon2,
      MaskPitCheckCount,
      (ValuePitCheckThreshold << 24) & MaskPitCheckCount);
  PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegAoDlPktInfoCon0,
      MaskBatReserveLength, ValueReceiveRingCheck & MaskBatReserveLength);
  PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegPdDlBatInitCon1,
      MaskBatCacheEnable, MaskBatCacheEnable);
  PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegAoDlReadyCheck,
      MaskPitBurstEnable, MaskPitBurstEnable);

  PUSH_POLL_CLEAR(T70DpmaifHwRegionPdUl, RegPdDlPitInit,
      MaskInitNotReady);
  PUSH_WRITE(T70DpmaifHwRegionPdUl, RegPdDlPitInitCon0,
      (uint32_t)Config->PitAddress);
  AddrHigh = (uint32_t)((Config->PitAddress >> 8) & MaskPitAddrHigh);
  PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegPdDlPitInitCon1,
      MaskPitAddrHigh | MaskPitSize,
      AddrHigh | (Config->PitEntries & MaskPitSize));
  PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegPdDlPitInitCon3,
      MaskPitEnable, MaskPitEnable);
  PUSH_WRITE(T70DpmaifHwRegionPdUl, RegPdDlPitInit, ValueInit);
  PUSH_POLL_CLEAR(T70DpmaifHwRegionPdUl, RegPdDlPitInit,
      MaskInitNotReady);

  /* ccci_dpmaif_bat_hw_init_v3: packet BAT table. */
  EncodedSize = ValueBatPacketBytes / ValueBatBufferUnit;
  PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegAoDlPktInfoCon2,
      MaskBatBufferSize, (EncodedSize << 8) & MaskBatBufferSize);
  PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegAoDlPktInfoCon2,
      MaskBatReserveLength, ValueBatReserveBytes & MaskBatReserveLength);
  PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegAoDlReadyCheck,
      MaskBatCheckThreshold,
      (ValueBatCheckThreshold << 16) & MaskBatCheckThreshold);
  PUSH_POLL_CLEAR(T70DpmaifHwRegionPdUl, RegPdDlBatInit,
      MaskInitNotReady);
  PUSH_WRITE(T70DpmaifHwRegionPdUl, RegPdDlBatInitCon0,
      (uint32_t)Config->RequestBatAddress);
  AddrHigh = (uint32_t)((Config->RequestBatAddress >> 8) & MaskBatAddrHigh);
  PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegPdDlBatInitCon1,
      MaskBatAddrHigh, AddrHigh);
  PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegPdDlBatInitCon1,
      MaskBatSize, Config->RequestBatEntries & MaskBatSize);
  PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegPdDlBatInitCon1,
      MaskBatEnable, 0U);
  PUSH_WRITE(T70DpmaifHwRegionPdUl, RegPdDlBatInit, ValueInit);
  PUSH_POLL_CLEAR(T70DpmaifHwRegionPdUl, RegPdDlBatInit,
      MaskInitNotReady);

  if (Config->FragmentEnabled) {
    EncodedSize = ValueFragmentPacketBytes / ValueBatBufferUnit;
    PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegAoDlFragReadyCheck,
        MaskFragmentFeature, MaskFragmentFeature);
    PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegAoDlFragReadyCheck,
        MaskFragmentBufferSize, (EncodedSize << 8) & MaskFragmentBufferSize);
    PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegAoDlFragReadyCheck,
        MaskFragmentCheckThreshold,
        ValueFragmentCheckThreshold & MaskFragmentCheckThreshold);
    PUSH_POLL_CLEAR(T70DpmaifHwRegionPdUl, RegPdDlBatInit,
        MaskInitNotReady);
    PUSH_WRITE(T70DpmaifHwRegionPdUl, RegPdDlBatInitCon0,
        (uint32_t)Config->FragmentBatAddress);
    AddrHigh = (uint32_t)((Config->FragmentBatAddress >> 8) & MaskBatAddrHigh);
    PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegPdDlBatInitCon1,
        MaskBatAddrHigh, AddrHigh);
    PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegPdDlBatInitCon1,
        MaskBatSize, Config->FragmentBatEntries & MaskBatSize);
    PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegPdDlBatInitCon1,
        MaskBatEnable, 0U);
    PUSH_WRITE(T70DpmaifHwRegionPdUl, RegPdDlBatInit, ValueInitFragment);
    PUSH_POLL_CLEAR(T70DpmaifHwRegionPdUl, RegPdDlBatInit,
        MaskInitNotReady);
  }

  /* dpmaif_tx_hw_init: size/base then ready/arb for four stock UL queues. */
  for (Index = 0U; Index < T70_DPMAIF_HW_TX_QUEUES; ++Index) {
    uint32_t QueueOffset = (uint32_t)Index * 0x10U;
    EncodedSize = Config->TxDrbEntries[Index] * ValueTxCountWords;
    PUSH_UPDATE(T70DpmaifHwRegionPdUl,
        RegAoUlChannel0Con1 + QueueOffset, MaskBatSize, EncodedSize);
    PUSH_WRITE(T70DpmaifHwRegionPdUl,
        RegAoUlChannel0Con0 + QueueOffset,
        (uint32_t)Config->TxDrbAddress[Index]);
    AddrHigh = (uint32_t)((Config->TxDrbAddress[Index] >> 8) & MaskBatAddrHigh);
    PUSH_UPDATE(T70DpmaifHwRegionPdUl,
        RegAoUlChannel0Con1 + QueueOffset, MaskBatAddrHigh, AddrHigh);
    PUSH_UPDATE(T70DpmaifHwRegionAoUl, RegAoUlChannelArb0,
        1U << Index, 1U << Index);
    PUSH_UPDATE(T70DpmaifHwRegionAoUl, RegAoUlChannelArb0,
        1U << (Index + 8U), 1U << (Index + 8U));
  }

  if (Count > OperationCapacity) {
    return T70DpmaifRingNoSpace;
  }
  memcpy(Operations, Plan, Count * sizeof(Plan[0]));
  *OperationCount = Count;
  return T70DpmaifRingSuccess;
}


static uint32_t
RemapValue (
  uint64_t Base,
  uint32_t EnableMask
  )
{
  uint64_t Bank0 = Base;
  uint64_t Bank1 = Base + RemapBankBytes;
  uint64_t Bank2 = Base + (2U * RemapBankBytes);

  return (uint32_t)(((Bank0 >> 24) & 0x3feU) +
      ((Bank1 >> 14) & (0x3feU << 10)) +
      ((Bank2 >> 4) & (0x3feU << 20)) +
      ((EnableMask & 1U) << 0) +
      ((EnableMask & 2U) << 9) +
      ((EnableMask & 4U) << 18));
}

T70_DPMAIF_RING_STATUS
T70DpmaifBuildCommonInitPlan (
  const T70_DPMAIF_MODEM_MEMORY *Memory,
  T70_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  static const uint32_t RemapOffsets[8] = {
    0x0cU, 0x10U, 0x14U, 0x18U, 0x1cU, 0x20U, 0x24U, 0x28U
  };
  T70_DPMAIF_HW_OP Plan[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;
  size_t Index;
  uint64_t Base;

  if (Memory == NULL || Operations == NULL || OperationCount == NULL ||
      Memory->ModemMemoryBytes < RemapBankBytes ||
      Memory->ModemMemoryBytes > RemapMaximumBytes ||
      (Memory->ModemMemoryBase & (RemapBankBytes - 1U)) != 0U ||
      (Memory->ModemMemoryBytes & (RemapBankBytes - 1U)) != 0U ||
      Memory->ModemMemoryBase >= RemapAddressLimit ||
      Memory->ModemMemoryBytes > RemapAddressLimit - Memory->ModemMemoryBase ||
      !T70DpmaifDmaRangeValid(Memory->ModemMemoryBase,
                              Memory->ModemMemoryBytes)) {
    return T70DpmaifRingInvalid;
  }
  Base = Memory->ModemMemoryBase;

  PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegPdMiscMemoryClear,
      MaskMemoryClear, MaskMemoryClear);
  PUSH_POLL_CLEAR(T70DpmaifHwRegionPdUl, RegPdMiscMemoryClear,
      MaskMemoryClear);
  PUSH_WRITE(T70DpmaifHwRegionPdUl, RegPdMiscClockEnable, 0x7fU);
  for (Index = 0U; Index < 8U; ++Index) {
    uint64_t GroupOffset = (uint64_t)Index * RemapGroupBytes;
    uint64_t Remaining = Memory->ModemMemoryBytes > GroupOffset ?
        Memory->ModemMemoryBytes - GroupOffset : 0U;
    uint32_t BankCount = (uint32_t)((Remaining + RemapBankBytes - 1U) /
                                    RemapBankBytes);
    uint32_t EnableMask;
    uint64_t BankBase;
    uint32_t Value;
    if (BankCount > 3U) BankCount = 3U;
    EnableMask = BankCount == 0U ? 0U : (1U << BankCount) - 1U;
    BankBase = Base + GroupOffset;
    Value = EnableMask == 0U ? 0U : RemapValue(BankBase, EnableMask);
    PUSH_WRITE(T70DpmaifHwRegionPdUl,
        RegPdSramMiscBase + RemapOffsets[Index], Value);
  }
  PUSH_WRITE(T70DpmaifHwRegionAoUl, RegAoUlL1Timer,
      (1U << 9) | (1U << 10) | (1U << 15) | (1U << 16));
  PUSH_WRITE(T70DpmaifHwRegionPdUl, RegPdDlReserveRw, 0xffU);

  if (Count > OperationCapacity) {
    return T70DpmaifRingNoSpace;
  }
  memcpy(Operations, Plan, Count * sizeof(Plan[0]));
  *OperationCount = Count;
  return T70DpmaifRingSuccess;
}

T70_DPMAIF_RING_STATUS
T70DpmaifBuildInterruptInitPlan (
  T70_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  T70_DPMAIF_HW_OP Plan[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;
  const uint32_t UlMask = 0x01fffc1fU;
  const uint32_t DlMask = 0x00000043U;

  if (Operations == NULL || OperationCount == NULL) {
    return T70DpmaifRingInvalid;
  }

  PUSH_WRITE(T70DpmaifHwRegionPdUl,
      RegPdMiscApUlInterruptStatus, UINT32_MAX);
  PUSH_WRITE(T70DpmaifHwRegionAoUl,
      RegAoUlInterruptClear, UlMask);
  PUSH_WRITE(T70DpmaifHwRegionAoUl,
      RegAoUlInterruptSet, ~UlMask);
  if (!Append(Plan, &Count, T70DpmaifHwRegionAoUl,
          T70DpmaifHwPollMaskedNotEqual, RegAoUlInterruptStatus,
          UlMask, UlMask, T70_DPMAIF_HW_POLL_LIMIT)) {
    return T70DpmaifRingNoSpace;
  }

  PUSH_WRITE(T70DpmaifHwRegionPdUl,
      RegPdMiscApDlInterruptStatus, UINT32_MAX);
  PUSH_WRITE(T70DpmaifHwRegionAoUl,
      RegAoDlInterruptClear, DlMask);
  PUSH_WRITE(T70DpmaifHwRegionAoUl,
      RegAoDlInterruptSet, ~DlMask);
  if (!Append(Plan, &Count, T70DpmaifHwRegionAoUl,
          T70DpmaifHwPollMaskedNotEqual, RegAoDlInterruptStatus,
          DlMask, DlMask, T70_DPMAIF_HW_POLL_LIMIT)) {
    return T70DpmaifRingNoSpace;
  }
  PUSH_WRITE(T70DpmaifHwRegionPdUl, RegPdMiscApIpBusy, UINT32_MAX);
  PUSH_WRITE(T70DpmaifHwRegionAoUl, RegAoUlIpBusyMask, 1U);

  if (Count > OperationCapacity) {
    return T70DpmaifRingNoSpace;
  }
  memcpy(Operations, Plan, Count * sizeof(Plan[0]));
  *OperationCount = Count;
  return T70DpmaifRingSuccess;
}

T70_DPMAIF_RING_STATUS
T70DpmaifBuildBatStartPlan (
  const T70_DPMAIF_QUEUE_CONFIG *Config,
  T70_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  T70_DPMAIF_HW_OP Plan[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count=0U;
  if (Config==NULL || Operations==NULL || OperationCount==NULL ||
      Config->RequestBatEntries<2U ||
      Config->RequestBatPostedEntries!=Config->RequestBatEntries-1U ||
      Config->FragmentEnabled>1U ||
      (Config->FragmentEnabled &&
       (Config->FragmentBatEntries<2U ||
        Config->FragmentBatPostedEntries!=Config->FragmentBatEntries-1U)) ||
      (!Config->FragmentEnabled &&
       (Config->FragmentBatEntries!=0U || Config->FragmentBatPostedEntries!=0U)))
    return T70DpmaifRingInvalid;

  if (Config->FragmentEnabled) {
    PUSH_POLL_CLEAR(T70DpmaifHwRegionPdUl,RegPdDlBatAdd,MaskBatAddNotReady);
    PUSH_WRITE(T70DpmaifHwRegionPdUl,RegPdDlBatAdd,
        ValueBatAddUpdate | MaskBatFragmentAdd | Config->FragmentBatPostedEntries);
    PUSH_POLL_CLEAR(T70DpmaifHwRegionPdUl,RegPdDlBatAdd,MaskBatAddNotReady);
  }
  PUSH_POLL_CLEAR(T70DpmaifHwRegionPdUl,RegPdDlBatAdd,MaskBatAddNotReady);
  PUSH_WRITE(T70DpmaifHwRegionPdUl,RegPdDlBatAdd,
      ValueBatAddUpdate | Config->RequestBatPostedEntries);
  PUSH_POLL_CLEAR(T70DpmaifHwRegionPdUl,RegPdDlBatAdd,MaskBatAddNotReady);

  if (Config->FragmentEnabled) {
    PUSH_POLL_CLEAR(T70DpmaifHwRegionPdUl,RegPdDlBatInit,MaskInitNotReady);
    PUSH_UPDATE(T70DpmaifHwRegionPdUl,RegPdDlBatInitCon1,
        MaskBatEnable,MaskBatEnable);
    PUSH_WRITE(T70DpmaifHwRegionPdUl,RegPdDlBatInit,
        ValueInitFragmentEnableOnly);
    PUSH_POLL_CLEAR(T70DpmaifHwRegionPdUl,RegPdDlBatInit,MaskInitNotReady);
  }
  PUSH_POLL_CLEAR(T70DpmaifHwRegionPdUl,RegPdDlBatInit,MaskInitNotReady);
  PUSH_UPDATE(T70DpmaifHwRegionPdUl,RegPdDlBatInitCon1,
      MaskBatEnable,MaskBatEnable);
  PUSH_WRITE(T70DpmaifHwRegionPdUl,RegPdDlBatInit,ValueInitEnableOnly);
  PUSH_POLL_CLEAR(T70DpmaifHwRegionPdUl,RegPdDlBatInit,MaskInitNotReady);

  if (Count>OperationCapacity) return T70DpmaifRingNoSpace;
  memcpy(Operations,Plan,Count*sizeof(Plan[0]));
  *OperationCount=Count;
  return T70DpmaifRingSuccess;
}

T70_DPMAIF_RING_STATUS
T70DpmaifBuildInitDonePlan (
  T70_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  T70_DPMAIF_HW_OP Plan[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;

  if (Operations == NULL || OperationCount == NULL) {
    return T70DpmaifRingInvalid;
  }
  PUSH_UPDATE(T70DpmaifHwRegionPdUl, RegPdMiscOverwrite,
      MaskSramSync, MaskSramSync);
  PUSH_POLL_CLEAR(T70DpmaifHwRegionPdUl, RegPdMiscOverwrite,
      MaskSramSync);
  PUSH_WRITE(T70DpmaifHwRegionAoUl, 0x000U, MaskUlInitDone);
  PUSH_WRITE(T70DpmaifHwRegionAoUl, RegAoDlNoSramInitSet,
      MaskDlInitDone);

  if (Count > OperationCapacity) {
    return T70DpmaifRingNoSpace;
  }
  memcpy(Operations, Plan, Count * sizeof(Plan[0]));
  *OperationCount = Count;
  return T70DpmaifRingSuccess;
}

static int
ValidOperation (
  const T70_DPMAIF_HW_OP *Op,
  int *HasPoll
  )
{
  if (Op == NULL || Op->Reserved != 0U ||
      Op->Region > T70DpmaifHwRegionPdSram ||
      Op->Offset > 0xffcU || (Op->Offset & 3U) != 0U) {
    return 0;
  }

  switch (Op->Kind) {
  case T70DpmaifHwWrite:
    return Op->Mask == UINT32_MAX && Op->PollLimit == 0U;
  case T70DpmaifHwUpdate:
    return Op->Mask != 0U && (Op->Value & ~Op->Mask) == 0U &&
        Op->PollLimit == 0U;
  case T70DpmaifHwPollClear:
    if (Op->Mask == 0U || Op->Value != 0U || Op->PollLimit == 0U ||
        Op->PollLimit > T70_DPMAIF_HW_POLL_LIMIT) {
      return 0;
    }
    *HasPoll = 1;
    return 1;
  case T70DpmaifHwPollMaskedNotEqual:
  case T70DpmaifHwPollMaskedEqual:
    if (Op->Mask == 0U || (Op->Value & ~Op->Mask) != 0U ||
        Op->PollLimit == 0U ||
        Op->PollLimit > T70_DPMAIF_HW_POLL_LIMIT) {
      return 0;
    }
    *HasPoll = 1;
    return 1;
  default:
    return 0;
  }
}

T70_DPMAIF_HW_EXEC_STATUS
T70DpmaifApplyQueueInitPlan (
  const T70_DPMAIF_HW_OP *Operations,
  size_t OperationCount,
  const T70_DPMAIF_HW_IO *Io
  )
{
  size_t Index;
  int HasPoll = 0;

  if (Operations == NULL || OperationCount == 0U ||
      OperationCount > T70_DPMAIF_HW_MAX_PLAN_OPS ||
      Io == NULL || Io->Read32 == NULL || Io->Write32 == NULL) {
    return T70DpmaifHwExecInvalid;
  }
  for (Index = 0U; Index < OperationCount; ++Index) {
    if (!ValidOperation(&Operations[Index], &HasPoll)) {
      return T70DpmaifHwExecInvalid;
    }
  }
  if (HasPoll && Io->PollStep == NULL) {
    return T70DpmaifHwExecInvalid;
  }

  for (Index = 0U; Index < OperationCount; ++Index) {
    const T70_DPMAIF_HW_OP *Op = &Operations[Index];
    uint32_t Value;

    if (Op->Kind == T70DpmaifHwWrite) {
      if (!Io->Write32(Io->Context, Op->Region, Op->Offset, Op->Value)) {
        return T70DpmaifHwExecIoError;
      }
    } else if (Op->Kind == T70DpmaifHwUpdate) {
      if (!Io->Read32(Io->Context, Op->Region, Op->Offset, &Value) ||
          !Io->Write32(Io->Context, Op->Region, Op->Offset,
              (Value & ~Op->Mask) | (Op->Value & Op->Mask))) {
        return T70DpmaifHwExecIoError;
      }
    } else {
      uint32_t Attempt;
      for (Attempt = 0U; Attempt < Op->PollLimit; ++Attempt) {
        int Satisfied;
        if (!Io->Read32(Io->Context, Op->Region, Op->Offset, &Value)) {
          return T70DpmaifHwExecIoError;
        }
        if (Op->Kind == T70DpmaifHwPollClear) {
          Satisfied = ((Value & Op->Mask) == 0U);
        } else if (Op->Kind == T70DpmaifHwPollMaskedEqual) {
          Satisfied = ((Value & Op->Mask) == (Op->Value & Op->Mask));
        } else {
          Satisfied = ((Value & Op->Mask) != (Op->Value & Op->Mask));
        }
        if (Satisfied) {
          break;
        }
        if (Attempt + 1U == Op->PollLimit) {
          return T70DpmaifHwExecTimeout;
        }
        if (!Io->PollStep(Io->Context)) {
          return T70DpmaifHwExecCancelled;
        }
      }
    }
  }
  return T70DpmaifHwExecSuccess;
}

T70_DPMAIF_RING_STATUS
T70DpmaifBuildStartupPlan (
  const T70_DPMAIF_MODEM_MEMORY *Memory,
  const T70_DPMAIF_QUEUE_CONFIG *QueueConfig,
  T70_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  T70_DPMAIF_HW_OP Plan[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;
  size_t StageCount = 0U;
  T70_DPMAIF_RING_STATUS Status;

  if (Memory == NULL || QueueConfig == NULL || Operations == NULL ||
      OperationCount == NULL) {
    return T70DpmaifRingInvalid;
  }

  Status = T70DpmaifBuildCommonInitPlan(Memory, Plan + Count,
      T70_DPMAIF_HW_MAX_PLAN_OPS - Count, &StageCount);
  if (Status != T70DpmaifRingSuccess) return Status;
  Count += StageCount;

  Status = T70DpmaifBuildInterruptInitPlan(Plan + Count,
      T70_DPMAIF_HW_MAX_PLAN_OPS - Count, &StageCount);
  if (Status != T70DpmaifRingSuccess) return Status;
  Count += StageCount;

  Status = T70DpmaifBuildQueueInitPlan(QueueConfig, Plan + Count,
      T70_DPMAIF_HW_MAX_PLAN_OPS - Count, &StageCount);
  if (Status != T70DpmaifRingSuccess) return Status;
  Count += StageCount;

  Status = T70DpmaifBuildBatStartPlan(QueueConfig,Plan+Count,
      T70_DPMAIF_HW_MAX_PLAN_OPS-Count,&StageCount);
  if (Status != T70DpmaifRingSuccess) return Status;
  Count += StageCount;

  Status = T70DpmaifBuildInitDonePlan(Plan + Count,
      T70_DPMAIF_HW_MAX_PLAN_OPS - Count, &StageCount);
  if (Status != T70DpmaifRingSuccess) return Status;
  Count += StageCount;

  if (Count > OperationCapacity) {
    return T70DpmaifRingNoSpace;
  }
  memcpy(Operations, Plan, Count * sizeof(Plan[0]));
  *OperationCount = Count;
  return T70DpmaifRingSuccess;
}

/*
 * DPMAIF v1, from ccci_hif_dpmaif_v1.c (dpmaif_start, dpmaif_rx_hw_init,
 * dpmaif_tx_hw_init, dpmaif_stop_hw, dpmaif_irq_cb) and dpmaif_drv_v1.c
 * (drv1_* helpers) with dpmaif_reg_v1.h offsets. The T70 build defines
 * HW_FRG_FEATURE_ENABLE and HW_CHECK_SUM_ENABLE (ccci_common_config.h) and
 * BAT_CNT_BURST_UPDATE (no _E1_SB_SW_WORKAROUND_); MT6297 is undefined.
 */
#define V1_AO_DL 0x400U          /* ao_dl = reg[1] 0x10014400, page 0 */
#define V1_PD_DL 0x100U          /* pd_dl = reg[3] 0x1022d100, page 1 */
#define V1_PD_MISC 0x400U        /* pd_misc = reg[4] 0x1022d400, page 1 */
#define V1_AO_DL_PKTINFO_CON0 (V1_AO_DL + 0x000U)
#define V1_AO_DL_PKTINFO_CON1 (V1_AO_DL + 0x004U)
#define V1_AO_DL_PKTINFO_CON2 (V1_AO_DL + 0x008U)
#define V1_AO_DL_RDY_CHK_THRES (V1_AO_DL + 0x00cU)
#define V1_AO_DL_RDY_CHK_FRG_THRES (V1_AO_DL + 0x030U)
#define V1_PD_UL_CHNL_ARB0 0x010U
#define V1_PD_UL_CHNL0_CON0 0x020U
#define V1_PD_UL_CHNL0_CON1 0x024U
#define V1_PD_UL_DBG_STA2 0x088U
#define V1_PD_DL_BAT_INIT (V1_PD_DL + 0x000U)
#define V1_PD_DL_BAT_ADD (V1_PD_DL + 0x004U)
#define V1_PD_DL_BAT_INIT_CON0 (V1_PD_DL + 0x008U)
#define V1_PD_DL_BAT_INIT_CON1 (V1_PD_DL + 0x00cU)
#define V1_PD_DL_PIT_INIT (V1_PD_DL + 0x020U)
#define V1_PD_DL_PIT_INIT_CON0 (V1_PD_DL + 0x028U)
#define V1_PD_DL_PIT_INIT_CON1 (V1_PD_DL + 0x02cU)
#define V1_PD_DL_PIT_INIT_CON3 (V1_PD_DL + 0x034U)
#define V1_PD_DL_DBG_STA1 (V1_PD_DL + 0x0b4U)
#define V1_UL_L2TISAR0 (V1_PD_MISC + 0x000U)
#define V1_UL_L2TIMR0 (V1_PD_MISC + 0x004U)
#define V1_UL_L2TICR0 (V1_PD_MISC + 0x008U)
#define V1_UL_L2TISR0 (V1_PD_MISC + 0x00cU)
#define V1_DL_L2TISAR0 (V1_PD_MISC + 0x050U)
#define V1_DL_L2TIMR0 (V1_PD_MISC + 0x054U)
#define V1_DL_L2TIMCR0 (V1_PD_MISC + 0x058U)
#define V1_DL_L2TIMSR0 (V1_PD_MISC + 0x05cU)
#define V1_AP_IP_BUSY (V1_PD_MISC + 0x060U)
#define V1_AP_DLUL_IP_BUSY_MASK (V1_PD_MISC + 0x064U)

#define R_AO ((uint8_t)T70DpmaifHwRegionAoUl)
#define R_PD ((uint8_t)T70DpmaifHwRegionPdUl)

#define V1_NOT_READY 0x80000000U         /* *_INIT/ADD_NOT_READY */
#define V1_INIT_ALLSET 0x80000001U       /* INIT_EN | INIT_ALLSET */
#define V1_FRG_INIT_ALLSET 0x80010001U   /* + DPMAIF_DL_BAT_FRG_INIT */
#define V1_INIT_ENABLE_ONLY 0x80000000U  /* INIT_EN | ONLY_ENABLE_BIT */
#define V1_FRG_INIT_ENABLE_ONLY 0x80010000U
#define V1_ADD_UPDATE 0x80000000U
#define V1_BAT_FRG_ADD 0x00010000U
#define V1_BAT_EN 0x00010000U
#define V1_SIZE_MASK 0x0000ffffU         /* PIT/BAT/DRB size masks */
#define V1_ADDRH_MASK 0xff000000U
#define V1_DL_ISR_MASK 0x0000007fU       /* DPMAIF_AO_DL_ISR_MSK */
#define V1_UL_IDLE_MASK (0x3fU << 26)    /* DPMAIF_PD_UL_DBG_STA2 [31:26] */
#define V1_UL_IDLE_VALUE (0x01U << 26)
#define V1_DL_IDLE (1U << 25)            /* DPMAIF_DL_IDLE_STS */
#define V1_HW_BAT_REMAIN 64U
#define V1_HW_MTU (3U * 1024U + 8U)
#define V1_HW_CHK_PIT 6U
#define V1_HW_CHK_BAT 3U
#define V1_HW_CHK_FRG 3U

#define PUSH_POLL_EQUAL(R,O,M,V) do { if (!Append(Plan,&Count,(R),T70DpmaifHwPollMaskedEqual,(O),(M),(V),T70_DPMAIF_HW_POLL_LIMIT)) return T70DpmaifRingNoSpace; } while (0)
#define PUSH_POLL_NOT_EQUAL(R,O,M,V) do { if (!Append(Plan,&Count,(R),T70DpmaifHwPollMaskedNotEqual,(O),(M),(V),T70_DPMAIF_HW_POLL_LIMIT)) return T70DpmaifRingNoSpace; } while (0)

static int
ValidV1Table (
  uint64_t Address,
  uint32_t Entries,
  uint32_t EntryBytes,
  uint32_t MaxEntries
  )
{
  if (Entries < 2U || Entries > MaxEntries ||
      (Address & (ValueDmaAlignBytes - 1U)) != 0U) {
    return 0;
  }
  return T70DpmaifDmaRangeValid(Address, (uint64_t)Entries * EntryBytes);
}

static int
ValidV1Config (
  const T70_DPMAIF_QUEUE_CONFIG *Config
  )
{
  size_t Index;

  /* The stock v1 build always enables the fragment BAT. */
  if (Config == NULL || Config->FragmentEnabled != 1U ||
      !ValidV1Table(Config->PitAddress, Config->PitEntries,
          T70_DPMAIF_V1_PIT_ENTRY_BYTES, V1_SIZE_MASK) ||
      !ValidV1Table(Config->RequestBatAddress, Config->RequestBatEntries,
          T70_DPMAIF_V1_BAT_ENTRY_BYTES, V1_SIZE_MASK) ||
      !ValidV1Table(Config->FragmentBatAddress, Config->FragmentBatEntries,
          T70_DPMAIF_V1_BAT_ENTRY_BYTES, V1_SIZE_MASK)) {
    return 0;
  }
  for (Index = 0U; Index < T70_DPMAIF_HW_TX_QUEUES; ++Index) {
    /* drv1_dpmaif_ul_update_drb_size programs bytes / 4 in 16 bits. */
    if (!ValidV1Table(Config->TxDrbAddress[Index], Config->TxDrbEntries[Index],
            T70_DPMAIF_V1_DRB_ENTRY_BYTES, V1_SIZE_MASK / 2U)) {
      return 0;
    }
  }
  return 1;
}

T70_DPMAIF_RING_STATUS
T70DpmaifV1BuildInterruptInitPlan (
  T70_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  T70_DPMAIF_HW_OP Plan[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;
  const uint32_t Ul = T70_DPMAIF_V1_UL_INTR_ENABLE;
  const uint32_t Dl = T70_DPMAIF_V1_DL_INTR_ENABLE;

  if (Operations == NULL || OperationCount == NULL) {
    return T70DpmaifRingInvalid;
  }
  /* UL: clear dummy status, unmask the enable set, mask the rest, then
   * wait until the mask register no longer shows every enable bit set. */
  PUSH_WRITE(R_PD, V1_UL_L2TISAR0, UINT32_MAX);
  PUSH_WRITE(R_PD, V1_UL_L2TICR0, Ul);
  PUSH_WRITE(R_PD, V1_UL_L2TISR0, ~Ul);
  PUSH_POLL_NOT_EQUAL(R_PD, V1_UL_L2TIMR0, Ul, Ul);
  /* DL: same, plus the AO copy of the DL mask (set_dl_interrupt_mask). */
  PUSH_WRITE(R_PD, V1_DL_L2TISAR0, UINT32_MAX);
  PUSH_WRITE(R_PD, V1_DL_L2TIMCR0, Dl);
  PUSH_WRITE(R_PD, V1_DL_L2TIMSR0, ~Dl);
  PUSH_UPDATE(R_AO, V1_AO_DL_RDY_CHK_THRES, V1_DL_ISR_MASK,
      ~Dl & V1_DL_ISR_MASK);
  PUSH_POLL_NOT_EQUAL(R_PD, V1_DL_L2TIMR0, Dl, Dl);
  /* AP IP busy: clear dummy status, unmask. */
  PUSH_WRITE(R_PD, V1_AP_IP_BUSY, UINT32_MAX);
  PUSH_WRITE(R_PD, V1_AP_DLUL_IP_BUSY_MASK, 0U);

  if (Count > OperationCapacity) {
    return T70DpmaifRingNoSpace;
  }
  memcpy(Operations, Plan, Count * sizeof(Plan[0]));
  *OperationCount = Count;
  return T70DpmaifRingSuccess;
}

T70_DPMAIF_RING_STATUS
T70DpmaifV1BuildRxInitPlan (
  const T70_DPMAIF_QUEUE_CONFIG *Config,
  T70_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  T70_DPMAIF_HW_OP Plan[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;

  if (Operations == NULL || OperationCount == NULL || !ValidV1Config(Config)) {
    return T70DpmaifRingInvalid;
  }
  /* 1. BAT buffer parameters. */
  PUSH_UPDATE(R_AO, V1_AO_DL_PKTINFO_CON0, 0x0000ff00U,
      ((V1_HW_BAT_REMAIN / 16U) << 8) & 0x0000ff00U);
  PUSH_UPDATE(R_AO, V1_AO_DL_PKTINFO_CON2, 0x0001ff00U,
      ((T70_DPMAIF_V1_PKT_BUFFER_BYTES / 128U) << 8) & 0x0001ff00U);
  PUSH_UPDATE(R_AO, V1_AO_DL_PKTINFO_CON2, 0x000000ffU, 0U);
  PUSH_UPDATE(R_AO, V1_AO_DL_PKTINFO_CON0, 0xffff0000U, 1U << 16);
  /* DPMAIF_HW_PKT_ALIGN 64: enable bit 23, mode 0 in bit 22. */
  PUSH_UPDATE(R_AO, V1_AO_DL_RDY_CHK_THRES, 0x00c00000U, 0x00800000U);
  PUSH_WRITE(R_AO, V1_AO_DL_PKTINFO_CON1, V1_HW_MTU);
  /* 2. PIT/BAT thresholds, addresses, sizes and enables. */
  PUSH_UPDATE(R_AO, V1_AO_DL_PKTINFO_CON2, 0xff000000U, V1_HW_CHK_PIT << 24);
  PUSH_UPDATE(R_AO, V1_AO_DL_RDY_CHK_THRES, 0x003f0000U, V1_HW_CHK_BAT << 16);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_INIT_CON0, (uint32_t)Config->RequestBatAddress);
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_ADDRH_MASK,
      (uint32_t)((Config->RequestBatAddress >> 8) & V1_ADDRH_MASK));
  PUSH_WRITE(R_PD, V1_PD_DL_PIT_INIT_CON0, (uint32_t)Config->PitAddress);
  PUSH_UPDATE(R_PD, V1_PD_DL_PIT_INIT_CON1, V1_ADDRH_MASK,
      (uint32_t)((Config->PitAddress >> 8) & V1_ADDRH_MASK));
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_SIZE_MASK,
      Config->RequestBatEntries & V1_SIZE_MASK);
  PUSH_UPDATE(R_PD, V1_PD_DL_PIT_INIT_CON1, V1_SIZE_MASK,
      Config->PitEntries & V1_SIZE_MASK);
  PUSH_UPDATE(R_PD, V1_PD_DL_PIT_INIT_CON3, 1U, 1U);
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_BAT_EN, 0U);
  /* 3. drv1_dpmaif_dl_bat_init_done(false), drv1_dpmaif_dl_pit_init_done. */
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_INIT, V1_INIT_ALLSET);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_PIT_INIT, V1_NOT_READY);
  PUSH_WRITE(R_PD, V1_PD_DL_PIT_INIT, V1_INIT_ALLSET);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_PIT_INIT, V1_NOT_READY);
  /* 4. HW_FRG_FEATURE_ENABLE: fragment BAT. */
  PUSH_UPDATE(R_AO, V1_AO_DL_RDY_CHK_FRG_THRES, 1U << 28, 1U << 28);
  PUSH_UPDATE(R_AO, V1_AO_DL_RDY_CHK_FRG_THRES, 0x0000ff00U,
      ((T70_DPMAIF_V1_FRG_BUFFER_BYTES / 128U) << 8) & 0x0000ff00U);
  PUSH_UPDATE(R_AO, V1_AO_DL_RDY_CHK_FRG_THRES, 0x000000ffU, V1_HW_CHK_FRG);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_INIT_CON0,
      (uint32_t)Config->FragmentBatAddress);
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_ADDRH_MASK,
      (uint32_t)((Config->FragmentBatAddress >> 8) & V1_ADDRH_MASK));
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_SIZE_MASK,
      Config->FragmentBatEntries & V1_SIZE_MASK);
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_BAT_EN, 0U);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_INIT, V1_FRG_INIT_ALLSET);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  /* HW_CHECK_SUM_ENABLE. */
  PUSH_UPDATE(R_AO, V1_AO_DL_RDY_CHK_THRES, 0x80000000U, 0x80000000U);

  if (Count > OperationCapacity) {
    return T70DpmaifRingNoSpace;
  }
  memcpy(Operations, Plan, Count * sizeof(Plan[0]));
  *OperationCount = Count;
  return T70DpmaifRingSuccess;
}

T70_DPMAIF_RING_STATUS
T70DpmaifV1BuildBatStartPlan (
  const T70_DPMAIF_QUEUE_CONFIG *Config,
  T70_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  T70_DPMAIF_HW_OP Plan[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;

  if (Operations == NULL || OperationCount == NULL || !ValidV1Config(Config) ||
      Config->RequestBatPostedEntries != Config->RequestBatEntries - 1U ||
      Config->FragmentBatPostedEntries != Config->FragmentBatEntries - 1U) {
    return T70DpmaifRingInvalid;
  }
  /* drv1_dpmaif_dl_add_frg_bat_cnt(bat_frag.bat_size_cnt - 1). */
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_ADD, V1_NOT_READY);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_ADD, V1_ADD_UPDATE | V1_BAT_FRG_ADD |
      (Config->FragmentBatPostedEntries & V1_SIZE_MASK));
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_ADD, V1_NOT_READY);
  /* drv1_dpmaif_dl_add_bat_cnt(bat_req.bat_size_cnt - 1). */
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_ADD, V1_NOT_READY);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_ADD, V1_ADD_UPDATE |
      (Config->RequestBatPostedEntries & V1_SIZE_MASK));
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_ADD, V1_NOT_READY);
  /* drv1_dpmaif_dl_all_frg_queue_en(true). */
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_BAT_EN, V1_BAT_EN);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_INIT, V1_FRG_INIT_ENABLE_ONLY);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  /* drv1_dpmaif_dl_all_queue_en(true). */
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_BAT_EN, V1_BAT_EN);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_INIT, V1_INIT_ENABLE_ONLY);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);

  if (Count > OperationCapacity) {
    return T70DpmaifRingNoSpace;
  }
  memcpy(Operations, Plan, Count * sizeof(Plan[0]));
  *OperationCount = Count;
  return T70DpmaifRingSuccess;
}

T70_DPMAIF_RING_STATUS
T70DpmaifV1BuildTxInitPlan (
  const T70_DPMAIF_QUEUE_CONFIG *Config,
  T70_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  T70_DPMAIF_HW_OP Plan[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;
  size_t Index;

  if (Operations == NULL || OperationCount == NULL || !ValidV1Config(Config)) {
    return T70DpmaifRingInvalid;
  }
  for (Index = 0U; Index < T70_DPMAIF_HW_TX_QUEUES; ++Index) {
    uint32_t Stride = (uint32_t)Index * 0x10U;
    uint64_t Base = Config->TxDrbAddress[Index];
    uint32_t Words = Config->TxDrbEntries[Index] *
        T70_DPMAIF_V1_DRB_ENTRY_BYTES / 4U;
    /* drv1_dpmaif_ul_update_drb_size, update_drb_base_addr, rdy_en, arb_en. */
    PUSH_UPDATE(R_PD, V1_PD_UL_CHNL0_CON1 + Stride, V1_SIZE_MASK,
        Words & V1_SIZE_MASK);
    PUSH_WRITE(R_PD, V1_PD_UL_CHNL0_CON0 + Stride, (uint32_t)Base);
    PUSH_UPDATE(R_PD, V1_PD_UL_CHNL0_CON1 + Stride, V1_ADDRH_MASK,
        (uint32_t)(((Base >> 32) << 24) & V1_ADDRH_MASK));
    PUSH_UPDATE(R_PD, V1_PD_UL_CHNL_ARB0, 1U << Index, 1U << Index);
    PUSH_UPDATE(R_PD, V1_PD_UL_CHNL_ARB0, 1U << (Index + 8U),
        1U << (Index + 8U));
  }
  if (Count > OperationCapacity) {
    return T70DpmaifRingNoSpace;
  }
  memcpy(Operations, Plan, Count * sizeof(Plan[0]));
  *OperationCount = Count;
  return T70DpmaifRingSuccess;
}

T70_DPMAIF_RING_STATUS
T70DpmaifV1BuildStartupPlan (
  const T70_DPMAIF_QUEUE_CONFIG *Config,
  T70_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  T70_DPMAIF_HW_OP Plan[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;
  size_t StageCount = 0U;
  T70_DPMAIF_RING_STATUS Status;

  if (Config == NULL || Operations == NULL || OperationCount == NULL) {
    return T70DpmaifRingInvalid;
  }
  Status = T70DpmaifV1BuildInterruptInitPlan(Plan + Count,
      T70_DPMAIF_HW_MAX_PLAN_OPS - Count, &StageCount);
  if (Status != T70DpmaifRingSuccess) return Status;
  Count += StageCount;
  Status = T70DpmaifV1BuildRxInitPlan(Config, Plan + Count,
      T70_DPMAIF_HW_MAX_PLAN_OPS - Count, &StageCount);
  if (Status != T70DpmaifRingSuccess) return Status;
  Count += StageCount;
  Status = T70DpmaifV1BuildBatStartPlan(Config, Plan + Count,
      T70_DPMAIF_HW_MAX_PLAN_OPS - Count, &StageCount);
  if (Status != T70DpmaifRingSuccess) return Status;
  Count += StageCount;
  Status = T70DpmaifV1BuildTxInitPlan(Config, Plan + Count,
      T70_DPMAIF_HW_MAX_PLAN_OPS - Count, &StageCount);
  if (Status != T70DpmaifRingSuccess) return Status;
  Count += StageCount;
  if (Count > OperationCapacity) {
    return T70DpmaifRingNoSpace;
  }
  memcpy(Operations, Plan, Count * sizeof(Plan[0]));
  *OperationCount = Count;
  return T70DpmaifRingSuccess;
}

T70_DPMAIF_RING_STATUS
T70DpmaifV1BuildStopPlan (
  T70_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  T70_DPMAIF_HW_OP Plan[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;

  if (Operations == NULL || OperationCount == NULL) {
    return T70DpmaifRingInvalid;
  }
  /* Quiet every source first (drv1 mask registers), IP busy included. */
  PUSH_WRITE(R_PD, V1_UL_L2TISR0, UINT32_MAX);
  PUSH_WRITE(R_PD, V1_DL_L2TIMSR0, UINT32_MAX);
  PUSH_UPDATE(R_AO, V1_AO_DL_RDY_CHK_THRES, V1_DL_ISR_MASK, V1_DL_ISR_MASK);
  PUSH_WRITE(R_PD, V1_AP_DLUL_IP_BUSY_MASK, UINT32_MAX);
  /* dpmaif_stop_hw: drv1_dpmaif_ul_all_queue_en(false) until UL idle. */
  PUSH_UPDATE(R_PD, V1_PD_UL_CHNL_ARB0, 0x00000f00U, 0U);
  PUSH_POLL_EQUAL(R_PD, V1_PD_UL_DBG_STA2, V1_UL_IDLE_MASK, V1_UL_IDLE_VALUE);
  /* drv1_dpmaif_dl_all_queue_en(false), frag queue too, until DL idle. */
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_BAT_EN, 0U);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_INIT, V1_INIT_ENABLE_ONLY);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_BAT_EN, 0U);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_INIT, V1_FRG_INIT_ENABLE_ONLY);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  PUSH_POLL_EQUAL(R_PD, V1_PD_DL_DBG_STA1, V1_DL_IDLE, V1_DL_IDLE);

  if (Count > OperationCapacity) {
    return T70DpmaifRingNoSpace;
  }
  memcpy(Operations, Plan, Count * sizeof(Plan[0]));
  *OperationCount = Count;
  return T70DpmaifRingSuccess;
}

#define IO_READ(R,O,V) do { if (!Io->Read32(Io->Context,(R),(O),(V))) return T70DpmaifHwExecIoError; } while (0)
#define IO_WRITE(R,O,V) do { if (!Io->Write32(Io->Context,(R),(O),(V))) return T70DpmaifHwExecIoError; } while (0)

static T70_DPMAIF_HW_EXEC_STATUS
UpdateAoDlMask (
  const T70_DPMAIF_HW_IO *Io,
  uint32_t Bits,
  int Mask
  )
{
  uint32_t Value;

  /* drv1_dpmaif_set_dl_interrupt_mask on the AO copy of the DL mask. */
  IO_READ(R_AO, V1_AO_DL_RDY_CHK_THRES, &Value);
  Value = Mask ? (Value | (Bits & V1_DL_ISR_MASK)) :
      (Value & ~(Bits & V1_DL_ISR_MASK));
  IO_WRITE(R_AO, V1_AO_DL_RDY_CHK_THRES, Value);
  return T70DpmaifHwExecSuccess;
}

T70_DPMAIF_HW_EXEC_STATUS
T70DpmaifV1SetInterruptMask (
  const T70_DPMAIF_HW_IO *Io,
  uint32_t UlBits,
  uint32_t DlBits,
  int Mask
  )
{
  if (Io == NULL || Io->Read32 == NULL || Io->Write32 == NULL) {
    return T70DpmaifHwExecInvalid;
  }
  if (!Mask) {
    UlBits &= T70_DPMAIF_V1_UL_INTR_ENABLE;
    DlBits &= T70_DPMAIF_V1_DL_INTR_ENABLE;
  }
  if (UlBits != 0U) {
    IO_WRITE(R_PD, Mask ? V1_UL_L2TISR0 : V1_UL_L2TICR0, UlBits);
  }
  if (DlBits != 0U) {
    IO_WRITE(R_PD, Mask ? V1_DL_L2TIMSR0 : V1_DL_L2TIMCR0, DlBits);
    if ((DlBits & V1_DL_ISR_MASK) != 0U) {
      return UpdateAoDlMask(Io, DlBits, Mask);
    }
  }
  return T70DpmaifHwExecSuccess;
}

T70_DPMAIF_HW_EXEC_STATUS
T70DpmaifV1MaskAll (
  const T70_DPMAIF_HW_IO *Io
  )
{
  T70_DPMAIF_HW_EXEC_STATUS Status;

  Status = T70DpmaifV1SetInterruptMask(Io, UINT32_MAX, UINT32_MAX, 1);
  if (Status != T70DpmaifHwExecSuccess) {
    return Status;
  }
  IO_WRITE(R_PD, V1_AP_DLUL_IP_BUSY_MASK, UINT32_MAX);
  return T70DpmaifHwExecSuccess;
}

T70_DPMAIF_HW_EXEC_STATUS
T70DpmaifV1ServiceInterrupt (
  const T70_DPMAIF_HW_IO *Io,
  T70_DPMAIF_V1_IRQ_STATE *State,
  T70_DPMAIF_V1_ISR_RESULT *Result
  )
{
  T70_DPMAIF_V1_ISR_RESULT R;
  uint32_t DlStatus, DlMask, UlStatus, UlMask, Busy, Value, Queue;
  T70_DPMAIF_HW_EXEC_STATUS Status;

  if (Io == NULL || Io->Read32 == NULL || Io->Write32 == NULL ||
      Result == NULL) {
    return T70DpmaifHwExecInvalid;
  }
  memset(&R, 0, sizeof(R));
  /* dpmaif_irq_cb: DL status and mask, UL status and mask. */
  IO_READ(R_PD, V1_DL_L2TISAR0, &DlStatus);
  IO_READ(R_PD, V1_DL_L2TIMR0, &DlMask);
  IO_READ(R_PD, V1_UL_L2TISAR0, &UlStatus);
  IO_READ(R_PD, V1_UL_L2TIMR0, &UlMask);
  /* drv1_dpmaif_clear_ip_busy: write the current value back. */
  IO_READ(R_PD, V1_AP_IP_BUSY, &Busy);
  if (Busy != 0U) {
    IO_READ(R_PD, V1_AP_IP_BUSY, &Value);
    IO_WRITE(R_PD, V1_AP_IP_BUSY, Value);
    R.IpBusy = Busy;
  }
  if (UlStatus != 0U) {
    UlStatus &= ~UlMask;
    IO_WRITE(R_PD, V1_UL_L2TISAR0, UlStatus);
    R.UlStatus = UlStatus;
    /* dpmaif_irq_tx_done: drv1_dpmaif_mask_ul_que_interrupt per queue. */
    for (Queue = 0U; Queue < T70_DPMAIF_HW_TX_QUEUES; ++Queue) {
      if ((UlStatus & (1U << Queue)) != 0U) {
        IO_WRITE(R_PD, V1_UL_L2TISR0, 1U << Queue);
        R.TxDoneQueues |= (uint8_t)(1U << Queue);
      }
    }
  }
  if (DlStatus != 0U) {
    DlStatus &= ~DlMask;
    /* dpmaif_irq_rx_lenerr_handler only logs on this build. */
    IO_WRITE(R_PD, V1_DL_L2TISAR0, DlStatus);
    R.DlStatus = DlStatus;
    if ((DlStatus & T70_DPMAIF_V1_DL_QDONE_MASK) != 0U) {
      /* dpmaif_irq_rx_done: drv1_dpmaif_mask_dl_interrupt. */
      IO_WRITE(R_PD, V1_DL_L2TIMSR0, T70_DPMAIF_V1_DL_QDONE_MASK);
      Status = UpdateAoDlMask(Io, T70_DPMAIF_V1_DL_QDONE_MASK, 1);
      if (Status != T70DpmaifHwExecSuccess) {
        return Status;
      }
      R.RxDone = 1U;
    }
  }
  R.Claimed = (uint8_t)((R.UlStatus | R.DlStatus | R.IpBusy) != 0U);
  if (R.Claimed) {
    /* Read back so the posted acknowledgements reach the block before the
     * interrupt controller sees the end of the interrupt. */
    IO_READ(R_PD, V1_UL_L2TISAR0, &Value);
  }
  if (State != NULL) {
    if (R.Claimed) {
      State->EmptyRun = 0U;
    } else if (State->Faulted == 0U &&
        ++State->EmptyRun >= T70_DPMAIF_V1_EMPTY_IRQ_LIMIT) {
      Status = T70DpmaifV1MaskAll(Io);
      if (Status != T70DpmaifHwExecSuccess) {
        return Status;
      }
      State->Faulted = 1U;
      R.Masked = 1U;
    }
  }
  *Result = R;
  return T70DpmaifHwExecSuccess;
}

int
T70DpmaifV1ClockReady (
  uint32_t InfraCg3Status,
  uint32_t TopClkCfg13
  )
{
  return (InfraCg3Status & T70_DPMAIF_V1_INFRA_DPMAIF_CG) == 0U &&
      (TopClkCfg13 & T70_DPMAIF_V1_TOP_DPMAIF_PDN) == 0U;
}

int
T70DpmaifV1WakeupRoutingIsStock (
  uint32_t InfraDpmaifCtrl
  )
{
  return (InfraDpmaifCtrl & (3U << 12)) == (1U << 12);
}
