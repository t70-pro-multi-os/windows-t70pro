/* SPDX-License-Identifier: GPL-2.0-only */
/* MD1 boot handshake data for the gen 6295 modem, after the T70 kernel:
 *
 *  - HS1 (modem -> AP): the control message with data[1] ==
 *    MD_INIT_START_BOOT and reserved == MD_INIT_CHK_ID that carries
 *    struct md_query_ap_feature (ccci_fsm.c:ccci_fsm_recv_control_packet
 *    and fsm_routine_start).
 *  - The AP runtime records written at the start of RAW_RUNTIME_DATA
 *    (ccci_fsm.c:ccci_md_prepare_runtime_data with config_ap_side_feature,
 *    append_runtime_feature, get_booting_start_id, ccci_md_get_time_info,
 *    ccci_smem_region_set_runtime, ccci_sib_region_set_runtime and
 *    ccci_md_mem_inf_prepare).
 *  - HS2 (AP -> modem): struct ap_query_md_feature or
 *    ap_query_md_feature_v2_1 behind the up_header in the CCIF SRAM
 *    (modem_sys1.c:md_cd_send_runtime_data_v2, config_ap_runtime_data_v2,
 *    config_ap_runtime_data_v2_1; ccci_hif_ccif.c:ccif_hif_fill_rt_header),
 *    and the RAW_DBM guard image of md_cd_smem_sub_region_init_old.
 *
 * Everything is built into caller buffers in normal memory, byte by byte in
 * little-endian order; the driver copies them to the uncached shared memory
 * or SRAM with 32-bit writes (the kernel uses memcpy_toio/ccif_write32).
 * Nothing here touches hardware or allocates.
 *
 * Stock order on every start: MtkMdSmemClearPlan (BOOT_WAITING_FOR_HS1,
 * before power-on), power on, wait for HS1, MtkMdRuntimeBuild into
 * RAW_RUNTIME_DATA, MtkMdRuntimeBuildHs2 into the SRAM, MtkMdRuntimeBuildDbm
 * into RAW_DBM, then the H2D_SRAM channel interrupt. */
#ifndef MTK_MD_RUNTIME_H
#define MTK_MD_RUNTIME_H
#include <stddef.h>
#include <stdint.h>
#include "MdSmem.h"

#define MTK_MD_RT_FEATURE_COUNT 64U             /* FEATURE_COUNT */
#define MTK_MD_RT_MD_QUERY_PATTERN 0x49434343U  /* MD_FEATURE_QUERY_PATTERN */
#define MTK_MD_RT_AP_QUERY_PATTERN 0x43434349U  /* AP_FEATURE_QUERY_PATTERN */
#define MTK_MD_RT_CCCI_HEADER_BYTES 16U         /* struct ccci_header */
#define MTK_MD_RT_MD_QUERY_BYTES 224U           /* struct md_query_ap_feature */
#define MTK_MD_RT_HS1_BYTES (MTK_MD_RT_CCCI_HEADER_BYTES + MTK_MD_RT_MD_QUERY_BYTES)
#define MTK_MD_RT_AP_QUERY_V2_BYTES 220U        /* struct ap_query_md_feature */
#define MTK_MD_RT_AP_QUERY_V2_1_BYTES 156U      /* struct ap_query_md_feature_v2_1 */
#define MTK_MD_RT_AP_AREA_BYTES 0x800U          /* CCCI_SMEM_SIZE_RUNTIME_AP */
#define MTK_MD_RT_MD_AREA_BYTES 0x800U          /* CCCI_SMEM_SIZE_RUNTIME_MD */
#define MTK_MD_RT_RECORD_HEADER_BYTES 8U        /* struct ccci_runtime_feature */
#define MTK_MD_RT_INIT_CHK_ID 0x5555FFFFU       /* MD_INIT_CHK_ID */
#define MTK_MD_RT_INIT_START_BOOT 0U            /* MD_INIT_START_BOOT */
#define MTK_MD_RT_CONTROL_RX 0U                 /* CCCI_CONTROL_RX */
#define MTK_MD_RT_CONTROL_TX 1U                 /* CCCI_CONTROL_TX */
/* NET_RX_BUF (SKB_4K = CCCI_MTU + 128 = 3584) - sizeof(struct ccci_header). */
#define MTK_MD_RT_CCMNI_MTU 3568U
#define MTK_MD_RT_EE_SMEM_BYTES 0x10000U        /* CCCI_EE_SMEM_TOTAL_SIZE */
/* md_cd_smem_sub_region_init_old: two guard words, CCCI_SMEM_SIZE_DBM (160)
 * bytes of zero, two guard words. The MDPM table of mtk_mdpm
 * (init_md_section_level(KR_MD1, dbm + 8 ints)) starts at byte 0x20. */
