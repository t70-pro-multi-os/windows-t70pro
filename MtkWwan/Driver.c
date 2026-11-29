/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ndis.h>
#include <ntddndis.h>
#include "DpmaifResources.h"
#include "DpmaifLayout.h"
#include "DpmaifBatCore.h"
#include "DpmaifWdmDma.h"
#include "NdisCallbackCore.h"
#include <Library/MtkCcciMemoryHandoff.h>
/* Windows/build.py links a fixed MtkWwan source list. The HANA6798 CCIF
 * cores are compiled into this translation unit; if build.py ever adds
 * them to that list, remove these two lines in the same change. */
#include "CcciCcifCore.c"
#include "CcciCcifResources.c"

#define T70_WWAN_TAG 0x57373054U
#define T70_WWAN_MAX_IP_PACKET 65535U
#define T70_WWAN_MTU 1500U
#define T70_WWAN_MMIO_COUNT 4U
#define T70_WWAN_MEMORY_COUNT 5U
#define T70_WWAN_DMA_INTERRUPT_RESOURCES 6U
#define T70_WWAN_CCIF_RESOURCES 4U
#define T70_WWAN_CCIF_LINES 2U
/* Stock v1 dpmaif_bat_init: request BAT buffers DPMAIF_PKT_SIZE, fragment
 * BAT buffers DPMAIF_FRG_SIZE (ccci_common_config.h, HW_FRG_FEATURE_ENABLE). */
#define T70_WWAN_REQUEST_BAT_BUFFER_BYTES T70_DPMAIF_V1_PKT_BUFFER_BYTES
#define T70_WWAN_FRAGMENT_BAT_BUFFER_BYTES T70_DPMAIF_V1_FRG_BUFFER_BYTES
#define T70_WWAN_BAT_BUFFER_ALIGNMENT 128U
/* Stock DT infracfg_ao@10001000 and topckgen@10000000. Both pages belong
 * to the MFG0 device (Windows/MtkMali); MtkWwan only reads them. */
#define T70_WWAN_INFRACFG_AO_BASE 0x10001000ULL
#define T70_WWAN_TOPCKGEN_BASE 0x10000000ULL
#define T70_WWAN_SOC_PAGE_BYTES 0x1000U
/* Total time one register plan may spend in its bounded polls (100 ns). */
#define T70_WWAN_PLAN_BUDGET (20LL * 10000LL)

/* T70 DT selects DPMAIF v1 (mediatek,dpmaif_ver = <1>): one RX queue with
 * DPMAIF_DL_BAT_ENTRY_SIZE 1024 request and fragment BAT entries, a
 * 2048-entry PIT and four 2048-entry UL DRBs. The PIT allocation uses the
 * 16-byte layout helper; v1 only consumes 2048 * 12 bytes of it. */
static const T70_DPMAIF_QUEUE_COUNTS gDpmaifQueueCounts = {
  T70_DPMAIF_V1_PIT_ENTRIES, T70_DPMAIF_V1_BAT_ENTRIES,
  T70_DPMAIF_V1_BAT_ENTRIES,
  {T70_DPMAIF_V1_DRB_ENTRIES, T70_DPMAIF_V1_DRB_ENTRIES,
   T70_DPMAIF_V1_DRB_ENTRIES, T70_DPMAIF_V1_DRB_ENTRIES}, 1U
};

static NDIS_HANDLE gMiniportDriverHandle;
static const CHAR gVendorDescription[] = "T70Pro MediaTek WWAN port";
static const NDIS_OID gSupportedOids[] = {
  OID_GEN_SUPPORTED_LIST,
  OID_GEN_HARDWARE_STATUS,
  OID_GEN_MEDIA_SUPPORTED,
  OID_GEN_MEDIA_IN_USE,
  OID_GEN_MAXIMUM_LOOKAHEAD,
  OID_GEN_MAXIMUM_FRAME_SIZE,
  OID_GEN_LINK_SPEED,
  OID_GEN_TRANSMIT_BUFFER_SPACE,
  OID_GEN_RECEIVE_BUFFER_SPACE,
  OID_GEN_TRANSMIT_BLOCK_SIZE,
  OID_GEN_RECEIVE_BLOCK_SIZE,
  OID_GEN_VENDOR_ID,
  OID_GEN_VENDOR_DESCRIPTION,
  OID_GEN_CURRENT_PACKET_FILTER,
  OID_GEN_CURRENT_LOOKAHEAD,
  OID_GEN_MAXIMUM_TOTAL_SIZE,
  OID_GEN_MAC_OPTIONS,
  OID_GEN_MEDIA_CONNECT_STATUS,
  OID_GEN_PHYSICAL_MEDIUM,
  OID_GEN_DRIVER_VERSION
};

typedef enum {
  T70WwRoleDpmaif = 1,
  T70WwRoleCcif = 2
} T70_WW_ROLE;

struct _T70_WWAN_ADAPTER;

typedef struct {
  struct _T70_WWAN_ADAPTER *Adapter;
  T70_CCCI_CCIF_INTERRUPT_KIND Kind;
  T70_CCCI_CCIF_LINE_STATE State;   /* touched only by this line's ISR */
  PKINTERRUPT Interrupt;
  CM_PARTIAL_RESOURCE_DESCRIPTOR Translated;
  volatile LONG Count;
} T70_WWAN_CCIF_LINE;

