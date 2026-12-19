/* SPDX-License-Identifier: GPL-2.0-only */
/* AP <-> MD1 shared-memory layout; see MdSmem.h. */
#include "MdSmem.h"
#include <string.h>

#define LK_REGION_BYTES 40U     /* struct rt_smem_region_lk_fmt */
#define LK_CSMEM_ITEM_BYTES 24U /* struct _csmem_item */
#define LK_NC_NODE_BYTES 16U    /* struct nc_smem_node */
#define LK_MODEM_INFO_BYTES 24U /* one hdr_tbl_inf entry */
#define LK_MAX_HDR_COUNT 4U
#define CSMEM_LAYOUT_NUM 10U    /* ccci_util_md_mem.c */
#define HASH_NONE 0U
#define HASH_NC 1U
#define HASH_C 2U
#define MD_VIEW_LIMIT UINT64_C(0x100000000)

static uint32_t Le32(const uint8_t *P)
{
  return (uint32_t)P[0] | ((uint32_t)P[1] << 8) | ((uint32_t)P[2] << 16) |
      ((uint32_t)P[3] << 24);
}

static uint64_t Le64(const uint8_t *P)
{
  return (uint64_t)Le32(P) | ((uint64_t)Le32(P + 4) << 32);
}

/* eccci/fsm/ap_md_mem.c: md1_noncacheable_tbl and md1_cacheable_tbl, in
 * order, with their SMF flags (identical in the stock ccci_md_all.ko). */
static const uint8_t NcTable[MTK_MD_SMEM_NC_REGIONS][2] = {
  {MTK_SMEM_USER_RAW_DFD, 0}, {MTK_SMEM_USER_RAW_UDC_DATA, 0},
  {MTK_SMEM_USER_MD_WIFI_PROXY, 0}, {MTK_SMEM_USER_SECURITY_SMEM, MTK_SMF_NCLR_FIRST},
  {MTK_SMEM_USER_RAW_MDCCCI_DBG, 0}, {MTK_SMEM_USER_RAW_MDSS_DBG, 0},
  {MTK_SMEM_USER_32K_LOW_POWER, 0}, {MTK_SMEM_USER_RAW_RESERVED, 0},
  {MTK_SMEM_USER_RAW_RUNTIME_DATA, 0}, {MTK_SMEM_USER_RAW_FORCE_ASSERT, 0},
  {MTK_SMEM_USER_LOW_POWER, 0}, {MTK_SMEM_USER_RAW_DBM, 0},
  {MTK_SMEM_USER_CCISM_SCP, 0}, {MTK_SMEM_USER_RAW_CCB_CTRL, 0},
  {MTK_SMEM_USER_RAW_NETD, 0}, {MTK_SMEM_USER_RAW_USB, 0},
  {MTK_SMEM_USER_RAW_AUDIO, 0}, {MTK_SMEM_USER_CCISM_MCU, MTK_SMF_NCLR_FIRST},
  {MTK_SMEM_USER_CCISM_MCU_EXP, MTK_SMF_NCLR_FIRST}, {MTK_SMEM_USER_RESERVED, 0},
  {MTK_SMEM_USER_MD_DRDI, MTK_SMF_NCLR_FIRST}, {MTK_SMEM_USER_RAW_LWA, 0},
  {MTK_SMEM_USER_RAW_PHY_CAP, MTK_SMF_NCLR_FIRST}, {MTK_SMEM_USER_RAW_AMMS_POS, MTK_SMF_NCLR_FIRST},
  {MTK_SMEM_USER_RAW_ALIGN_PADDING, 0}, {MTK_SMEM_USER_MD_DATA, MTK_SMF_NCLR_FIRST},
};
static const uint8_t CTable[MTK_MD_SMEM_C_REGIONS][2] = {
  {MTK_SMEM_USER_RAW_MD_CONSYS, MTK_SMF_NCLR_FIRST | MTK_SMF_NO_REMAP},
  {MTK_SMEM_USER_MD_NVRAM_CACHE, 0}, {MTK_SMEM_USER_CCB_DHL, 0},
  {MTK_SMEM_USER_CCB_MD_MONITOR, 0}, {MTK_SMEM_USER_CCB_META, 0},
  {MTK_SMEM_USER_RAW_DHL, 0}, {MTK_SMEM_USER_RAW_MDM, 0},
  {MTK_SMEM_USER_MD_POST_DUMP, 0}, {MTK_SMEM_USER_RAW_UDC_DESCTAB, 0},
  {MTK_SMEM_USER_RAW_USIP, MTK_SMF_NCLR_FIRST},
};

/* ccci_util_md_mem.c: gen6295_noncacheable_tbl and gen6295_cacheable_tbl
 * (id, size, align, flags; ap_offset is recomputed by the chain). The
 * CCISM_MCU_EXP row puts SMEM_NO_CLR_FIRST in "align" in the source; its
 * flags are 0, as in the stock ccci_util_lib.ko. */
static const uint32_t Gen6295Nc[][4] = {
  {MTK_SMEM_USER_RAW_MDCCCI_DBG, 2U * 1024U, 0, 0}, {MTK_SMEM_USER_RAW_MDSS_DBG, 10U * 1024U, 0, 0},
  {MTK_SMEM_USER_RAW_RESERVED, 46U * 1024U, 0, 0}, {MTK_SMEM_USER_RAW_RUNTIME_DATA, 4U * 1024U, 0, 0},
  {MTK_SMEM_USER_RAW_FORCE_ASSERT, 1U * 1024U, 0, 0}, {MTK_SMEM_USER_RAW_DBM, 176U, 0, 0},
  {MTK_SMEM_USER_CCISM_SCP, 32U * 1024U, 0, 0},
  {MTK_SMEM_USER_RAW_CCB_CTRL, 4U * 1024U, 0, MTK_SMEM_NO_CLR_FIRST},
  {MTK_SMEM_USER_RAW_NETD, 4U * 1024U, 0, 0}, {MTK_SMEM_USER_RAW_USB, 4U * 1024U, 0, 0},
  {MTK_SMEM_USER_RAW_AUDIO, 52U * 1024U, 0, MTK_SMEM_NO_CLR_FIRST},
  {MTK_SMEM_USER_CCISM_MCU, 721U * 1024U, 0, MTK_SMEM_NO_CLR_FIRST},
  {MTK_SMEM_USER_CCISM_MCU_EXP, 121U * 1024U, MTK_SMEM_NO_CLR_FIRST, 0},
  {MTK_SMEM_USER_RAW_DFD, 448U * 1024U, 0, 0},
  {MTK_SMEM_USER_RAW_UDC_DATA, 0, 0, 0}, {MTK_SMEM_USER_RAW_AMMS_POS, 0, 0, MTK_SMEM_NO_CLR_FIRST},
  {MTK_SMEM_USER_RAW_ALIGN_PADDING, 0, 0, MTK_SMEM_NO_CLR_FIRST}, {MTK_SMEM_USER_RAW_LWA, 0, 0, 0},
  {MTK_SMEM_USER_RAW_PHY_CAP, 0, 0, MTK_SMEM_NO_CLR_FIRST},
};
static const uint32_t Gen6295C[][4] = {
  {MTK_SMEM_USER_CCB_DHL, 0, 0, 0}, {MTK_SMEM_USER_RAW_UDC_DESCTAB, 0, 0, 0},
  {MTK_SMEM_USER_RAW_MD_CONSYS, 0, 0, MTK_SMEM_NO_CLR_FIRST | MTK_SMEM_ATTR_NO_MAP},
  {MTK_SMEM_USER_RAW_USIP, 0, 0, MTK_SMEM_NO_CLR_FIRST},
};