#define MTK_MD_RT_DBM_BYTES 176U
#define MTK_MD_RT_DBM_GUARD 0x44444444U
#define MTK_MD_RT_DBM_MDPM_OFFSET 0x20U

/* MtkCcciMemoryHandoff.h flag bits, repeated to keep this core free of
 * firmware headers (the tests check that they match). */
#define MTK_MD_RT_HANDOFF_IMAGE_LOAD_OK 0x1U
#define MTK_MD_RT_HANDOFF_BOOT_STATUS_MATCHED 0x2U

/* enum CCCI_FEATURE_* (support_mask). */
#define MTK_MD_FEATURE_NOT_EXIST 0U
#define MTK_MD_FEATURE_NOT_SUPPORT 1U
#define MTK_MD_FEATURE_MUST_SUPPORT 2U
#define MTK_MD_FEATURE_OPTIONAL_SUPPORT 3U
#define MTK_MD_FEATURE_SUPPORT_BACKWARD_COMPAT 4U

/* inc/ccci_modem.h: MD_CCCI_RUNTIME_FEATURE_ID. */
#define MTK_MD_RT_BOOT_INFO 0U
#define MTK_MD_RT_EXCEPTION_SHARE_MEMORY 1U
#define MTK_MD_RT_CCIF_SHARE_MEMORY 2U
#define MTK_MD_RT_SMART_LOGGING_SHARE_MEMORY 3U
#define MTK_MD_RT_MD1MD3_SHARE_MEMORY 4U
#define MTK_MD_RT_MISC_INFO_HIF_DMA_REMAP 5U
#define MTK_MD_RT_MISC_INFO_RTC_32K_LESS 6U
#define MTK_MD_RT_MISC_INFO_RANDOM_SEED_NUM 7U
#define MTK_MD_RT_MISC_INFO_GPS_COCLOCK 8U
#define MTK_MD_RT_MISC_INFO_SBP_ID 9U
#define MTK_MD_RT_MISC_INFO_CCCI 10U
#define MTK_MD_RT_MISC_INFO_CLIB_TIME 11U
#define MTK_MD_RT_MISC_INFO_C2K 12U
#define MTK_MD_RT_MD_IMAGE_START_MEMORY 13U
#define MTK_MD_RT_CCISM_SHARE_MEMORY 14U
#define MTK_MD_RT_CCB_SHARE_MEMORY 15U
#define MTK_MD_RT_DHL_RAW_SHARE_MEMORY 16U
#define MTK_MD_RT_DT_NETD_SHARE_MEMORY 17U
#define MTK_MD_RT_DT_USB_SHARE_MEMORY 18U
#define MTK_MD_RT_EE_AFTER_EPOF 19U
#define MTK_MD_RT_AP_CCMNI_MTU 20U
#define MTK_MD_RT_MISC_INFO_CUSTOMER_VAL 21U
#define MTK_MD_RT_CCCI_FAST_HEADER 22U
#define MTK_MD_RT_MISC_INFO_C2K_MEID 24U
#define MTK_MD_RT_LWA_SHARE_MEMORY 25U
#define MTK_MD_RT_AUDIO_RAW_SHARE_MEMORY 26U
#define MTK_MD_RT_MULTI_MD_MPU 27U
#define MTK_MD_RT_CCISM_SHARE_MEMORY_EXP 28U
#define MTK_MD_RT_MD_PHY_CAPTURE 29U
#define MTK_MD_RT_MD_CONSYS_SHARE_MEMORY 30U
#define MTK_MD_RT_MD_USIP_SHARE_MEMORY 31U
#define MTK_MD_RT_MD_MTEE_SHARE_MEMORY_ENABLE 32U
#define MTK_MD_RT_MD_POS_SHARE_MEMORY 33U
#define MTK_MD_RT_UDC_RAW_SHARE_MEMORY 34U
#define MTK_MD_RT_MD_WIFI_PROXY_SHARE_MEMORY 35U
#define MTK_MD_RT_NVRAM_CACHE_SHARE_MEMORY 36U
#define MTK_MD_RT_SECURITY_SHARE_MEMORY 37U
#define MTK_MD_RT_MD_MEM_AP_VIEW_INF 38U
#define MTK_MD_RT_AMMS_DRDI_COPY 45U
#define MTK_MD_RT_MD_DATA_SMEM_INF 49U
#define MTK_MD_RT_SPM_MD_PARA 54U
#define MTK_MD_RT_MD_POST_DUMP 55U
#define MTK_MD_RT_LOW_POWER_SHARE_MEMORY 56U
#define MTK_MD_RT_DBM_SHARE_MEMORY 57U