typedef struct _T70_WWAN_ADAPTER {
  NDIS_HANDLE NdisHandle;
  PDEVICE_OBJECT Pdo;
  T70_WW_ROLE Role;
  PVOID Mmio[T70_WWAN_MMIO_COUNT];
  NDIS_PHYSICAL_ADDRESS MmioPhysical[T70_WWAN_MMIO_COUNT];
  ULONG MmioLength[T70_WWAN_MMIO_COUNT];
  PVOID CcciHandoff;
  PHYSICAL_ADDRESS CcciHandoffPhysical;
  ULONG CcciHandoffLength;
  T70_CCCI_MEMORY_HANDOFF ModemMemory;
  BOOLEAN ModemMemoryValid;
  BOOLEAN ModemBooted;
  T70_DPMAIF_RESOURCE_MAP Resources;
  T70_DPMAIF_WDM_DMA Dma;
  T70_DPMAIF_COMMON_BUFFER PitMemory;
  T70_DPMAIF_COMMON_BUFFER RequestBatMemory;
  T70_DPMAIF_COMMON_BUFFER FragmentBatMemory;
  T70_DPMAIF_COMMON_BUFFER TxDrbMemory[T70_DPMAIF_HW_TX_QUEUES];
  T70_DPMAIF_WDM_COMMON_BUFFER_VECTOR RequestBatBuffers;
  T70_DPMAIF_WDM_COMMON_BUFFER_VECTOR FragmentBatBuffers;
  T70_DPMAIF_BAT_CORE RequestBatCore;
  T70_DPMAIF_BAT_CORE FragmentBatCore;
  T70_DPMAIF_BAT_SLOT *RequestBatSlots;
  T70_DPMAIF_BAT_SLOT *FragmentBatSlots;
  T70_DPMAIF_QUEUE_LAYOUT QueueLayout;
  T70_DPMAIF_HW_OP StartupPlan[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t StartupPlanCount;
  size_t StartupArmIndex;           /* first op of BAT start + TX init */
  BOOLEAN StartupPlanBuilt;
  BOOLEAN HardwareTouched;          /* a DPMAIF register was written */
  BOOLEAN DmaArmed;                 /* BAT/DRB engines may have started */
  BOOLEAN DmaQuiesced;              /* stop plan reported UL and DL idle */
  BOOLEAN HardwareStarted;
  ULONGLONG PollDeadline;
  NDIS_HANDLE InterruptHandle;
  T70_DPMAIF_V1_IRQ_STATE IrqState; /* touched only at DIRQL */
  volatile LONG PendingTxDone;
  volatile LONG PendingRxDone;
  volatile LONG HeldUl;             /* sources the stock ISR masked */
  volatile LONG HeldDl;
  volatile LONG Faulted;
  volatile LONG FaultPending;
  volatile LONG RemoveRequested;
  volatile LONG InterruptCount;
  volatile LONG ErrorCount;
  volatile LONG RxConsumerReported;
  /* HANA6798 CCIF role. */
  T70_CCCI_CCIF_RESOURCE_MAP CcifResources;
  PVOID CcifAp;
  PHYSICAL_ADDRESS CcifApPhysical;
  T70_WWAN_CCIF_LINE CcifLine[T70_WWAN_CCIF_LINES];
  KSPIN_LOCK CcifInterruptLock;
  KDPC CcifDpc;
  volatile LONG CcifChannels;
  NDIS_SPIN_LOCK OidLock;
  ULONG PacketFilter;
  ULONG Lookahead;
  BOOLEAN LockReady;
  BOOLEAN Running;
} T70_WWAN_ADAPTER;

static NDIS_STATUS
WwReadResources (
  PNDIS_RESOURCE_LIST Raw,
  PCM_RESOURCE_LIST Translated,
  T70_DPMAIF_RESOURCE_MAP *Map,
  PHYSICAL_ADDRESS TranslatedMemory[T70_WWAN_MEMORY_COUNT]
  )
{
  T70_DPMAIF_RESOURCE Resources[T70_WWAN_DMA_INTERRUPT_RESOURCES];
  PCM_PARTIAL_RESOURCE_LIST TranslatedPartial;
  ULONG Index;
  T70_DPMAIF_RESOURCE_STATUS MapStatus;

  if (Raw == NULL || Translated == NULL || Map == NULL ||
      Translated->Count != 1U || Raw->Count != T70_WWAN_DMA_INTERRUPT_RESOURCES) {
    return NDIS_STATUS_FAILURE;
  }
  TranslatedPartial = &Translated->List[0].PartialResourceList;
  if (TranslatedPartial->Count != Raw->Count) {
    return NDIS_STATUS_FAILURE;
  }
  RtlZeroMemory(Resources, sizeof(Resources));
  RtlZeroMemory(TranslatedMemory,
      sizeof(PHYSICAL_ADDRESS) * T70_WWAN_MEMORY_COUNT);

  for (Index = 0U; Index < Raw->Count; ++Index) {
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *RawDescriptor =
        &Raw->PartialDescriptors[Index];
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *TranslatedDescriptor =
        &TranslatedPartial->PartialDescriptors[Index];
    T70_DPMAIF_RESOURCE *Resource = &Resources[Index];

    if (RawDescriptor->Type != TranslatedDescriptor->Type ||
        RawDescriptor->ShareDisposition !=
            TranslatedDescriptor->ShareDisposition) {
      return NDIS_STATUS_FAILURE;
    }
    if (RawDescriptor->Type == CmResourceTypeMemory) {
      ULONG Slot;
      uint64_t RawBase = (uint64_t)RawDescriptor->u.Memory.Start.QuadPart;

      if (RawDescriptor->u.Memory.Length !=
          TranslatedDescriptor->u.Memory.Length) {
        return NDIS_STATUS_FAILURE;
      }
      Resource->Type = T70DpmaifResourceMemory;
      Resource->Start = RawBase;
      Resource->Length = RawDescriptor->u.Memory.Length;
      Resource->Shared = (uint8_t)(RawDescriptor->ShareDisposition !=
          CmResourceShareDeviceExclusive);
      /* Four slots are the stock v1 DPMAIF pages: ao_ul (+ao_dl at 0x400),
       * pd_ul (+pd_dl at 0x100, pd_misc at 0x400), pd_md_misc, pd_sram.
       * Slot four is the reserved 64-byte MD1 handoff data exposed by ACPI,
       * not a device MMIO window. */
      if (RawBase == UINT64_C(0x10014000)) Slot = 0U;
      else if (RawBase == UINT64_C(0x1022D000)) Slot = 1U;
      else if (RawBase == UINT64_C(0x1022C000)) Slot = 2U;
      else if (RawBase == UINT64_C(0x1022E000)) Slot = 3U;
      else if (RawBase == T70_CCCI_MEMORY_HANDOFF_ADDRESS) Slot = 4U;
      else return NDIS_STATUS_FAILURE;
      if (TranslatedMemory[Slot].QuadPart != 0) {
        return NDIS_STATUS_FAILURE;
      }
      TranslatedMemory[Slot] = TranslatedDescriptor->u.Memory.Start;
    } else if (RawDescriptor->Type == CmResourceTypeInterrupt) {
      Resource->Type = T70DpmaifResourceInterrupt;
      Resource->Start = RawDescriptor->u.Interrupt.Vector;
      Resource->Length = 0U;
      /* ACPI HANA6797 is verified level/high/exclusive. CM_RESOURCE flags
       * encode edge as LATCHED; zero therefore means level-triggered. */
      Resource->LevelTriggered = (uint8_t)(
          (RawDescriptor->Flags & CM_RESOURCE_INTERRUPT_LATCHED) == 0U);
      Resource->ActiveHigh = 1U;
      Resource->Shared = (uint8_t)(RawDescriptor->ShareDisposition !=
          CmResourceShareDeviceExclusive);
    } else {
      return NDIS_STATUS_FAILURE;
    }
  }

  MapStatus = T70DpmaifMapResources(Resources,
      T70_WWAN_DMA_INTERRUPT_RESOURCES, Map);
  if (MapStatus != T70DpmaifResourceSuccess) {
    return NDIS_STATUS_FAILURE;
  }
  for (Index = 0U; Index < T70_WWAN_MEMORY_COUNT; ++Index) {
    if (TranslatedMemory[Index].QuadPart < 0 ||
        (uint64_t)TranslatedMemory[Index].QuadPart == 0U) {
      return NDIS_STATUS_FAILURE;
    }
  }
  return NDIS_STATUS_SUCCESS;
}

static VOID
WwUnmapResources (
  T70_WWAN_ADAPTER *Adapter
  )
{
  ULONG Index;
  for (Index = 0U; Index < T70_WWAN_MMIO_COUNT; ++Index) {
    if (Adapter->Mmio[Index] != NULL) {
      NdisMUnmapIoSpace(Adapter->NdisHandle, Adapter->Mmio[Index],
          Adapter->MmioLength[Index]);
      Adapter->Mmio[Index] = NULL;
    }
  }
  if (Adapter->CcciHandoff != NULL) {
    NdisMUnmapIoSpace(Adapter->NdisHandle, Adapter->CcciHandoff,
        Adapter->CcciHandoffLength);
    Adapter->CcciHandoff = NULL;
  }
  if (Adapter->CcifAp != NULL) {
    NdisMUnmapIoSpace(Adapter->NdisHandle, Adapter->CcifAp,
        T70_WWAN_SOC_PAGE_BYTES);
    Adapter->CcifAp = NULL;
  }
}

static BOOLEAN
WwModemBooted (
  const T70_CCCI_MEMORY_HANDOFF *Handoff,
  BOOLEAN Valid
  )
{
  /* LK found the MD1 image and the SMC MD_BOOT_STATUS matched the stock
   * md_sys1_platform value: the modem runs. Anything else: stay down. */
  return (BOOLEAN)(Valid && Handoff != NULL &&
      Handoff->Version == T70_CCCI_MEMORY_HANDOFF_VERSION &&
      (Handoff->Flags & T70_CCCI_MEMORY_FLAGS_MASK) ==
          T70_CCCI_MEMORY_FLAGS_MASK);
}

static NDIS_STATUS
WwMapResources (
  T70_WWAN_ADAPTER *Adapter,
  PNDIS_RESOURCE_LIST Raw,
  PCM_RESOURCE_LIST Translated
  )
{
  PHYSICAL_ADDRESS TranslatedMemory[T70_WWAN_MEMORY_COUNT];
  NDIS_STATUS Status;
  ULONG Index;

  Status = WwReadResources(Raw, Translated, &Adapter->Resources,
      TranslatedMemory);
  if (Status != NDIS_STATUS_SUCCESS) {
    return Status;
  }
  for (Index = 0U; Index < T70_WWAN_MMIO_COUNT; ++Index) {
    Adapter->MmioPhysical[Index] = TranslatedMemory[Index];
    Adapter->MmioLength[Index] = 0x1000U;
    Status = NdisMMapIoSpace(&Adapter->Mmio[Index], Adapter->NdisHandle,
        Adapter->MmioPhysical[Index], Adapter->MmioLength[Index]);
    if (Status != NDIS_STATUS_SUCCESS) {
      WwUnmapResources(Adapter);
      return Status;
    }
  }
  Adapter->CcciHandoffPhysical = TranslatedMemory[4];
  Adapter->CcciHandoffLength = T70_CCCI_MEMORY_HANDOFF_BYTES;
  Status = NdisMMapIoSpace(&Adapter->CcciHandoff, Adapter->NdisHandle,
      Adapter->CcciHandoffPhysical, Adapter->CcciHandoffLength);
  if (Status != NDIS_STATUS_SUCCESS) {
    WwUnmapResources(Adapter);
    return Status;
  }
  T70WwCopyFromDeviceMemory(&Adapter->ModemMemory,
      (const volatile uint8_t *)Adapter->CcciHandoff,
      sizeof(Adapter->ModemMemory));
  Adapter->ModemMemoryValid =
      (BOOLEAN)T70CcciMemoryHandoffIsValid(&Adapter->ModemMemory);
  return NDIS_STATUS_SUCCESS;
}

/* Read-only snapshot of registers in a SoC page this device does not own.
 * Nothing is written; the mapping lives only for these reads. */
static NTSTATUS
WwReadSocRegisters (
  ULONGLONG Base,
  const ULONG *Offsets,
  ULONG *Values,
  ULONG Count
  )
{
  PHYSICAL_ADDRESS Address;
  PUCHAR Va;
  ULONG Index;

  if (Offsets == NULL || Values == NULL || Count == 0U) {
    return STATUS_INVALID_PARAMETER;
  }
  for (Index = 0U; Index < Count; ++Index) {
    if (Offsets[Index] > T70_WWAN_SOC_PAGE_BYTES - sizeof(ULONG) ||
        (Offsets[Index] & 3U) != 0U) {
      return STATUS_INVALID_PARAMETER;
    }
  }
  Address.QuadPart = (LONGLONG)Base;
  Va = (PUCHAR)MmMapIoSpaceEx(Address, T70_WWAN_SOC_PAGE_BYTES,
      PAGE_READONLY | PAGE_NOCACHE);
  if (Va == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  for (Index = 0U; Index < Count; ++Index) {
    Values[Index] = READ_REGISTER_ULONG((volatile ULONG *)(Va + Offsets[Index]));
  }
  MmUnmapIoSpace(Va, T70_WWAN_SOC_PAGE_BYTES);
  return STATUS_SUCCESS;
}

/* ccci_dpmaif_set_clk(1, "infra-dpmaif-clk") is a CCF enable in stock. Here
 * INFRACFG_AO/TOPCKGEN are owned by MtkMali, so the gate state is only
 * verified; a gated clock fails the device before any DPMAIF access. */
static NDIS_STATUS
WwCheckDpmaifClock (
  T70_WWAN_ADAPTER *Adapter
  )
{
  static const ULONG InfraOffsets[2] = {
    T70_DPMAIF_V1_INFRA_CG3_STA, T70_DPMAIF_V1_INFRA_DPMAIF_CTRL
  };
  static const ULONG TopOffsets[1] = {T70_DPMAIF_V1_TOP_CLK_CFG_13};
  ULONG Infra[2] = {0U, 0U};
  ULONG Top[1] = {0U};
  UNREFERENCED_PARAMETER(Adapter);

  if (!NT_SUCCESS(WwReadSocRegisters(T70_WWAN_INFRACFG_AO_BASE,
          InfraOffsets, Infra, RTL_NUMBER_OF(Infra))) ||
      !NT_SUCCESS(WwReadSocRegisters(T70_WWAN_TOPCKGEN_BASE,
          TopOffsets, Top, RTL_NUMBER_OF(Top)))) {
    return NDIS_STATUS_RESOURCES;
  }
  if (!T70DpmaifV1ClockReady(Infra[0], Top[0])) {
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
        "MtkWwan: DPMAIF clock off (INFRA CG3_STA %08lx, CLK_CFG_13 %08lx); "
        "DPMAIF left untouched\n", Infra[0], Top[0]);
    return NDIS_STATUS_ADAPTER_NOT_READY;
  }
  if (!T70DpmaifV1WakeupRoutingIsStock(Infra[1])) {
    /* dpmaif_late_init writes this INFRACFG_AO register in stock. */
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_WARNING_LEVEL,
        "MtkWwan: INFRA_DPMAIF_CTRL %08lx lacks the stock wakeup routing; "
        "INFRACFG_AO belongs to MtkMali and is not written\n", Infra[1]);
  }
  return NDIS_STATUS_SUCCESS;
}

static int
WwDpmaifRead32 (
  void *Context,
  uint8_t Region,
  uint32_t Offset,
  uint32_t *Value
  )
{
  T70_WWAN_ADAPTER *Adapter = (T70_WWAN_ADAPTER *)Context;
  if (Adapter == NULL || Value == NULL || Region >= T70_WWAN_MMIO_COUNT ||
      Offset > 0xffcU || (Offset & 3U) != 0U || Adapter->Mmio[Region] == NULL) {
    return 0;
  }
  *Value = READ_REGISTER_ULONG(
      (volatile ULONG *)((PUCHAR)Adapter->Mmio[Region] + Offset));
  return 1;
}

