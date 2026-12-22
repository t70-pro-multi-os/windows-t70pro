/* SPDX-License-Identifier: GPL-2.0-only */
/* MD1 boot handshake data; see MdRuntime.h. */
#include "MdRuntime.h"
#include <string.h>

#define HIRES_TIME_VER 1U /* inc/ccci_modem.h */

static uint32_t Le32(const uint8_t *P)
{
  return (uint32_t)P[0] | ((uint32_t)P[1] << 8) | ((uint32_t)P[2] << 16) |
      ((uint32_t)P[3] << 24);
}

static void Put32(uint8_t *P, uint32_t Value)
{
  P[0] = (uint8_t)Value;
  P[1] = (uint8_t)(Value >> 8);
  P[2] = (uint8_t)(Value >> 16);
  P[3] = (uint8_t)(Value >> 24);
}

static uint8_t Mask(uint8_t Support) { return (uint8_t)(Support & 0xFU); }
static uint8_t Version(uint8_t Support) { return (uint8_t)(Support >> 4); }
static uint8_t Pack(uint8_t SupportMask, uint8_t Ver)
{
  return (uint8_t)((SupportMask & 0xFU) | ((Ver & 0xFU) << 4));
}

void MtkMdBootEnvDefaults(MTK_MD_BOOT_ENV *Env)
{
  if (Env == NULL) return;
  memset(Env, 0, sizeof(*Env));
  Env->DbgDumpFlag = MTK_MD_DBG_DUMP_INVALID;
  Env->RatBitmap = MTK_MD_RAT_STOCK;
  Env->AdcMilliVolts = -1;
}

void MtkMdBootEnvSetBootData(MTK_MD_BOOT_ENV *Env, const uint32_t Data[MTK_MD_BOOT_DATA_WORDS])
{
  if (Env == NULL || Data == NULL) return;
  Env->MdlogMode = Data[MTK_MD_BOOT_DATA_MDLOG_MODE];
  Env->SbpCode = Data[MTK_MD_BOOT_DATA_SBP_CODE];
  if (Data[MTK_MD_BOOT_DATA_DUMP_FLAG] != MTK_MD_DBG_DUMP_INVALID)
    Env->DbgDumpFlag = Data[MTK_MD_BOOT_DATA_DUMP_FLAG];
  Env->SbpSubId = Data[MTK_MD_BOOT_DATA_SBP_SUB_ID];
}

MTK_MD_RT_STATUS MtkMdRuntimeLkModemReady(const MTK_MD_SMEM_LAYOUT *Layout, uint32_t HandoffFlags)
{
  if (Layout == NULL) return MtkMdRtInvalid;
  /* ccci_util_lib_fo.c: hdr_count missing (LK_LOAD_MD_ERR_NO_MD_LOAD) or a
   * nonzero lk_load_img_err_no leaves the modem disabled. */
  if ((HandoffFlags & MTK_MD_RT_HANDOFF_IMAGE_LOAD_OK) == 0U || Layout->HdrCount == 0U ||
      Layout->MdLoadErrno != 0 || Layout->HdrBase == 0U || Layout->HdrSize == 0U)
    return MtkMdRtNoModem;
  if ((HandoffFlags & MTK_MD_RT_HANDOFF_BOOT_STATUS_MATCHED) == 0U) return MtkMdRtNotBooted;
  return MtkMdRtOk;
}

MTK_MD_CONTROL_KIND MtkMdRuntimeClassify(const void *Header, uint32_t Bytes)
{
  const uint8_t *P = (const uint8_t *)Header;
  if (P == NULL || Bytes < MTK_MD_RT_CCCI_HEADER_BYTES) return MtkMdControlOther;
  /* switch (ccci_h->data[1]) case MD_INIT_START_BOOT: HS1 when reserved is
   * MD_INIT_CHK_ID, otherwise HS2. */
  if (Le32(P + 4) != MTK_MD_RT_INIT_START_BOOT) return MtkMdControlOther;
  return Le32(P + 12) == MTK_MD_RT_INIT_CHK_ID ? MtkMdControlHs1 : MtkMdControlHs2;
}