/* CCCI_IOC_SET_BOOT_DATA payload (u32[16], enum MD_CFG_*), sent by
 * ccci_mdinit before it starts the modem. */
#define MTK_MD_BOOT_DATA_WORDS 16U
#define MTK_MD_BOOT_DATA_MDLOG_MODE 0U
#define MTK_MD_BOOT_DATA_SBP_CODE 1U
#define MTK_MD_BOOT_DATA_DUMP_FLAG 2U
#define MTK_MD_BOOT_DATA_SBP_SUB_ID 3U
#define MTK_MD_BOOT_DATA_RAT_CHK_FLAG 4U
#define MTK_MD_BOOT_DATA_RAT_STR0 5U   /* ..RAT_STR5 (10): RAT string */
#define MTK_MD_BOOT_DATA_WM_IDX 11U
#define MTK_MD_BOOT_DATA_LOG_LEVEL 12U
#define MTK_MD_DBG_DUMP_INVALID 0xFFFFFFFFU /* MD_DBG_DUMP_INVALID */
/* ccci_util_md_rat.c capability bits: G 0x1, T 0x2, C 0x4, W 0x8,
 * Lt 0x10, Lf 0x20, N 0x40. */
#define MTK_MD_RAT_C2K 0x4U
/* ro.vendor.mtk_protocol1_rat_config = Lf/Lt/W/G on the stock image. */
#define MTK_MD_RAT_STOCK 0x39U

/* Inputs the stock kernel takes from Android user space, the device tree
 * or hardware. Windows has no Android property store or NVRAM service, so
 * the caller fills these; MtkMdBootEnvDefaults gives the stock values where
 * they are known.
 *
 * UNRESOLVED (defaults used until settled):
 *  - SbpCode: ccci_mdinit sends persist.vendor.mtk_usp_md_sbp_code or the
 *    NVRAM APCFG/APRDCL MD_SBP record; neither exists on Windows. 0 here;
 *    the modem then uses its own default carrier profile.
 *  - MdlogMode: 0 = logging idle, no mdwait (ccci_mdinit with the modem
 *    logger off).
 *  - RatBitmap: ccci_util_md_rat.c derives it from the boot data RAT
 *    string or WM index checked against the image capability (md1_chk);
 *    not ported. MTK_MD_RAT_STOCK here.
 *  - AdcMilliVolts: ccci_auxadc.c reads md-auxadc channel 2 of
 *    auxadc@11001000 at probe; >= 100 mV marks a phone, below an EVB.
 *    Not measured on the T70; 100 (phone) here.
 *  - TimeZone: port_ipc.c current_time_zone comes from an Android ioctl;
 *    the caller passes minutes west of UTC (0 if unknown).
 *  - The MDPM table that mtk_mdpm writes into RAW_DBM + 0x20 is not ported
 *    (see MtkMdRuntimeBuildDbm). */
