/* SPDX-License-Identifier: GPL-2.0-only */
/* AP <-> MD1 shared-memory layout for the gen 6295 modem on an MT6789
 * (ap-plat-info 6789), as the T70 kernel builds it:
 *
 *  - ccci_util/ccci_util_md_mem.c:mtk_ccci_md_smem_layout_init: the
 *    non-cacheable and cacheable tables from the LK tags nc_smem_layout and
 *    c_smem_layout (get_md_smem_layout_tbl_from_lk_tag), or the
 *    gen6295_noncacheable_tbl/gen6295_cacheable_tbl fallback filled by
 *    cmpt_nc_smem_layout_init/cmpt_c_smem_layout_init; the id hash and the
 *    per-run mapping of map_phy_to_kernel/map_and_update_tbl;
 *    mtk_ccci_get_smem_by_id and mtk_ccci_get_md_nc/c_smem_inf.
 *  - eccci/fsm/ap_md_mem.c:ap_md_mem_init (chosen by
 *    modem_sys1.c:ccci_md_config because ap-plat-info is 6789):
 *    md1_noncacheable_tbl/md1_cacheable_tbl filled by init_smem_regions,
 *    then post_cfg_for_ccb; ccci_md_get_smem_by_user_id; and the zeroing of
 *    ccci_md_clear_smem/clear_smem_region as a plan.
 *  - ccci_util/ccci_util_lib_fo.c:share_memory_info_parsing,
 *    nc_smem_info_parsing and cshare_memory_info_parsing for the values the
 *    runtime data reports.
 *
 * Addresses: ApPhys is the AP physical address the kernel records for a
 * region (rt_smem_region_lk_fmt.ap_phy / ccci_smem_region.base_ap_view_phy);
 * ApAccess is the physical address behind the kernel's mapping
 * (base_ap_view_vir), which is what the AP actually reads and writes;
 * MdView is the modem's address (md_offset + 0x40000000).
 *
 * MtkMdSmemInit fails closed: every sized region must lie below 2^36 on the
 * AP side and below 2^32 on the modem side, sit 4-byte aligned inside its
 * table's window at the same offset on both sides, and overlap no other
 * sized region, the other table or the modem image. Nothing here maps,
 * reads or writes shared memory; nothing allocates. */
#ifndef MTK_MD_SMEM_H
#define MTK_MD_SMEM_H
#include <stddef.h>
#include <stdint.h>
#include "LkCcciTags.h"

