/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Soc.h"
#include "../MtkSpm/ResourceList.h"
#define SOC_SIGNATURE 0x534f4330u
#define SOC_MFG_TOP_BASE UINT64_C(0x13fbf000)
#define SOC_MFG_TOP_REGION 2u
static NTSTATUS SocExact(NTSTATUS S) {return S!=STATUS_SUCCESS && NT_SUCCESS(S)?STATUS_UNSUCCESSFUL:S;}
static void SocQualifyBuiltin(MALI_SOC_PROVIDER *S);
static int SocRange(const void *P,size_t N) {return P && N && (uintptr_t)P<=UINTPTR_MAX-N;}
static int SocOverlap(const void *A,size_t An,const void *B,size_t Bn) {
    return (uintptr_t)A<(uintptr_t)B+Bn && (uintptr_t)B<(uintptr_t)A+An;
}
static NTSTATUS SocLock(MALI_SOC_PROVIDER *S) {
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !SocRange(S,sizeof(*S)) || ((uintptr_t)S&7u) || S->Signature!=SOC_SIGNATURE)
        return STATUS_INVALID_PARAMETER;
    return SocExact(KeWaitForSingleObject(&S->Mutex,Executive,KernelMode,FALSE,0));
}
static NTSTATUS SocUnlock(MALI_SOC_PROVIDER *S,NTSTATUS Result) {
    KeReleaseMutex(&S->Mutex,FALSE);return SocExact(Result);
}
static int SocClean(const MALI_SOC_PROVIDER *S) {
    const MALI_MFG_CONTROLLER *C=&S->Controller;
    return !C->Poisoned && !C->Power.Poisoned && !C->Power.Domains.Poisoned &&
        !C->Power.Clocks.Poisoned && !S->Pmic.Poisoned && !S->Rails.Poisoned && !S->Clock.Poisoned &&
        !C->Power.References && !C->Power.Stages && !C->Power.Clocks.Stages &&
        !C->Prepared && !C->Enabled && !C->ReferencePrepared && !C->ReferenceEnabled &&
        !S->Rails.Acquired && !S->Rails.Owned && !S->Clock.Held;
}
static int SocPoisoned(const MALI_SOC_PROVIDER *S) {
    const MALI_MFG_CONTROLLER *C=&S->Controller;
    return C->Poisoned || C->Power.Poisoned || C->Power.Domains.Poisoned || C->Power.Clocks.Poisoned ||
        S->Pmic.Poisoned || S->Clock.Poisoned || S->Rails.Poisoned;
}
static int SocAccess(MALI_SOC_PROVIDER *S) {
    return S && S->Signature==SOC_SIGNATURE && S->Started && !S->Removed && !S->Suspended && !S->Quarantined &&
        S->SpmBound && S->SpmToken && S->OpenCookie && S->ResourceCookie && S->AccessThread==KeGetCurrentThread();
}
/* Uncalibrated MT6789 stock g_default_gpu (mtk_gpufreq_mt6789.ko V1.08, also the
   MT6789 DT gpu_mali_opp): Hz, VGPU, VSRAM_GPU. Only exact live points match;
   the driver itself only ever programs opp44 (390 MHz, 675/750 mV). */
static const MALI_MFG_OPP SocStockOpp[MALI_MFG_STOCK_OPP_COUNT]={
    {UINT64_C(1100000000),900000u,900000u},{UINT64_C(1086000000),893750u,893750u},
    {UINT64_C(1072000000),887500u,887500u},{UINT64_C(1058000000),881250u,881250u},
    {UINT64_C(1045000000),875000u,875000u},{UINT64_C(1031000000),868750u,868750u},
    {UINT64_C(1017000000),862500u,862500u},{UINT64_C(1003000000),856250u,856250u},
    {UINT64_C(990000000),850000u,850000u},{UINT64_C(976000000),843750u,843750u},
    {UINT64_C(962000000),831250u,831250u},{UINT64_C(948000000),825000u,825000u},
    {UINT64_C(935000000),818750u,818750u},{UINT64_C(921000000),812500u,812500u},
    {UINT64_C(907000000),806250u,806250u},{UINT64_C(893000000),800000u,800000u},
    {UINT64_C(880000000),793750u,793750u},{UINT64_C(868000000),787500u,787500u},
    {UINT64_C(857000000),781250u,781250u},{UINT64_C(846000000),775000u,775000u},
    {UINT64_C(835000000),768750u,768750u},{UINT64_C(823000000),762500u,762500u},
    {UINT64_C(812000000),756250u,756250u},{UINT64_C(801000000),756250u,756250u},
    {UINT64_C(790000000),750000u,750000u},{UINT64_C(778000000),743750u,750000u},
    {UINT64_C(767000000),737500u,750000u},{UINT64_C(756000000),731250u,750000u},
    {UINT64_C(745000000),725000u,750000u},{UINT64_C(733000000),718750u,750000u},
    {UINT64_C(722000000),712500u,750000u},{UINT64_C(711000000),706250u,750000u},
    {UINT64_C(700000000),700000u,750000u},{UINT64_C(674000000),700000u,750000u},
    {UINT64_C(648000000),700000u,750000u},{UINT64_C(622000000),693750u,750000u},
    {UINT64_C(596000000),693750u,750000u},{UINT64_C(570000000),693750u,750000u},
    {UINT64_C(545000000),687500u,750000u},{UINT64_C(519000000),687500u,750000u},
    {UINT64_C(493000000),687500u,750000u},{UINT64_C(467000000),681250u,750000u},
    {UINT64_C(441000000),681250u,750000u},{UINT64_C(415000000),681250u,750000u},
    {UINT64_C(390000000),675000u,750000u}
};
#define SOC_BUILTIN_APERTURE (64u*1024u*1024u)
static void SocBuiltinReference(void *X) {(void)X;}
static void SocBuiltinDereference(void *X) {(void)X;}
static NTSTATUS SocBuiltinValidate(void *X,PDEVICE_OBJECT Pdo,ULONG Proofs,uint64_t Hz,uint32_t Gpu,uint32_t Sram) {
    MALI_SOC_PROVIDER *S=X;(void)Hz;(void)Gpu;(void)Sram;
    /* OPP proofs are already restricted to exact stock points by SocOperatingPoint. */
    return S && Pdo && Pdo==S->GpuPdo && Proofs && !(Proofs&~15u)?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
}
static NTSTATUS SocProof(MALI_SOC_PROVIDER *S,ULONG Proofs,uint64_t Hz,uint32_t Gpu,uint32_t Sram) {
    if(!S->Qualified || !S->GpuPdo || !S->Qualification.Validate)return STATUS_DEVICE_NOT_READY;
    return SocExact(S->Qualification.Validate(S->Qualification.Context,S->GpuPdo,Proofs,Hz,Gpu,Sram));
}
/* MFG_TOP is local; the four shared regions route through the leased SoC
   power interface, inside the Enter/Leave bracket SocEnter establishes. */