MTK_MD_RT_STATUS MtkMdRuntimeParseHs1(const void *Message, uint32_t Bytes, MTK_MD_HS1 *Hs1)
{
  const uint8_t *P = (const uint8_t *)Message;
  if (Hs1 != NULL) memset(Hs1, 0, sizeof(*Hs1));
  if (P == NULL || Hs1 == NULL) return MtkMdRtInvalid;
  if (MtkMdRuntimeClassify(P, Bytes) != MtkMdControlHs1) return MtkMdRtNotHs1;
  if (Bytes == MTK_MD_RT_CCCI_HEADER_BYTES) return MtkMdRtOldHandshake;
  if (Bytes != MTK_MD_RT_HS1_BYTES) return MtkMdRtBadLength;
  P += MTK_MD_RT_CCCI_HEADER_BYTES;
  Hs1->HeadPattern = Le32(P);
  memcpy(Hs1->Feature, P + 4, MTK_MD_RT_FEATURE_COUNT);
  Hs1->TailPattern = Le32(P + 4 + MTK_MD_RT_FEATURE_COUNT);
  if (Hs1->HeadPattern != MTK_MD_RT_MD_QUERY_PATTERN || Hs1->TailPattern != MTK_MD_RT_MD_QUERY_PATTERN)
    return MtkMdRtBadPattern;
  return MtkMdRtOk;
}

static const MTK_MD_SMEM_REGION *Region(const MTK_MD_SMEM_LAYOUT *Layout, uint32_t Id)
{
  return MtkMdSmemFind(Layout, Id);
}

/* ccci_fsm.c:config_ap_side_feature as built for the stock kernel
 * (FEATURE_SCP_CCCI_SUPPORT on; ENABLE_FAST_HEADER,
 * FEATURE_TC1_CUSTOMER_VAL, FEATURE_SYNC_C2K_MEID,
 * CCCI_SUPPORT_AP_MD_SECURE_FEATURE and the MTK_TC10 options off, as the
 * stock ccci_md_all.ko shows). Versions are 0 except CLIB_TIME. */