/* Optional fixed-size tag: absent keeps the default, a wrong size fails. */
static MTK_MD_SMEM_STATUS Optional(const MTK_LK_TAGS *Tags, const char *Name,
                                   uint8_t *Out, uint32_t Bytes, int *Found)
{
  int Result = MtkLkTagsGetExact(Tags, Name, Out, Bytes);
  if (Found != NULL) *Found = Result > 0;
  return Result < 0 ? MtkMdSmemMalformed : MtkMdSmemOk;
}

static MTK_MD_SMEM_STATUS OptionalU32(const MTK_LK_TAGS *Tags, const char *Name,
                                      uint32_t *Value, int *Found)
{
  uint8_t Bytes[4];
  int Present = 0;
  MTK_MD_SMEM_STATUS Status = Optional(Tags, Name, Bytes, 4U, &Present);
  if (Present) *Value = Le32(Bytes);
  if (Found != NULL) *Found = Present;
  return Status;
}

/* ccci_util_lib_fo.c:md_mem_info_parsing. */
static MTK_MD_SMEM_STATUS ParseModemInfo(MTK_MD_SMEM_LAYOUT *Layout, const MTK_LK_TAGS *Tags)
{
  const uint8_t *Table;
  uint32_t Bytes = 0U, Index;
  int Found = 0, HaveMd1 = 0;
  MTK_MD_SMEM_STATUS Status;

  if ((Status = OptionalU32(Tags, "hdr_count", &Layout->HdrCount, &Found)) != MtkMdSmemOk)
    return Status;
  /* LK_LOAD_MD_ERR_NO_MD_LOAD: LK loaded no modem. */
  if (!Found) return MtkMdSmemNoModem;
  if (Layout->HdrCount == 0U || Layout->HdrCount > LK_MAX_HDR_COUNT) return MtkMdSmemMalformed;
  Table = (const uint8_t *)MtkLkTagsData(Tags, "hdr_tbl_inf", &Bytes);
  if (Table == NULL) return MtkMdSmemNoModem;
  if (Bytes < Layout->HdrCount * LK_MODEM_INFO_BYTES) return MtkMdSmemMalformed;
  for (Index = 0U; Index < Layout->HdrCount; ++Index) {
    const uint8_t *Entry = Table + Index * LK_MODEM_INFO_BYTES;
    uint8_t Errno;
    if (Entry[12] != 0U) continue; /* md_id: MD_SYS1 */
    if (HaveMd1) return MtkMdSmemMalformed;
    HaveMd1 = 1;
    Layout->HdrBase = Le64(Entry);
    Layout->HdrSize = Le32(Entry + 8);
    Errno = Entry[13];
    /* if (md_inf.errno & 0x80) lk_load_img_err_no = errno | 0xFFFFFF00 */
    Layout->MdLoadErrno = (Errno & 0x80U) ? (int32_t)(Errno | 0xFFFFFF00U) : (int32_t)Errno;
    Layout->MdType = Le32(Entry + 16);
    Layout->MdImageVersion = Entry[20];
  }
  if (!HaveMd1) return MtkMdSmemNoModem;
  /* s_g_md_env_rdy_flag gets the MD1 bit only for errno 0. */
  if (Layout->MdLoadErrno != 0 || Layout->HdrBase == 0U || Layout->HdrSize == 0U)
    return MtkMdSmemNoModem;
  return MtkMdSmemOk;
}

/* ccci_util_lib_fo.c:share_memory_info_parsing, nc_smem_info_parsing,
 * cshare_memory_info_parsing, and md1img from md_chk_hdr_info_parse. */