typedef struct {
  /* CCCI_IOC_SET_BOOT_DATA via ccci_fsm_ioctl.c:ccci_md_set_boot_data. */
  uint32_t MdlogMode;   /* [0] md->mdlg_mode: bits 0..7 logging mode
                         * (get_booting_start_id casts to unsigned char),
                         * bits 16..31 mdwait time */
  uint32_t SbpCode;     /* [1] md->sbp_code -> MISC_INFO_SBP_ID[0] */
  uint32_t DbgDumpFlag; /* [2] md_dbg_dump_flag; exception dumps only */
  uint32_t SbpSubId;    /* [3] stored by the ioctl, read by nothing */
  uint32_t RatBitmap;   /* get_soc_md_rt_rat(): SBP_ID[1], C2K */
  /* Other sources. */
  uint32_t BootMode;        /* ccci_get_boot_mode_from_dts: 0 normal */
  int32_t AdcMilliVolts;    /* ccci_get_adc_mV */
  uint32_t UnifiedPortsCfg; /* mddriver unified-ports-cfg; absent in stock: 0 */
  int32_t TimeZone;         /* current_time_zone (minutes west) */
  int32_t DstTime;          /* sys_tz.tz_dsttime */
  int64_t UnixSeconds;      /* ktime_get_real_ts64: tv_sec */
  uint32_t Microseconds;    /* tv_nsec / NSEC_PER_USEC */
  uint64_t ArchCounter;     /* arch_timer_read_counter (CNTVCT) */
  uint32_t RandomSeed;      /* get_random_bytes */
  const void *SpmResource;  /* mddriver spm-resource-setting; absent in stock */
  uint32_t SpmResourceBytes;
} MTK_MD_BOOT_ENV;

typedef enum {
  MtkMdRtOk = 0,
  MtkMdRtInvalid,
  MtkMdRtNoModem,         /* LK did not load MD1, or reported an error */
  MtkMdRtNotBooted,       /* image loaded, MD boot status did not match */
  MtkMdRtNotHs1,          /* not an HS1 control message */
  MtkMdRtOldHandshake,    /* 16-byte HS1 without a feature query */
  MtkMdRtBadLength,       /* "invalid MD_QUERY_MSG" */
  MtkMdRtBadPattern,      /* "md_feature pattern is wrong" */
  MtkMdRtMustUnsupported, /* "feature %u not support for AP" */
  MtkMdRtNoRegion,        /* a region the step writes is missing/too small */
  MtkMdRtTooSmall,        /* caller buffer or the 0x800-byte AP area */
  MtkMdRtUnsupported      /* path not ported (gen >= 6297 DBM) */
} MTK_MD_RT_STATUS;

typedef enum {
  MtkMdControlOther = 0,
  MtkMdControlHs1,
  MtkMdControlHs2 /* boot ready */
} MTK_MD_CONTROL_KIND;

typedef struct {
  uint32_t HeadPattern;
  uint32_t TailPattern;
  uint8_t Feature[MTK_MD_RT_FEATURE_COUNT]; /* support_mask | version << 4 */
} MTK_MD_HS1;

typedef struct {
  uint32_t Bytes;   /* runtime records written */
  uint32_t Records;
  uint8_t MultiMdMpu; /* md->multi_md_mpu_support: selects the HS2 format */
  uint8_t FailedFeature;
  uint8_t Support[MTK_MD_RT_FEATURE_COUNT]; /* negotiated support_info */
  uint8_t Ap[MTK_MD_RT_FEATURE_COUNT];      /* config_ap_side_feature */
} MTK_MD_RT_RESULT;

typedef struct {
  /* up_header (ccif_hif_fill_rt_header). */
  uint32_t Data0;       /* 0 */
  uint32_t Data1;       /* packet size */
  uint32_t ChannelWord; /* CCCI_CONTROL_TX, sequence 0 */
  uint32_t Reserved;    /* MD_INIT_CHK_ID */
  uint8_t Header[MTK_MD_RT_CCCI_HEADER_BYTES];
  uint32_t PacketBytes;  /* header + payload: 172 (v2_1) or 236 (v2) */
  uint32_t PayloadBytes; /* 156 or 220, at ccif_sram_layout.ap_rt_data */
  uint8_t Version21;
} MTK_MD_HS2;