void MtkMdRuntimeApFeatures(const MTK_MD_SMEM_LAYOUT *Layout, const MTK_MD_HS1 *Hs1,
                            uint8_t Ap[MTK_MD_RT_FEATURE_COUNT])
{
  const uint8_t Must = MTK_MD_FEATURE_MUST_SUPPORT, Not = MTK_MD_FEATURE_NOT_SUPPORT,
      Optional = MTK_MD_FEATURE_OPTIONAL_SUPPORT;
  uint32_t Gen;
  const MTK_MD_SMEM_REGION *MdData;

  if (Ap == NULL) return;
  memset(Ap, 0, MTK_MD_RT_FEATURE_COUNT);
  if (Layout == NULL) return;
  Gen = Layout->MdGeneration;
  Ap[MTK_MD_RT_BOOT_INFO] = Must;
  Ap[MTK_MD_RT_EXCEPTION_SHARE_MEMORY] = Must;
  Ap[MTK_MD_RT_CCIF_SHARE_MEMORY] = Must;
  Ap[MTK_MD_RT_CCISM_SHARE_MEMORY] = Must;
  Ap[MTK_MD_RT_CCISM_SHARE_MEMORY_EXP] = Must;
  Ap[MTK_MD_RT_MD_PHY_CAPTURE] = (Layout->PhyCapSize > 0U || Layout->SibSize > 0U) ? Must : Not;
  Ap[MTK_MD_RT_MD_CONSYS_SHARE_MEMORY] = Must;
  Ap[MTK_MD_RT_MD1MD3_SHARE_MEMORY] = Not;
  if (Gen >= 6297U) {
    const MTK_MD_SMEM_REGION *Desc = Region(Layout, MTK_SMEM_USER_RAW_UDC_DESCTAB);
    const MTK_MD_SMEM_REGION *Data = Region(Layout, MTK_SMEM_USER_RAW_UDC_DATA);
    Ap[MTK_MD_RT_UDC_RAW_SHARE_MEMORY] =
        (Data != NULL && Data->Size > 0U && Desc != NULL && Desc->Size > 0U) ? Must : Not;
  } else {
    /* get_md_resv_udc_info: the udc_layout tag. */
    Ap[MTK_MD_RT_UDC_RAW_SHARE_MEMORY] = (Layout->UdcNcSize > 0U && Layout->UdcCSize > 0U) ? Must : Not;
  }
  Ap[MTK_MD_RT_MD_POS_SHARE_MEMORY] = Layout->AmmsPosSize > 0 ? Must : Not;
  Ap[MTK_MD_RT_CCB_SHARE_MEMORY] = Must;
  Ap[MTK_MD_RT_DHL_RAW_SHARE_MEMORY] = Must;
  Ap[MTK_MD_RT_LWA_SHARE_MEMORY] = Must;
  Ap[MTK_MD_RT_DT_NETD_SHARE_MEMORY] = Must;
  Ap[MTK_MD_RT_DT_USB_SHARE_MEMORY] = Must;
  Ap[MTK_MD_RT_AUDIO_RAW_SHARE_MEMORY] = Must;
  Ap[MTK_MD_RT_MISC_INFO_HIF_DMA_REMAP] = Must;
  Ap[MTK_MD_RT_MULTI_MD_MPU] = Must;
  Ap[MTK_MD_RT_MISC_INFO_RTC_32K_LESS] = Must;
  Ap[MTK_MD_RT_MISC_INFO_RANDOM_SEED_NUM] = Must;
  Ap[MTK_MD_RT_MISC_INFO_GPS_COCLOCK] = Must;
  Ap[MTK_MD_RT_MISC_INFO_SBP_ID] = Must;
  Ap[MTK_MD_RT_MISC_INFO_CCCI] = Must;
  Ap[MTK_MD_RT_MISC_INFO_CLIB_TIME] = Must;
  if (Hs1 != NULL && Version(Hs1->Feature[MTK_MD_RT_MISC_INFO_CLIB_TIME]) == HIRES_TIME_VER)
    Ap[MTK_MD_RT_MISC_INFO_CLIB_TIME] = Pack(Must, HIRES_TIME_VER);
  Ap[MTK_MD_RT_MISC_INFO_C2K] = Must;
  Ap[MTK_MD_RT_MD_IMAGE_START_MEMORY] = Optional;
  Ap[MTK_MD_RT_EE_AFTER_EPOF] = Must;
  Ap[MTK_MD_RT_AP_CCMNI_MTU] = Must;
  Ap[MTK_MD_RT_MISC_INFO_CUSTOMER_VAL] = Not;
  Ap[MTK_MD_RT_MISC_INFO_C2K_MEID] = Not;
  Ap[MTK_MD_RT_SMART_LOGGING_SHARE_MEMORY] = Not;
  Ap[MTK_MD_RT_MD_USIP_SHARE_MEMORY] = Gen >= 6295U ? Optional : Not;
  Ap[MTK_MD_RT_MD_MTEE_SHARE_MEMORY_ENABLE] = Optional;
  Ap[MTK_MD_RT_MD_WIFI_PROXY_SHARE_MEMORY] = Gen >= 6297U ? Optional : Not;
  Ap[MTK_MD_RT_NVRAM_CACHE_SHARE_MEMORY] = Gen >= 6297U ? Must : Not;
  Ap[MTK_MD_RT_SECURITY_SHARE_MEMORY] = Not;
  Ap[MTK_MD_RT_AMMS_DRDI_COPY] = (Gen >= 6297U || Layout->ApPlatform == 6789U) ? Must : Not;
  if (Gen >= 6297U) Ap[MTK_MD_RT_MD_MEM_AP_VIEW_INF] = Optional;
  Ap[MTK_MD_RT_SPM_MD_PARA] = Optional;
  Ap[MTK_MD_RT_LOW_POWER_SHARE_MEMORY] = Optional;
  Ap[MTK_MD_RT_DBM_SHARE_MEMORY] = Optional;
  Ap[MTK_MD_RT_MD_POST_DUMP] = Optional;
  MdData = Region(Layout, MTK_SMEM_USER_MD_DATA);
  Ap[MTK_MD_RT_MD_DATA_SMEM_INF] = (MdData != NULL && MdData->Size > 0U) ? Optional : Not;
}

typedef struct {
  uint8_t *Out;
  uint32_t Limit;
  uint32_t Used;
  uint32_t Records;
} WRITER;

/* append_runtime_feature: 8-byte ccci_runtime_feature, then data_len
 * bytes when Data is given. */
static int Append(WRITER *Writer, uint8_t Feature, uint8_t Support, const uint8_t *Data,
                  uint32_t DataBytes)
{
  uint32_t Total = MTK_MD_RT_RECORD_HEADER_BYTES + (Data != NULL ? DataBytes : 0U);
  uint8_t *P;
  if (Data != NULL && DataBytes > Writer->Limit) return 0;
  if (Total > Writer->Limit - Writer->Used) return 0;
  P = Writer->Out + Writer->Used;
  P[0] = Feature;
  P[1] = Support;
  P[2] = 0U;
  P[3] = 0U;
  Put32(P + 4, DataBytes);
  if (Data != NULL && DataBytes != 0U) memcpy(P + 8, Data, DataBytes);
  Writer->Used += Total;
  Writer->Records++;
  return 1;
}