static MTK_MD_SMEM_STATUS ParseUtilValues(MTK_MD_SMEM_LAYOUT *Layout, const MTK_LK_TAGS *Tags)
{
  uint8_t Buffer[40];
  uint32_t Value, Count = 0U, Index;
  int Found = 0;
  MTK_MD_SMEM_STATUS Status;

  /* A missing smem_layout clears s_g_md_env_rdy_flag: no modem start. */
  Status = Optional(Tags, "smem_layout", Buffer, 40U, &Found);
  if (Status != MtkMdSmemOk) return Status;
  if (!Found) return MtkMdSmemMissing;
  if (Le64(Buffer) > UINT64_MAX - Le32(Buffer + 8)) return MtkMdSmemOutOfRange;
  Layout->ResvSmemAddr = Le64(Buffer) + Le32(Buffer + 8);
  Layout->ResvSmemSize = Le32(Buffer + 12);

  if ((Status = Optional(Tags, "ccb_info", Buffer, 16U, &Found)) != MtkMdSmemOk) return Status;
  if (Found) {
    Layout->CcbAddr = Le64(Buffer);
    Layout->CcbSize = Le32(Buffer + 8);
  }
  if ((Status = Optional(Tags, "udc_layout", Buffer, 8U, &Found)) != MtkMdSmemOk) return Status;
  if (Found) {
    Layout->UdcNcSize = Le32(Buffer);
    Layout->UdcCSize = Le32(Buffer + 4);
  }
  if ((Status = Optional(Tags, "md1_sib_info", Buffer, 16U, &Found)) != MtkMdSmemOk) return Status;
  if (Found) {
    Layout->SibAddr = Le64(Buffer);
    Layout->SibSize = Le32(Buffer + 8);
  }
  if ((Status = OptionalU32(Tags, "md1_phy_cap", &Layout->PhyCapSize, NULL)) != MtkMdSmemOk) return Status;
  Value = UINT32_MAX;
  if ((Status = OptionalU32(Tags, "smem_dfd_size", &Value, NULL)) != MtkMdSmemOk) return Status;
  Layout->DfdSize = (int32_t)Value;
  Value = UINT32_MAX;
  if ((Status = OptionalU32(Tags, "smem_amms_pos_size", &Value, NULL)) != MtkMdSmemOk) return Status;
  Layout->AmmsPosSize = (int32_t)Value;
  Value = UINT32_MAX;
  if ((Status = OptionalU32(Tags, "smem_align_padding_size", &Value, NULL)) != MtkMdSmemOk) return Status;
  Layout->AlignPaddingSize = (int32_t)Value;
  Layout->CacheOffset = MTK_SMEM_DEFAULT_CACHE_OFFSET;
  if ((Status = OptionalU32(Tags, "md1_smem_cahce_offset", &Layout->CacheOffset, NULL)) != MtkMdSmemOk)
    return Status;
  if ((Status = OptionalU32(Tags, "mtee_support", &Layout->MteeSupport, NULL)) != MtkMdSmemOk) return Status;
  if ((Status = OptionalU32(Tags, "md1img", &Layout->Md1ImageRawSize, NULL)) != MtkMdSmemOk) return Status;

  /* nc_smem_info_parsing: nc_smem_info_ext overrides the DFD and AMMS POS
   * sizes reported by get_md_smem_dfd_size/get_smem_amms_pos_size (first
   * matching node, get_nc_smem_region_info). */
  if ((Status = OptionalU32(Tags, "nc_smem_info_ext_num", &Count, &Found)) != MtkMdSmemOk) return Status;
  if (Found && Count != 0U) {
    const uint8_t *Nodes;
    uint32_t Bytes = 0U;
    int DfdSeen = 0, PosSeen = 0;
    if (Count > MTK_MD_SMEM_MAX_ENTRIES) return MtkMdSmemMalformed;
    Nodes = (const uint8_t *)MtkLkTagsData(Tags, "nc_smem_info_ext", &Bytes);
    if (Nodes == NULL || Bytes != Count * LK_NC_NODE_BYTES) return MtkMdSmemMalformed;
    for (Index = 0U; Index < Count; ++Index) {
      const uint8_t *Node = Nodes + Index * LK_NC_NODE_BYTES;
      uint32_t Id = Le32(Node + 12);
      if (Id == MTK_SMEM_USER_RAW_DFD && !DfdSeen) {
        Layout->DfdSize = (int32_t)Le32(Node + 8);
        DfdSeen = 1;
      } else if (Id == MTK_SMEM_USER_RAW_AMMS_POS && !PosSeen) {
        Layout->AmmsPosSize = (int32_t)Le32(Node + 8);
        PosSeen = 1;
      }
    }
  }

  /* cshare_memory_info_parsing: an old LK without md1_bank4_cache_info but
   * with ccb_info gets one synthesized CCB item. */
  if ((Status = Optional(Tags, "md1_bank4_cache_info", Buffer, LK_CSMEM_ITEM_BYTES, &Found)) !=
      MtkMdSmemOk)
    return Status;
  if (Found) {
    Layout->CsmemAddr = Le64(Buffer);
    Layout->CsmemSize = Le32(Buffer + 12);
  } else if (Layout->CcbAddr != 0U) {
    Layout->CsmemAddr = Layout->CcbAddr;
    Layout->CsmemSize = Layout->CcbSize;
  }
  return MtkMdSmemOk;
}

static void ParseRegion(const uint8_t *P, MTK_MD_SMEM_ENTRY *Entry)
{
  memset(Entry, 0, sizeof(*Entry));
  Entry->ApPhys = Le64(P);
  /* P + 8 is LK's ap_vir; map_and_update_tbl replaces it for mapped runs. */
  Entry->Id = (int32_t)Le32(P + 16);
  Entry->ApOffset = Le32(P + 20);
  Entry->Size = Le32(P + 24);
  Entry->Align = Le32(P + 28);
  Entry->Flags = Le32(P + 32);
  Entry->MdOffset = Le32(P + 36);
}

/* ccci_util_md_mem.c:get_md_smem_layout_tbl_from_lk_tag. */
static MTK_MD_SMEM_STATUS LoadLkTables(MTK_MD_SMEM_LAYOUT *Layout, const MTK_LK_TAGS *Tags,
                                       int *Present)
{
  uint32_t NcNum = 0U, CNum = 0U, Bytes = 0U, Index;
  int NcFound = 0, CFound = 0;
  const uint8_t *Nc, *C;
  MTK_MD_SMEM_STATUS Status;

  *Present = 0;
  if ((Status = OptionalU32(Tags, "nc_smem_layout_num", &NcNum, &NcFound)) != MtkMdSmemOk) return Status;
  if ((Status = OptionalU32(Tags, "c_smem_layout_num", &CNum, &CFound)) != MtkMdSmemOk) return Status;
  if (!NcFound && !CFound) return MtkMdSmemOk;
  if (!NcFound || !CFound || NcNum == 0U || CNum == 0U ||
      NcNum > MTK_MD_SMEM_MAX_ENTRIES || CNum > MTK_MD_SMEM_MAX_ENTRIES)
    return MtkMdSmemMalformed;
  Nc = (const uint8_t *)MtkLkTagsData(Tags, "nc_smem_layout", &Bytes);
  if (Nc == NULL || Bytes != NcNum * LK_REGION_BYTES) return MtkMdSmemMalformed;
  C = (const uint8_t *)MtkLkTagsData(Tags, "c_smem_layout", &Bytes);
  if (C == NULL || Bytes != CNum * LK_REGION_BYTES) return MtkMdSmemMalformed;
  for (Index = 0U; Index < NcNum; ++Index) ParseRegion(Nc + Index * LK_REGION_BYTES, &Layout->Nc[Index]);
  for (Index = 0U; Index < CNum; ++Index) ParseRegion(C + Index * LK_REGION_BYTES, &Layout->C[Index]);
  Layout->NcCount = NcNum;
  Layout->CCount = CNum;
  *Present = 1;
  return MtkMdSmemOk;
}

/* Chained placement shared by cmpt_nc/c_smem_layout_init: each entry starts
 * where the previous one ends, after that one's size was adjusted. */
static MTK_MD_SMEM_STATUS Chain(MTK_MD_SMEM_ENTRY *Entry, const MTK_MD_SMEM_ENTRY *Previous)
{
  if (Previous->ApPhys > UINT64_MAX - Previous->Size ||
      Previous->ApOffset > UINT32_MAX - Previous->Size ||
      Previous->MdOffset > UINT32_MAX - Previous->Size)
    return MtkMdSmemOutOfRange;
  Entry->ApPhys = Previous->ApPhys + Previous->Size;
  Entry->ApOffset = Previous->ApOffset + Previous->Size;
  Entry->MdOffset = Previous->MdOffset + Previous->Size;
  return MtkMdSmemOk;
}

typedef struct {
  uint32_t Offset, Size;
  uint64_t Addr;
} CSMEM_ITEM;