static const uint32_t SocSpmRegion[MALI_SOC_REGIONS]={
    MtkMfgPowerSpm,MtkMfgPowerInfra,MTK_MFG_POWER_REGIONS,MtkMfgPowerTopckgen,MtkMfgPowerApmixed};
static uint32_t SocRead(void *X,uint32_t Region,uint32_t Offset) {
    MALI_SOC_PROVIDER *S=X;
    if(!SocAccess(S) || Region>=MALI_SOC_REGIONS || Offset>4092 || (Offset&3)) {
        if(S)S->Quarantined=1;return 0;
    }
    if(Region==SOC_MFG_TOP_REGION)
        return READ_REGISTER_ULONG((volatile ULONG *)((UCHAR *)S->Mappings[Region]+Offset));
    ULONG Value=0;
    if(S->Spm.Read32(S->Spm.Header.Context,S->SpmToken,(MTK_MFG_POWER_REGION)SocSpmRegion[Region],Offset,&Value)
        !=STATUS_SUCCESS){S->Quarantined=1;return 0;}
    return Value;
}
static void SocWrite(void *X,uint32_t Region,uint32_t Offset,uint32_t Value) {
    MALI_SOC_PROVIDER *S=X;
    if(!SocAccess(S) || Region>=MALI_SOC_REGIONS || Offset>4092 || (Offset&3)) {
        if(S)S->Quarantined=1;return;
    }
    if(Region==SOC_MFG_TOP_REGION) {
        WRITE_REGISTER_ULONG((volatile ULONG *)((UCHAR *)S->Mappings[Region]+Offset),Value);return;
    }
    if(S->Spm.Write32(S->Spm.Header.Context,S->SpmToken,(MTK_MFG_POWER_REGION)SocSpmRegion[Region],Offset,Value)
        !=STATUS_SUCCESS)S->Quarantined=1;
}
static void SocBarrier(void *X) {(void)X;__dsb(15);}
static void SocDelay(void *X,uint32_t Us) {
    MALI_SOC_PROVIDER *S=X;
    if(!SocAccess(S) || !Us || Us>1000){S->Quarantined=1;return;}
    KeStallExecutionProcessor(Us);
}
/* Exact inverse of the provider's MALI_RESULT mapping, so the original PRM
   client result crosses the interface unchanged. */
static MALI_RESULT SocPmicStatus(NTSTATUS Status) {
    switch(Status) {
    case STATUS_SUCCESS:return MaliOk;
    case STATUS_INVALID_PARAMETER:return MaliInvalid;
    case STATUS_NOT_SUPPORTED:return MaliUnsupported;
    case STATUS_DEVICE_BUSY:return MaliBusy;
    case STATUS_IO_TIMEOUT:return MaliTimeout;
    case STATUS_DEVICE_HARDWARE_ERROR:return MaliFault;
    default:return MaliOffline;
    }
}
static MALI_RESULT SocPmicRead16(void *X,uint32_t Address,uint16_t *Value) {
    MALI_SOC_PROVIDER *S=X;USHORT Word=0;
    if(!Value)return MaliInvalid;
    if(!SocAccess(S))return MaliOffline;
    MALI_RESULT Result=SocPmicStatus(S->Spm.PmicRead16(S->Spm.Header.Context,S->SpmToken,Address,&Word));
    if(Result==MaliOk)*Value=Word;
    return Result;
}
static MALI_RESULT SocPmicWrite16(void *X,uint32_t Address,uint16_t Value) {
    MALI_SOC_PROVIDER *S=X;
    if(!SocAccess(S))return MaliOffline;
    return SocPmicStatus(S->Spm.PmicWrite16(S->Spm.Header.Context,S->SpmToken,Address,Value));
}
static int SocPmicAuthorized(void *X) {return SocAccess(X);}
static int SocPowerAuthorized(void *X,uint32_t On) {
    MALI_SOC_PROVIDER *S=X;
    return On<2 && SocAccess(S) &&
        SocProof(S,MaliSocProofOwner|MaliSocProofDirectDma|(On?0:MaliSocProofIdle),0,0,0)==STATUS_SUCCESS;
}
static int SocRailAuthorized(void *X,uint32_t Rail,uint32_t On) {
    return Rail<2 && SocPowerAuthorized(X,On);
}
static int SocClockAuthorized(void *X,uint32_t Clock,uint32_t On) {
    return Clock<4 && SocPowerAuthorized(X,On);
}
static int SocDomainAuthorized(void *X,uint32_t Domain,uint32_t On) {
    MALI_SOC_PROVIDER *S=X;
    return Domain<4 && S->Rails.Acquired==3 &&
        (Domain<2 || (S->Controller.ReferenceEnabled && (S->Clock.Held&1))) && SocPowerAuthorized(X,On);
}
static int SocOperatingPoint(void *X,uint64_t Hz,uint32_t Gpu,uint32_t Sram) {
    MALI_SOC_PROVIDER *S=X;
    if(!SocAccess(S) || S->Policy.Signature!=MALI_MFG_OPP_SIGNATURE)return 0;
    for(uint32_t I=0;I<S->Policy.Count;I++)
        if(S->Policy.ActualHz[I]==Hz && S->Policy.Entries[I].VgpuUv==Gpu && S->Policy.Entries[I].VsramUv==Sram)
            return SocProof(S,MaliSocProofOwner|MaliSocProofDirectDma|MaliSocProofOpp,Hz,Gpu,Sram)==STATUS_SUCCESS;
    return 0;
}
/* Stock gpufreq programs its working OPP before __gpufreq_power_control(ON).
   The tablet module and GpuPowerDxe bring up at opp44: MFGPLL 390 MHz (posdiv 4,
   1560 MHz VCO, CON1 0x020F0000), VGPU 675 mV, VSRAM_GPU 750 mV. Only a fully
   unpowered GPU is programmed: no MFG domain on, mfg_pll_sel moved to the
   reference and MFGPLL stopped first (MFGPLL feeds only the GPU). A GPU that
   firmware or the preloader left powered is adopted unchanged; the controller
   then accepts it only at an exact stock point. Failures leave the GPU off. */