/* ccci_smem_region_set_runtime: {base_md_view_phy, size}, {0, 0} for ids
 * no eccci table lists. */
static void ShareMemory(const MTK_MD_SMEM_LAYOUT *Layout, uint32_t Id, uint8_t Data[8])
{
  const MTK_MD_SMEM_REGION *Smem = Region(Layout, Id);
  Put32(Data, Smem != NULL ? Smem->MdView : 0U);
  Put32(Data + 4, Smem != NULL ? Smem->Size : 0U);
}

static void Words(uint8_t *Data, uint32_t A, uint32_t B, uint32_t C, uint32_t D)
{
  Put32(Data, A);
  Put32(Data + 4, B);
  Put32(Data + 8, C);
  Put32(Data + 12, D);
}

MTK_MD_RT_STATUS MtkMdRuntimeBuild(const MTK_MD_SMEM_LAYOUT *Layout, const MTK_MD_BOOT_ENV *Env,
                                   const MTK_MD_HS1 *Hs1, void *Out, uint32_t Capacity,
                                   MTK_MD_RT_RESULT *Result)
{
  const MTK_MD_SMEM_REGION *RuntimeData;
  WRITER Writer;
  uint32_t Index;

  if (Result != NULL) memset(Result, 0, sizeof(*Result));
  if (Layout == NULL || Env == NULL || Hs1 == NULL || Out == NULL || Result == NULL)
    return MtkMdRtInvalid;
  if (Layout->HdrCount == 0U || Layout->MdLoadErrno != 0) return MtkMdRtNoModem;
  if (Hs1->HeadPattern != MTK_MD_RT_MD_QUERY_PATTERN || Hs1->TailPattern != MTK_MD_RT_MD_QUERY_PATTERN)
    return MtkMdRtBadPattern;
  RuntimeData = Region(Layout, MTK_SMEM_USER_RAW_RUNTIME_DATA);
  if (RuntimeData == NULL || !RuntimeData->Present || !RuntimeData->Mapped ||
      RuntimeData->Size < MTK_MD_RT_AP_AREA_BYTES + MTK_MD_RT_MD_AREA_BYTES)
    return MtkMdRtNoRegion;
  Writer.Out = (uint8_t *)Out;
  Writer.Limit = Capacity < MTK_MD_RT_AP_AREA_BYTES ? Capacity : MTK_MD_RT_AP_AREA_BYTES;
  Writer.Used = 0U;
  Writer.Records = 0U;
  MtkMdRuntimeApFeatures(Layout, Hs1, Result->Ap);

  for (Index = 0U; Index < MTK_MD_RT_FEATURE_COUNT; ++Index) {
    uint8_t Md = Hs1->Feature[Index], Ap = Result->Ap[Index], Support = 0U;
    uint8_t Data[64];
    const uint8_t *Payload = NULL;
    uint32_t DataBytes = 0U;
    int Skip = 0;
    const MTK_MD_SMEM_REGION *Smem;

    memset(Data, 0, sizeof(Data));
    if (Mask(Md) == MTK_MD_FEATURE_MUST_SUPPORT && Mask(Ap) < MTK_MD_FEATURE_MUST_SUPPORT) {
      Result->FailedFeature = (uint8_t)Index;
      Result->Bytes = Writer.Used;
      Result->Records = Writer.Records;
      return MtkMdRtMustUnsupported;
    }
    switch (Mask(Md)) {
    case MTK_MD_FEATURE_NOT_EXIST:
    case MTK_MD_FEATURE_MUST_SUPPORT:
      Support = Md;
      break;
    case MTK_MD_FEATURE_OPTIONAL_SUPPORT:
      Support = (Version(Md) == Version(Ap) && Mask(Ap) >= MTK_MD_FEATURE_MUST_SUPPORT) ?
          Pack(MTK_MD_FEATURE_MUST_SUPPORT, Version(Ap)) : Pack(MTK_MD_FEATURE_NOT_SUPPORT, Version(Ap));
      break;
    case MTK_MD_FEATURE_SUPPORT_BACKWARD_COMPAT:
      /* The AP mask is not consulted here. */
      Support = Version(Md) >= Version(Ap) ?
          Pack(MTK_MD_FEATURE_MUST_SUPPORT, Version(Ap)) : Pack(MTK_MD_FEATURE_NOT_SUPPORT, Version(Ap));
      break;
    default:
      Support = 0U; /* rt_feature was zeroed */
      break;
    }
    Result->Support[Index] = Support;

    if (Mask(Support) != MTK_MD_FEATURE_MUST_SUPPORT) {
      if (!Append(&Writer, (uint8_t)Index, Support, NULL, 0U)) return MtkMdRtTooSmall;
      continue;
    }
    Payload = Data;
    switch (Index) {
    case MTK_MD_RT_BOOT_INFO: {
      /* get_booting_start_id: (char)logging mode << 8 | boot mode |
       * mdwait time; boot_attributes bit 1 marks a phone. */
      uint32_t StartId = ((Env->MdlogMode & 0xFFU) << 8) | Env->BootMode | (Env->MdlogMode & 0xFFFF0000U);
      Words(Data, MTK_MD_RT_CONTROL_RX, StartId, Env->AdcMilliVolts >= 100 ? 2U : 0U, 0U);
      DataBytes = 16U;
      break;
    }
    case MTK_MD_RT_EXCEPTION_SHARE_MEMORY:
      Smem = Region(Layout, MTK_SMEM_USER_RAW_MDCCCI_DBG);
      if (Smem == NULL) {
        Skip = 1;
        break;
      }
      Put32(Data, Smem->MdView);
      Put32(Data + 4, MTK_MD_RT_EE_SMEM_BYTES);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_CCIF_SHARE_MEMORY:
      ShareMemory(Layout, MTK_SMEM_USER_CCISM_MCU, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_CCISM_SHARE_MEMORY:
      ShareMemory(Layout, MTK_SMEM_USER_CCISM_SCP, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_CCB_SHARE_MEMORY: {
      /* Control part first, then the CCB data: base of CCB_START and the
       * sum of the CCB_START..CCB_END sizes. data_len stays 0 when there is
       * no RAW_CCB_CTRL region. */
      uint32_t Id, Sum = 0U, Base = 0U;
      Smem = Region(Layout, MTK_SMEM_USER_RAW_CCB_CTRL);
      if (Smem != NULL) {
        Put32(Data, Smem->MdView);
        Put32(Data + 4, Smem->Size);
        DataBytes = 16U;
      }
      for (Id = MTK_SMEM_USER_CCB_DHL; Id <= MTK_SMEM_USER_CCB_META; ++Id) {
        Smem = Region(Layout, Id);
        if (Id == MTK_SMEM_USER_CCB_DHL) {
          if (Smem == NULL) break;
          Base = Smem->MdView;
          Sum = 0U;
        }
        if (Smem != NULL) Sum += Smem->Size;
      }
      Put32(Data + 8, Base);
      Put32(Data + 12, Sum);
      break;
    }
    case MTK_MD_RT_DHL_RAW_SHARE_MEMORY:
      ShareMemory(Layout, MTK_SMEM_USER_RAW_DHL, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_LWA_SHARE_MEMORY:
      ShareMemory(Layout, MTK_SMEM_USER_RAW_LWA, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_MD_DATA_SMEM_INF:
      Smem = Region(Layout, MTK_SMEM_USER_MD_DATA);
      if (Smem == NULL || Smem->Size == 0U) {
        Skip = 1;
        break;
      }
      ShareMemory(Layout, MTK_SMEM_USER_MD_DATA, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_MULTI_MD_MPU:
      Result->MultiMdMpu = 1U;
      Payload = NULL;
      DataBytes = 0U;
      break;
    case MTK_MD_RT_DT_NETD_SHARE_MEMORY:
      ShareMemory(Layout, MTK_SMEM_USER_RAW_NETD, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_DT_USB_SHARE_MEMORY:
      ShareMemory(Layout, MTK_SMEM_USER_RAW_USB, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_SMART_LOGGING_SHARE_MEMORY:
      ShareMemory(Layout, MTK_SMEM_USER_SMART_LOGGING, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_MD1MD3_SHARE_MEMORY:
      ShareMemory(Layout, MTK_SMEM_USER_RAW_MD2MD, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_MISC_INFO_HIF_DMA_REMAP:
    case MTK_MD_RT_MISC_INFO_RTC_32K_LESS:
    case MTK_MD_RT_MISC_INFO_GPS_COCLOCK:
    case MTK_MD_RT_EE_AFTER_EPOF:
      DataBytes = 16U;
      break;
    case MTK_MD_RT_MISC_INFO_RANDOM_SEED_NUM:
      Put32(Data, Env->RandomSeed);
      DataBytes = 16U;
      break;
    case MTK_MD_RT_MISC_INFO_SBP_ID:
      Put32(Data, Env->SbpCode);
      Put32(Data + 4, Env->RatBitmap);
      DataBytes = 16U;
      break;
    case MTK_MD_RT_MISC_INFO_CCCI:
      /* Sequence check, MD status polling, unified ports. */
      Put32(Data, 1U | 2U | (Env->UnifiedPortsCfg ? 4U : 0U));
      DataBytes = 16U;
      break;
    case MTK_MD_RT_MISC_INFO_CLIB_TIME: {
      uint64_t Seconds = (uint64_t)Env->UnixSeconds;
      Put32(Data, (uint32_t)Seconds);
      Put32(Data + 4, (uint32_t)(Seconds >> 32));
      Put32(Data + 8, (uint32_t)Env->TimeZone);
      Put32(Data + 12, (uint32_t)Env->DstTime);
      if (Version(Support) == HIRES_TIME_VER) {
        Put32(Data + 16, Env->Microseconds);
        Put32(Data + 20, 0U);
        Put32(Data + 24, (uint32_t)Env->ArchCounter);
        Put32(Data + 28, (uint32_t)(Env->ArchCounter >> 32));
        DataBytes = 32U;
      } else {
        DataBytes = 16U;
      }
      break;
    }
    case MTK_MD_RT_MISC_INFO_C2K:
      /* check_rat_at_rt_setting("C"). */
      Put32(Data, (Env->RatBitmap & MTK_MD_RAT_C2K) ? 4U : 0U);
      DataBytes = 16U;
      break;
    case MTK_MD_RT_MD_IMAGE_START_MEMORY:
      /* img_info[IMG_MD]: address = md_bank0.base_ap_view_phy (truncated
       * to u32), size = md1img. */
      Put32(Data, (uint32_t)Layout->Bank0Base);
      Put32(Data + 4, Layout->Md1ImageRawSize);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_AP_CCMNI_MTU:
      Put32(Data, MTK_MD_RT_CCMNI_MTU);
      DataBytes = 4U;
      break;
    case MTK_MD_RT_CCCI_FAST_HEADER:
      Put32(Data, 1U);
      DataBytes = 4U;
      break;
    case MTK_MD_RT_AUDIO_RAW_SHARE_MEMORY:
      ShareMemory(Layout, MTK_SMEM_USER_RAW_AUDIO, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_CCISM_SHARE_MEMORY_EXP:
      ShareMemory(Layout, MTK_SMEM_USER_CCISM_MCU_EXP, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_MD_PHY_CAPTURE:
      if (Layout->MdGeneration >= 6297U) {
        /* ccci_sib_region_set_runtime. */
        Put32(Data, 0U);
        Put32(Data + 4, Layout->SibAddr != 0U ? Layout->SibSize : 0U);
      } else {
        ShareMemory(Layout, MTK_SMEM_USER_RAW_PHY_CAP, Data);
      }
      DataBytes = 8U;
      break;
    case MTK_MD_RT_UDC_RAW_SHARE_MEMORY: {
      const MTK_MD_SMEM_REGION *UdcData = Region(Layout, MTK_SMEM_USER_RAW_UDC_DATA);
      const MTK_MD_SMEM_REGION *UdcDesc = Region(Layout, MTK_SMEM_USER_RAW_UDC_DESCTAB);
      Words(Data, UdcData != NULL ? UdcData->MdView : 0U, UdcData != NULL ? UdcData->Size : 0U,
            UdcDesc != NULL ? UdcDesc->MdView : 0U, UdcDesc != NULL ? UdcDesc->Size : 0U);
      DataBytes = 16U;
      break;
    }
    case MTK_MD_RT_MD_CONSYS_SHARE_MEMORY:
      ShareMemory(Layout, MTK_SMEM_USER_RAW_MD_CONSYS, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_MD_USIP_SHARE_MEMORY:
      ShareMemory(Layout, MTK_SMEM_USER_RAW_USIP, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_MD_MTEE_SHARE_MEMORY_ENABLE:
      Put32(Data, Layout->MteeSupport); /* get_mtee_is_enabled */
      DataBytes = 4U;
      break;
    case MTK_MD_RT_MD_POS_SHARE_MEMORY:
      ShareMemory(Layout, MTK_SMEM_USER_RAW_AMMS_POS, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_MD_WIFI_PROXY_SHARE_MEMORY:
      ShareMemory(Layout, MTK_SMEM_USER_MD_WIFI_PROXY, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_LOW_POWER_SHARE_MEMORY:
      ShareMemory(Layout, MTK_SMEM_USER_LOW_POWER, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_DBM_SHARE_MEMORY:
      ShareMemory(Layout, MTK_SMEM_USER_RAW_DBM, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_NVRAM_CACHE_SHARE_MEMORY:
      ShareMemory(Layout, MTK_SMEM_USER_MD_NVRAM_CACHE, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_MD_MEM_AP_VIEW_INF:
      /* ccci_md_mem_inf_prepare: bank 0, bank 4 non-cacheable (the
       * smem_layout share), bank 4 cacheable (csmem). */
      Words(Data, 0U, Layout->Bank0Size, (uint32_t)Layout->Bank0Base, (uint32_t)(Layout->Bank0Base >> 32));
      Words(Data + 16, MTK_SMEM_MD_VIEW_BASE, Layout->ResvSmemSize, (uint32_t)Layout->ResvSmemAddr,
            (uint32_t)(Layout->ResvSmemAddr >> 32));
      Words(Data + 32, MTK_SMEM_MD_VIEW_BASE + Layout->CacheOffset, Layout->CsmemSize,
            (uint32_t)Layout->CsmemAddr, (uint32_t)(Layout->CsmemAddr >> 32));
      DataBytes = 48U;
      break;
    case MTK_MD_RT_AMMS_DRDI_COPY:
      ShareMemory(Layout, MTK_SMEM_USER_MD_DRDI, Data);
      DataBytes = 8U;
      break;
    case MTK_MD_RT_SPM_MD_PARA:
      if (Env->SpmResource != NULL && Env->SpmResourceBytes != 0U) {
        Payload = (const uint8_t *)Env->SpmResource;
        DataBytes = Env->SpmResourceBytes;
      } else {
        DataBytes = 4U; /* u32 0 */
      }
      break;
    case MTK_MD_RT_MD_POST_DUMP:
      ShareMemory(Layout, MTK_SMEM_USER_MD_POST_DUMP, Data);
      DataBytes = 8U;
      break;
    default:
      /* No case in the stock switch (CUSTOMER_VAL, C2K_MEID, SECURITY,
       * the TC10 features, unused ids): nothing is appended. */
      Skip = 1;
      break;
    }
    if (Skip) continue;
    if (!Append(&Writer, (uint8_t)Index, Support, Payload, DataBytes)) {
      Result->Bytes = Writer.Used;
      Result->Records = Writer.Records;
      return MtkMdRtTooSmall;
    }
  }
  Result->Bytes = Writer.Used;
  Result->Records = Writer.Records;
  return MtkMdRtOk;
}

MTK_MD_RT_STATUS MtkMdRuntimeBuildHs2(const MTK_MD_SMEM_LAYOUT *Layout, int MultiMdMpu,
                                      void *Payload, uint32_t Capacity, MTK_MD_HS2 *Hs2)
{
  const MTK_MD_SMEM_REGION *RuntimeData;
  uint8_t *P = (uint8_t *)Payload;
  uint32_t Bytes, Address;

  if (Hs2 != NULL) memset(Hs2, 0, sizeof(*Hs2));
  if (Layout == NULL || P == NULL || Hs2 == NULL) return MtkMdRtInvalid;
  if (Layout->HdrCount == 0U || Layout->MdLoadErrno != 0) return MtkMdRtNoModem;
  RuntimeData = Region(Layout, MTK_SMEM_USER_RAW_RUNTIME_DATA);
  if (RuntimeData == NULL || !RuntimeData->Present ||
      RuntimeData->Size < MTK_MD_RT_AP_AREA_BYTES + MTK_MD_RT_MD_AREA_BYTES)
    return MtkMdRtNoRegion;
  Bytes = MultiMdMpu ? MTK_MD_RT_AP_QUERY_V2_1_BYTES : MTK_MD_RT_AP_QUERY_V2_BYTES;
  if (Capacity < Bytes) return MtkMdRtTooSmall;
  /* memset_io(ap_rt_data, 0, sizeof(...)) then config_ap_runtime_data_v2(_1). */
  memset(P, 0, Bytes);
  Address = RuntimeData->MdView;
  Put32(P, MTK_MD_RT_AP_QUERY_PATTERN);
  /* feature_set[1]: support_mask 0, version 1 ("set_md_mpu_total_size =
   * ap md1 share + md1&md3 share"). */
  P[4 + 1] = Pack(0U, 1U);
  Put32(P + 68, MultiMdMpu ? 2U : 1U); /* MULTI_MD_MPU_SUPPORT : INTERNAL_MODEM */
  Put32(P + 72, Address);
  Put32(P + 76, MTK_MD_RT_AP_AREA_BYTES);
  Put32(P + 80, Address + MTK_MD_RT_AP_AREA_BYTES);
  Put32(P + 84, MTK_MD_RT_MD_AREA_BYTES);
  Put32(P + 88, Layout->NcTotal.MdView);
  Put32(P + 92, Layout->NcTotal.Size);
  if (MultiMdMpu) {
    Put32(P + 96, Layout->CTotal.MdView);
    Put32(P + 100, Layout->CTotal.Size);
    Put32(P + 152, MTK_MD_RT_AP_QUERY_PATTERN);
  } else {
    Put32(P + 96, MTK_MD_RT_AP_QUERY_PATTERN);
  }
  Hs2->Data0 = 0U;
  Hs2->PacketBytes = Bytes + MTK_MD_RT_CCCI_HEADER_BYTES;
  Hs2->PayloadBytes = Bytes;
  Hs2->Data1 = Hs2->PacketBytes;
  Hs2->ChannelWord = MTK_MD_RT_CONTROL_TX;
  Hs2->Reserved = MTK_MD_RT_INIT_CHK_ID;
  Hs2->Version21 = (uint8_t)(MultiMdMpu ? 1U : 0U);
  Put32(Hs2->Header, Hs2->Data0);
  Put32(Hs2->Header + 4, Hs2->Data1);
  Put32(Hs2->Header + 8, Hs2->ChannelWord);
  Put32(Hs2->Header + 12, Hs2->Reserved);
  return MtkMdRtOk;
}

/* init_md_section_level (mtk_mdpm.c:43-66, :386-418) with rfhw_6789 of the
 * stock mtk_mdpm.ko: words SECTION_LEVEL_START to _END, the transmit-power
 * steps of 2G, 3G, 4G, TDD and C2K, five bits each. For generation 6295 word
 * 84 of its map is the one behind the guard. */
static const uint32_t SectionLevels[20] = {
  0x2B7CEFBFU, 0x2329D2B7U, 0x2329D2B7U, 0U, 0U, 0U, 0U, 0U, 0U, 0U,
  0U, 0x0096BE33U, 0x0013ADCFU, 0x0013ADCFU, 0x1001U /* AP_MD_MDPM_VERSION */,
  0x2329D2B7U, 0x274ADAF8U, 0U, 0x00453612U, 0x0013ADCFU,
};

MTK_MD_RT_STATUS MtkMdRuntimeBuildDbm(const MTK_MD_SMEM_LAYOUT *Layout, void *Out, uint32_t Capacity,
                                      uint64_t *ApPhys)
{
  const MTK_MD_SMEM_REGION *Dbm;
  uint8_t *P = (uint8_t *)Out;
  uint32_t Offset;

  if (ApPhys != NULL) *ApPhys = 0U;
  if (Layout == NULL || P == NULL || ApPhys == NULL) return MtkMdRtInvalid;
  /* md_cd_smem_sub_region_init_new (gen >= 6297) only runs mtk_mdpm. */
  if (Layout->MdGeneration >= 6297U) return MtkMdRtUnsupported;
  if (Capacity < MTK_MD_RT_DBM_BYTES) return MtkMdRtTooSmall;
  Dbm = Region(Layout, MTK_SMEM_USER_RAW_DBM);
  /* The kernel writes 176 bytes whatever the region's size. */
  if (Dbm == NULL || !Dbm->Present || !Dbm->Mapped || Dbm->ApAccess == 0U || Dbm->Size < MTK_MD_RT_DBM_BYTES)
    return MtkMdRtNoRegion;
  memset(P, 0, MTK_MD_RT_DBM_BYTES); /* !DISABLE_PBM_FEATURE: zeros */
  for (Offset = 0U; Offset < 8U; Offset += 4U) {
    Put32(P + Offset, MTK_MD_RT_DBM_GUARD);
    Put32(P + MTK_MD_RT_DBM_BYTES - 8U + Offset, MTK_MD_RT_DBM_GUARD);
  }
  for (Offset = 0U; Offset < 20U; Offset++)
    Put32(P + MTK_MD_RT_DBM_SECTIONS + Offset * 4U, SectionLevels[Offset]);
  *ApPhys = Dbm->ApAccess;
  return MtkMdRtOk;
}