/* ccci_util_md_mem.c:get_cache_smem_regin_info over the first
 * min(item_cnt, CSMEM_LAYOUT_NUM) items (item_cnt doubles as the id). */
static int FindCsmem(const uint8_t *Items, uint32_t Count, uint32_t Id, CSMEM_ITEM *Item)
{
  uint32_t Index;
  for (Index = 0U; Index < Count; ++Index) {
    const uint8_t *P = Items + Index * LK_CSMEM_ITEM_BYTES;
    if (Le32(P + 16) != Id) continue;
    Item->Addr = Le64(P);
    Item->Offset = Le32(P + 8);
    Item->Size = Le32(P + 12);
    return 1;
  }
  return 0;
}

/* ccci_util_md_mem.c:get_md_smem_layout_tbl_from_lk_legacy_tag for
 * s_md_gen < 6297: cmpt_nc_smem_layout_init and cmpt_c_smem_layout_init
 * over the gen6295 tables. */
static MTK_MD_SMEM_STATUS LoadLegacyTables(MTK_MD_SMEM_LAYOUT *Layout, const MTK_LK_TAGS *Tags)
{
  uint8_t Buffer[40];
  const uint8_t *Items = NULL;
  uint32_t Index, ItemCount = 0U, Bytes = 0U, Value;
  uint64_t Base;
  int Found = 0;
  MTK_MD_SMEM_STATUS Status;

  if (Optional(Tags, "smem_layout", Buffer, 40U, &Found) != MtkMdSmemOk || !Found)
    return MtkMdSmemMissing;
  Base = Le64(Buffer); /* nc_layout.base_addr */
  Layout->NcCount = (uint32_t)(sizeof(Gen6295Nc) / sizeof(Gen6295Nc[0]));
  for (Index = 0U; Index < Layout->NcCount; ++Index) {
    MTK_MD_SMEM_ENTRY *Entry = &Layout->Nc[Index];
    int32_t Size;
    memset(Entry, 0, sizeof(*Entry));
    Entry->Id = (int32_t)Gen6295Nc[Index][0];
    Entry->Size = Gen6295Nc[Index][1];
    Entry->Align = Gen6295Nc[Index][2];
    Entry->Flags = Gen6295Nc[Index][3];
    if (Index == 0U) Entry->ApPhys = Base;
    else if ((Status = Chain(Entry, &Layout->Nc[Index - 1U])) != MtkMdSmemOk) return Status;
    /* The size overrides read the raw tags, not the getters. */
    Value = UINT32_MAX;
    switch ((uint32_t)Entry->Id) {
    case MTK_SMEM_USER_RAW_PHY_CAP: /* get_phy_cap_size */
      Value = 0U;
      if ((Status = OptionalU32(Tags, "md1_phy_cap", &Value, NULL)) != MtkMdSmemOk) return Status;
      Entry->Size = Value;
      break;
    case MTK_SMEM_USER_RAW_DFD: /* get_dfd_size */
      if ((Status = OptionalU32(Tags, "smem_dfd_size", &Value, NULL)) != MtkMdSmemOk) return Status;
      Size = (int32_t)Value;
      if (Size >= 0) Entry->Size = (uint32_t)Size;
      break;
    case MTK_SMEM_USER_RAW_AMMS_POS: /* get_amms_pose_size */
      if ((Status = OptionalU32(Tags, "smem_amms_pos_size", &Value, NULL)) != MtkMdSmemOk) return Status;
      Size = (int32_t)Value;
      if (Size >= 0) Entry->Size = (uint32_t)Size;
      break;
    case MTK_SMEM_USER_RAW_ALIGN_PADDING: /* get_raw_align_padding_size */
      if ((Status = OptionalU32(Tags, "smem_align_padding_size", &Value, NULL)) != MtkMdSmemOk) return Status;
      Size = (int32_t)Value;
      if (Size >= 0) Entry->Size = (uint32_t)Size;
      break;
    case MTK_SMEM_USER_RAW_UDC_DATA: /* get_udc_nc_size */
      if (Layout->UdcNcSize > 0U) Entry->Size = Layout->UdcNcSize;
      break;
    default:
      break;
    }
  }

  /* c_smem_info_parsing (the md_mem.c copy, without the old-LK CCB item). */
  if ((Status = Optional(Tags, "md1_bank4_cache_info", Buffer, LK_CSMEM_ITEM_BYTES, &Found)) != MtkMdSmemOk)
    return Status;
  Base = Layout->CcbAddr;
  if (Found) {
    ItemCount = Le32(Buffer + 16);
    if (Le64(Buffer) != 0U) Base = Le64(Buffer);
  }
  if (ItemCount != 0U) {
    /* csmem_layout[CSMEM_LAYOUT_NUM]: a longer tag overruns it. */
    if (ItemCount > CSMEM_LAYOUT_NUM) return MtkMdSmemMalformed;
    Items = (const uint8_t *)MtkLkTagsData(Tags, "md1_bank4_cache_layout", &Bytes);
    if (Items == NULL || Bytes != ItemCount * LK_CSMEM_ITEM_BYTES) return MtkMdSmemMalformed;
  }
  Layout->CCount = (uint32_t)(sizeof(Gen6295C) / sizeof(Gen6295C[0]));
  for (Index = 0U; Index < Layout->CCount; ++Index) {
    MTK_MD_SMEM_ENTRY *Entry = &Layout->C[Index];
    CSMEM_ITEM Item;
    memset(Entry, 0, sizeof(*Entry));
    Entry->Id = (int32_t)Gen6295C[Index][0];
    Entry->Size = Gen6295C[Index][1];
    Entry->Align = Gen6295C[Index][2];
    Entry->Flags = Gen6295C[Index][3];
    if (Index == 0U) {
      Entry->ApPhys = Base;
      Entry->MdOffset = Layout->CacheOffset;
    } else if ((Status = Chain(Entry, &Layout->C[Index - 1U])) != MtkMdSmemOk) {
      return Status;
    }
    switch ((uint32_t)Entry->Id) {
    case MTK_SMEM_USER_CCB_DHL:
      if (FindCsmem(Items, ItemCount, MTK_SMEM_USER_CCB_DHL, &Item)) {
        /* ap_phy_addr is an unsigned int in the kernel. */
        if (Item.Addr > UINT32_MAX) return MtkMdSmemOutOfRange;
        if (Item.Offset > UINT32_MAX - Layout->CacheOffset) return MtkMdSmemOutOfRange;
        Entry->Size = Item.Size;
        Entry->ApPhys = Item.Addr;
        Entry->ApOffset = Item.Offset;
        Entry->MdOffset = Item.Offset + Layout->CacheOffset;
      } else {
        Entry->Size = Layout->CcbSize;
      }
      break;
    case MTK_SMEM_USER_RAW_MD_CONSYS:
    case MTK_SMEM_USER_MD_NVRAM_CACHE:
    case MTK_SMEM_USER_RAW_USIP:
    case MTK_SMEM_USER_MD_POST_DUMP:
    case MTK_SMEM_USER_RAW_UDC_DESCTAB:
      if (FindCsmem(Items, ItemCount, (uint32_t)Entry->Id, &Item)) {
        Entry->Size = Item.Size;
        if (Item.Offset != 0U || Item.Size != 0U) {
          if (Item.Offset > UINT32_MAX - Layout->CacheOffset) return MtkMdSmemOutOfRange;
          Entry->ApOffset = Item.Offset;
          Entry->MdOffset = Item.Offset + Layout->CacheOffset;
        }
      }
      break;
    default:
      Entry->Size = 0U;
      Entry->ApOffset = 0U;
      Entry->MdOffset = 0U;
      break;
    }
  }
  return MtkMdSmemOk;
}