static int
WwDpmaifWrite32 (
  void *Context,
  uint8_t Region,
  uint32_t Offset,
  uint32_t Value
  )
{
  T70_WWAN_ADAPTER *Adapter = (T70_WWAN_ADAPTER *)Context;
  if (Adapter == NULL || Region >= T70_WWAN_MMIO_COUNT ||
      Offset > 0xffcU || (Offset & 3U) != 0U || Adapter->Mmio[Region] == NULL) {
    return 0;
  }
  WRITE_REGISTER_ULONG(
      (volatile ULONG *)((PUCHAR)Adapter->Mmio[Region] + Offset), Value);
  return 1;
}

/* PASSIVE_LEVEL poll pacing: 1 us per unsuccessful read, bounded by the
 * plan deadline far below the stock 1,600,000-iteration counters. */
static int
WwPollStep (
  void *Context
  )
{
  T70_WWAN_ADAPTER *Adapter = (T70_WWAN_ADAPTER *)Context;
  if (Adapter == NULL || KeQueryInterruptTime() >= Adapter->PollDeadline) {
    return 0;
  }
  KeStallExecutionProcessor(1U);
  return 1;
}

static T70_DPMAIF_HW_IO
WwDpmaifIo (
  T70_WWAN_ADAPTER *Adapter,
  BOOLEAN AllowPolling
  )
{
  T70_DPMAIF_HW_IO Io;
  Io.Context = Adapter;
  Io.Read32 = WwDpmaifRead32;
  Io.Write32 = WwDpmaifWrite32;
  Io.PollStep = AllowPolling ? WwPollStep : NULL;
  return Io;
}

static T70_DPMAIF_HW_EXEC_STATUS
WwApplyPlan (
  T70_WWAN_ADAPTER *Adapter,
  const T70_DPMAIF_HW_OP *Operations,
  size_t Count
  )
{
  T70_DPMAIF_HW_IO Io = WwDpmaifIo(Adapter, TRUE);
  if (Count == 0U) {
    return T70DpmaifHwExecSuccess;
  }
  Adapter->PollDeadline = KeQueryInterruptTime() + (ULONGLONG)T70_WWAN_PLAN_BUDGET;
  return T70DpmaifApplyQueueInitPlan(Operations, Count, &Io);
}

static NDIS_STATUS
WwInitializeBatPool (
  T70_WWAN_ADAPTER *Adapter,
  ULONG EntryCount,
  ULONG BufferBytes,
  UCHAR BufferType,
  T70_DPMAIF_WDM_COMMON_BUFFER_VECTOR *Buffers,
  T70_DPMAIF_BAT_CORE *Core,
  T70_DPMAIF_BAT_SLOT **Slots,
  PVOID DescriptorTable,
  ULONG DescriptorTableBytes
  )
{
  ULONG BufferCount;
  ULONG Index;
  SIZE_T SlotBytes;
  SIZE_T AddressBytes;
  uint64_t *Addresses = NULL;
  PVOID BufferVa;
  PHYSICAL_ADDRESS LogicalAddress;
  uint32_t PostedCount = 0U;
  T70_DPMAIF_RING_STATUS RingStatus;
  NTSTATUS Status;

  if (Adapter == NULL || Buffers == NULL || Core == NULL || Slots == NULL ||
      DescriptorTable == NULL || EntryCount < 2U || BufferBytes == 0U ||
      EntryCount > MAXULONG / sizeof(**Slots)) {
    return NDIS_STATUS_INVALID_DATA;
  }
  BufferCount = EntryCount - 1U;
  SlotBytes = (SIZE_T)EntryCount * sizeof(**Slots);
  AddressBytes = (SIZE_T)BufferCount * sizeof(*Addresses);
  *Slots = (T70_DPMAIF_BAT_SLOT *)NdisAllocateMemoryWithTagPriority(
      Adapter->NdisHandle, (UINT)SlotBytes, T70_WWAN_TAG, NormalPoolPriority);
  if (*Slots == NULL) {
    return NDIS_STATUS_RESOURCES;
  }
  NdisZeroMemory(*Slots, SlotBytes);
  Addresses = (uint64_t *)NdisAllocateMemoryWithTagPriority(
      Adapter->NdisHandle, (UINT)AddressBytes, T70_WWAN_TAG, NormalPoolPriority);
  if (Addresses == NULL) {
    return NDIS_STATUS_RESOURCES;
  }

  Status = T70DpmaifWdmAllocateCommonBufferVector(&Adapter->Dma,
      BufferCount, BufferBytes, T70_WWAN_BAT_BUFFER_ALIGNMENT, Buffers);
  if (!NT_SUCCESS(Status)) {
    goto Exit;
  }
  for (Index = 0U; Index < BufferCount; ++Index) {
    Status = T70DpmaifWdmGetCommonBufferVectorElement(Buffers, Index,
        &BufferVa, &LogicalAddress);
    if (!NT_SUCCESS(Status)) {
      goto Exit;
    }
    Addresses[Index] = (uint64_t)LogicalAddress.QuadPart;
  }
  /* dpmaif_alloc_rx_buf/dpmaif_alloc_rx_frag(bat_size_cnt - 1): one buffer
   * address per BAT entry, the last slot left empty. */
  RingStatus = T70DpmaifBatPostInitialBuffers(Core, *Slots, EntryCount,
      Addresses, BufferCount, BufferBytes, T70_WWAN_BAT_BUFFER_ALIGNMENT,
      (uint8_t *)DescriptorTable, DescriptorTableBytes, &PostedCount);
  if (RingStatus != T70DpmaifRingSuccess || PostedCount != BufferCount) {
    Status = STATUS_DEVICE_CONFIGURATION_ERROR;
    goto Exit;
  }
  Core->BufferType = BufferType;
  Status = STATUS_SUCCESS;

Exit:
  if (Addresses != NULL) {
    NdisFreeMemory(Addresses, 0U, 0U);
  }
  return (NDIS_STATUS)Status;
}

static NDIS_STATUS
WwInitializeRxBatPools (
  T70_WWAN_ADAPTER *Adapter
  )
{
  T70_DPMAIF_QUEUE_MEMORY_SIZES Sizes;
  NDIS_STATUS Status;

  if (Adapter == NULL ||
      T70DpmaifQueueMemorySizes(&gDpmaifQueueCounts, &Sizes) !=
          T70DpmaifRingSuccess ||
      !gDpmaifQueueCounts.FragmentEnabled) {
    return NDIS_STATUS_FAILURE;
  }
  Status = WwInitializeBatPool(Adapter, gDpmaifQueueCounts.RequestBatEntries,
      T70_WWAN_REQUEST_BAT_BUFFER_BYTES, T70_DPMAIF_BUFFER_TYPE_REQUEST,
      &Adapter->RequestBatBuffers,
      &Adapter->RequestBatCore, &Adapter->RequestBatSlots,
      Adapter->RequestBatMemory.VirtualAddress, Sizes.RequestBatBytes);
  if (Status != NDIS_STATUS_SUCCESS) {
    return Status;
  }
  Status = WwInitializeBatPool(Adapter, gDpmaifQueueCounts.FragmentBatEntries,
      T70_WWAN_FRAGMENT_BAT_BUFFER_BYTES, T70_DPMAIF_BUFFER_TYPE_FRAGMENT,
      &Adapter->FragmentBatBuffers,
      &Adapter->FragmentBatCore, &Adapter->FragmentBatSlots,
      Adapter->FragmentBatMemory.VirtualAddress, Sizes.FragmentBatBytes);
  return Status;
}

static NDIS_STATUS
WwInitializeQueueMemory (
  T70_WWAN_ADAPTER *Adapter
  )
{
  T70_DPMAIF_QUEUE_MEMORY_SIZES Sizes;
  T70_DPMAIF_QUEUE_ADDRESSES Addresses;
  NTSTATUS Status;
  ULONG Index;

  if (Adapter == NULL ||
      T70DpmaifQueueMemorySizes(&gDpmaifQueueCounts,&Sizes) !=
          T70DpmaifRingSuccess) {
    return NDIS_STATUS_FAILURE;
  }
  NdisZeroMemory(&Addresses,sizeof(Addresses));
  Status = T70DpmaifWdmAllocateCommonBuffer(&Adapter->Dma,
      Sizes.PitBytes,64U,FALSE,&Adapter->PitMemory);
  if (!NT_SUCCESS(Status)) return (NDIS_STATUS)Status;
  Status = T70DpmaifWdmAllocateCommonBuffer(&Adapter->Dma,
      Sizes.RequestBatBytes,64U,FALSE,&Adapter->RequestBatMemory);
  if (!NT_SUCCESS(Status)) return (NDIS_STATUS)Status;
  if (Sizes.FragmentBatBytes != 0U) {
    Status = T70DpmaifWdmAllocateCommonBuffer(&Adapter->Dma,
        Sizes.FragmentBatBytes,64U,FALSE,&Adapter->FragmentBatMemory);
    if (!NT_SUCCESS(Status)) return (NDIS_STATUS)Status;
  }
  for (Index=0U;Index<T70_DPMAIF_HW_TX_QUEUES;Index++) {
    Status = T70DpmaifWdmAllocateCommonBuffer(&Adapter->Dma,
        Sizes.TxDrbBytes[Index],64U,FALSE,&Adapter->TxDrbMemory[Index]);
    if (!NT_SUCCESS(Status)) return (NDIS_STATUS)Status;
    Addresses.TxDrbAddress[Index] =
        (uint64_t)Adapter->TxDrbMemory[Index].LogicalAddress.QuadPart;
  }

  Addresses.PitAddress =
      (uint64_t)Adapter->PitMemory.LogicalAddress.QuadPart;
  Addresses.RequestBatAddress =
      (uint64_t)Adapter->RequestBatMemory.LogicalAddress.QuadPart;
  if (Sizes.FragmentBatBytes != 0U) {
    Addresses.FragmentBatAddress =
        (uint64_t)Adapter->FragmentBatMemory.LogicalAddress.QuadPart;
  }
  if (T70DpmaifBuildQueueLayout(&gDpmaifQueueCounts,&Addresses,
          &Adapter->QueueLayout) != T70DpmaifRingSuccess) {
    return NDIS_STATUS_FAILURE;
  }

  T70WwZeroDeviceMemory((volatile uint8_t *)Adapter->PitMemory.VirtualAddress,
      Sizes.PitBytes);
  T70WwZeroDeviceMemory((volatile uint8_t *)Adapter->RequestBatMemory.VirtualAddress,
      Sizes.RequestBatBytes);
  if (Sizes.FragmentBatBytes != 0U) {
    T70WwZeroDeviceMemory((volatile uint8_t *)Adapter->FragmentBatMemory.VirtualAddress,
        Sizes.FragmentBatBytes);
  }
  for (Index=0U;Index<T70_DPMAIF_HW_TX_QUEUES;Index++) {
    T70WwZeroDeviceMemory((volatile uint8_t *)Adapter->TxDrbMemory[Index].VirtualAddress,
        Sizes.TxDrbBytes[Index]);
  }
  return NDIS_STATUS_SUCCESS;
}