/* include/mt-plat/mtk_ccci_common.h: enum SMEM_USER_ID. */
#define MTK_SMEM_USER_RAW_DBM 0U
#define MTK_SMEM_USER_CCB_DHL 1U /* SMEM_USER_CCB_START */
#define MTK_SMEM_USER_CCB_MD_MONITOR 2U
#define MTK_SMEM_USER_CCB_META 3U /* SMEM_USER_CCB_END */
#define MTK_SMEM_USER_RAW_CCB_CTRL 4U
#define MTK_SMEM_USER_RAW_DHL 5U
#define MTK_SMEM_USER_RAW_MDM 6U
#define MTK_SMEM_USER_RAW_NETD 7U
#define MTK_SMEM_USER_RAW_USB 8U
#define MTK_SMEM_USER_RAW_AUDIO 9U
#define MTK_SMEM_USER_RAW_DFD 10U
#define MTK_SMEM_USER_RAW_LWA 11U
#define MTK_SMEM_USER_RAW_MDCCCI_DBG 12U
#define MTK_SMEM_USER_RAW_MDSS_DBG 13U
#define MTK_SMEM_USER_RAW_RUNTIME_DATA 14U
#define MTK_SMEM_USER_RAW_FORCE_ASSERT 15U
#define MTK_SMEM_USER_CCISM_SCP 16U
#define MTK_SMEM_USER_RAW_MD2MD 17U
#define MTK_SMEM_USER_RAW_RESERVED 18U
#define MTK_SMEM_USER_CCISM_MCU 19U
#define MTK_SMEM_USER_CCISM_MCU_EXP 20U
#define MTK_SMEM_USER_SMART_LOGGING 21U
#define MTK_SMEM_USER_RAW_MD_CONSYS 22U
#define MTK_SMEM_USER_RAW_PHY_CAP 23U
#define MTK_SMEM_USER_RAW_USIP 24U
#define MTK_SMEM_USER_RESV_0 25U
#define MTK_SMEM_USER_ALIGN_PADDING 26U
#define MTK_SMEM_USER_RAW_UDC_DATA 27U
#define MTK_SMEM_USER_RAW_UDC_DESCTAB 28U
#define MTK_SMEM_USER_RAW_AMMS_POS 29U
#define MTK_SMEM_USER_RAW_ALIGN_PADDING 30U
#define MTK_SMEM_USER_MD_WIFI_PROXY 31U
#define MTK_SMEM_USER_MD_NVRAM_CACHE 32U
#define MTK_SMEM_USER_LOW_POWER 33U
#define MTK_SMEM_USER_SECURITY_SMEM 34U
#define MTK_SMEM_USER_SAP_EX_DBG 35U
#define MTK_SMEM_USER_SAP_DFD_DBG 36U
#define MTK_SMEM_USER_32K_LOW_POWER 37U
#define MTK_SMEM_USER_USB_DATA 38U
#define MTK_SMEM_USER_MD_CDMR 39U
#define MTK_SMEM_USER_RESERVED 40U
#define MTK_SMEM_USER_MD_DRDI 41U
#define MTK_SMEM_USER_MD_DATA 42U
#define MTK_SMEM_USER_MD_BIGDATA 43U
#define MTK_SMEM_USER_MD_IPCA_BIGDATA 44U
#define MTK_SMEM_USER_MD_POST_DUMP 46U
#define MTK_SMEM_USER_MAX 47U

/* ccci_util_md_mem.c: SMEM_ATTR_* flags of the util tables (only NO_MAP
 * changes the layout). */
#define MTK_SMEM_ATTR_MD_NC 0x001U
#define MTK_SMEM_ATTR_MD_C 0x002U
#define MTK_SMEM_ATTR_PADDING 0x004U
#define MTK_SMEM_ATTR_NO_MAP 0x008U
#define MTK_SMEM_ATTR_NO_INIT 0x010U
#define MTK_SMEM_ATTR_CCCI_USE 0x020U
#define MTK_SMEM_ATTR_DEDICATED_MPU 0x040U
#define MTK_SMEM_CLR_RESET 0x080U
#define MTK_SMEM_NO_CLR_FIRST 0x100U

/* eccci/fsm/ap_md_mem.h: enum SMEM_FLAG of the eccci tables. */
#define MTK_SMF_CLR_RESET 0x1U
#define MTK_SMF_NCLR_FIRST 0x2U
#define MTK_SMF_MD3_RELATED 0x4U
#define MTK_SMF_NO_REMAP 0x8U

#define MTK_SMEM_MD_VIEW_BASE 0x40000000U
#define MTK_SMEM_AP_LIMIT UINT64_C(0x1000000000) /* 36-bit AP physical space */
/* ap_md_mem.c: CCB_CACHE_CTRL_SIZE, and CCB_CACHE_CTRL_SIZE_1M when the
 * mddriver node has md1_ccb_gear_ver = 1 (the stock T70 DT has none). */
#define MTK_SMEM_CCB_CTRL_2M 0x200000U
#define MTK_SMEM_CCB_CTRL_1M 0x100000U
/* ccci_util_md_mem.c:cmpt_c_smem_layout_init default cache offset. */
#define MTK_SMEM_DEFAULT_CACHE_OFFSET 0x8000000U
/* mtk_ccci_get_smem_start_addr: gen < 6297 users of RAW_DBM skip the
 * 8-byte head guard. */
#define MTK_SMEM_DBM_USER_OFFSET 8U
/* ccci_md_clear_smem: on a reboot only the first 128 * sizeof(long long)
 * bytes of RAW_DHL are cleared. */