/* map_and_update_tbl: ap_vir = vir + ap_offset - tbl[start].ap_offset for
 * every entry of the run; the run maps [start.ap_phy, + Size). */
static MTK_MD_SMEM_STATUS AssignRun(MTK_MD_SMEM_ENTRY *Entries, uint32_t Start, uint32_t End,
                                    uint64_t Size)
{
  uint64_t Base = Entries[Start].ApPhys;
  uint32_t StartOffset = Entries[Start].ApOffset, Index;

  if (Base >= MTK_SMEM_AP_LIMIT || Size > MTK_SMEM_AP_LIMIT - Base) return MtkMdSmemOutOfRange;
  for (Index = Start; Index <= End; ++Index) {
    MTK_MD_SMEM_ENTRY *Entry = &Entries[Index];
    Entry->Mapped = 1U;
    Entry->ApAccess = Base + (uint64_t)Entry->ApOffset - (uint64_t)StartOffset;
    if (Entry->Size == 0U) continue;
    /* A sized entry must lie inside the mapping. */
    if (Entry->ApOffset < StartOffset || (uint64_t)(Entry->ApOffset - StartOffset) > Size ||
        Entry->Size > Size - (Entry->ApOffset - StartOffset))
      return MtkMdSmemInconsistent;
  }
  return MtkMdSmemOk;
}

/* map_phy_to_kernel: hash every id (the last entry wins), map runs of
 * entries without SMEM_ATTR_NO_MAP. A zero-size run before a NO_MAP entry is
 * skipped; a zero-size final run makes map_and_update_tbl fail. */
static MTK_MD_SMEM_STATUS MapTable(MTK_MD_SMEM_LAYOUT *Layout, MTK_MD_SMEM_ENTRY *Entries,
                                   uint32_t Count, uint8_t Table)
{
  uint32_t Index, Start = 0U, Running = 0U;
  uint64_t Size = 0U;
  MTK_MD_SMEM_STATUS Status;

  for (Index = 0U; Index < Count; ++Index) {
    MTK_MD_SMEM_ENTRY *Entry = &Entries[Index];
    Entry->Mapped = 0U;
    Entry->ApAccess = 0U;
    if (Entry->Id >= 0 && (uint32_t)Entry->Id < MTK_SMEM_USER_MAX) {
      Layout->HashTable[Entry->Id] = Table;
      Layout->HashIndex[Entry->Id] = (uint8_t)Index;
    }
    if (!Running) {
      if (Entry->Flags & MTK_SMEM_ATTR_NO_MAP) continue;
      Start = Index;
      Size = Entry->Size;
      Running = 1U;
    } else if (Entry->Flags & MTK_SMEM_ATTR_NO_MAP) {
      Running = 0U;
      if (Size == 0U) continue;
      if ((Status = AssignRun(Entries, Start, Index - 1U, Size)) != MtkMdSmemOk) return Status;
    } else {
      Size += Entry->Size;
    }
  }
  if (Running) {
    if (Size != 0U) return AssignRun(Entries, Start, Count - 1U, Size);
    /* mtk_ccci_md_smem_layout_init returns before the cacheable table is
     * hashed when this happens to the non-cacheable one. */
    if (Table == HASH_NC) return MtkMdSmemMalformed;
  }
  return MtkMdSmemOk;
}

/* md_nc/c_smem_size_cal and mtk_ccci_get_md_nc/c_smem_inf. */
static MTK_MD_SMEM_STATUS Total(const MTK_MD_SMEM_ENTRY *Entries, uint32_t Count,
                                MTK_MD_SMEM_TOTAL *Out)
{
  uint64_t Sum = 0U;
  uint32_t Index;
  for (Index = 0U; Index < Count; ++Index) Sum += Entries[Index].Size;
  if (Sum > UINT32_MAX) return MtkMdSmemOutOfRange;
  if ((uint64_t)Entries[0].MdOffset + MTK_SMEM_MD_VIEW_BASE >= MD_VIEW_LIMIT) return MtkMdSmemOutOfRange;
  Out->ApPhys = Entries[0].ApPhys;
  Out->MdView = Entries[0].MdOffset + MTK_SMEM_MD_VIEW_BASE;
  Out->Size = (uint32_t)Sum;
  return MtkMdSmemOk;
}

typedef struct {
  uint64_t Start, End;
} SPAN;

/* Window and per-entry checks; collects the AP span of every sized entry. */
static MTK_MD_SMEM_STATUS CheckTable(const MTK_MD_SMEM_ENTRY *Entries, uint32_t Count,
                                     const MTK_MD_SMEM_TOTAL *Window, SPAN *Spans, uint32_t *SpanCount)
{
  uint32_t Index;
  if (Window->Size == 0U) return MtkMdSmemOk;
  if ((Window->ApPhys & 0xFFFU) != 0U || (Window->MdView & 0xFFFU) != 0U) return MtkMdSmemMisaligned;
  if (Window->ApPhys >= MTK_SMEM_AP_LIMIT || Window->Size > MTK_SMEM_AP_LIMIT - Window->ApPhys ||
      (uint64_t)Window->MdView + Window->Size > MD_VIEW_LIMIT)
    return MtkMdSmemOutOfRange;
  for (Index = 0U; Index < Count; ++Index) {
    const MTK_MD_SMEM_ENTRY *Entry = &Entries[Index];
    uint64_t Md = (uint64_t)Entry->MdOffset + MTK_SMEM_MD_VIEW_BASE, Ap;
    if (Entry->Size == 0U) continue;
    if (Md + Entry->Size > MD_VIEW_LIMIT) return MtkMdSmemOutOfRange;
    /* The modem reaches the table through one window: the region must sit
     * inside it, at the same offset on the AP side. */
    if (Md < Window->MdView || Md - Window->MdView > Window->Size ||
        Entry->Size > Window->Size - (Md - Window->MdView))
      return MtkMdSmemInconsistent;
    Ap = Window->ApPhys + (Md - Window->MdView);
    if (Entry->Mapped && (Entry->ApAccess != Ap || Entry->ApPhys != Ap)) return MtkMdSmemInconsistent;
    if (((Ap | Md) & 3U) != 0U) return MtkMdSmemMisaligned;
    Spans[*SpanCount].Start = Ap;
    Spans[*SpanCount].End = Ap + Entry->Size;
    (*SpanCount)++;
  }
  return MtkMdSmemOk;
}