/* Queue-start path (dpmaif_late_init + the buffer part of dpmaif_start), at
 * PASSIVE_LEVEL from MiniportInitializeEx, only after WwModemBooted and the
 * clock check passed. Allocates the v1 tables, posts both BAT pools and
 * builds the v1 startup plan. A failure leaves partial allocations to
 * WwReleaseAdapter. */
NDIS_STATUS WwPrepareQueueStart (T70_WWAN_ADAPTER *Adapter);

NDIS_STATUS
WwPrepareQueueStart (
  T70_WWAN_ADAPTER *Adapter
  )
{
  T70_DPMAIF_HW_OP Scratch[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t InterruptCount = 0U, RxCount = 0U;
  NDIS_STATUS Status;

  if (Adapter == NULL || Adapter->StartupPlanBuilt || !Adapter->ModemBooted) {
    return NDIS_STATUS_FAILURE;
  }
  Status = WwInitializeQueueMemory(Adapter);
  if (Status != NDIS_STATUS_SUCCESS) {
    return Status;
  }
  Status = WwInitializeRxBatPools(Adapter);
  if (Status != NDIS_STATUS_SUCCESS) {
    return Status;
  }
  Adapter->QueueLayout.Queues.RequestBatPostedEntries =
      Adapter->RequestBatCore.WriteIndex;
  Adapter->QueueLayout.Queues.FragmentBatPostedEntries =
      Adapter->FragmentBatCore.WriteIndex;
  if (T70DpmaifV1BuildStartupPlan(&Adapter->QueueLayout.Queues,
          Adapter->StartupPlan, T70_DPMAIF_HW_MAX_PLAN_OPS,
          &Adapter->StartupPlanCount) != T70DpmaifRingSuccess ||
      T70DpmaifV1BuildInterruptInitPlan(Scratch, T70_DPMAIF_HW_MAX_PLAN_OPS,
          &InterruptCount) != T70DpmaifRingSuccess ||
      T70DpmaifV1BuildRxInitPlan(&Adapter->QueueLayout.Queues, Scratch,
          T70_DPMAIF_HW_MAX_PLAN_OPS, &RxCount) != T70DpmaifRingSuccess ||
      InterruptCount + RxCount >= Adapter->StartupPlanCount) {
    return NDIS_STATUS_FAILURE;
  }
  Adapter->StartupArmIndex = InterruptCount + RxCount;
  Adapter->StartupPlanBuilt = TRUE;
  return NDIS_STATUS_SUCCESS;
}

/* dpmaif_start register part: interrupt and RX configuration first, then
 * the BAT counts/enables and TX DRB queues that arm the DMA engines. */
static NDIS_STATUS
WwStartDpmaif (
  T70_WWAN_ADAPTER *Adapter
  )
{
  T70_DPMAIF_HW_EXEC_STATUS Exec;

  if (!Adapter->StartupPlanBuilt || Adapter->HardwareTouched) {
    return NDIS_STATUS_FAILURE;
  }
  /* BAT/PIT/DRB tables are written before the block may read them. */
  KeMemoryBarrier();
  Adapter->HardwareTouched = TRUE;
  Exec = WwApplyPlan(Adapter, Adapter->StartupPlan, Adapter->StartupArmIndex);
  if (Exec == T70DpmaifHwExecSuccess) {
    Adapter->DmaArmed = TRUE;
    Exec = WwApplyPlan(Adapter, Adapter->StartupPlan + Adapter->StartupArmIndex,
        Adapter->StartupPlanCount - Adapter->StartupArmIndex);
  }
  if (Exec != T70DpmaifHwExecSuccess) {
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
        "MtkWwan: DPMAIF v1 start failed (%d, armed %u)\n",
        (int)Exec, (unsigned)Adapter->DmaArmed);
    return NDIS_STATUS_HARD_ERRORS;
  }
  Adapter->HardwareStarted = TRUE;
  return NDIS_STATUS_SUCCESS;
}

/* Quiesce before any DMA memory is released. Returns TRUE when the tables
 * and buffers may be freed. */
static BOOLEAN
WwStopDpmaif (
  T70_WWAN_ADAPTER *Adapter
  )
{
  T70_DPMAIF_HW_OP Ops[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;
  T70_DPMAIF_HW_IO Io = WwDpmaifIo(Adapter, FALSE);
  T70_DPMAIF_HW_EXEC_STATUS Exec;

  if (!Adapter->HardwareTouched || Adapter->DmaQuiesced) {
    return TRUE;
  }
  if (!Adapter->DmaArmed) {
    /* Only interrupt/RX configuration ran; no BAT or DRB queue enabled. */
    (VOID)T70DpmaifV1MaskAll(&Io);
    Adapter->DmaQuiesced = TRUE;
    return TRUE;
  }
  if (T70DpmaifV1BuildStopPlan(Ops, T70_DPMAIF_HW_MAX_PLAN_OPS, &Count) ==
      T70DpmaifRingSuccess) {
    Exec = WwApplyPlan(Adapter, Ops, Count);
    if (Exec == T70DpmaifHwExecSuccess) {
      Adapter->DmaQuiesced = TRUE;
      Adapter->HardwareStarted = FALSE;
      return TRUE;
    }
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
        "MtkWwan: DPMAIF stop did not reach idle (%d); DMA memory kept\n",
        (int)Exec);
  }
  return FALSE;
}

static VOID
WwRequestRemoval (
  T70_WWAN_ADAPTER *Adapter
  )
{
  /* NdisMRemoveMiniport is callable at DISPATCH_LEVEL; halt follows later. */
  if (InterlockedCompareExchange(&Adapter->RemoveRequested, 1, 0) == 0) {
    (VOID)NdisMRemoveMiniport(Adapter->NdisHandle);
  }
}

/* --- DPMAIF interrupt, GSIV 273 (SPI 241, level-high), through NDIS --- */
static BOOLEAN
WwDpmaifIsr (
  NDIS_HANDLE MiniportInterruptContext,
  PBOOLEAN QueueDefaultInterruptDpc,
  PULONG TargetProcessors
  )
{
  T70_WWAN_ADAPTER *Adapter = (T70_WWAN_ADAPTER *)MiniportInterruptContext;
  T70_DPMAIF_HW_IO Io = WwDpmaifIo(Adapter, FALSE);
  T70_DPMAIF_V1_ISR_RESULT Result;

  *QueueDefaultInterruptDpc = FALSE;
  *TargetProcessors = 0U;
  /* Exclusive level line: every assertion is ours. dpmaif_irq_cb acks and
   * masks the pending sources; the guard masks a line that stays empty. */
  if (T70DpmaifV1ServiceInterrupt(&Io, &Adapter->IrqState, &Result) !=
      T70DpmaifHwExecSuccess) {
    return TRUE;
  }
  InterlockedIncrement(&Adapter->InterruptCount);
  if (Result.TxDoneQueues != 0U) {
    InterlockedOr(&Adapter->HeldUl, (LONG)Result.TxDoneQueues);
    InterlockedOr(&Adapter->PendingTxDone, (LONG)Result.TxDoneQueues);
    *QueueDefaultInterruptDpc = TRUE;
  }
  if (Result.RxDone != 0U) {
    InterlockedOr(&Adapter->HeldDl, (LONG)T70_DPMAIF_V1_DL_QDONE_MASK);
    InterlockedExchange(&Adapter->PendingRxDone, 1);
    *QueueDefaultInterruptDpc = TRUE;
  }
  if ((Result.UlStatus & ~T70_DPMAIF_V1_UL_QDONE_MASK) != 0U ||
      (Result.DlStatus & ~T70_DPMAIF_V1_DL_QDONE_MASK) != 0U) {
    InterlockedIncrement(&Adapter->ErrorCount);
  }
  if (Result.Masked != 0U) {
    InterlockedExchange(&Adapter->Faulted, 1);
    InterlockedExchange(&Adapter->FaultPending, 1);
    *QueueDefaultInterruptDpc = TRUE;
  }
  return TRUE;
}

static VOID
WwDpmaifDpc (
  NDIS_HANDLE MiniportInterruptContext,
  PVOID MiniportDpcContext,
  PVOID ReceiveThrottleParameters,
  PVOID NdisReserved2
  )
{
  T70_WWAN_ADAPTER *Adapter = (T70_WWAN_ADAPTER *)MiniportInterruptContext;
  LONG TxDone;
  T70_DPMAIF_HW_IO Io;
  UNREFERENCED_PARAMETER(MiniportDpcContext);
  UNREFERENCED_PARAMETER(ReceiveThrottleParameters);
  UNREFERENCED_PARAMETER(NdisReserved2);

  if (InterlockedExchange(&Adapter->FaultPending, 0) != 0) {
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
        "MtkWwan: DPMAIF line asserted with nothing pending; sources masked, "
        "removing adapter\n");
    WwRequestRemoval(Adapter);
    return;
  }
  TxDone = InterlockedExchange(&Adapter->PendingTxDone, 0);
  if (TxDone != 0 && InterlockedCompareExchange(&Adapter->Faulted, 0, 0) == 0) {
    /* dpmaif_tx_done: no DRB has been submitted by this driver, so there is
     * nothing to release; re-arm the queue-done sources as stock does after
     * its release (drv1_dpmaif_unmask_ul_interrupt, a write-only clear). */
    InterlockedAnd(&Adapter->HeldUl, ~TxDone);
    Io = WwDpmaifIo(Adapter, FALSE);
    (VOID)T70DpmaifV1SetInterruptMask(&Io, (uint32_t)TxDone, 0U, 0);
  }
  if (InterlockedExchange(&Adapter->PendingRxDone, 0) != 0 &&
      InterlockedExchange(&Adapter->RxConsumerReported, 1) == 0) {
    /* Stock re-enables DL queue done after dpmaif_rx_data_collect; the v1
     * PIT consumer is not implemented, so the source stays masked. */
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_WARNING_LEVEL,
        "MtkWwan: DPMAIF RX done received; v1 PIT consumer missing, DL "
        "queue-done stays masked\n");
  }
}

static VOID
WwDpmaifDisableInterrupt (
  NDIS_HANDLE MiniportInterruptContext
  )
{
  T70_WWAN_ADAPTER *Adapter = (T70_WWAN_ADAPTER *)MiniportInterruptContext;
  T70_DPMAIF_HW_IO Io = WwDpmaifIo(Adapter, FALSE);
  (VOID)T70DpmaifV1SetInterruptMask(&Io, T70_DPMAIF_V1_UL_INTR_ENABLE,
      T70_DPMAIF_V1_DL_INTR_ENABLE, 1);
}