#define MTK_SMEM_RAW_DHL_RESET_CLEAR_BYTES 1024U

#define MTK_MD_SMEM_MAX_ENTRIES 64U /* per LK table; more is rejected */
#define MTK_MD_SMEM_NC_REGIONS 26U  /* md1_noncacheable_tbl */
#define MTK_MD_SMEM_C_REGIONS 10U   /* md1_cacheable_tbl */

typedef enum {
  MtkMdSmemOk = 0,
  MtkMdSmemInvalid,      /* arguments or parameters */
  MtkMdSmemUnsupported,  /* generation/platform path not ported */
  MtkMdSmemNoModem,      /* LK did not load MD1 (hdr_count/hdr_tbl_inf) */
  MtkMdSmemMissing,      /* a required tag is absent */
  MtkMdSmemMalformed,    /* a tag has the wrong size or impossible contents */
  MtkMdSmemOutOfRange,   /* beyond 36-bit AP or 32-bit MD space, or overflow */
  MtkMdSmemMisaligned,
  MtkMdSmemInconsistent, /* AP address, mapping and MD view disagree */
  MtkMdSmemOverlap,
  MtkMdSmemUnmapped,     /* a region to clear has no AP mapping */
  MtkMdSmemTooSmall      /* caller capacity */
} MTK_MD_SMEM_STATUS;

/* rt_smem_region_lk_fmt (40 bytes in the LK tag) plus derived fields. */
typedef struct {
  uint64_t ApPhys;
  int32_t Id;
  uint32_t ApOffset;
  uint32_t Size;
  uint32_t Align;
  uint32_t Flags;    /* MTK_SMEM_ATTR_* */
  uint32_t MdOffset; /* MdView = MdOffset + MTK_SMEM_MD_VIEW_BASE */
  uint64_t ApAccess; /* 0 when not mapped */
  uint8_t Mapped;    /* inside a map_phy_to_kernel run */
} MTK_MD_SMEM_ENTRY;

/* struct ccci_smem_region as ap_md_mem_init leaves it. */
typedef struct {
  uint32_t Id;
  uint32_t Flag;     /* MTK_SMF_* */
  uint32_t Size;
  uint32_t Offset;   /* MdView - table MdView base, modulo 2^32 */
  uint64_t ApPhys;   /* 0 for ids the util tables lack */
  uint64_t ApAccess; /* 0 when not mapped */
  uint32_t MdView;   /* see MtkMdSmemInit about ids the util tables lack */
  uint8_t Present;   /* the util tables have this id */
  uint8_t Mapped;
} MTK_MD_SMEM_REGION;

typedef struct {
  uint64_t ApPhys; /* first table entry's ap_phy */
  uint32_t MdView; /* first table entry's md_offset + 0x40000000 */
  uint32_t Size;   /* sum of every entry's size */
} MTK_MD_SMEM_TOTAL;

typedef struct {
  uint32_t MdGeneration; /* mddriver mediatek,md_generation (stock 6295) */
  uint32_t ApPlatform;   /* mddriver mediatek,ap-plat-info (stock 6789) */
  uint64_t Bank0Base;    /* modem image (MD ROM/RW) from the CCCI handoff */
  uint32_t Bank0Size;
  uint32_t CcbCtrlSize;  /* MTK_SMEM_CCB_CTRL_2M or MTK_SMEM_CCB_CTRL_1M */
} MTK_MD_SMEM_PARAMS;