static int Overlaps(uint64_t AStart, uint64_t AEnd, uint64_t BStart, uint64_t BEnd)
{
  return AStart < BEnd && BStart < AEnd;
}

static MTK_MD_SMEM_STATUS CheckLayout(const MTK_MD_SMEM_LAYOUT *Layout)
{
  SPAN Spans[2U * MTK_MD_SMEM_MAX_ENTRIES];
  uint32_t SpanCount = 0U, A, B;
  uint64_t Bank0End = Layout->Bank0Base + Layout->Bank0Size;
  MTK_MD_SMEM_STATUS Status;

  if ((Status = CheckTable(Layout->Nc, Layout->NcCount, &Layout->NcTotal, Spans, &SpanCount)) != MtkMdSmemOk)
    return Status;
  if ((Status = CheckTable(Layout->C, Layout->CCount, &Layout->CTotal, Spans, &SpanCount)) != MtkMdSmemOk)
    return Status;
  for (A = 0U; A < SpanCount; ++A) {
    if (Overlaps(Spans[A].Start, Spans[A].End, Layout->Bank0Base, Bank0End)) return MtkMdSmemOverlap;
    for (B = A + 1U; B < SpanCount; ++B)
      if (Overlaps(Spans[A].Start, Spans[A].End, Spans[B].Start, Spans[B].End)) return MtkMdSmemOverlap;
  }
  if (Layout->NcTotal.Size != 0U && Layout->CTotal.Size != 0U) {
    uint64_t NcEnd = Layout->NcTotal.ApPhys + Layout->NcTotal.Size;
    uint64_t CEnd = Layout->CTotal.ApPhys + Layout->CTotal.Size;
    if (Overlaps(Layout->NcTotal.ApPhys, NcEnd, Layout->CTotal.ApPhys, CEnd) ||
        Overlaps((uint64_t)Layout->NcTotal.MdView, (uint64_t)Layout->NcTotal.MdView + Layout->NcTotal.Size,
                 (uint64_t)Layout->CTotal.MdView, (uint64_t)Layout->CTotal.MdView + Layout->CTotal.Size))
      return MtkMdSmemOverlap;
  }
  if (Layout->NcTotal.Size != 0U &&
      Overlaps(Layout->NcTotal.ApPhys, Layout->NcTotal.ApPhys + Layout->NcTotal.Size, Layout->Bank0Base, Bank0End))
    return MtkMdSmemOverlap;
  if (Layout->CTotal.Size != 0U &&
      Overlaps(Layout->CTotal.ApPhys, Layout->CTotal.ApPhys + Layout->CTotal.Size, Layout->Bank0Base, Bank0End))
    return MtkMdSmemOverlap;
  return MtkMdSmemOk;
}

static const MTK_MD_SMEM_ENTRY *Hashed(const MTK_MD_SMEM_LAYOUT *Layout, uint32_t Id)
{
  if (Id >= MTK_SMEM_USER_MAX) return NULL;
  if (Layout->HashTable[Id] == HASH_NC) return &Layout->Nc[Layout->HashIndex[Id]];
  if (Layout->HashTable[Id] == HASH_C) return &Layout->C[Layout->HashIndex[Id]];
  return NULL;
}

/* ap_md_mem.c:init_smem_regions. md_phy is a local that keeps the previous
 * entry's value when mtk_ccci_get_smem_by_id finds nothing. */
static void FillRegions(const MTK_MD_SMEM_LAYOUT *Layout, const uint8_t (*Table)[2], uint32_t Count,
                        uint32_t MdViewBase, MTK_MD_SMEM_REGION *Regions)
{
  uint32_t Index, MdPhy = 0U;
  for (Index = 0U; Index < Count; ++Index) {
    MTK_MD_SMEM_REGION *Region = &Regions[Index];
    const MTK_MD_SMEM_ENTRY *Entry = Hashed(Layout, Table[Index][0]);
    memset(Region, 0, sizeof(*Region));
    Region->Id = Table[Index][0];
    Region->Flag = Table[Index][1];
    if (Entry != NULL) {
      Region->Present = 1U;
      Region->Size = Entry->Size;
      Region->ApPhys = Entry->ApPhys;
      Region->Mapped = Entry->Mapped;
      Region->ApAccess = Entry->Mapped ? Entry->ApAccess : 0U;
      MdPhy = Entry->MdOffset + MTK_SMEM_MD_VIEW_BASE;
    }
    Region->MdView = MdPhy;
    Region->Offset = MdPhy - MdViewBase;
  }
}

/* ap_md_mem.c:post_cfg_for_ccb: CCB_DHL keeps the control part; MONITOR and
 * META alias it; RAW_DHL and RAW_MDM share the rest. */
static void PostConfigCcb(MTK_MD_SMEM_LAYOUT *Layout, uint32_t CtrlSize)
{
  uint32_t Index, Ctrl = 0U, Raw = 0U, Offset = 0U, MdView = 0U;
  uint64_t ApPhys = 0U, ApAccess = 0U;
  uint8_t Mapped = 0U;

  for (Index = 0U; Index < MTK_MD_SMEM_C_REGIONS; ++Index) {
    MTK_MD_SMEM_REGION *Region = &Layout->CRegions[Index];
    switch (Region->Id) {
    case MTK_SMEM_USER_CCB_DHL:
      if (Region->Size > CtrlSize) {
        Ctrl = CtrlSize;
        Raw = Region->Size - CtrlSize;
      } else {
        Ctrl = 0U;
        Raw = 0U;
      }
      Region->Size = Ctrl;
      ApAccess = Region->ApAccess;
      ApPhys = Region->ApPhys;
      MdView = Region->MdView;
      Offset = Region->Offset;
      Mapped = Region->Mapped;
      break;
    case MTK_SMEM_USER_CCB_MD_MONITOR:
    case MTK_SMEM_USER_CCB_META:
      Region->Size = Ctrl;
      Region->Offset = Offset;
      Region->ApAccess = ApAccess;
      Region->ApPhys = ApPhys;
      Region->MdView = MdView;
      Region->Mapped = Mapped;
      break;
    case MTK_SMEM_USER_RAW_DHL:
    case MTK_SMEM_USER_RAW_MDM:
      Region->Size = Raw;
      Region->Offset = Raw ? Offset + Ctrl : Offset;
      Region->ApAccess = (Raw && ApAccess) ? ApAccess + Ctrl : ApAccess;
      Region->ApPhys = Raw ? ApPhys + Ctrl : ApPhys;
      Region->MdView = Raw ? MdView + Ctrl : MdView;
      Region->Mapped = Mapped;
      break;
    default:
      break;
    }
  }
}