#define SOC_BRINGUP_PLL 0x020f0000u
#define SOC_BRINGUP_VGPU 28u   /* (675000-500000)/6250 */
#define SOC_BRINGUP_VSRAM 40u  /* (750000-500000)/6250 */
/* The live MFGPLL setting and both rail selectors already form an approved
   stock point (programmed by the preloader, firmware or an earlier D0). */
static int SocLivePointApproved(MALI_SOC_PROVIDER *S) {
    uint32_t Setting=SocRead(S,4,0x26c)&0x073fffffu;uint64_t Vco,Hz;uint16_t G,V;
    MaliMfgPllDecodeRate(Setting&~0x07000000u,&Vco);MaliMfgPllDecodeRate(Setting,&Hz);
    if(((Setting>>24)&7u)>4 || Vco<UINT64_C(1500000000) || Vco>UINT64_C(3800000000))return 0;
    if(SocPmicRead16(S,0x1526,&G)!=MaliOk || SocPmicRead16(S,0x1bf4,&V)!=MaliOk)return 0;
    return SocOperatingPoint(S,Hz,500000u+6250u*(G&0x7fu),500000u+6250u*(V&0x7fu));
}
static MALI_RESULT SocPrepareOn(void *X) {
    MALI_SOC_PROVIDER *S=X;
    if(!SocAccess(S) || !SocPowerAuthorized(S,1))return MaliOffline;
    if((SocRead(S,0,0x16c)|SocRead(S,0,0x170))&0x3cu)return MaliOk;
    if(SocLivePointApproved(S))return MaliOk;
    if(SocRead(S,3,0x50)&0x40000u) {
        SocWrite(S,3,0x58,0x40000u);SocBarrier(S);
        if(SocRead(S,3,0x50)&0x40000u)return MaliFault;
    }
    if(SocRead(S,4,0x268)&1u) {
        SocWrite(S,4,0x268,SocRead(S,4,0x268)&~1u);SocBarrier(S);
        SocWrite(S,4,0x274,SocRead(S,4,0x274)|2u);SocBarrier(S);
        SocWrite(S,4,0x274,SocRead(S,4,0x274)&~1u);SocBarrier(S);
        if((SocRead(S,4,0x268)&1u) || (SocRead(S,4,0x274)&3u)!=2u)return MaliFault;
    }
    uint32_t Pll=SocRead(S,4,0x26c);
    if((Pll&0x073fffffu)!=SOC_BRINGUP_PLL) {
        SocWrite(S,4,0x26c,(Pll&~0x073fffffu)|SOC_BRINGUP_PLL);SocBarrier(S);
        SocWrite(S,4,0x26c,SocRead(S,4,0x26c)|0x80000000u);SocBarrier(S);
        SocDelay(S,20);
        if((SocRead(S,4,0x26c)&0x073fffffu)!=SOC_BRINGUP_PLL)return MaliFault;
    }
    static const uint16_t Select[2]={0x1526,0x1bf4};
    static const uint16_t Want[2]={SOC_BRINGUP_VGPU,SOC_BRINGUP_VSRAM};
    uint16_t Value[2];MALI_RESULT R;
    for(uint32_t N=0;N<2;N++){R=SocPmicRead16(S,Select[N],&Value[N]);if(R)return R;}
    /* Keep VSRAM_GPU >= VGPU throughout: lowering writes VGPU first,
       raising writes VSRAM_GPU first (stock __gpufreq_volt_scale_gpu). */
    uint32_t First=(Value[0]&0x7fu)>Want[0]?0u:1u,Changed=0;
    for(uint32_t I=0;I<2;I++) {
        uint32_t N=I?First^1u:First;
        if((Value[N]&0x7fu)==Want[N])continue;
        R=SocPmicWrite16(S,Select[N],(uint16_t)((Value[N]&~0x7fu)|Want[N]));if(R)return R;
        Changed=1;
    }
    if(Changed)SocDelay(S,240);
    for(uint32_t N=0;N<2;N++) {
        R=SocPmicRead16(S,Select[N],&Value[N]);if(R)return R;
        if((Value[N]&0x7fu)!=Want[N])return MaliFault;
    }
    return MaliOk;
}
void MtkMaliSocCleanForGpu(void *Context,const void *Address,size_t Length) {
    (void)Context;
    /* Wddm.c accepts only trusted nonpaged CPU_VIRTUAL Dxgkrnl tables. Split
       at page boundaries, so the stack MDL always has exactly one PFN slot. */
    struct {MDL Mdl;PFN_NUMBER Pfn;} Storage;
    while(Length) {
        size_t Part=PAGE_SIZE-((uintptr_t)Address&(PAGE_SIZE-1u));if(Part>Length)Part=Length;
        MmInitializeMdl(&Storage.Mdl,(void *)Address,(ULONG)Part);
        MmBuildMdlForNonPagedPool(&Storage.Mdl);
        KeFlushIoBuffers(&Storage.Mdl,FALSE,TRUE);
        Address=(const UCHAR *)Address+Part;Length-=Part;
    }
    __dsb(15);
}
void MtkMaliSocStoreBarrier(void *Context) {(void)Context;__dsb(15);}
static NTSTATUS SocValidate(void *X,const MALI_BOARD_LEASE *L) {
    MALI_SOC_PROVIDER *S=X;
    if(!SocAccess(S) || !L || L->Cookie!=S->ResourceCookie ||
        L->AddressModel!=MaliVmDirectSystemPhysical || L->Cache.Context!=S ||
        L->Cache.CleanForGpu!=MtkMaliSocCleanForGpu || L->Cache.StoreBarrier!=MtkMaliSocStoreBarrier ||
        L->ApertureCommitLimit!=S->Qualification.ApertureCommitLimit || L->TimeoutTicks!=S->Qualification.TimeoutTicks)
        return STATUS_DEVICE_NOT_READY;
    return SocProof(S,MaliSocProofOwner|MaliSocProofDirectDma,0,0,0);
}
static NTSTATUS SocAcquire(void *X,MALI_BOARD_LEASE *L) {
    MALI_SOC_PROVIDER *S=X;NTSTATUS Result=SocLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SocRange(L,sizeof(*L)) || SocOverlap(S,sizeof(*S),L,sizeof(*L)))return SocUnlock(S,STATUS_INVALID_PARAMETER);
    if(!S->Started || S->Closing || S->Removed || S->Stopping || S->Suspended || S->Quarantined || S->ReferenceFault ||
       !S->OpenCookie || !S->References)return SocUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->ResourceCookie || S->AccessThread || !SocClean(S))return SocUnlock(S,STATUS_DEVICE_BUSY);
    if(S->Generation==UINTPTR_MAX)return SocUnlock(S,STATUS_INSUFFICIENT_RESOURCES);
    Result=SocProof(S,MaliSocProofOwner|MaliSocProofDirectDma,0,0,0);
    if(Result!=STATUS_SUCCESS)return SocUnlock(S,Result);
    MALI_BOARD_LEASE Value={0};S->ResourceCookie=(void *)++S->Generation;
    Value.Cookie=S->ResourceCookie;Value.AddressModel=MaliVmDirectSystemPhysical;
    Value.Cache.Context=S;Value.Cache.CleanForGpu=MtkMaliSocCleanForGpu;Value.Cache.StoreBarrier=MtkMaliSocStoreBarrier;
    Value.ApertureCommitLimit=S->Qualification.ApertureCommitLimit;Value.TimeoutTicks=S->Qualification.TimeoutTicks;
    *L=Value;return SocUnlock(S,STATUS_SUCCESS);
}
static NTSTATUS SocEnter(void *X,void *Cookie) {
    MALI_SOC_PROVIDER *S=X;NTSTATUS Result=SocLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!Cookie || Cookie!=S->ResourceCookie)return SocUnlock(S,STATUS_INVALID_PARAMETER);
    if(!S->Started || S->Closing || S->Removed || S->Stopping || S->Suspended || S->Quarantined || S->ReferenceFault)
        return SocUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->AccessThread)return SocUnlock(S,STATUS_DEVICE_BUSY);
    Result=SocProof(S,MaliSocProofOwner|MaliSocProofDirectDma,0,0,0);
    if(Result!=STATUS_SUCCESS)return SocUnlock(S,Result);
    S->AccessThread=KeGetCurrentThread();
    /* Take the SoC power owner's gate second, always in this order. Both
       mutexes then span the whole hardware operation. */
    Result=SocExact(S->Spm.Enter(S->Spm.Header.Context,S->SpmToken));
    if(Result!=STATUS_SUCCESS){S->AccessThread=0;return SocUnlock(S,Result);}
    return STATUS_SUCCESS;
}
static void SocLeave(void *X,void *Cookie,BOOLEAN Quarantine) {
    MALI_SOC_PROVIDER *S=X;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !S || S->Signature!=SOC_SIGNATURE ||
       !Cookie || Cookie!=S->ResourceCookie || S->AccessThread!=KeGetCurrentThread()) {
        if(S)S->Quarantined=1;return; /* Never release another thread's mutex. */
    }
    if(Quarantine || SocPoisoned(S))S->Quarantined=1;
    /* An uncertain MFG hardware journal also poisons the shared-region lease. */
    S->Spm.Leave(S->Spm.Header.Context,S->SpmToken,(BOOLEAN)(S->Quarantined!=0));
    S->AccessThread=0;KeReleaseMutex(&S->Mutex,FALSE);
}
static NTSTATUS SocRelease(void *X,void *Cookie) {
    MALI_SOC_PROVIDER *S=X;NTSTATUS Result=SocLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!Cookie || Cookie!=S->ResourceCookie)return SocUnlock(S,STATUS_INVALID_PARAMETER);
    if(S->Removed || S->Quarantined || S->ReferenceFault || S->AccessThread || !SocClean(S))
        return SocUnlock(S,STATUS_DEVICE_BUSY);
    S->ResourceCookie=0;return SocUnlock(S,STATUS_SUCCESS);
}
static void SocReference(void *X) {
    MALI_SOC_PROVIDER *S=X;NTSTATUS Result=SocLock(S);
    if(Result!=STATUS_SUCCESS){if(S && S->Signature==SOC_SIGNATURE)InterlockedExchange((volatile LONG *)&S->ReferenceFault,1);return;}
    if(S->References<=0 || S->References==MAXLONG){S->ReferenceFault=1;SocUnlock(S,STATUS_DRIVER_INTERNAL_ERROR);return;}
    ++S->References;S->Lifetime.Reference(S->Lifetime.Context);SocUnlock(S,STATUS_SUCCESS);
}
static void SocDereference(void *X) {
    MALI_SOC_PROVIDER *S=X;NTSTATUS Result=SocLock(S);
    if(Result!=STATUS_SUCCESS){if(S && S->Signature==SOC_SIGNATURE)InterlockedExchange((volatile LONG *)&S->ReferenceFault,1);return;}
    if(S->References<=0){S->ReferenceFault=1;SocUnlock(S,STATUS_DRIVER_INTERNAL_ERROR);return;}
    --S->References;
    if(!S->References) {
        if(S->OpenCookie)S->ReferenceFault=1;
        else {PDEVICE_OBJECT Pdo=S->GpuPdo;S->GpuPdo=0;ObDereferenceObject(Pdo);}
    }
    MALI_BOARD_LIFETIME Life=S->Lifetime;SocUnlock(S,STATUS_SUCCESS);
    Life.Dereference(Life.Context); /* may queue final destruction; no S access after this */
}
static NTSTATUS SocOpen(void *X,PDEVICE_OBJECT Pdo,MALI_BOARD_CONFIG *Out,void **Cookie) {
    MALI_SOC_PROVIDER *S=X;NTSTATUS Result=SocLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SocRange(Out,sizeof(*Out)) || !SocRange(Cookie,sizeof(*Cookie)) ||
       SocOverlap(S,sizeof(*S),Out,sizeof(*Out)) || SocOverlap(S,sizeof(*S),Cookie,sizeof(*Cookie)) ||
       SocOverlap(Out,sizeof(*Out),Cookie,sizeof(*Cookie)))return SocUnlock(S,STATUS_INVALID_PARAMETER);
    if(!S->Started || S->Closing || S->Removed || S->Stopping || S->Suspended || S->Quarantined || S->ReferenceFault ||
       S->References<=0 || !Pdo || Pdo!=S->GpuPdo)return SocUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->OpenCookie || S->ResourceCookie || S->AccessThread || !SocClean(S))return SocUnlock(S,STATUS_DEVICE_BUSY);
    if(S->Generation==UINTPTR_MAX)return SocUnlock(S,STATUS_INSUFFICIENT_RESOURCES);
    /* Only a fully closed, clean client is reconstructed. A live/failed child
       is never zeroed to make initialization pass. No initializer does MMIO. */
    RtlZeroMemory(&S->Pmic,sizeof(S->Pmic));RtlZeroMemory(&S->Rails,sizeof(S->Rails));
    RtlZeroMemory(&S->Clock,sizeof(S->Clock));RtlZeroMemory(&S->Controller,sizeof(S->Controller));
    MALI_MFG_PMIC_IO Pmic={0};
    Pmic.Context=S;Pmic.DelayUs=SocDelay;Pmic.Authorized=SocPmicAuthorized;
    Pmic.BrokerRead16=SocPmicRead16;Pmic.BrokerWrite16=SocPmicWrite16;
    MALI_MFG_RAIL_IO Rails={&S->Pmic,S,SocRailAuthorized};
    MALI_MFG_HW_CLOCK_IO Clock={S,SocRead,SocWrite,SocBarrier,SocDelay,SocClockAuthorized};
    MALI_MFG_CONTROLLER_IO Controller={{S,SocRead,SocWrite,SocBarrier,SocDelay,SocDomainAuthorized},
        &S->Rails,&S->Clock,SocPowerAuthorized,SocOperatingPoint,SocPrepareOn};
    if(MaliMfgPmicInitialize(&S->Pmic,&Pmic)!=MaliOk || MaliMfgRailsInitialize(&S->Rails,&Rails)!=MaliOk ||
       MaliMfgHwClockInitialize(&S->Clock,&Clock)!=MaliOk ||
       MaliMfgControllerInitialize(&S->Controller,&Controller)!=MaliOk) {
        S->Quarantined=1;return SocUnlock(S,STATUS_DRIVER_INTERNAL_ERROR);
    }
    MALI_BOARD_CONFIG Value={0};Value.Controller=&S->Controller;
    Value.Resources.Context=S;Value.Resources.Acquire=SocAcquire;Value.Resources.Validate=SocValidate;
    Value.Resources.Enter=SocEnter;Value.Resources.Leave=SocLeave;Value.Resources.Release=SocRelease;
    S->OpenCookie=(void *)++S->Generation;*Out=Value;*Cookie=S->OpenCookie;
    return SocUnlock(S,STATUS_SUCCESS);
}
static NTSTATUS SocCloseClient(void *X,void *Cookie) {
    MALI_SOC_PROVIDER *S=X;NTSTATUS Result=SocLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!Cookie || Cookie!=S->OpenCookie)return SocUnlock(S,STATUS_INVALID_PARAMETER);
    if(S->ResourceCookie || S->AccessThread || S->Quarantined || S->ReferenceFault || !SocClean(S))
        return SocUnlock(S,STATUS_DEVICE_BUSY);
    S->OpenCookie=0;return SocUnlock(S,STATUS_SUCCESS);
}
static NTSTATUS SocGpuId(PDEVICE_OBJECT Pdo) {
    WCHAR Buffer[128],Text[]=L"ACPI\\HANA678E";ULONG Bytes=0;
    UNICODE_STRING Expected={sizeof(Text)-sizeof(WCHAR),sizeof(Text),Text};
    NTSTATUS Result=IoGetDeviceProperty(Pdo,DevicePropertyHardwareID,sizeof(Buffer),Buffer,&Bytes);
    if(Result!=STATUS_SUCCESS)return SocExact(Result);
    if(Bytes<2*sizeof(WCHAR) || Bytes>sizeof(Buffer) || (Bytes&1) ||
       Buffer[Bytes/sizeof(WCHAR)-1] || Buffer[Bytes/sizeof(WCHAR)-2])return STATUS_DEVICE_CONFIGURATION_ERROR;
    for(ULONG Offset=0,Count=Bytes/sizeof(WCHAR);Offset<Count && Buffer[Offset];) {
        ULONG End=Offset;while(End<Count && Buffer[End])++End;
        UNICODE_STRING Id={(USHORT)((End-Offset)*sizeof(WCHAR)),(USHORT)((End-Offset)*sizeof(WCHAR)),Buffer+Offset};
        if(RtlEqualUnicodeString(&Id,&Expected,TRUE))return STATUS_SUCCESS;
        Offset=End+1;
    }
    return STATUS_NO_SUCH_DEVICE;
}
NTSTATUS MtkMaliSocInitialize(MALI_SOC_PROVIDER *S,const MALI_BOARD_LIFETIME *Life) {
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !SocRange(S,sizeof(*S)) || ((uintptr_t)S&7u) ||
       !SocRange(Life,sizeof(*Life)) || SocOverlap(S,sizeof(*S),Life,sizeof(*Life)) ||
       !Life->Reference || !Life->Dereference)return STATUS_INVALID_PARAMETER;
    if(S->Signature || S->Started || S->Closing || S->Removed || S->OpenCookie || S->ResourceCookie ||
       S->References || S->SpmBound || S->SpmToken || S->AccessThread || S->Qualified ||
       S->Quarantined || S->ReferenceFault)return STATUS_DEVICE_BUSY;
    S->Lifetime=*Life;KeInitializeMutex(&S->Mutex,0);S->Signature=SOC_SIGNATURE;return STATUS_SUCCESS;
}
NTSTATUS MtkMaliSocStart(MALI_SOC_PROVIDER *S,const CM_RESOURCE_LIST *Raw,const CM_RESOURCE_LIST *Translated,
    const MTK_MFG_POWER_INTERFACE *Spm) {
    NTSTATUS Result=SocLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SocRange(Spm,sizeof(*Spm)) || SocOverlap(S,sizeof(*S),Spm,sizeof(*Spm)) ||
       Spm->Header.Size<sizeof(*Spm) || Spm->Header.Version!=MTK_MFG_POWER_INTERFACE_VERSION ||
       !Spm->Header.Context || !Spm->Acquire || !Spm->Enter || !Spm->Read32 || !Spm->Write32 ||
       !Spm->PmicRead16 || !Spm->PmicWrite16 || !Spm->Leave || !Spm->Release)
        return SocUnlock(S,STATUS_INVALID_PARAMETER);
    if(S->Closing || S->Removed || S->Quarantined || S->ReferenceFault)return SocUnlock(S,STATUS_DELETE_PENDING);
    if(S->Started || S->References || S->SpmBound || S->SpmToken || S->GpuPdo ||
       S->OpenCookie || S->ResourceCookie || S->AccessThread || !SocClean(S))
        return SocUnlock(S,STATUS_DEVICE_BUSY);
    /* Content, not layout: Version/Revision and descriptors of other types or
       unrelated addresses do not decide START. Raw and translated lists stay
       parallel; the one MFG_TOP DT region must appear exactly once. */
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *RawItems[MALI_RESOURCE_MAX_PARTIAL],*TranslatedItems[MALI_RESOURCE_MAX_PARTIAL];
    ULONG Count=MaliResourceFlatten(Raw,RawItems,MALI_RESOURCE_MAX_PARTIAL);
    if(!Count || MaliResourceFlatten(Translated,TranslatedItems,MALI_RESOURCE_MAX_PARTIAL)!=Count)
        return SocUnlock(S,STATUS_DEVICE_CONFIGURATION_ERROR);
    ULONG Seen=0;
    for(ULONG I=0;I<Count;I++) {
        const CM_PARTIAL_RESOURCE_DESCRIPTOR *A=RawItems[I],*B=TranslatedItems[I];
        if(A->Type!=B->Type)return SocUnlock(S,STATUS_DEVICE_CONFIGURATION_ERROR);
        if(A->Type!=CmResourceTypeMemory || (uint64_t)A->u.Memory.Start.QuadPart!=SOC_MFG_TOP_BASE)continue;
        if(Seen ||
           A->ShareDisposition!=CmResourceShareDeviceExclusive || B->ShareDisposition!=CmResourceShareDeviceExclusive ||
           (A->Flags&CM_RESOURCE_MEMORY_WRITEABILITY_MASK)!=CM_RESOURCE_MEMORY_READ_WRITE ||
           (B->Flags&CM_RESOURCE_MEMORY_WRITEABILITY_MASK)!=CM_RESOURCE_MEMORY_READ_WRITE ||
           A->u.Memory.Length!=4096 || B->u.Memory.Length!=4096 || A->u.Memory.Start.QuadPart!=B->u.Memory.Start.QuadPart)
            return SocUnlock(S,STATUS_DEVICE_CONFIGURATION_ERROR);
        Seen=1;S->Raw[SOC_MFG_TOP_REGION]=*A;S->Translated[SOC_MFG_TOP_REGION]=*B;
    }
    if(!Seen)return SocUnlock(S,STATUS_DEVICE_CONFIGURATION_ERROR);
    S->Mappings[SOC_MFG_TOP_REGION]=
        MmMapIoSpaceEx(S->Translated[SOC_MFG_TOP_REGION].u.Memory.Start,4096,PAGE_READWRITE|PAGE_NOCACHE);
    if(!S->Mappings[SOC_MFG_TOP_REGION])return SocUnlock(S,STATUS_INSUFFICIENT_RESOURCES);
    /* The exclusive shared-region lease is part of START; Acquire does no MMIO. */
    S->Spm=*Spm;S->SpmBound=1;S->SpmToken=0;
    Result=SocExact(S->Spm.Acquire(S->Spm.Header.Context,&S->SpmToken));
    if(Result==STATUS_SUCCESS && !S->SpmToken)Result=STATUS_DEVICE_NOT_READY;
    if(Result!=STATUS_SUCCESS) {
        MmUnmapIoSpace(S->Mappings[SOC_MFG_TOP_REGION],4096);S->Mappings[SOC_MFG_TOP_REGION]=0;
        S->SpmBound=0;S->SpmToken=0;RtlZeroMemory(&S->Spm,sizeof(S->Spm));
        return SocUnlock(S,Result);
    }
    S->Started=1;S->Stopping=0;S->Suspended=0;
    /* No external qualification gate: real GPU0 bring-up is attempted. */
    if(!S->Qualified)SocQualifyBuiltin(S);
    return SocUnlock(S,STATUS_SUCCESS);
}
static void SocDropQualification(MALI_SOC_PROVIDER *S) {
    if(S->Qualified) {
        MALI_SOC_QUALIFICATION Q=S->Qualification;S->Qualified=0;S->BuiltinQualified=0;
        RtlZeroMemory(&S->Qualification,sizeof(S->Qualification));Q.Dereference(Q.Context);
    }
    RtlZeroMemory(&S->Policy,sizeof(S->Policy));
}
/* Caller holds the owner mutex and has validated Q. */
static NTSTATUS SocQualifyLocked(MALI_SOC_PROVIDER *S,const MALI_SOC_QUALIFICATION *Q) {
    MALI_RESULT Built=Q->Calibration?MaliMfgOppCalibrate(&S->Policy,Q->Entries,Q->EntryCount,Q->Calibration):
        MaliMfgOppBuild(&S->Policy,Q->Entries,Q->EntryCount);
    if(Built!=MaliOk){RtlZeroMemory(&S->Policy,sizeof(S->Policy));return STATUS_INVALID_PARAMETER;}
    Q->Reference(Q->Context);S->Qualification=*Q;S->Qualification.Entries=S->Policy.Entries;
    S->Qualification.EntryCount=S->Policy.Count;S->Qualification.Calibration=0;S->Qualified=1;
    return STATUS_SUCCESS;
}
static void SocQualifyBuiltin(MALI_SOC_PROVIDER *S) {
    LARGE_INTEGER Frequency;Frequency.QuadPart=0;KeQueryPerformanceCounter(&Frequency);
    MALI_SOC_QUALIFICATION Q;RtlZeroMemory(&Q,sizeof(Q));
    Q.Size=sizeof(Q);Q.Version=2;Q.Context=S;Q.Reference=SocBuiltinReference;Q.Dereference=SocBuiltinDereference;
    Q.Validate=SocBuiltinValidate;Q.Entries=SocStockOpp;Q.EntryCount=MALI_MFG_STOCK_OPP_COUNT;
    Q.AddressModel=MaliVmDirectSystemPhysical;Q.ApertureCommitLimit=SOC_BUILTIN_APERTURE;
    /* Worker time is KeQueryPerformanceCounter ticks: two seconds per job. */
    Q.TimeoutTicks=Frequency.QuadPart>0?(uint64_t)Frequency.QuadPart*2u:UINT64_C(26000000);
    if(SocQualifyLocked(S,&Q)==STATUS_SUCCESS)S->BuiltinQualified=1;
}
NTSTATUS MtkMaliSocSetQualification(MALI_SOC_PROVIDER *S,const MALI_SOC_QUALIFICATION *Q) {
    NTSTATUS Result=SocLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SocRange(Q,sizeof(*Q)) || SocOverlap(S,sizeof(*S),Q,sizeof(*Q)) ||
       Q->Size!=sizeof(*Q) || Q->Version!=2 || !Q->Reference || !Q->Dereference || !Q->Validate ||
       !SocRange(Q->Entries,(size_t)Q->EntryCount*sizeof(*Q->Entries)) || Q->EntryCount>MALI_MFG_OPP_MAX ||
       SocOverlap(S,sizeof(*S),Q->Entries,(size_t)Q->EntryCount*sizeof(*Q->Entries)) ||
       Q->AddressModel!=MaliVmDirectSystemPhysical || !Q->TimeoutTicks ||
       Q->ApertureCommitLimit<4096 || Q->ApertureCommitLimit>MALI_ALLOCATION_MAX_BYTES || (Q->ApertureCommitLimit&4095u))
        return SocUnlock(S,STATUS_INVALID_PARAMETER);
    if(!S->Started || S->Closing || S->Removed || S->Stopping || S->Suspended || S->Quarantined || S->ReferenceFault)
        return SocUnlock(S,STATUS_DEVICE_NOT_READY);
    if((S->Qualified && !S->BuiltinQualified) || S->References || S->OpenCookie || S->ResourceCookie || S->AccessThread || !SocClean(S))
        return SocUnlock(S,STATUS_DEVICE_BUSY);
    if(Q->Calibration && (!SocRange(Q->Calibration,sizeof(*Q->Calibration)) ||
       SocOverlap(S,sizeof(*S),Q->Calibration,sizeof(*Q->Calibration)) ||
       SocOverlap(Q,sizeof(*Q),Q->Calibration,sizeof(*Q->Calibration))))return SocUnlock(S,STATUS_INVALID_PARAMETER);
    /* A platform qualification replaces the built-in stock one; a rejected
       table restores the built-in policy rather than leaving the GPU sealed. */
    SocDropQualification(S);
    Result=SocQualifyLocked(S,Q);
    if(Result!=STATUS_SUCCESS)SocQualifyBuiltin(S);
    return SocUnlock(S,Result);
}
NTSTATUS MtkMaliSocGetFactory(MALI_SOC_PROVIDER *S,PDEVICE_OBJECT Pdo,MALI_BOARD_PARENT_INTERFACE *Out) {
    if(!Pdo || !SocRange(Out,sizeof(*Out)))return STATUS_INVALID_PARAMETER;
    NTSTATUS Result=SocGpuId(Pdo);if(Result!=STATUS_SUCCESS)return Result;
    Result=SocLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(SocOverlap(S,sizeof(*S),Out,sizeof(*Out)))return SocUnlock(S,STATUS_INVALID_PARAMETER);
    if(!S->Started || S->Closing || S->Removed || S->Stopping || S->Suspended || S->Quarantined || S->ReferenceFault)
        return SocUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->References==MAXLONG)return SocUnlock(S,STATUS_INSUFFICIENT_RESOURCES);
    if(S->GpuPdo && S->GpuPdo!=Pdo)return SocUnlock(S,STATUS_DEVICE_BUSY);
    if(!S->GpuPdo){S->GpuPdo=Pdo;ObReferenceObject(Pdo);}
    ++S->References;S->Lifetime.Reference(S->Lifetime.Context);
    MALI_BOARD_PARENT_INTERFACE Value={0};Value.Header.Size=sizeof(Value);Value.Header.Version=1;
    Value.Header.Context=S;Value.Header.InterfaceReference=SocReference;Value.Header.InterfaceDereference=SocDereference;
    Value.Open=SocOpen;Value.Close=SocCloseClient;*Out=Value;return SocUnlock(S,STATUS_SUCCESS);
}
static int SocIdle(const MALI_SOC_PROVIDER *S) {
    return !S->References && !S->GpuPdo && !S->OpenCookie && !S->ResourceCookie &&
        !S->AccessThread && !S->Quarantined && !S->ReferenceFault && SocClean(S);
}
/* Idle-only lease return. A provider-side poisoned lease keeps its token (the
   hardware journal is uncertain); the caller then retains this provider too. */