typedef struct {
  uint32_t MdGeneration;
  uint32_t ApPlatform;
  uint8_t FromLkTables;  /* 1: nc/c_smem_layout tags, 0: gen6295 fallback */
  uint32_t NcCount, CCount;
  MTK_MD_SMEM_ENTRY Nc[MTK_MD_SMEM_MAX_ENTRIES];
  MTK_MD_SMEM_ENTRY C[MTK_MD_SMEM_MAX_ENTRIES];
  /* s_smem_hash_tbl: 0 none, 1 Nc, 2 C; the last entry of an id wins. */
  uint8_t HashTable[MTK_SMEM_USER_MAX];
  uint8_t HashIndex[MTK_SMEM_USER_MAX];
  MTK_MD_SMEM_TOTAL NcTotal, CTotal;
  MTK_MD_SMEM_REGION NcRegions[MTK_MD_SMEM_NC_REGIONS];
  MTK_MD_SMEM_REGION CRegions[MTK_MD_SMEM_C_REGIONS];
  uint64_t Bank0Base;
  uint32_t Bank0Size;
  /* ccci_util_lib_fo.c getters (absent tags keep the kernel defaults). */
  uint64_t ResvSmemAddr;     /* smem_layout.base_addr + ap_md1_smem_offset */
  uint32_t ResvSmemSize;     /* smem_layout.ap_md1_smem_size */
  uint64_t CcbAddr;          /* ccb_info */
  uint32_t CcbSize;
  uint64_t CsmemAddr;        /* md1_bank4_cache_info, or ccb_info for old LK */
  uint32_t CsmemSize;
  uint32_t UdcNcSize;        /* udc_layout */
  uint32_t UdcCSize;
  uint64_t SibAddr;          /* md1_sib_info */
  uint32_t SibSize;
  uint32_t PhyCapSize;       /* md1_phy_cap, default 0 */
  int32_t DfdSize;           /* smem_dfd_size, default -1, nc_smem_info_ext wins */
  int32_t AmmsPosSize;       /* smem_amms_pos_size, default -1, nc_smem_info_ext wins */
  int32_t AlignPaddingSize;  /* smem_align_padding_size, default -1 */
  uint32_t CacheOffset;      /* md1_smem_cahce_offset, default 0x8000000 */
  uint32_t MteeSupport;      /* mtee_support, default 0 */
  uint32_t Md1ImageRawSize;  /* md1img, default 0 */
  /* ccci_util_lib_fo.c:md_mem_info_parsing: the MD1 (md_id 0) entry of
   * hdr_tbl_inf, 24 bytes per entry as LK writes them. */
  uint32_t HdrCount;         /* hdr_count */
  uint64_t HdrBase;          /* base_addr, must equal Bank0Base */
  uint32_t HdrSize;          /* size, must equal Bank0Size */
  int32_t MdLoadErrno;       /* errno, sign-extended like lk_load_img_err_no */
  uint32_t MdType;           /* md_type (md_type_at_lk) */
  uint32_t MdImageVersion;   /* ver */
} MTK_MD_SMEM_LAYOUT;

typedef struct {
  uint64_t ApPhys; /* physical address to zero through an uncached mapping */
  uint32_t Bytes;
  uint32_t Id;     /* SMEM user id that asked for it */
} MTK_MD_SMEM_RANGE;

/* Builds the layout from the LK tags. hdr_count and hdr_tbl_inf come
 * first: without them, without an md_id 0 entry, or with a nonzero LK load
 * errno the result is MtkMdSmemNoModem (the kernel leaves the modem
 * disabled) and only the Hdr and Md fields are meaningful. The kernel reads
 * the first hdr_tbl_inf entry into a 32-byte struct and gets zeros when the
 * tag is longer; like the UEFI parser this picks the md_id 0 entry of the
 * 24-byte table instead and requires it to match the handoff's image.
 * On any other failure the layout must not be used.
 *
 * Only the ap_md_mem_init path of a
 * gen >= 6295 modem is ported: gen < 6295, or gen 6295 on another platform
 * (ap_md_mem_init_for_legacy), returns MtkMdSmemUnsupported, as does a
 * gen >= 6297 block without nc/c_smem_layout tags (no gen6297 fallback).
 *
 * Deviations from the kernel, all failing closed: a tag present with the
 * wrong size is an error (the kernel logs and copies a part of it); a block
 * with only some of the four nc/c_smem_layout(_num) tags, or with zero or
 * more than MTK_MD_SMEM_MAX_ENTRIES entries in a table, is an error (the
 * kernel falls back to the gen6295 tables); more than ten
 * md1_bank4_cache_layout items is an error (the kernel overruns a ten-entry
 * array); a csmem CCB address above 4 GiB is an error (the kernel keeps
 * only its low 32 bits).
 *
 * Kept from the kernel: ids missing from the util tables get size 0, ApPhys
 * 0 and the MdView of the previous eccci table entry (init_smem_regions
 * reuses its md_phy local when mtk_ccci_get_smem_by_id finds nothing; 0 for
 * a table's first entry). */