MTK_MD_SMEM_STATUS MtkMdSmemInit(MTK_MD_SMEM_LAYOUT *Layout, const MTK_LK_TAGS *Tags,
                                 const MTK_MD_SMEM_PARAMS *Params)
{
  MTK_MD_SMEM_STATUS Status;
  int FromLk = 0;

  if (Layout == NULL) return MtkMdSmemInvalid;
  memset(Layout, 0, sizeof(*Layout));
  if (Tags == NULL || Tags->Block == NULL || Params == NULL) return MtkMdSmemInvalid;
  if (Params->CcbCtrlSize != MTK_SMEM_CCB_CTRL_2M && Params->CcbCtrlSize != MTK_SMEM_CCB_CTRL_1M)
    return MtkMdSmemInvalid;
  if (Params->Bank0Base == 0U || Params->Bank0Size == 0U || Params->Bank0Base >= MTK_SMEM_AP_LIMIT ||
      Params->Bank0Size > MTK_SMEM_AP_LIMIT - Params->Bank0Base)
    return MtkMdSmemInvalid;
  /* mtk_ccci_md_smem_layout_init bypasses gen < 6295; ccci_md_config
   * takes ap_md_mem_init_for_legacy for gen <= 6295 off the 6789. */
  if (Params->MdGeneration < 6295U || (Params->MdGeneration == 6295U && Params->ApPlatform != 6789U))
    return MtkMdSmemUnsupported;
  Layout->MdGeneration = Params->MdGeneration;
  Layout->ApPlatform = Params->ApPlatform;
  Layout->Bank0Base = Params->Bank0Base;
  Layout->Bank0Size = Params->Bank0Size;

  if ((Status = ParseModemInfo(Layout, Tags)) != MtkMdSmemOk) return Status;
  if (Layout->HdrBase != Params->Bank0Base || Layout->HdrSize != Params->Bank0Size)
    return MtkMdSmemInconsistent;
  if ((Status = ParseUtilValues(Layout, Tags)) != MtkMdSmemOk) return Status;
  if ((Status = LoadLkTables(Layout, Tags, &FromLk)) != MtkMdSmemOk) return Status;
  if (!FromLk) {
    if (Params->MdGeneration >= 6297U) return MtkMdSmemUnsupported;
    if ((Status = LoadLegacyTables(Layout, Tags)) != MtkMdSmemOk) return Status;
  }
  Layout->FromLkTables = (uint8_t)FromLk;
  if ((Status = Total(Layout->Nc, Layout->NcCount, &Layout->NcTotal)) != MtkMdSmemOk) return Status;
  if ((Status = Total(Layout->C, Layout->CCount, &Layout->CTotal)) != MtkMdSmemOk) return Status;
  if ((Status = MapTable(Layout, Layout->Nc, Layout->NcCount, HASH_NC)) != MtkMdSmemOk) return Status;
  if ((Status = MapTable(Layout, Layout->C, Layout->CCount, HASH_C)) != MtkMdSmemOk) return Status;
  if ((Status = CheckLayout(Layout)) != MtkMdSmemOk) return Status;
  /* ap_md_mem_init. */
  FillRegions(Layout, NcTable, MTK_MD_SMEM_NC_REGIONS, Layout->NcTotal.MdView, Layout->NcRegions);
  FillRegions(Layout, CTable, MTK_MD_SMEM_C_REGIONS, Layout->CTotal.MdView, Layout->CRegions);
  PostConfigCcb(Layout, Params->CcbCtrlSize);
  return MtkMdSmemOk;
}

const MTK_MD_SMEM_REGION *MtkMdSmemFind(const MTK_MD_SMEM_LAYOUT *Layout, uint32_t Id)
{
  uint32_t Index;
  if (Layout == NULL) return NULL;
  for (Index = 0U; Index < MTK_MD_SMEM_NC_REGIONS; ++Index)
    if (Layout->NcRegions[Index].Id == Id) return &Layout->NcRegions[Index];
  for (Index = 0U; Index < MTK_MD_SMEM_C_REGIONS; ++Index)
    if (Layout->CRegions[Index].Id == Id) return &Layout->CRegions[Index];
  return NULL;
}

uint32_t MtkMdSmemUtilGet(const MTK_MD_SMEM_LAYOUT *Layout, uint32_t Id,
                          uint64_t *ApPhys, uint64_t *ApAccess, uint32_t *MdView)
{
  const MTK_MD_SMEM_ENTRY *Entry;
  if (Layout == NULL || (Entry = Hashed(Layout, Id)) == NULL) return 0U;
  if (ApPhys != NULL) *ApPhys = Entry->ApPhys;
  if (ApAccess != NULL) *ApAccess = Entry->Mapped ? Entry->ApAccess : 0U;
  if (MdView != NULL) *MdView = Entry->MdOffset + MTK_SMEM_MD_VIEW_BASE;
  return Entry->Size;
}

static MTK_MD_SMEM_STATUS Emit(const MTK_MD_SMEM_REGION *Region, uint32_t Bytes,
                               MTK_MD_SMEM_RANGE *Ranges, uint32_t Capacity, uint32_t *Count,
                               MTK_MD_SMEM_RANGE *Failure)
{
  uint32_t Index;
  MTK_MD_SMEM_STATUS Status;
  if (!Region->Mapped || Region->ApAccess == 0U) {
    Status = MtkMdSmemUnmapped;
  } else {
    for (Index = 0U; Index < *Count; ++Index)
      if (Region->ApAccess >= Ranges[Index].ApPhys &&
          Region->ApAccess + Bytes <= Ranges[Index].ApPhys + Ranges[Index].Bytes)
        return MtkMdSmemOk;
    if (*Count < Capacity) {
      Ranges[*Count].ApPhys = Region->ApAccess;
      Ranges[*Count].Bytes = Bytes;
      Ranges[*Count].Id = Region->Id;
      (*Count)++;
      return MtkMdSmemOk;
    }
    Status = MtkMdSmemTooSmall;
  }
  if (Failure != NULL) {
    Failure->Id = Region->Id;
    Failure->ApPhys = Region->ApAccess ? Region->ApAccess : Region->ApPhys;
    Failure->Bytes = Bytes;
  }
  return Status;
}