static VOID
WwDpmaifEnableInterrupt (
  NDIS_HANDLE MiniportInterruptContext
  )
{
  T70_WWAN_ADAPTER *Adapter = (T70_WWAN_ADAPTER *)MiniportInterruptContext;
  T70_DPMAIF_HW_IO Io = WwDpmaifIo(Adapter, FALSE);
  if (Adapter->IrqState.Faulted != 0U) {
    return;
  }
  (VOID)T70DpmaifV1SetInterruptMask(&Io,
      T70_DPMAIF_V1_UL_INTR_ENABLE & ~(uint32_t)Adapter->HeldUl,
      T70_DPMAIF_V1_DL_INTR_ENABLE & ~(uint32_t)Adapter->HeldDl, 0);
}

static NDIS_STATUS
WwRegisterDpmaifInterrupt (
  T70_WWAN_ADAPTER *Adapter
  )
{
  NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS Interrupt;
  NDIS_STATUS Status;

  NdisZeroMemory(&Interrupt, sizeof(Interrupt));
  Interrupt.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_INTERRUPT;
  Interrupt.Header.Revision = NDIS_MINIPORT_INTERRUPT_REVISION_1;
  Interrupt.Header.Size = NDIS_SIZEOF_MINIPORT_INTERRUPT_CHARACTERISTICS_REVISION_1;
  Interrupt.InterruptHandler = WwDpmaifIsr;
  Interrupt.InterruptDpcHandler = WwDpmaifDpc;
  Interrupt.DisableInterruptHandler = WwDpmaifDisableInterrupt;
  Interrupt.EnableInterruptHandler = WwDpmaifEnableInterrupt;
  Interrupt.MsiSupported = FALSE;
  /* dpmaif_enable_irq happens after dpmaif_start in stock; same here. */
  Status = NdisMRegisterInterruptEx(Adapter->NdisHandle, Adapter, &Interrupt,
      &Adapter->InterruptHandle);
  if (Status != NDIS_STATUS_SUCCESS) {
    Adapter->InterruptHandle = NULL;
    return Status;
  }
  if (Interrupt.InterruptType != NDIS_CONNECT_LINE_BASED) {
    NdisMDeregisterInterruptEx(Adapter->InterruptHandle);
    Adapter->InterruptHandle = NULL;
    return NDIS_STATUS_RESOURCE_CONFLICT;
  }
  return NDIS_STATUS_SUCCESS;
}

/* --- HANA6798 CCIF: GSIV 258 = md_ccif_isr, GSIV 259 = md_cd_ccif_isr --- */
static int
WwCcifRead32 (
  void *Context,
  uint32_t Offset,
  uint32_t *Value
  )
{
  T70_WWAN_ADAPTER *Adapter = (T70_WWAN_ADAPTER *)Context;
  if (Adapter == NULL || Value == NULL || Adapter->CcifAp == NULL ||
      Offset > 0xffcU || (Offset & 3U) != 0U) {
    return -1;
  }
  *Value = READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Adapter->CcifAp + Offset));
  return 0;
}

static int
WwCcifWrite32 (
  void *Context,
  uint32_t Offset,
  uint32_t Value
  )
{
  T70_WWAN_ADAPTER *Adapter = (T70_WWAN_ADAPTER *)Context;
  if (Adapter == NULL || Adapter->CcifAp == NULL ||
      Offset > 0xffcU || (Offset & 3U) != 0U) {
    return -1;
  }
  WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Adapter->CcifAp + Offset), Value);
  return 0;
}

static BOOLEAN
WwCcifIsr (
  PKINTERRUPT Interrupt,
  PVOID ServiceContext
  )
{
  T70_WWAN_CCIF_LINE *Line = (T70_WWAN_CCIF_LINE *)ServiceContext;
  T70_WWAN_ADAPTER *Adapter = Line->Adapter;
  T70_CCCI_CCIF_IO Io;
  T70_CCCI_CCIF_LINE_RESULT Result;
  UNREFERENCED_PARAMETER(Interrupt);

  Io.Context = Adapter;
  Io.Read32 = WwCcifRead32;
  Io.Write32 = WwCcifWrite32;
  if (T70CcciCcifServiceLine(&Io, Line->Kind, &Line->State, &Result) !=
      T70CcciCcifSuccess) {
    return TRUE;
  }
  InterlockedIncrement(&Line->Count);
  if (Result.ReceivedChannels != 0U) {
    /* Channel events are kept for the CCCI control path (not implemented);
     * stock hands them to its ring-buffer work or md_fsm_exp_info. */
    InterlockedOr(&Adapter->CcifChannels, (LONG)Result.ReceivedChannels);
  }
  if (Result.Masked != 0U) {
    InterlockedExchange(&Adapter->FaultPending, 1);
    KeInsertQueueDpc(&Adapter->CcifDpc, NULL, NULL);
  }
  return TRUE;
}

static VOID
WwCcifDpc (
  PKDPC Dpc,
  PVOID DeferredContext,
  PVOID SystemArgument1,
  PVOID SystemArgument2
  )
{
  T70_WWAN_ADAPTER *Adapter = (T70_WWAN_ADAPTER *)DeferredContext;
  UNREFERENCED_PARAMETER(Dpc);
  UNREFERENCED_PARAMETER(SystemArgument1);
  UNREFERENCED_PARAMETER(SystemArgument2);
  if (InterlockedExchange(&Adapter->FaultPending, 0) != 0) {
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
        "MtkWwan: CCIF line asserted with RCHNUM empty; line masked, "
        "removing adapter\n");
    WwRequestRemoval(Adapter);
  }
}

static NDIS_STATUS
WwReadCcifResources (
  T70_WWAN_ADAPTER *Adapter,
  PNDIS_RESOURCE_LIST Raw,
  PCM_RESOURCE_LIST Translated
  )
{
  T70_CCCI_CCIF_RESOURCE Resources[T70_WWAN_CCIF_RESOURCES];
  PCM_PARTIAL_RESOURCE_LIST TranslatedPartial;
  BOOLEAN ApSeen = FALSE;
  BOOLEAN LineSeen[T70_WWAN_CCIF_LINES] = {FALSE, FALSE};
  ULONG Index;

  if (Raw == NULL || Translated == NULL || Translated->Count != 1U ||
      Raw->Count != T70_WWAN_CCIF_RESOURCES) {
    return NDIS_STATUS_FAILURE;
  }
  TranslatedPartial = &Translated->List[0].PartialResourceList;
  if (TranslatedPartial->Count != Raw->Count) {
    return NDIS_STATUS_FAILURE;
  }
  RtlZeroMemory(Resources, sizeof(Resources));
  for (Index = 0U; Index < Raw->Count; ++Index) {
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *R = &Raw->PartialDescriptors[Index];
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *T =
        &TranslatedPartial->PartialDescriptors[Index];

    if (R->Type != T->Type || R->ShareDisposition != T->ShareDisposition) {
      return NDIS_STATUS_FAILURE;
    }
    Resources[Index].Shared = (uint8_t)(R->ShareDisposition !=
        CmResourceShareDeviceExclusive);
    if (R->Type == CmResourceTypeMemory) {
      if (R->u.Memory.Length != T->u.Memory.Length) {
        return NDIS_STATUS_FAILURE;
      }
      Resources[Index].Type = T70CcciCcifResourceMemory;
      Resources[Index].Start = (uint64_t)R->u.Memory.Start.QuadPart;
      Resources[Index].Length = R->u.Memory.Length;
      if (Resources[Index].Start == UINT64_C(0x10209000)) {
        Adapter->CcifApPhysical = T->u.Memory.Start;
        ApSeen = TRUE;
      }
    } else if (R->Type == CmResourceTypeInterrupt) {
      Resources[Index].Type = T70CcciCcifResourceInterrupt;
      Resources[Index].Start = R->u.Interrupt.Vector;
      Resources[Index].LevelTriggered = (uint8_t)(
          (R->Flags & CM_RESOURCE_INTERRUPT_LATCHED) == 0U);
      Resources[Index].ActiveHigh = 1U;
      if (R->u.Interrupt.Vector == 258U || R->u.Interrupt.Vector == 259U) {
        ULONG Line = R->u.Interrupt.Vector - 258U;
        if (LineSeen[Line] || (T->Flags & CM_RESOURCE_INTERRUPT_LATCHED) != 0U) {
          return NDIS_STATUS_FAILURE;
        }
        Adapter->CcifLine[Line].Translated = *T;
        LineSeen[Line] = TRUE;
      }
    } else {
      return NDIS_STATUS_FAILURE;
    }
  }
  if (T70CcciCcifMapResources(Resources, T70_WWAN_CCIF_RESOURCES,
          &Adapter->CcifResources) != T70CcciCcifResourceSuccess ||
      !ApSeen || !LineSeen[0] || !LineSeen[1] ||
      Adapter->CcifApPhysical.QuadPart <= 0) {
    return NDIS_STATUS_FAILURE;
  }
  return NDIS_STATUS_SUCCESS;
}

/* The HANA6798 _CRS has no handoff resource; read the same UEFI record
 * read-only, as MtkUsb does for its handoff. */
static VOID
WwReadModemHandoff (
  T70_WWAN_ADAPTER *Adapter
  )
{
  PHYSICAL_ADDRESS Address;
  PVOID Va;

  Address.QuadPart = (LONGLONG)T70_CCCI_MEMORY_HANDOFF_ADDRESS;
  Va = MmMapIoSpaceEx(Address, T70_CCCI_MEMORY_HANDOFF_BYTES,
      PAGE_READONLY | PAGE_NOCACHE);
  if (Va == NULL) {
    Adapter->ModemMemoryValid = FALSE;
    return;
  }
  T70WwCopyFromDeviceMemory(&Adapter->ModemMemory, (const volatile uint8_t *)Va,
      sizeof(Adapter->ModemMemory));
  MmUnmapIoSpace(Va, T70_CCCI_MEMORY_HANDOFF_BYTES);
  Adapter->ModemMemoryValid =
      (BOOLEAN)T70CcciMemoryHandoffIsValid(&Adapter->ModemMemory);
}

static VOID
WwDisconnectCcif (
  T70_WWAN_ADAPTER *Adapter
  )
{
  IO_DISCONNECT_INTERRUPT_PARAMETERS Disconnect;
  ULONG Index;
  BOOLEAN Connected = FALSE;

  for (Index = 0U; Index < T70_WWAN_CCIF_LINES; ++Index) {
    if (Adapter->CcifLine[Index].Interrupt != NULL) {
      RtlZeroMemory(&Disconnect, sizeof(Disconnect));
      Disconnect.Version = CONNECT_FULLY_SPECIFIED;
      Disconnect.ConnectionContext.InterruptObject =
          Adapter->CcifLine[Index].Interrupt;
      IoDisconnectInterruptEx(&Disconnect);
      Adapter->CcifLine[Index].Interrupt = NULL;
      Connected = TRUE;
    }
  }
  if (Connected) {
    KeFlushQueuedDpcs();
  }
}