MTK_MD_SMEM_STATUS MtkMdSmemInit(MTK_MD_SMEM_LAYOUT *Layout, const MTK_LK_TAGS *Tags,
                                 const MTK_MD_SMEM_PARAMS *Params);

/* ccci_md_get_smem_by_user_id: the non-cacheable table first, then the
 * cacheable one; NULL for ids neither eccci table lists (size 0 entries are
 * returned). */
const MTK_MD_SMEM_REGION *MtkMdSmemFind(const MTK_MD_SMEM_LAYOUT *Layout, uint32_t Id);

/* mtk_ccci_get_smem_by_id: size, or 0 without touching the outputs when the
 * util tables lack the id. */
uint32_t MtkMdSmemUtilGet(const MTK_MD_SMEM_LAYOUT *Layout, uint32_t Id,
                          uint64_t *ApPhys, uint64_t *ApAccess, uint32_t *MdView);

/* ccci_md_clear_smem(FirstBoot), run on BOOT_WAITING_FOR_HS1 before the
 * modem is powered on (FirstBoot is 1 only for the first start after the
 * driver loads). Lists, in the kernel's order, the AP physical ranges to
 * zero: first boot, every eccci region with a size and without
 * MTK_SMF_NCLR_FIRST; any other boot, regions with MTK_SMF_CLR_RESET (none
 * in these tables), then all of CCB_DHL and the first
 * MTK_SMEM_RAW_DHL_RESET_CLEAR_BYTES of RAW_DHL. A range inside one already
 * listed (CCB_MD_MONITOR/CCB_META share CCB_DHL, RAW_MDM shares RAW_DHL) is
 * not repeated. A range without an AP mapping is an error: the kernel would
 * write through a NULL pointer. */
MTK_MD_SMEM_STATUS MtkMdSmemClearPlan(const MTK_MD_SMEM_LAYOUT *Layout, int FirstBoot,
                                      MTK_MD_SMEM_RANGE *Ranges, uint32_t Capacity,
                                      uint32_t *Count);

/* Diagnostic copy of the parsed tables, for a clear plan that failed. All
 * integers little-endian. Header, 32 bytes: u8 version 1, u8 FromLkTables,
 * u8 NcCount, u8 CCount, u8 entries written, 3 reserved, u64 NcTotal.ApPhys,
 * u32 NcTotal.Size, u32 ResvSmemSize, u64 ResvSmemAddr. Then per entry, NC
 * table first, 32 bytes: u8 table (0 NC, 1 C), u8 index, u8 Mapped, u8 1 if
 * the entry is the one its id hashes to, i32 Id, u32 Flags (MTK_SMEM_ATTR_*),
 * u32 Size, u32 ApOffset, u32 MdOffset, u64 ApPhys. Entries that do not fit
 * are left out. Returns the bytes written, 0 when not even the header fits. */
#define MTK_MD_SMEM_DESCRIBE_HEADER 32U
#define MTK_MD_SMEM_DESCRIBE_ENTRY 32U
uint32_t MtkMdSmemDescribe(const MTK_MD_SMEM_LAYOUT *Layout, uint8_t *Out, uint32_t Capacity);

/* As above, optionally capture the first region that could not be emitted.
 * On an unmapped region ApPhys is the known backing address, if any. */
MTK_MD_SMEM_STATUS MtkMdSmemClearPlanWithFailure(const MTK_MD_SMEM_LAYOUT *Layout, int FirstBoot,
                                      MTK_MD_SMEM_RANGE *Ranges, uint32_t Capacity,
                                      uint32_t *Count, MTK_MD_SMEM_RANGE *Failure);

#endif