/* ap_md_mem.c:clear_smem_region over a table. */
static MTK_MD_SMEM_STATUS ClearTable(const MTK_MD_SMEM_REGION *Regions, uint32_t RegionCount,
                                     int FirstBoot, MTK_MD_SMEM_RANGE *Ranges,
                                     uint32_t Capacity, uint32_t *Count, MTK_MD_SMEM_RANGE *Failure)
{
  uint32_t Index;
  MTK_MD_SMEM_STATUS Status;
  for (Index = 0U; Index < RegionCount; ++Index) {
    const MTK_MD_SMEM_REGION *Region = &Regions[Index];
    int Clear = FirstBoot ? !(Region->Flag & MTK_SMF_NCLR_FIRST) : (Region->Flag & MTK_SMF_CLR_RESET) != 0U;
    if (!Clear || Region->Size == 0U) continue;
    if ((Status = Emit(Region, Region->Size, Ranges, Capacity, Count, Failure)) != MtkMdSmemOk) return Status;
  }
  return MtkMdSmemOk;
}

MTK_MD_SMEM_STATUS MtkMdSmemClearPlanWithFailure(const MTK_MD_SMEM_LAYOUT *Layout, int FirstBoot,
                                      MTK_MD_SMEM_RANGE *Ranges, uint32_t Capacity,
                                      uint32_t *Count, MTK_MD_SMEM_RANGE *Failure)
{
  const MTK_MD_SMEM_REGION *Region;
  MTK_MD_SMEM_STATUS Status;

  if (Failure != NULL) {
    Failure->Id = UINT32_MAX;
    Failure->ApPhys = 0U;
    Failure->Bytes = 0U;
  }
  if (Layout == NULL || Count == NULL || (Ranges == NULL && Capacity != 0U)) return MtkMdSmemInvalid;
  *Count = 0U;
  if ((Status = ClearTable(Layout->NcRegions, MTK_MD_SMEM_NC_REGIONS, FirstBoot, Ranges, Capacity, Count, Failure)) !=
      MtkMdSmemOk)
    return Status;
  if ((Status = ClearTable(Layout->CRegions, MTK_MD_SMEM_C_REGIONS, FirstBoot, Ranges, Capacity, Count, Failure)) !=
      MtkMdSmemOk)
    return Status;
  if (FirstBoot) return MtkMdSmemOk;
  /* "clear buffer ! first_boot": CCB data, then the DSP log head. */
  Region = MtkMdSmemFind(Layout, MTK_SMEM_USER_CCB_DHL);
  if (Region != NULL && Region->Size != 0U &&
      (Status = Emit(Region, Region->Size, Ranges, Capacity, Count, Failure)) != MtkMdSmemOk)
    return Status;
  Region = MtkMdSmemFind(Layout, MTK_SMEM_USER_RAW_DHL);
  if (Region != NULL && Region->Size != 0U) {
    uint32_t Bytes = Region->Size > MTK_SMEM_RAW_DHL_RESET_CLEAR_BYTES ?
        MTK_SMEM_RAW_DHL_RESET_CLEAR_BYTES : Region->Size;
    if ((Status = Emit(Region, Bytes, Ranges, Capacity, Count, Failure)) != MtkMdSmemOk) return Status;
  }
  return MtkMdSmemOk;
}

static void Put32(uint8_t *P, uint32_t Value)
{
  P[0] = (uint8_t)Value;
  P[1] = (uint8_t)(Value >> 8);
  P[2] = (uint8_t)(Value >> 16);
  P[3] = (uint8_t)(Value >> 24);
}

static void Put64(uint8_t *P, uint64_t Value)
{
  Put32(P, (uint32_t)Value);
  Put32(P + 4, (uint32_t)(Value >> 32));
}

uint32_t MtkMdSmemDescribe(const MTK_MD_SMEM_LAYOUT *Layout, uint8_t *Out, uint32_t Capacity)
{
  uint32_t Table, Index, Written = 0U, Offset = MTK_MD_SMEM_DESCRIBE_HEADER;
  if (Layout == NULL || Out == NULL || Capacity < MTK_MD_SMEM_DESCRIBE_HEADER) return 0U;
  memset(Out, 0, MTK_MD_SMEM_DESCRIBE_HEADER);
  for (Table = 0U; Table < 2U; ++Table) {
    const MTK_MD_SMEM_ENTRY *Entries = Table ? Layout->C : Layout->Nc;
    uint32_t Count = Table ? Layout->CCount : Layout->NcCount;
    if (Count > MTK_MD_SMEM_MAX_ENTRIES) Count = MTK_MD_SMEM_MAX_ENTRIES;
    for (Index = 0U; Index < Count && Capacity - Offset >= MTK_MD_SMEM_DESCRIBE_ENTRY; ++Index) {
      const MTK_MD_SMEM_ENTRY *Entry = &Entries[Index];
      uint8_t *P = Out + Offset;
      int Hashed = Entry->Id >= 0 && (uint32_t)Entry->Id < MTK_SMEM_USER_MAX &&
                   Layout->HashTable[Entry->Id] == (Table ? HASH_C : HASH_NC) &&
                   Layout->HashIndex[Entry->Id] == Index;
      P[0] = (uint8_t)Table;
      P[1] = (uint8_t)Index;
      P[2] = Entry->Mapped;
      P[3] = (uint8_t)Hashed;
      Put32(P + 4, (uint32_t)Entry->Id);
      Put32(P + 8, Entry->Flags);
      Put32(P + 12, Entry->Size);
      Put32(P + 16, Entry->ApOffset);
      Put32(P + 20, Entry->MdOffset);
      Put64(P + 24, Entry->ApPhys);
      Offset += MTK_MD_SMEM_DESCRIBE_ENTRY;
      ++Written;
    }
  }
  Out[0] = 1U;
  Out[1] = Layout->FromLkTables;
  Out[2] = (uint8_t)(Layout->NcCount > 0xFFU ? 0xFFU : Layout->NcCount);
  Out[3] = (uint8_t)(Layout->CCount > 0xFFU ? 0xFFU : Layout->CCount);
  Out[4] = (uint8_t)Written;
  Put64(Out + 8, Layout->NcTotal.ApPhys);
  Put32(Out + 16, Layout->NcTotal.Size);
  Put32(Out + 20, Layout->ResvSmemSize);
  Put64(Out + 24, Layout->ResvSmemAddr);
  return Offset;
}

MTK_MD_SMEM_STATUS MtkMdSmemClearPlan(const MTK_MD_SMEM_LAYOUT *Layout, int FirstBoot,
                                      MTK_MD_SMEM_RANGE *Ranges, uint32_t Capacity,
                                      uint32_t *Count)
{
  return MtkMdSmemClearPlanWithFailure(Layout, FirstBoot, Ranges, Capacity, Count, NULL);
}