static NDIS_STATUS
WwConnectCcif (
  T70_WWAN_ADAPTER *Adapter
  )
{
  IO_CONNECT_INTERRUPT_PARAMETERS Connect;
  KIRQL SynchronizeIrql = 0;
  ULONG Index;
  NTSTATUS Status;

  for (Index = 0U; Index < T70_WWAN_CCIF_LINES; ++Index) {
    KIRQL Irql = (KIRQL)Adapter->CcifLine[Index].Translated.u.Interrupt.Level;
    if (Irql > SynchronizeIrql) SynchronizeIrql = Irql;
  }
  KeInitializeSpinLock(&Adapter->CcifInterruptLock);
  KeInitializeDpc(&Adapter->CcifDpc, WwCcifDpc, Adapter);
  for (Index = 0U; Index < T70_WWAN_CCIF_LINES; ++Index) {
    T70_WWAN_CCIF_LINE *Line = &Adapter->CcifLine[Index];
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *T = &Line->Translated;

    Line->Adapter = Adapter;
    Line->Kind = Index == 0U ? T70CcciCcifDataInterrupt :
        T70CcciCcifExceptionInterrupt;
    RtlZeroMemory(&Connect, sizeof(Connect));
    Connect.Version = CONNECT_FULLY_SPECIFIED;
    Connect.FullySpecified.PhysicalDeviceObject = Adapter->Pdo;
    Connect.FullySpecified.InterruptObject = &Line->Interrupt;
    Connect.FullySpecified.ServiceRoutine = WwCcifIsr;
    Connect.FullySpecified.ServiceContext = Line;
    /* One lock for both lines: the two ISRs share RCHNUM/ACK. */
    Connect.FullySpecified.SpinLock = &Adapter->CcifInterruptLock;
    Connect.FullySpecified.SynchronizeIrql = SynchronizeIrql;
    Connect.FullySpecified.FloatingSave = FALSE;
    Connect.FullySpecified.ShareVector =
        (BOOLEAN)(T->ShareDisposition == CmResourceShareShared);
    Connect.FullySpecified.Vector = T->u.Interrupt.Vector;
    Connect.FullySpecified.Irql = (KIRQL)T->u.Interrupt.Level;
    Connect.FullySpecified.InterruptMode = LevelSensitive;
    Connect.FullySpecified.ProcessorEnableMask = T->u.Interrupt.Affinity;
#if defined(NT_PROCESSOR_GROUPS)
    Connect.FullySpecified.Group = T->u.Interrupt.Group;
#else
    Connect.FullySpecified.Group = 0U;
#endif
    Status = IoConnectInterruptEx(&Connect);
    if (!NT_SUCCESS(Status)) {
      Line->Interrupt = NULL;
      WwDisconnectCcif(Adapter);
      return (NDIS_STATUS)Status;
    }
  }
  return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS
WwInitializeCcif (
  T70_WWAN_ADAPTER *Adapter,
  PNDIS_RESOURCE_LIST Raw,
  PCM_RESOURCE_LIST Translated
  )
{
  static const ULONG InfraOffsets[1] = {T70_CCCI_CCIF_INFRA_CG1_STA};
  ULONG Infra[1] = {0U};
  NDIS_STATUS Status;

  Status = WwReadCcifResources(Adapter, Raw, Translated);
  if (Status != NDIS_STATUS_SUCCESS) {
    return Status;
  }
  WwReadModemHandoff(Adapter);
  Adapter->ModemBooted = WwModemBooted(&Adapter->ModemMemory,
      Adapter->ModemMemoryValid);
  if (!Adapter->ModemBooted) {
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_WARNING_LEVEL,
        "MtkWwan: MD1 not reported booted; CCIF stays down\n");
    return NDIS_STATUS_SUCCESS;
  }
  /* ccif_set_clk_on enables CCIF_AP/CCIF_MD (and CCIF1/4/5) in stock and
   * gates every access on it; here the two block gates must already be on. */
  if (!NT_SUCCESS(WwReadSocRegisters(T70_WWAN_INFRACFG_AO_BASE,
          InfraOffsets, Infra, RTL_NUMBER_OF(Infra)))) {
    return NDIS_STATUS_RESOURCES;
  }
  if (!T70CcciCcifClocksReady(Infra[0])) {
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
        "MtkWwan: CCIF clocks off (INFRA CG1_STA %08lx); CCIF untouched\n",
        Infra[0]);
    return NDIS_STATUS_ADAPTER_NOT_READY;
  }
  Status = NdisMMapIoSpace(&Adapter->CcifAp, Adapter->NdisHandle,
      Adapter->CcifApPhysical, T70_WWAN_SOC_PAGE_BYTES);
  if (Status != NDIS_STATUS_SUCCESS) {
    Adapter->CcifAp = NULL;
    return Status;
  }
  return WwConnectCcif(Adapter);
}

static NDIS_STATUS
WwInitializeDpmaif (
  T70_WWAN_ADAPTER *Adapter,
  PNDIS_RESOURCE_LIST Raw,
  PCM_RESOURCE_LIST Translated
  )
{
  NDIS_STATUS Status;

  Status = WwMapResources(Adapter, Raw, Translated);
  if (Status != NDIS_STATUS_SUCCESS) {
    return Status;
  }
  Adapter->ModemBooted = WwModemBooted(&Adapter->ModemMemory,
      Adapter->ModemMemoryValid);
  if (!Adapter->ModemBooted) {
    /* No DPMAIF register, DMA or interrupt use without a booted modem. */
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_WARNING_LEVEL,
        "MtkWwan: MD1 not reported booted; DPMAIF stays down\n");
    return NDIS_STATUS_SUCCESS;
  }
  Status = WwCheckDpmaifClock(Adapter);
  if (Status != NDIS_STATUS_SUCCESS) {
    return Status;
  }
  Status = (NDIS_STATUS)T70DpmaifWdmDmaInitialize(&Adapter->Dma, Adapter->Pdo,
      T70_WWAN_MAX_IP_PACKET);
  if (Status != NDIS_STATUS_SUCCESS) {
    return Status;
  }
  Status = WwPrepareQueueStart(Adapter);
  if (Status != NDIS_STATUS_SUCCESS) {
    return Status;
  }
  Status = WwStartDpmaif(Adapter);
  if (Status != NDIS_STATUS_SUCCESS) {
    return Status;
  }
  return WwRegisterDpmaifInterrupt(Adapter);
}

static VOID
WwReleaseAdapter (
  T70_WWAN_ADAPTER *Adapter
  )
{
  NTSTATUS DmaStatus;
  T70_DPMAIF_WDM_COMMON_BUFFER_VECTOR *Vectors[2];
  T70_DPMAIF_COMMON_BUFFER *Buffers[3U + T70_DPMAIF_HW_TX_QUEUES];
  BOOLEAN Failed = FALSE;
  ULONG Index;
  if (Adapter == NULL) return;

  /* Interrupts first: no ISR or DPC may run while the block is stopped. */
  if (Adapter->InterruptHandle != NULL) {
    NdisMDeregisterInterruptEx(Adapter->InterruptHandle);
    Adapter->InterruptHandle = NULL;
  }
  WwDisconnectCcif(Adapter);
  if (!WwStopDpmaif(Adapter)) {
    /* The block may still own these buffers: keep them and the mappings. */
    return;
  }

  Vectors[0] = &Adapter->RequestBatBuffers;
  Vectors[1] = &Adapter->FragmentBatBuffers;
  for (Index = 0U; Index < RTL_NUMBER_OF(Vectors); ++Index) {
    if (Vectors[Index]->Owner != NULL) {
      DmaStatus = T70DpmaifWdmFreeCommonBufferVector(&Adapter->Dma,
          Vectors[Index]);
      if (!NT_SUCCESS(DmaStatus)) {
        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
            "MtkWwan: unable to release DPMAIF RX buffer vector %lu: %08lx\n",
            Index, DmaStatus);
        Failed = TRUE;
      }
    }
  }
  // Vector buffers refer to these slot records until the vector is released.
  if (Adapter->RequestBatBuffers.Owner == NULL && Adapter->RequestBatSlots != NULL) {
    NdisFreeMemory(Adapter->RequestBatSlots, 0U, 0U);
    Adapter->RequestBatSlots = NULL;
  }
  if (Adapter->FragmentBatBuffers.Owner == NULL && Adapter->FragmentBatSlots != NULL) {
    NdisFreeMemory(Adapter->FragmentBatSlots, 0U, 0U);
    Adapter->FragmentBatSlots = NULL;
  }
  Buffers[0] = &Adapter->PitMemory;
  Buffers[1] = &Adapter->RequestBatMemory;
  Buffers[2] = &Adapter->FragmentBatMemory;
  for (Index = 0U; Index < T70_DPMAIF_HW_TX_QUEUES; ++Index)
    Buffers[3U + Index] = &Adapter->TxDrbMemory[Index];
  for (Index = 0U; Index < RTL_NUMBER_OF(Buffers); ++Index) {
    if (Buffers[Index]->Owner != NULL) {
      DmaStatus = T70DpmaifWdmFreeCommonBuffer(&Adapter->Dma,Buffers[Index]);
      if (!NT_SUCCESS(DmaStatus)) {
        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
            "MtkWwan: unable to release DPMAIF table buffer %lu: %08lx\n",
            Index, DmaStatus);
        Failed = TRUE;
      }
    }
  }
  if (Adapter->Dma.Ready) {
    DmaStatus = T70DpmaifWdmDmaRelease(&Adapter->Dma);
    if (!NT_SUCCESS(DmaStatus)) {
      DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
          "MtkWwan: DMA objects remain during adapter teardown: %08lx\n",
          DmaStatus);
      Failed = TRUE;
    }
  }
  if (Failed) return;
  WwUnmapResources(Adapter);
  if (Adapter->LockReady) {
    NdisFreeSpinLock(&Adapter->OidLock);
    Adapter->LockReady = FALSE;
  }
  NdisFreeMemory(Adapter, 0U, 0U);
}

