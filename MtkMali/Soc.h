/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MALI_SOC_H
#define MTK_MALI_SOC_H
#include "Host.h"
#include "../MtkSpm/MfgPowerInterface.h"
/* Register-space model of the portable MFG core: SPM, INFRACFG_AO, MFG_TOP,
   TOPCKGEN, APMIXED. Only MFG_TOP is owned and mapped here; the other four
   route through the SoC power owner's exclusive leased MFG interface. */
#define MALI_SOC_REGIONS 5u
enum {MaliSocProofOwner=1,MaliSocProofDirectDma=2,MaliSocProofIdle=4,MaliSocProofOpp=8};
/* Kernel-only qualification input. The real owner proves firmware/secure-world
   exclusion, live shared PMIC/VS2/26 MHz supply, direct DMA for this PDO and current limits.
   Entries are the device-qualified adjusted table, never the ROM default.
   Validate must not reenter the broker; references are nonfailing at PASSIVE.
   No user IOCTL, registry switch, default certificate or success-only backend. */
typedef struct {
    ULONG Size,Version;
    void *Context;
    void (*Reference)(void *);
    void (*Dereference)(void *);
    NTSTATUS (*Validate)(void *,PDEVICE_OBJECT,ULONG Proofs,uint64_t Hz,uint32_t VgpuUv,uint32_t VsramUv);
    const MALI_MFG_OPP *Entries;
    ULONG EntryCount;
    /* Version 2: optional real platform-supplied raw calibration. Entries then
       contain the unadjusted stock table. The broker copies only the result. */
    const MALI_MFG_CALIBRATION *Calibration;
    MALI_VM_ADDRESS_MODEL AddressModel;
    SIZE_T ApertureCommitLimit;
    uint64_t TimeoutTicks;
} MALI_SOC_QUALIFICATION;
typedef struct {
    ULONG Signature,Started,Stopping,Quarantined,Qualified,ReferenceFault,Suspended;
    ULONG BuiltinQualified; /* Qualified by the in-driver stock policy below */
    volatile LONG Closing,Removed;
    KMUTEX Mutex;
    PKTHREAD AccessThread;
    uintptr_t Generation;
    void *OpenCookie,*ResourceCookie;
    PDEVICE_OBJECT GpuPdo;
    LONG References;
    ULONG SpmBound; /* leased SoC power interface below is valid */
    ULONGLONG SpmToken;
    MTK_MFG_POWER_INTERFACE Spm;
    MALI_BOARD_LIFETIME Lifetime;
    void *Mappings[MALI_SOC_REGIONS];
    CM_PARTIAL_RESOURCE_DESCRIPTOR Raw[MALI_SOC_REGIONS],Translated[MALI_SOC_REGIONS];
    MALI_SOC_QUALIFICATION Qualification;
    MALI_MFG_OPP_POLICY Policy;
    MALI_MFG_PMIC Pmic;
    MALI_MFG_RAILS Rails;
    MALI_MFG_HW_CLOCK Clock;
    MALI_MFG_CONTROLLER Controller;
} MALI_SOC_PROVIDER;
/* OS-owned successful START resources only: the one exact exclusive MFG_TOP
   DT range. START also acquires the exclusive MFG lease on the caller-held
   SoC power interface, whose functions the caller keeps valid (referenced)
   until after Stop/Close/Withdraw cleanup. Initialization/START/Open do no
   MMIO and the lease Acquire performs none either. */
NTSTATUS MtkMaliSocInitialize(MALI_SOC_PROVIDER *,const MALI_BOARD_LIFETIME *);
NTSTATUS MtkMaliSocStart(MALI_SOC_PROVIDER *,const CM_RESOURCE_LIST *,const CM_RESOURCE_LIST *,
    const MTK_MFG_POWER_INTERFACE *);
/* START installs the built-in stock qualification (MT6789 mtk_gpufreq_mt6789.ko
   g_default_gpu table, direct physical DMA, 64 MiB aperture, 2 s timeout), so
   GPU0 bring-up is attempted on real hardware. A platform qualification may
   replace it while no client holds the owner. */
NTSTATUS MtkMaliSocSetQualification(MALI_SOC_PROVIDER *,const MALI_SOC_QUALIFICATION *);
/* Caller has verified the GPU hardware ID; GetFactory independently checks it.
   Success owns one device-pinned reference and retains that GPU PDO. */
NTSTATUS MtkMaliSocGetFactory(MALI_SOC_PROVIDER *,PDEVICE_OBJECT,MALI_BOARD_PARENT_INTERFACE *);
NTSTATUS MtkMaliSocSetStopping(MALI_SOC_PROVIDER *,ULONG Minor);
NTSTATUS MtkMaliSocCancelStopping(MALI_SOC_PROVIDER *,ULONG Minor);
NTSTATUS MtkMaliSocStop(MALI_SOC_PROVIDER *);
NTSTATUS MtkMaliSocFencePower(MALI_SOC_PROVIDER *);
NTSTATUS MtkMaliSocSuspend(MALI_SOC_PROVIDER *);
NTSTATUS MtkMaliSocResume(MALI_SOC_PROVIDER *);
/* Withdraw before waiting for active accesses, then prohibit all MMIO.
   Give back the SoC power lease. Retain mappings until references drain. */
NTSTATUS MtkMaliSocWithdraw(MALI_SOC_PROVIDER *);
NTSTATUS MtkMaliSocClose(MALI_SOC_PROVIDER *);
/* Trusted nonpaged Dxgkrnl page-table range, as required by Wddm.h. Stack MDL
   per page; real HAL cache clean and a completion barrier, no allocation. */
void MtkMaliSocCleanForGpu(void *,const void *,size_t);
void MtkMaliSocStoreBarrier(void *);
#endif