void MtkMdBootEnvDefaults(MTK_MD_BOOT_ENV *Env);
/* ccci_md_set_boot_data: logger mode, SBP code, dump flag (kept when
 * MD_DBG_DUMP_INVALID) and sub id. The RAT words are not interpreted. */
void MtkMdBootEnvSetBootData(MTK_MD_BOOT_ENV *Env, const uint32_t Data[MTK_MD_BOOT_DATA_WORDS]);

/* The handoff's flags and the hdr_tbl_inf result: MtkMdRtNoModem unless LK
 * loaded MD1 without error, MtkMdRtNotBooted unless the MD boot status
 * matched. */
MTK_MD_RT_STATUS MtkMdRuntimeLkModemReady(const MTK_MD_SMEM_LAYOUT *Layout, uint32_t HandoffFlags);

/* ccci_fsm_recv_control_packet on a 16-byte ccci_header. */
MTK_MD_CONTROL_KIND MtkMdRuntimeClassify(const void *Header, uint32_t Bytes);

/* fsm_routine_start: Message is the header followed by the query
 * (MTK_MD_RT_HS1_BYTES). A 16-byte HS1 is MtkMdRtOldHandshake: stock then
 * skips the runtime records but still sends HS2 (v2). Stock also sends HS2
 * after a bad length, a bad pattern or MtkMdRtMustUnsupported; whether to
 * do the same is the driver's choice. */
MTK_MD_RT_STATUS MtkMdRuntimeParseHs1(const void *Message, uint32_t Bytes, MTK_MD_HS1 *Hs1);

/* config_ap_side_feature for this layout and the modem's CLIB version. */
void MtkMdRuntimeApFeatures(const MTK_MD_SMEM_LAYOUT *Layout, const MTK_MD_HS1 *Hs1,
                            uint8_t Ap[MTK_MD_RT_FEATURE_COUNT]);

/* ccci_md_prepare_runtime_data: negotiates all 64 features in order and
 * writes the records to Out, which the driver then copies to the start of
 * RAW_RUNTIME_DATA (ApAccess of MtkMdSmemFind(.., RAW_RUNTIME_DATA)). The
 * records must fit both Capacity and the 0x800-byte AP half of that region
 * (the kernel does not check). RAW_RUNTIME_DATA must exist, be mapped and
 * hold both halves. On MtkMdRtMustUnsupported the records before
 * FailedFeature are in Out, as in the kernel. */
MTK_MD_RT_STATUS MtkMdRuntimeBuild(const MTK_MD_SMEM_LAYOUT *Layout, const MTK_MD_BOOT_ENV *Env,
                                   const MTK_MD_HS1 *Hs1, void *Out, uint32_t Capacity,
                                   MTK_MD_RT_RESULT *Result);

/* md_cd_send_runtime_data_v2: v2_1 when the negotiation enabled
 * MULTI_MD_MPU (stock never clears md->multi_md_mpu_support afterwards),
 * else v2. Payload receives PayloadBytes for ccif_sram_layout.ap_rt_data. */
MTK_MD_RT_STATUS MtkMdRuntimeBuildHs2(const MTK_MD_SMEM_LAYOUT *Layout, int MultiMdMpu,
                                      void *Payload, uint32_t Capacity, MTK_MD_HS2 *Hs2);

/* md_cd_smem_sub_region_init_old (gen < 6297): the MTK_MD_RT_DBM_BYTES
 * image for the start of RAW_DBM (not the +8 user address) and where it
 * goes. The stock kernel then lets mtk_mdpm write its MDPM section table
 * at RAW_DBM + MTK_MD_RT_DBM_MDPM_OFFSET; that table is not ported. */
MTK_MD_RT_STATUS MtkMdRuntimeBuildDbm(const MTK_MD_SMEM_LAYOUT *Layout, void *Out, uint32_t Capacity,
                                      uint64_t *ApPhys);

#endif