static NDIS_STATUS
WwSetAttributes (
  T70_WWAN_ADAPTER *Adapter,
  NDIS_HANDLE NdisMiniportHandle
  )
{
  NDIS_MINIPORT_ADAPTER_ATTRIBUTES Attributes;
  NDIS_STATUS Status;

  NdisZeroMemory(&Attributes, sizeof(Attributes));
  Attributes.RegistrationAttributes.Header.Type =
      NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;
  Attributes.RegistrationAttributes.Header.Revision =
      NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1;
  Attributes.RegistrationAttributes.Header.Size =
      NDIS_SIZEOF_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1;
  Attributes.RegistrationAttributes.MiniportAdapterContext = Adapter;
  Attributes.RegistrationAttributes.AttributeFlags =
      NDIS_MINIPORT_ATTRIBUTES_HARDWARE_DEVICE |
      NDIS_MINIPORT_ATTRIBUTES_NDIS_WDM |
      NDIS_MINIPORT_ATTRIBUTES_BUS_MASTER;
  Attributes.RegistrationAttributes.CheckForHangTimeInSeconds = 0U;
  Attributes.RegistrationAttributes.InterfaceType = NdisInterfaceInternal;
  Status = NdisMSetMiniportAttributes(NdisMiniportHandle, &Attributes);
  if (Status != NDIS_STATUS_SUCCESS) {
    return Status;
  }

  NdisZeroMemory(&Attributes, sizeof(Attributes));
  Attributes.GeneralAttributes.Header.Type =
      NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES;
  Attributes.GeneralAttributes.Header.Revision =
      NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2;
  Attributes.GeneralAttributes.Header.Size =
      NDIS_SIZEOF_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2;
  Attributes.GeneralAttributes.MediaType = NdisMediumWirelessWan;
  Attributes.GeneralAttributes.PhysicalMediumType = NdisPhysicalMediumWirelessWan;
  Attributes.GeneralAttributes.MtuSize = T70_WWAN_MTU;
  Attributes.GeneralAttributes.MaxXmitLinkSpeed = 0U;
  Attributes.GeneralAttributes.XmitLinkSpeed = 0U;
  Attributes.GeneralAttributes.MaxRcvLinkSpeed = 0U;
  Attributes.GeneralAttributes.RcvLinkSpeed = 0U;
  Attributes.GeneralAttributes.MediaConnectState = MediaConnectStateDisconnected;
  Attributes.GeneralAttributes.MediaDuplexState = MediaDuplexStateUnknown;
  Attributes.GeneralAttributes.LookaheadSize = 0U;
  Attributes.GeneralAttributes.MacOptions = NDIS_MAC_OPTION_NO_LOOPBACK;
  Attributes.GeneralAttributes.SupportedPacketFilters = T70_WWAN_PACKET_FILTER_SUPPORTED;
  Attributes.GeneralAttributes.MaxMulticastListSize = 0U;
  Attributes.GeneralAttributes.MacAddressLength = 0U;
  Attributes.GeneralAttributes.AccessType = NET_IF_ACCESS_POINT_TO_POINT;
  Attributes.GeneralAttributes.DirectionType = NET_IF_DIRECTION_SENDRECEIVE;
  Attributes.GeneralAttributes.ConnectionType = NET_IF_CONNECTION_DEDICATED;
  Attributes.GeneralAttributes.IfType = IF_TYPE_WWANPP;
  Attributes.GeneralAttributes.IfConnectorPresent = FALSE;
  Attributes.GeneralAttributes.SupportedStatistics = 0U;
  Attributes.GeneralAttributes.SupportedOidList = (PNDIS_OID)gSupportedOids;
  Attributes.GeneralAttributes.SupportedOidListLength = sizeof(gSupportedOids);
  return NdisMSetMiniportAttributes(NdisMiniportHandle, &Attributes);
}

static NDIS_STATUS
WwInitialize (
  NDIS_HANDLE NdisMiniportHandle,
  NDIS_HANDLE MiniportDriverContext,
  PNDIS_MINIPORT_INIT_PARAMETERS InitParameters
  )
{
  T70_WWAN_ADAPTER *Adapter = NULL;
  PDEVICE_OBJECT Pdo = NULL;
  PCM_RESOURCE_LIST RawResources = NULL;
  PCM_RESOURCE_LIST Translated = NULL;
  PNDIS_RESOURCE_LIST RawPartial;
  NDIS_STATUS Status;
  UNREFERENCED_PARAMETER(MiniportDriverContext);

  if (InitParameters == NULL || InitParameters->AllocatedResources == NULL) {
    return NDIS_STATUS_FAILURE;
  }
  Adapter = (T70_WWAN_ADAPTER *)NdisAllocateMemoryWithTagPriority(
      NdisMiniportHandle, sizeof(*Adapter), T70_WWAN_TAG, NormalPoolPriority);
  if (Adapter == NULL) {
    return NDIS_STATUS_RESOURCES;
  }
  NdisZeroMemory(Adapter, sizeof(*Adapter));
  Adapter->NdisHandle = NdisMiniportHandle;
  NdisAllocateSpinLock(&Adapter->OidLock);
  Adapter->LockReady = TRUE;
  Adapter->Lookahead = 0U;

  /* Registration and general attributes come first, as before. */
  Status = WwSetAttributes(Adapter, NdisMiniportHandle);
  if (Status != NDIS_STATUS_SUCCESS) {
    WwReleaseAdapter(Adapter);
    return Status;
  }
  NdisMGetDeviceProperty(NdisMiniportHandle, &Pdo, NULL, NULL,
      &RawResources, &Translated);
  if (Pdo == NULL || RawResources == NULL || Translated == NULL ||
      RawResources->Count != 1U || RawResources->List[0].PartialResourceList.Count == 0U) {
    WwReleaseAdapter(Adapter);
    return NDIS_STATUS_FAILURE;
  }
  Adapter->Pdo = Pdo;
  RawPartial = (PNDIS_RESOURCE_LIST)&RawResources->List[0].PartialResourceList;
  /* HANA6797 DPM0 has six resources; HANA6798 CCF0 has four. */
  if (RawPartial->Count == T70_WWAN_DMA_INTERRUPT_RESOURCES) {
    Adapter->Role = T70WwRoleDpmaif;
    Status = WwInitializeDpmaif(Adapter, RawPartial, Translated);
  } else if (RawPartial->Count == T70_WWAN_CCIF_RESOURCES) {
    Adapter->Role = T70WwRoleCcif;
    Status = WwInitializeCcif(Adapter, RawPartial, Translated);
  } else {
    WwReleaseAdapter(Adapter);
    return NDIS_STATUS_FAILURE;
  }
  if (Status != NDIS_STATUS_SUCCESS) {
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
        "MtkWwan: %s initialization failed: %08lx\n",
        Adapter->Role == T70WwRoleDpmaif ? "DPMAIF" : "CCIF", (ULONG)Status);
    WwReleaseAdapter(Adapter);
    /* Any failure is a clean start failure (Code 10), never a bugcheck. */
    return Status == NDIS_STATUS_RESOURCES ? Status : NDIS_STATUS_FAILURE;
  }
  return NDIS_STATUS_SUCCESS;
}

static VOID
WwHalt (
  NDIS_HANDLE MiniportAdapterContext,
  NDIS_HALT_ACTION HaltAction
  )
{
  UNREFERENCED_PARAMETER(HaltAction);
  WwReleaseAdapter((T70_WWAN_ADAPTER *)MiniportAdapterContext);
}