static NTSTATUS SocReleaseLease(MALI_SOC_PROVIDER *S) {
    if(S->SpmBound && S->SpmToken) {
        NTSTATUS Result=SocExact(S->Spm.Release(S->Spm.Header.Context,S->SpmToken));
        if(Result!=STATUS_SUCCESS && Result!=STATUS_ACCESS_DENIED && Result!=STATUS_DEVICE_REMOVED)
            return STATUS_DEVICE_BUSY;
    }
    S->SpmToken=0;
    if(S->SpmBound){S->SpmBound=0;RtlZeroMemory(&S->Spm,sizeof(S->Spm));}
    return STATUS_SUCCESS;
}
NTSTATUS MtkMaliSocSetStopping(MALI_SOC_PROVIDER *S,ULONG Minor) {
    NTSTATUS Result=SocLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(Minor!=IRP_MN_QUERY_STOP_DEVICE && Minor!=IRP_MN_QUERY_REMOVE_DEVICE && Minor!=IRP_MN_STOP_DEVICE)
        return SocUnlock(S,STATUS_INVALID_PARAMETER);
    if(S->Closing || S->Removed)return SocUnlock(S,STATUS_DELETE_PENDING);
    if(!SocIdle(S) || (S->Stopping && S->Stopping!=Minor &&
        !(Minor==IRP_MN_STOP_DEVICE && S->Stopping==IRP_MN_QUERY_STOP_DEVICE)))return SocUnlock(S,STATUS_DEVICE_BUSY);
    S->Stopping=Minor;return SocUnlock(S,STATUS_SUCCESS);
}
NTSTATUS MtkMaliSocCancelStopping(MALI_SOC_PROVIDER *S,ULONG Minor) {
    NTSTATUS Result=SocLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(Minor!=IRP_MN_CANCEL_STOP_DEVICE && Minor!=IRP_MN_CANCEL_REMOVE_DEVICE)return SocUnlock(S,STATUS_INVALID_PARAMETER);
    if(!S->Closing && !S->Removed &&
       ((Minor==IRP_MN_CANCEL_STOP_DEVICE && S->Stopping==IRP_MN_QUERY_STOP_DEVICE) ||
        (Minor==IRP_MN_CANCEL_REMOVE_DEVICE && S->Stopping==IRP_MN_QUERY_REMOVE_DEVICE)))S->Stopping=0;
    return SocUnlock(S,STATUS_SUCCESS);
}
static void SocUnmap(MALI_SOC_PROVIDER *S) {
    for(ULONG I=MALI_SOC_REGIONS;I-->0;)if(S->Mappings[I]){MmUnmapIoSpace(S->Mappings[I],4096);S->Mappings[I]=0;}
    S->Started=0;SocDropQualification(S);
}
NTSTATUS MtkMaliSocStop(MALI_SOC_PROVIDER *S) {
    NTSTATUS Result=SocLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SocIdle(S))return SocUnlock(S,STATUS_DEVICE_BUSY);
    Result=SocReleaseLease(S);if(Result!=STATUS_SUCCESS)return SocUnlock(S,Result);
    SocUnmap(S);S->Stopping=IRP_MN_STOP_DEVICE;return SocUnlock(S,STATUS_SUCCESS);
}
NTSTATUS MtkMaliSocWithdraw(MALI_SOC_PROVIDER *S) {
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !S || S->Signature!=SOC_SIGNATURE)return STATUS_INVALID_PARAMETER;
    InterlockedExchange(&S->Closing,1);
    NTSTATUS Result=SocLock(S);if(Result!=STATUS_SUCCESS)return Result;
    InterlockedExchange(&S->Removed,1);
    /* Give the shared-region lease back now: the departing device must not
       keep the SoC power owner's one MFG lease. A poisoned lease stays. */
    if(S->SpmBound && S->SpmToken &&
       SocExact(S->Spm.Release(S->Spm.Header.Context,S->SpmToken))!=STATUS_DEVICE_BUSY)
        S->SpmToken=0;
    SocUnlock(S,STATUS_SUCCESS);
    return STATUS_SUCCESS;
}
NTSTATUS MtkMaliSocClose(MALI_SOC_PROVIDER *S) {
    NTSTATUS Result=SocLock(S);if(Result!=STATUS_SUCCESS)return Result;S->Closing=1;
    if(!SocIdle(S))return SocUnlock(S,STATUS_DEVICE_BUSY);
    Result=SocReleaseLease(S);if(Result!=STATUS_SUCCESS)return SocUnlock(S,Result);
    SocUnmap(S);return SocUnlock(S,STATUS_SUCCESS);
}