static NDIS_STATUS
WwPause (
  NDIS_HANDLE MiniportAdapterContext,
  PNDIS_MINIPORT_PAUSE_PARAMETERS PauseParameters
  )
{
  T70_WWAN_ADAPTER *Adapter = (T70_WWAN_ADAPTER *)MiniportAdapterContext;
  UNREFERENCED_PARAMETER(PauseParameters);
  NdisAcquireSpinLock(&Adapter->OidLock);
  Adapter->Running = FALSE;
  NdisReleaseSpinLock(&Adapter->OidLock);
  return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS
WwRestart (
  NDIS_HANDLE MiniportAdapterContext,
  PNDIS_MINIPORT_RESTART_PARAMETERS RestartParameters
  )
{
  T70_WWAN_ADAPTER *Adapter = (T70_WWAN_ADAPTER *)MiniportAdapterContext;
  UNREFERENCED_PARAMETER(RestartParameters);
  NdisAcquireSpinLock(&Adapter->OidLock);
  Adapter->Running = TRUE;
  NdisReleaseSpinLock(&Adapter->OidLock);
  return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS
WwCopyQuery (
  PNDIS_OID_REQUEST OidRequest,
  const VOID *Value,
  ULONG ValueBytes
  )
{
  if (OidRequest->DATA.QUERY_INFORMATION.InformationBuffer == NULL ||
      OidRequest->DATA.QUERY_INFORMATION.InformationBufferLength < ValueBytes) {
    OidRequest->DATA.QUERY_INFORMATION.BytesNeeded = ValueBytes;
    return NDIS_STATUS_BUFFER_TOO_SHORT;
  }
  RtlCopyMemory(OidRequest->DATA.QUERY_INFORMATION.InformationBuffer,
      Value, ValueBytes);
  OidRequest->DATA.QUERY_INFORMATION.BytesWritten = ValueBytes;
  return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS
WwQueryOid (
  T70_WWAN_ADAPTER *Adapter,
  PNDIS_OID_REQUEST OidRequest,
  NDIS_OID Oid
  )
{
  ULONG UlongValue = 0U;
  USHORT UshortValue;
  NDIS_MEDIUM Medium = NdisMediumWirelessWan;
  NDIS_PHYSICAL_MEDIUM PhysicalMedium = NdisPhysicalMediumWirelessWan;
  NDIS_HARDWARE_STATUS HardwareStatus = NdisHardwareStatusNotReady;
  NDIS_MEDIA_STATE MediaState = NdisMediaStateDisconnected;
  UCHAR Vendor[sizeof(gVendorDescription)];

  switch (Oid) {
  case OID_GEN_SUPPORTED_LIST:
    return WwCopyQuery(OidRequest, gSupportedOids, sizeof(gSupportedOids));
  case OID_GEN_HARDWARE_STATUS:
    return WwCopyQuery(OidRequest, &HardwareStatus, sizeof(HardwareStatus));
  case OID_GEN_MEDIA_SUPPORTED:
  case OID_GEN_MEDIA_IN_USE:
    return WwCopyQuery(OidRequest, &Medium, sizeof(Medium));
  case OID_GEN_MAXIMUM_LOOKAHEAD:
  case OID_GEN_MAXIMUM_FRAME_SIZE:
    UlongValue = (Oid == OID_GEN_MAXIMUM_FRAME_SIZE) ? T70_WWAN_MTU : 0U;
    return WwCopyQuery(OidRequest, &UlongValue, sizeof(UlongValue));
  case OID_GEN_LINK_SPEED:
  case OID_GEN_TRANSMIT_BUFFER_SPACE:
  case OID_GEN_RECEIVE_BUFFER_SPACE:
  case OID_GEN_TRANSMIT_BLOCK_SIZE:
  case OID_GEN_RECEIVE_BLOCK_SIZE:
  case OID_GEN_VENDOR_ID:
    return WwCopyQuery(OidRequest, &UlongValue, sizeof(UlongValue));
  case OID_GEN_VENDOR_DESCRIPTION:
    RtlCopyMemory(Vendor, gVendorDescription, sizeof(Vendor));
    return WwCopyQuery(OidRequest, Vendor, sizeof(Vendor));
  case OID_GEN_CURRENT_PACKET_FILTER:
    NdisAcquireSpinLock(&Adapter->OidLock);
    UlongValue = Adapter->PacketFilter;
    NdisReleaseSpinLock(&Adapter->OidLock);
    return WwCopyQuery(OidRequest, &UlongValue, sizeof(UlongValue));
  case OID_GEN_CURRENT_LOOKAHEAD:
    NdisAcquireSpinLock(&Adapter->OidLock);
    UlongValue = Adapter->Lookahead;
    NdisReleaseSpinLock(&Adapter->OidLock);
    return WwCopyQuery(OidRequest, &UlongValue, sizeof(UlongValue));
  case OID_GEN_MAXIMUM_TOTAL_SIZE:
    UlongValue = T70_WWAN_MTU;
    return WwCopyQuery(OidRequest, &UlongValue, sizeof(UlongValue));
  case OID_GEN_MAC_OPTIONS:
    UlongValue = NDIS_MAC_OPTION_NO_LOOPBACK;
    return WwCopyQuery(OidRequest, &UlongValue, sizeof(UlongValue));
  case OID_GEN_MEDIA_CONNECT_STATUS:
    return WwCopyQuery(OidRequest, &MediaState, sizeof(MediaState));
  case OID_GEN_PHYSICAL_MEDIUM:
    return WwCopyQuery(OidRequest, &PhysicalMedium, sizeof(PhysicalMedium));
  case OID_GEN_DRIVER_VERSION:
    UshortValue = (USHORT)((NDIS_MINIPORT_MAJOR_VERSION << 8) |
        NDIS_MINIPORT_MINOR_VERSION);
    return WwCopyQuery(OidRequest, &UshortValue, sizeof(UshortValue));
  case OID_WWAN_DRIVER_CAPS:
    /* The driver model is not implemented end-to-end. Do not qualify this
     * adapter for the MB Service until its control and packet paths exist. */
    return NDIS_STATUS_NOT_SUPPORTED;
  case OID_WWAN_DEVICE_CAPS:
    /* Do not claim device capabilities until the CCCI control path can read
     * them from the modem. The MB service will ignore this adapter for now. */
    return NDIS_STATUS_NOT_SUPPORTED;
  default:
    return NDIS_STATUS_NOT_SUPPORTED;
  }
}

static NDIS_STATUS
WwSetOid (
  T70_WWAN_ADAPTER *Adapter,
  PNDIS_OID_REQUEST OidRequest,
  NDIS_OID Oid
  )
{
  ULONG Value;
  uint32_t PacketFilter;
  if (Oid != OID_GEN_CURRENT_PACKET_FILTER &&
      Oid != OID_GEN_CURRENT_LOOKAHEAD) {
    return NDIS_STATUS_NOT_SUPPORTED;
  }
  if (OidRequest->DATA.SET_INFORMATION.InformationBuffer == NULL ||
      OidRequest->DATA.SET_INFORMATION.InformationBufferLength < sizeof(Value)) {
    OidRequest->DATA.SET_INFORMATION.BytesNeeded = sizeof(Value);
    return NDIS_STATUS_INVALID_LENGTH;
  }
  RtlCopyMemory(&Value, OidRequest->DATA.SET_INFORMATION.InformationBuffer,
      sizeof(Value));
  switch (Oid) {
  case OID_GEN_CURRENT_PACKET_FILTER:
    if (!T70WwPacketFilterStore(Value, &PacketFilter)) {
      return NDIS_STATUS_NOT_SUPPORTED;
    }
    NdisAcquireSpinLock(&Adapter->OidLock);
    Adapter->PacketFilter = (ULONG)PacketFilter;
    NdisReleaseSpinLock(&Adapter->OidLock);
    OidRequest->DATA.SET_INFORMATION.BytesRead = sizeof(Value);
    return NDIS_STATUS_SUCCESS;
  case OID_GEN_CURRENT_LOOKAHEAD:
    if (Value != 0U) {
      return NDIS_STATUS_INVALID_DATA;
    }
    NdisAcquireSpinLock(&Adapter->OidLock);
    Adapter->Lookahead = Value;
    NdisReleaseSpinLock(&Adapter->OidLock);
    OidRequest->DATA.SET_INFORMATION.BytesRead = sizeof(Value);
    return NDIS_STATUS_SUCCESS;
  default:
    return NDIS_STATUS_NOT_SUPPORTED;
  }
}

static NDIS_STATUS
WwOidRequest (
  NDIS_HANDLE MiniportAdapterContext,
  PNDIS_OID_REQUEST OidRequest
  )
{
  T70_WWAN_ADAPTER *Adapter = (T70_WWAN_ADAPTER *)MiniportAdapterContext;
  NDIS_STATUS Status;
  if (Adapter == NULL || OidRequest == NULL) {
    return NDIS_STATUS_INVALID_DATA;
  }
  switch (OidRequest->RequestType) {
  case NdisRequestQueryInformation:
  case NdisRequestQueryStatistics:
    OidRequest->DATA.QUERY_INFORMATION.BytesWritten = 0U;
    OidRequest->DATA.QUERY_INFORMATION.BytesNeeded = 0U;
    Status = WwQueryOid(Adapter, OidRequest,
        OidRequest->DATA.QUERY_INFORMATION.Oid);
    return Status;
  case NdisRequestSetInformation:
    OidRequest->DATA.SET_INFORMATION.BytesRead = 0U;
    OidRequest->DATA.SET_INFORMATION.BytesNeeded = 0U;
    return WwSetOid(Adapter, OidRequest,
        OidRequest->DATA.SET_INFORMATION.Oid);
  default:
    return NDIS_STATUS_NOT_SUPPORTED;
  }
}

static VOID
WwSendNetBufferLists (
  NDIS_HANDLE MiniportAdapterContext,
  PNET_BUFFER_LIST NetBufferLists,
  NDIS_PORT_NUMBER PortNumber,
  ULONG SendFlags
  )
{
  T70_WWAN_ADAPTER *Adapter =
      (T70_WWAN_ADAPTER *)MiniportAdapterContext;
  PNET_BUFFER_LIST Current;
  ULONG CompleteFlags;
  UNREFERENCED_PARAMETER(PortNumber);
  if (Adapter == NULL || NetBufferLists == NULL) return;
  for (Current = NetBufferLists; Current != NULL;
       Current = NET_BUFFER_LIST_NEXT_NBL(Current)) {
    NET_BUFFER_LIST_STATUS(Current) = NDIS_STATUS_MEDIA_DISCONNECTED;
  }
  CompleteFlags = T70WwSendCompleteFlags(
      NDIS_TEST_SEND_AT_DISPATCH_LEVEL(SendFlags),
      NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL);
  NdisMSendNetBufferListsComplete(Adapter->NdisHandle, NetBufferLists,
      CompleteFlags);
}

static VOID
WwReturnNetBufferLists (
  NDIS_HANDLE MiniportAdapterContext,
  PNET_BUFFER_LIST NetBufferLists,
  ULONG ReturnFlags
  )
{
  UNREFERENCED_PARAMETER(MiniportAdapterContext);
  UNREFERENCED_PARAMETER(NetBufferLists);
  UNREFERENCED_PARAMETER(ReturnFlags);
}

static VOID
WwCancelSend (
  NDIS_HANDLE MiniportAdapterContext,
  PVOID CancelId
  )
{
  UNREFERENCED_PARAMETER(MiniportAdapterContext);
  UNREFERENCED_PARAMETER(CancelId);
}

static BOOLEAN
WwCheckForHang (
  NDIS_HANDLE MiniportAdapterContext
  )
{
  UNREFERENCED_PARAMETER(MiniportAdapterContext);
  return FALSE;
}

static NDIS_STATUS
WwReset (
  NDIS_HANDLE MiniportAdapterContext,
  PBOOLEAN AddressingReset
  )
{
  UNREFERENCED_PARAMETER(MiniportAdapterContext);
  if (AddressingReset != NULL) {
    *AddressingReset = FALSE;
  }
  return NDIS_STATUS_SUCCESS;
}

static VOID
WwDevicePnPEventNotify (
  NDIS_HANDLE MiniportAdapterContext,
  PNET_DEVICE_PNP_EVENT NetDevicePnPEvent
  )
{
  UNREFERENCED_PARAMETER(MiniportAdapterContext);
  UNREFERENCED_PARAMETER(NetDevicePnPEvent);
}

static VOID
WwShutdown (
  NDIS_HANDLE MiniportAdapterContext,
  NDIS_SHUTDOWN_ACTION ShutdownAction
  )
{
  UNREFERENCED_PARAMETER(MiniportAdapterContext);
  UNREFERENCED_PARAMETER(ShutdownAction);
}

static VOID
WwCancelOidRequest (
  NDIS_HANDLE MiniportAdapterContext,
  PVOID RequestId
  )
{
  UNREFERENCED_PARAMETER(MiniportAdapterContext);
  UNREFERENCED_PARAMETER(RequestId);
}

static VOID
WwUnload (
  PDRIVER_OBJECT DriverObject
  )
{
  UNREFERENCED_PARAMETER(DriverObject);
  if (gMiniportDriverHandle != NULL) {
    NdisMDeregisterMiniportDriver(gMiniportDriverHandle);
    gMiniportDriverHandle = NULL;
  }
}

NTSTATUS
DriverEntry (
  PDRIVER_OBJECT DriverObject,
  PUNICODE_STRING RegistryPath
  )
{
  NDIS_MINIPORT_DRIVER_CHARACTERISTICS Characteristics;
  NDIS_STATUS Status;

  NdisZeroMemory(&Characteristics, sizeof(Characteristics));
  Characteristics.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS;
  Characteristics.Header.Revision = NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
  Characteristics.Header.Size = NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
  Characteristics.MajorNdisVersion = NDIS_MINIPORT_MAJOR_VERSION;
  Characteristics.MinorNdisVersion = NDIS_MINIPORT_MINOR_VERSION;
  Characteristics.MajorDriverVersion = 1U;
  Characteristics.MinorDriverVersion = 0U;
  Characteristics.SetOptionsHandler = NULL;
  Characteristics.InitializeHandlerEx = WwInitialize;
  Characteristics.HaltHandlerEx = WwHalt;
  Characteristics.UnloadHandler = WwUnload;
  Characteristics.PauseHandler = WwPause;
  Characteristics.RestartHandler = WwRestart;
  Characteristics.OidRequestHandler = WwOidRequest;
  Characteristics.SendNetBufferListsHandler = WwSendNetBufferLists;
  Characteristics.ReturnNetBufferListsHandler = WwReturnNetBufferLists;
  Characteristics.CancelSendHandler = WwCancelSend;
  Characteristics.CheckForHangHandlerEx = WwCheckForHang;
  Characteristics.ResetHandlerEx = WwReset;
  Characteristics.DevicePnPEventNotifyHandler = WwDevicePnPEventNotify;
  Characteristics.ShutdownHandlerEx = WwShutdown;
  Characteristics.CancelOidRequestHandler = WwCancelOidRequest;
  Status = NdisMRegisterMiniportDriver(DriverObject, RegistryPath, NULL,
      &Characteristics, &gMiniportDriverHandle);
  return (NTSTATUS)Status;
}