NTSTATUS MtkMaliSocSuspend(MALI_SOC_PROVIDER *S) {
    NTSTATUS Result=SocLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!S->Started || S->Closing || S->Removed || S->Quarantined || S->ReferenceFault)
        return SocUnlock(S,STATUS_DEVICE_NOT_READY);
    /* A D3 GPU may retain its software interfaces/lease, but no active or
       uncertain child hardware journal may cross the owner's power boundary. */
    if(S->AccessThread || !SocClean(S))return SocUnlock(S,STATUS_DEVICE_BUSY);
    S->Suspended=1;return SocUnlock(S,STATUS_SUCCESS);
}
NTSTATUS MtkMaliSocResume(MALI_SOC_PROVIDER *S) {
    NTSTATUS Result=SocLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!S->Started || S->Closing || S->Removed || S->Quarantined || S->ReferenceFault)
        return SocUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->AccessThread)return SocUnlock(S,STATUS_DEVICE_BUSY);
    if(S->ResourceCookie) {
        Result=SocProof(S,MaliSocProofOwner|MaliSocProofDirectDma,0,0,0);
        if(Result!=STATUS_SUCCESS)return SocUnlock(S,Result);
    }
    if(!SocClean(S)) {
        if(!S->ResourceCookie || S->Controller.State!=MaliMfgControllerOn)return SocUnlock(S,STATUS_DEVICE_BUSY);
        /* A repeated parent D0 may keep an ON child. Reprove its real state
           under the same mutex before reopening access after lower completion. */
        S->Suspended=0;S->AccessThread=KeGetCurrentThread();
        MALI_RESULT Ready=MaliInvalid;
        if(S->SpmBound && SocExact(S->Spm.Enter(S->Spm.Header.Context,S->SpmToken))==STATUS_SUCCESS) {
            Ready=MaliMfgControllerReady(&S->Controller);
            S->Spm.Leave(S->Spm.Header.Context,S->SpmToken,(BOOLEAN)((S->Quarantined || SocPoisoned(S))!=0));
        }
        S->AccessThread=0;
        if(Ready!=MaliOk){S->Suspended=1;return SocUnlock(S,STATUS_DEVICE_NOT_READY);}
    }
    S->Suspended=0;return SocUnlock(S,STATUS_SUCCESS);
}
NTSTATUS MtkMaliSocFencePower(MALI_SOC_PROVIDER *S) {
    NTSTATUS Result=SocLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!S->Started || S->Closing || S->Removed || S->Quarantined || S->ReferenceFault)
        return SocUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->AccessThread)return SocUnlock(S,STATUS_DEVICE_BUSY);
    S->Suspended=1;return SocUnlock(S,STATUS_SUCCESS);
}
