/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Actual resource owner, Windows host, Board adapter and MFG controller.
   Only OS objects/I/O/cache/MMIO and the mandatory qualification are virtual. */
#define MALI_HOST_TEST_ENTRY UnusedHostTestEntry
#define MtkMaliHostAssertionCount MtkMaliSocAssertionCount
#include "HostTests.c"
static MALI_SOC_PROVIDER Owner;
static MALI_BOARD_PARENT_INTERFACE Factory;
static MALI_BOARD_CONFIG OwnerConfig;
static MALI_SOC_QUALIFICATION Qualification;
static MALI_MFG_OPP QualifiedEntry;
static void *OpenToken;
static ULONG LifeRefs,QualificationRefs,ProofCalls,DeniedProofs;
static NTSTATUS ProofStatus;
#define SOC_LIST_BYTES (FIELD_OFFSET(CM_RESOURCE_LIST,List)+FIELD_OFFSET(CM_FULL_RESOURCE_DESCRIPTOR,PartialResourceList)+FIELD_OFFSET(CM_PARTIAL_RESOURCE_LIST,PartialDescriptors)+(MALI_SOC_REGIONS+2)*sizeof(CM_PARTIAL_RESOURCE_DESCRIPTOR))
#define SOC_MAP_ALL (1u<<SOC_MFG_TOP_REGION)
static union {CM_RESOURCE_LIST List;UCHAR Bytes[SOC_LIST_BYTES];} OwnerRaw,OwnerTranslated;
static CM_PARTIAL_RESOURCE_DESCRIPTOR *OwnerEntry(BOOLEAN Raw,ULONG I) {
    return &(Raw?&OwnerRaw:&OwnerTranslated)->List.List[0].PartialResourceList.PartialDescriptors[I];
}
static void LifeReference(void *X) {CHECK(X==&LifeRefs && LifeRefs<MAXULONG);++LifeRefs;}
static void LifeDereference(void *X) {CHECK(X==&LifeRefs && LifeRefs);--LifeRefs;}
static void QualificationReference(void *X) {CHECK(X==&QualificationRefs && !QualificationRefs);++QualificationRefs;}
static void QualificationDereference(void *X) {CHECK(X==&QualificationRefs && QualificationRefs==1);--QualificationRefs;}
static NTSTATUS Qualify(void *X,PDEVICE_OBJECT Pdo,ULONG Proofs,uint64_t Hz,uint32_t Gpu,uint32_t Sram) {
    CHECK(X==&QualificationRefs && QualificationRefs==1 && Pdo==&PnpPdo && Proofs && !(Proofs&~15u));++ProofCalls;
    if(Proofs&MaliSocProofOpp)CHECK(Hz==ControllerExpectedHz && Gpu==ControllerExpectedGpu && Sram==ControllerExpectedSram);
    else CHECK(!Hz && !Gpu && !Sram);
    return Proofs&DeniedProofs?STATUS_DEVICE_NOT_READY:ProofStatus;
}
/* The START list carries the one MFG_TOP DT region; content-based matching
   ignores unrelated descriptors around it. */
static void OwnerLists(ULONG Position,ULONG Extras) {
    RtlZeroMemory(&OwnerRaw,sizeof(OwnerRaw));RtlZeroMemory(&OwnerTranslated,sizeof(OwnerTranslated));
    OwnerRaw.List.Count=OwnerTranslated.List.Count=1;
    CM_PARTIAL_RESOURCE_LIST *A=&OwnerRaw.List.List[0].PartialResourceList,*B=&OwnerTranslated.List.List[0].PartialResourceList;
    ULONG Count=1+Extras;
    A->Count=B->Count=Count;A->Version=B->Version=A->Revision=B->Revision=1;
    for(ULONG I=0;I<Count;I++) {
        CM_PARTIAL_RESOURCE_DESCRIPTOR *R=OwnerEntry(TRUE,I);
        if(I==Position) {
            R->Type=CmResourceTypeMemory;R->ShareDisposition=CmResourceShareDeviceExclusive;
            R->Flags=CM_RESOURCE_MEMORY_READ_WRITE;
            R->u.Memory.Start.QuadPart=(LONGLONG)SOC_MFG_TOP_BASE;R->u.Memory.Length=4096;
        } else if(I&1) {
            R->Type=CmResourceTypeInterrupt;R->ShareDisposition=CmResourceShareDeviceExclusive;
            R->u.Interrupt.Vector=32+I;
        } else {
            R->Type=CmResourceTypeMemory;R->ShareDisposition=CmResourceShareDeviceExclusive;
            R->Flags=CM_RESOURCE_MEMORY_READ_WRITE;
            R->u.Memory.Start.QuadPart=0x10002000+(LONGLONG)I*0x1000;R->u.Memory.Length=4096;
        }
        *OwnerEntry(FALSE,I)=*R;
    }
}
static void InitOwner(ULONG Borrowed,ULONG Ref) {
    ResetHost();InitController(Borrowed,Ref);
    RtlZeroMemory(&Owner,sizeof(Owner));RtlZeroMemory(&Factory,sizeof(Factory));RtlZeroMemory(&OwnerConfig,sizeof(OwnerConfig));
    SocMapCalls=SocUnmapCalls=SocMapFail=SocMapMask=SocHardwareReads=SocHardwareWrites=SocStallUs=0;
    SocPmicReads=SocPmicWrites=0;
    SocMdlBuilds=SocCacheFlushes=LifeRefs=QualificationRefs=ProofCalls=DeniedProofs=0;SocMockThread=1;
    OpenToken=0;ProofStatus=STATUS_SUCCESS;OwnerLists(0,0);
    MALI_BOARD_LIFETIME Life={&LifeRefs,LifeReference,LifeDereference};
    CHECK(MtkMaliSocInitialize(&Owner,&Life)==STATUS_SUCCESS && Owner.Mutex.Header.SignalState==1);
    QualifiedEntry.Hz=ControllerExpectedHz;QualifiedEntry.VgpuUv=ControllerExpectedGpu;QualifiedEntry.VsramUv=ControllerExpectedSram;
    RtlZeroMemory(&Qualification,sizeof(Qualification));Qualification.Size=sizeof(Qualification);Qualification.Version=2;
    Qualification.Context=&QualificationRefs;Qualification.Reference=QualificationReference;Qualification.Dereference=QualificationDereference;
    Qualification.Validate=Qualify;Qualification.Entries=&QualifiedEntry;Qualification.EntryCount=1;
    Qualification.AddressModel=MaliVmDirectSystemPhysical;Qualification.ApertureCommitLimit=64u*1024u*1024u;Qualification.TimeoutTicks=100;
}
static void StartOwner(BOOLEAN Qualified) {
    CHECK(MtkMaliSocStart(&Owner,&OwnerRaw.List,&OwnerTranslated.List,&SpmFixture)==STATUS_SUCCESS);
    CHECK(Owner.Started && SocMapMask==SOC_MAP_ALL && !SocHardwareReads && !SocHardwareWrites);
    CHECK(Owner.SpmBound && Owner.SpmToken && Owner.SpmToken==SpmTokenLive && !SpmEntered);
    if(Qualified)CHECK(MtkMaliSocSetQualification(&Owner,&Qualification)==STATUS_SUCCESS && QualificationRefs==1);
}
static void OpenOwner(void) {
    CHECK(MtkMaliSocGetFactory(&Owner,&PnpPdo,&Factory)==STATUS_SUCCESS && LifeRefs==1 && PdoObjectRefs==1);
    CHECK(Factory.Open(Factory.Header.Context,&PnpPdo,&OwnerConfig,&OpenToken)==STATUS_SUCCESS && OpenToken);
    CHECK(OwnerConfig.Controller==&Owner.Controller && !OwnerConfig.Lifetime.Reference && !SocHardwareReads && !SocHardwareWrites);
}
static void CloseOwner(void) {
    CHECK(Factory.Close(Factory.Header.Context,OpenToken)==STATUS_SUCCESS);OpenToken=0;
    Factory.Header.InterfaceDereference(Factory.Header.Context);CHECK(!LifeRefs && !PdoObjectRefs && !Owner.GpuPdo);
    CHECK(MtkMaliSocClose(&Owner)==STATUS_SUCCESS && !SocMapMask && !QualificationRefs && !Owner.Started);
    CHECK(!Owner.SpmBound && !Owner.SpmToken && !SpmTokenLive);
}
static void ResourceMapping(void) {
    InitOwner(0,0);
    OwnerEntry(TRUE,0)->Flags|=CM_RESOURCE_MEMORY_PREFETCHABLE;
    OwnerEntry(FALSE,0)->Flags|=CM_RESOURCE_MEMORY_PREFETCHABLE;
    StartOwner(FALSE);
    CHECK(MtkMaliSocStop(&Owner)==STATUS_SUCCESS && MtkMaliSocClose(&Owner)==STATUS_SUCCESS);
    for(ULONG Position=0;Position<3;Position++) {
        InitOwner(0,0);OwnerLists(Position,2);StartOwner(FALSE);
        CHECK(MtkMaliSocStart(&Owner,&OwnerRaw.List,&OwnerTranslated.List,&SpmFixture)==STATUS_DEVICE_BUSY && SocMapCalls==1);
        CHECK(MtkMaliSocStop(&Owner)==STATUS_SUCCESS && SocUnmapCalls==1 && !SocMapMask && !SpmTokenLive);
        CHECK(MtkMaliSocStart(&Owner,&OwnerRaw.List,&OwnerTranslated.List,&SpmFixture)==STATUS_SUCCESS && SocMapCalls==2);
        CHECK(MtkMaliSocClose(&Owner)==STATUS_SUCCESS && SocUnmapCalls==2 && !SocHardwareReads && !SocHardwareWrites);
    }
    /* Mapping failure and lease failures unwind START completely. */
    InitOwner(0,0);SocMapFail=1;
    CHECK(MtkMaliSocStart(&Owner,&OwnerRaw.List,&OwnerTranslated.List,&SpmFixture)==STATUS_INSUFFICIENT_RESOURCES);
    CHECK(!SocMapMask && !Owner.Started && !SocUnmapCalls && !Owner.SpmBound && !SpmAcquires);
    SocMapFail=0;StartOwner(FALSE);CHECK(MtkMaliSocClose(&Owner)==STATUS_SUCCESS && !SocMapMask);
    InitOwner(0,0);SpmAcquireResult=STATUS_DEVICE_BUSY;
    CHECK(MtkMaliSocStart(&Owner,&OwnerRaw.List,&OwnerTranslated.List,&SpmFixture)==STATUS_DEVICE_BUSY);
    CHECK(!SocMapMask && SocUnmapCalls==1 && !Owner.Started && !Owner.SpmBound && !Owner.SpmToken);
    SpmAcquireResult=STATUS_SUCCESS;SpmAcquireEmpty=1;
    CHECK(MtkMaliSocStart(&Owner,&OwnerRaw.List,&OwnerTranslated.List,&SpmFixture)==STATUS_DEVICE_NOT_READY);
    CHECK(!SocMapMask && SocUnmapCalls==2 && !Owner.Started && !Owner.SpmBound && !SpmTokenLive);
    SpmAcquireEmpty=0;StartOwner(FALSE);CHECK(MtkMaliSocClose(&Owner)==STATUS_SUCCESS && !SocMapMask);
    for(ULONG Kind=0;Kind<20;Kind++) {
        InitOwner(0,0);const CM_RESOURCE_LIST *Raw=&OwnerRaw.List,*Translated=&OwnerTranslated.List;
        switch(Kind) {
        case 0:Raw=0;break;case 1:Translated=0;break;
        case 2:OwnerRaw.List.Count=MALI_RESOURCE_MAX_FULL+1;break;
        case 3:OwnerTranslated.List.Count=0;break;
        case 4:OwnerRaw.List.List[0].PartialResourceList.Count=MALI_RESOURCE_MAX_PARTIAL+1;break;
        case 5:OwnerLists(1,1);OwnerEntry(TRUE,0)->Type=OwnerEntry(FALSE,0)->Type=CmResourceTypeDeviceSpecific;break;
        case 6:OwnerRaw.List.List[0].PartialResourceList.Count=0;break;
        case 7:OwnerTranslated.List.List[0].PartialResourceList.Count=2;break;
        case 8:OwnerEntry(TRUE,0)->Type=CmResourceTypePort;break;
        case 9:OwnerEntry(FALSE,0)->Type=CmResourceTypeInterrupt;break;
        case 10:OwnerEntry(TRUE,0)->ShareDisposition=CmResourceShareShared;break;
        case 11:OwnerEntry(FALSE,0)->ShareDisposition=CmResourceShareUndetermined;break;
        case 12:OwnerEntry(TRUE,0)->Flags=CM_RESOURCE_MEMORY_READ_ONLY;break;
        case 13:OwnerEntry(FALSE,0)->Flags=CM_RESOURCE_MEMORY_WRITE_ONLY;break;
        case 14:OwnerEntry(TRUE,0)->u.Memory.Length=4095;break;
        case 15:OwnerEntry(FALSE,0)->u.Memory.Length=8192;break;
        case 16:OwnerEntry(FALSE,0)->u.Memory.Start.QuadPart+=4096;break;
        case 17:OwnerEntry(TRUE,0)->u.Memory.Start.QuadPart=OwnerEntry(FALSE,0)->u.Memory.Start.QuadPart=0x1000d000;break;
        case 18:OwnerLists(0,1);*OwnerEntry(TRUE,1)=*OwnerEntry(TRUE,0);*OwnerEntry(FALSE,1)=*OwnerEntry(FALSE,0);break;
        case 19:OwnerEntry(TRUE,0)->u.Memory.Start.QuadPart=OwnerEntry(FALSE,0)->u.Memory.Start.QuadPart=-4096;break;
        }
        CHECK(MtkMaliSocStart(&Owner,Raw,Translated,&SpmFixture)==STATUS_DEVICE_CONFIGURATION_ERROR);
        CHECK(!SocMapCalls && !SocHardwareReads && !SocHardwareWrites && !Owner.Started && !SpmAcquires);
        CHECK(MtkMaliSocClose(&Owner)==STATUS_SUCCESS);
    }
    /* A malformed or missing leased interface never starts, maps or acquires. */
    for(ULONG Bad=0;Bad<11;Bad++) {
        InitOwner(0,0);MTK_MFG_POWER_INTERFACE Spm=SpmFixture;
        switch(Bad) {
        case 0:Spm.Header.Size--;break;case 1:Spm.Header.Version++;break;case 2:Spm.Header.Context=0;break;
        case 3:Spm.Acquire=0;break;case 4:Spm.Enter=0;break;case 5:Spm.Read32=0;break;case 6:Spm.Write32=0;break;
        case 7:Spm.PmicRead16=0;break;case 8:Spm.PmicWrite16=0;break;case 9:Spm.Leave=0;break;case 10:Spm.Release=0;break;
        }
        CHECK(MtkMaliSocStart(&Owner,&OwnerRaw.List,&OwnerTranslated.List,&Spm)==STATUS_INVALID_PARAMETER);
        CHECK(!SocMapCalls && !Owner.Started && !Owner.SpmBound && !SpmAcquires);
        CHECK(MtkMaliSocClose(&Owner)==STATUS_SUCCESS);
    }
    InitOwner(0,0);
    CHECK(MtkMaliSocStart(&Owner,&OwnerRaw.List,&OwnerTranslated.List,0)==STATUS_INVALID_PARAMETER && !SocMapCalls);
    CHECK(MtkMaliSocClose(&Owner)==STATUS_SUCCESS);
}
/* Version/Revision, extra descriptors and a trailing empty full descriptor are
   layout, not content: START still owns exactly the five DT regions. */
static void ResourceLayoutTolerance(void) {
    for(ULONG Kind=0;Kind<6;Kind++) {
        InitOwner(0,0);
        CM_PARTIAL_RESOURCE_LIST *A=&OwnerRaw.List.List[0].PartialResourceList,*B=&OwnerTranslated.List.List[0].PartialResourceList;
        switch(Kind) {
        case 0:A->Version=B->Version=0;break;
        case 1:A->Revision=B->Revision=3;break;
        case 2:OwnerLists(0,1);
            OwnerEntry(TRUE,1)->Type=OwnerEntry(FALSE,1)->Type=CmResourceTypeDevicePrivate;break;
        case 3:OwnerLists(0,2);break; /* unrelated interrupt and memory follow */
        case 4:OwnerRaw.List.Count=OwnerTranslated.List.Count=2;break; /* zeroed second list: no descriptors */
        case 5:OwnerLists(0,1);
            OwnerEntry(TRUE,1)->Type=OwnerEntry(FALSE,1)->Type=CmResourceTypeDeviceSpecific;
            RtlZeroMemory(&OwnerEntry(TRUE,1)->u,sizeof(OwnerEntry(TRUE,1)->u));
            RtlZeroMemory(&OwnerEntry(FALSE,1)->u,sizeof(OwnerEntry(FALSE,1)->u));break;
        }
        StartOwner(FALSE);CHECK(SocMapCalls==1);
        CHECK(MtkMaliSocClose(&Owner)==STATUS_SUCCESS && !SocMapMask && !SpmTokenLive);
    }
}
static void MandatoryQualification(void) {
    /* START installs the built-in stock qualification: no external gate. */
    InitOwner(0,0);StartOwner(FALSE);
    CHECK(Owner.Qualified && Owner.BuiltinQualified && Owner.Policy.Count==MALI_MFG_STOCK_OPP_COUNT);
    CHECK(Owner.Policy.Entries[MALI_MFG_STOCK_OPP_COUNT-1].Hz==UINT64_C(390000000) &&
          Owner.Policy.Entries[MALI_MFG_STOCK_OPP_COUNT-1].VgpuUv==675000u && Owner.Policy.Entries[MALI_MFG_STOCK_OPP_COUNT-1].VsramUv==750000u);
    OpenOwner();MALI_BOARD_LEASE L={0};
    CHECK(OwnerConfig.Resources.Acquire(&Owner,&L)==STATUS_SUCCESS && L.Cookie && Owner.ResourceCookie);
    CHECK(L.TimeoutTicks==26000000u && L.ApertureCommitLimit==64u*1024u*1024u && L.AddressModel==MaliVmDirectSystemPhysical);
    CHECK(!SocHardwareReads && !SocHardwareWrites && !QualificationRefs);
    CHECK(OwnerConfig.Resources.Release(&Owner,L.Cookie)==STATUS_SUCCESS);CloseOwner();
    for(ULONG Kind=0;Kind<16;Kind++) {
        InitOwner(0,0);StartOwner(FALSE);MALI_SOC_QUALIFICATION Q=Qualification;
        switch(Kind) {
        case 0:Q.Size--;break;case 1:Q.Version++;break;case 2:Q.Reference=0;break;case 3:Q.Dereference=0;break;
        case 4:Q.Validate=0;break;case 5:Q.Entries=0;break;case 6:Q.EntryCount=0;break;case 7:Q.EntryCount=MALI_MFG_OPP_MAX+1;break;
        case 8:Q.AddressModel=MaliVmAddressingUnknown;break;case 9:Q.TimeoutTicks=0;break;case 10:Q.ApertureCommitLimit=0;break;
        case 11:Q.ApertureCommitLimit=4097;break;case 12:Q.ApertureCommitLimit=MALI_ALLOCATION_MAX_BYTES+4096;break;
        case 13:QualifiedEntry.Hz=0;break;case 14:QualifiedEntry.VgpuUv=1;break;case 15:Q.Entries=(const MALI_MFG_OPP *)&Owner;break;
        }
        /* A rejected platform table leaves the built-in stock policy in place. */
        CHECK(MtkMaliSocSetQualification(&Owner,&Q)==STATUS_INVALID_PARAMETER && Owner.BuiltinQualified && !QualificationRefs);
        CHECK(Owner.Qualified && Owner.Policy.Count==MALI_MFG_STOCK_OPP_COUNT);
        CHECK(!SocHardwareReads && !SocHardwareWrites);CHECK(MtkMaliSocClose(&Owner)==STATUS_SUCCESS);
    }
    InitOwner(0,0);StartOwner(TRUE);MALI_MFG_OPP Saved=Owner.Policy.Entries[0];QualifiedEntry.Hz=0;
    CHECK(Owner.Qualification.Entries==Owner.Policy.Entries && Owner.Policy.Entries[0].Hz==Saved.Hz);
    CHECK(MtkMaliSocSetQualification(&Owner,&Qualification)==STATUS_DEVICE_BUSY && QualificationRefs==1);
    CHECK(MtkMaliSocStop(&Owner)==STATUS_SUCCESS && !QualificationRefs && !Owner.Policy.Signature);
    QualifiedEntry=Saved;StartOwner(TRUE);OpenOwner();
    for(ULONG Proof=1;Proof<=2;Proof++) {
        DeniedProofs=Proof;MALI_BOARD_LEASE L={0};CHECK(OwnerConfig.Resources.Acquire(&Owner,&L)==STATUS_DEVICE_NOT_READY && !L.Cookie);
    }
    DeniedProofs=0;ProofStatus=STATUS_TIMEOUT;MALI_BOARD_LEASE Lease={0};
    CHECK(OwnerConfig.Resources.Acquire(&Owner,&Lease)==STATUS_UNSUCCESSFUL && !Lease.Cookie);ProofStatus=STATUS_SUCCESS;
    CHECK(!SocHardwareReads && !SocHardwareWrites);CloseOwner();
}
static void CalibratedQualification(void) {
    MALI_MFG_OPP E[MALI_MFG_STOCK_OPP_COUNT];MALI_MFG_CALIBRATION C;
    InitOwner(0,0);StartOwner(FALSE);CalibrationFixture(E,&C);C.Segment=1;
    Qualification.Entries=E;Qualification.EntryCount=MALI_MFG_STOCK_OPP_COUNT;Qualification.Calibration=&C;
    C.PresentMask=3;
    CHECK(MtkMaliSocSetQualification(&Owner,&Qualification)==STATUS_INVALID_PARAMETER && Owner.BuiltinQualified && !QualificationRefs);
    CHECK(Owner.Policy.Count==MALI_MFG_STOCK_OPP_COUNT && !SocHardwareReads && !SocHardwareWrites);
    C.PresentMask=7;
    CHECK(MtkMaliSocSetQualification(&Owner,&Qualification)==STATUS_SUCCESS && QualificationRefs==1);
    CHECK(Owner.Policy.Count==38 && Owner.Policy.Entries[0].Hz==E[7].Hz);
    CHECK(Owner.Qualification.Entries==Owner.Policy.Entries && Owner.Qualification.EntryCount==38 && !Owner.Qualification.Calibration);
    E[7].Hz=0;C.PresentMask=0;
    CHECK(Owner.Policy.Entries[0].Hz && !SocHardwareReads && !SocHardwareWrites);
    CHECK(MtkMaliSocStop(&Owner)==STATUS_SUCCESS && !Owner.Qualified && !QualificationRefs);
    for(ULONG Bad=0;Bad<3;Bad++) {
        InitOwner(0,0);StartOwner(FALSE);CalibrationFixture(E,&C);
        Qualification.Entries=E;Qualification.EntryCount=45;Qualification.Calibration=&C;
        if(Bad==0)Qualification.Calibration=(const MALI_MFG_CALIBRATION *)&Owner;
        if(Bad==1)Qualification.Calibration=(const MALI_MFG_CALIBRATION *)&Qualification;
        if(Bad==2)Qualification.Version=1;
        CHECK(MtkMaliSocSetQualification(&Owner,&Qualification)==STATUS_INVALID_PARAMETER && Owner.BuiltinQualified && !QualificationRefs);
        CHECK(!SocHardwareReads && !SocHardwareWrites && MtkMaliSocClose(&Owner)==STATUS_SUCCESS);
    }
}
static void ControllerThroughOwner(void) {
    for(ULONG Borrowed=0;Borrowed<4;Borrowed++)for(ULONG Ref=0;Ref<4;Ref++) {
        InitOwner(Borrowed,Ref);StartOwner(TRUE);OpenOwner();RtlZeroMemory(&Provider,sizeof(Provider));
        CHECK(MtkMaliBoardProviderInitialize(&Provider,&OwnerConfig)==STATUS_SUCCESS);GetBoth();MALI_BOARD_LEASE L={0};
        CHECK(BoardBase.Acquire(BoardBase.Header.Context,&L)==STATUS_SUCCESS && L.Cookie && Owner.ResourceCookie);
        CHECK(Owner.Controller.State==MaliMfgControllerOn && Owner.Rails.Acquired==3 && Owner.Clock.Held==7);
        CHECK(!Owner.AccessThread && Owner.Mutex.Header.SignalState==1 && !Owner.Quarantined);
        for(ULONG Cycle=0;Cycle<3;Cycle++) {
            CHECK(BoardBase.Ready(BoardBase.Header.Context,L.Cookie)==STATUS_SUCCESS);
            CHECK(MtkMaliSocSuspend(&Owner)==STATUS_DEVICE_BUSY && !Owner.Suspended);
            CHECK(BoardPower.SetPower(BoardPower.Header.Context,L.Cookie,PowerDeviceD3,PowerActionSleep)==STATUS_SUCCESS && SocClean(&Owner));
            CHECK(MtkMaliSocSuspend(&Owner)==STATUS_SUCCESS && Owner.Suspended);
            ULONG Reads=SocHardwareReads,Writes=SocHardwareWrites;
            CHECK(BoardBase.Ready(BoardBase.Header.Context,L.Cookie)==STATUS_DEVICE_NOT_READY);
            CHECK(SocHardwareReads==Reads && SocHardwareWrites==Writes && !Owner.AccessThread);
            CHECK(MtkMaliSocResume(&Owner)==STATUS_SUCCESS && !Owner.Suspended);
            CHECK(BoardPower.SetPower(BoardPower.Header.Context,L.Cookie,PowerDeviceD0,PowerActionNone)==STATUS_SUCCESS);
            CHECK(MtkMaliSocFencePower(&Owner)==STATUS_SUCCESS && Owner.Suspended);
            CHECK(MtkMaliSocResume(&Owner)==STATUS_SUCCESS && !Owner.Suspended);
        }
        void *Old=Owner.ResourceCookie;
        CHECK(BoardBase.Release(BoardBase.Header.Context,L.Cookie)==STATUS_SUCCESS && !Owner.ResourceCookie && SocClean(&Owner));DropBoth();
        MALI_BOARD_LEASE Direct={0};CHECK(OwnerConfig.Resources.Acquire(&Owner,&Direct)==STATUS_SUCCESS && Direct.Cookie!=Old);
        CHECK(OwnerConfig.Resources.Enter(&Owner,Old)==STATUS_INVALID_PARAMETER);
        CHECK(OwnerConfig.Resources.Enter(&Owner,Direct.Cookie)==STATUS_SUCCESS && SpmEntered);
        CHECK(Owner.AccessThread==SocTestThread() && Owner.Mutex.OwnerThread==SocTestThread() && Owner.Mutex.Header.SignalState==0);
        CHECK(OwnerConfig.Resources.Validate(&Owner,&Direct)==STATUS_SUCCESS);
        MALI_BOARD_LEASE Bad=Direct;Bad.TimeoutTicks++;CHECK(OwnerConfig.Resources.Validate(&Owner,&Bad)==STATUS_DEVICE_NOT_READY);
        OwnerConfig.Resources.Leave(&Owner,Direct.Cookie,FALSE);
        CHECK(!Owner.AccessThread && Owner.Mutex.Header.SignalState==1 && !SpmEntered && !SpmQuarantined);
        CHECK(OwnerConfig.Resources.Validate(&Owner,&Direct)==STATUS_DEVICE_NOT_READY);
        CHECK(OwnerConfig.Resources.Release(&Owner,Direct.Cookie)==STATUS_SUCCESS);
        CHECK(OwnerConfig.Resources.Release(&Owner,Direct.Cookie)==STATUS_INVALID_PARAMETER);
        CHECK(ProofCalls && SocHardwareReads && SocHardwareWrites && SocStallUs && !Owner.Quarantined);CloseOwner();
        if(Failure)return;
    }
}
/* Built-in stock policy from a cold, unprogrammed GPU: the owner programs
   opp44 (MFGPLL 0x020F0000 after moving mfg_pll_sel to the reference and
   stopping MFGPLL; VGPU 675 mV, VSRAM_GPU 750 mV) and the controller powers on. */
static void ColdStockBringUp(void) {
    for(ULONG Kind=0;Kind<3;Kind++) {
        InitOwner(0,0);
        if(Kind==1) {
            BRegs[0x1526/2]=(uint16_t)((BRegs[0x1526/2]&~0x7fu)|60u);
            BRegs[0x1bf4/2]=(uint16_t)((BRegs[0x1bf4/2]&~0x7fu)|70u);
        }
        if(Kind==2){HRegs[1][0x50/4]|=0x40000u;HRegs[2][0x268/4]|=1u;HRegs[2][0x274/4]=(HRegs[2][0x274/4]&~3u)|1u;}
        StartOwner(FALSE);OpenOwner();RtlZeroMemory(&Provider,sizeof(Provider));
        CHECK(MtkMaliBoardProviderInitialize(&Provider,&OwnerConfig)==STATUS_SUCCESS);GetBoth();MALI_BOARD_LEASE L={0};
        CHECK(BoardBase.Acquire(BoardBase.Header.Context,&L)==STATUS_SUCCESS && L.Cookie && Owner.BuiltinQualified);
        CHECK(Owner.Controller.State==MaliMfgControllerOn && Owner.Rails.Acquired==3 && Owner.Clock.Held==7);
        CHECK((HRegs[2][0x26c/4]&0x073fffffu)==0x020f0000u && (BRegs[0x1526/2]&0x7fu)==28u && (BRegs[0x1bf4/2]&0x7fu)==40u);
        CHECK(BoardBase.Ready(BoardBase.Header.Context,L.Cookie)==STATUS_SUCCESS && !Owner.Quarantined);
        CHECK(BoardBase.Release(BoardBase.Header.Context,L.Cookie)==STATUS_SUCCESS && SocClean(&Owner));DropBoth();
        CloseOwner();if(Failure)return;
    }
    /* A live unapproved PLL with a powered MFG domain is adopted, not reprogrammed:
       the controller then refuses it cleanly and nothing is poisoned. */
    InitOwner(0,0);StartOwner(FALSE);OpenOwner();RtlZeroMemory(&Provider,sizeof(Provider));
    CHECK(MtkMaliBoardProviderInitialize(&Provider,&OwnerConfig)==STATUS_SUCCESS);GetBoth();
    Regs[0][0x16c/4]|=4u;Regs[0][0x170/4]|=4u;ULONG Pll=HRegs[2][0x26c/4];MALI_BOARD_LEASE L={0};
    CHECK(BoardBase.Acquire(BoardBase.Header.Context,&L)!=STATUS_SUCCESS && HRegs[2][0x26c/4]==Pll);
    CHECK(Owner.Controller.State!=MaliMfgControllerOn && !Owner.Rails.Acquired && !Owner.Controller.Poisoned);
}
static void CacheAndFaultLifetime(void) {
    InitOwner(0,0);StartOwner(TRUE);OpenOwner();
    static UCHAR Buffer[4*4096];uintptr_t Page=((uintptr_t)Buffer+4095)&~(uintptr_t)4095;
    MtkMaliSocCleanForGpu(&Owner,(void *)(Page+4093),4102);
    CHECK(SocMdlBuilds==3 && SocCacheFlushes==3 && !SocHardwareReads && !SocHardwareWrites);
    MtkMaliSocCleanForGpu(&Owner,(void *)Page,0);CHECK(SocMdlBuilds==3);CloseOwner();
    for(ULONG Fault=0;Fault<3;Fault++) {
        InitOwner(0,0);StartOwner(TRUE);OpenOwner();MALI_BOARD_LEASE L={0};
        CHECK(OwnerConfig.Resources.Acquire(&Owner,&L)==STATUS_SUCCESS);
        if(Fault==0) {
            CHECK(OwnerConfig.Resources.Enter(&Owner,L.Cookie)==STATUS_SUCCESS);SocMockThread=2;
            /* The wrong thread never releases a gate; the lease stays entered. */
            OwnerConfig.Resources.Leave(&Owner,L.Cookie,FALSE);
            CHECK(Owner.Quarantined && Owner.AccessThread && Owner.Mutex.Header.SignalState==0 && SpmEntered && !SpmQuarantined);
            SocMockThread=1;OwnerConfig.Resources.Leave(&Owner,L.Cookie,FALSE);
            CHECK(!SpmEntered && SpmQuarantined);
        } else if(Fault==1) {
            CHECK(OwnerConfig.Resources.Enter(&Owner,L.Cookie)==STATUS_SUCCESS);
            CHECK(SocRead(&Owner,6,0)==0 && Owner.Quarantined);OwnerConfig.Resources.Leave(&Owner,L.Cookie,FALSE);
            CHECK(!SpmEntered && SpmQuarantined);
        } else {
            CHECK(MtkMaliSocWithdraw(&Owner)==STATUS_SUCCESS && Owner.Closing && Owner.Removed);
            /* Withdraw returns the clean lease even while the client lease lives. */
            CHECK(!Owner.SpmToken && !SpmTokenLive && SpmReleases==1);
        }
        ULONG Reads=SocHardwareReads,Writes=SocHardwareWrites;
        CHECK(OwnerConfig.Resources.Enter(&Owner,L.Cookie)==STATUS_DEVICE_NOT_READY);
        CHECK(OwnerConfig.Resources.Release(&Owner,L.Cookie)==STATUS_DEVICE_BUSY);
        CHECK(Factory.Close(&Owner,OpenToken)==STATUS_DEVICE_BUSY && Owner.OpenCookie && Owner.ResourceCookie && SocMapMask==SOC_MAP_ALL);
        CHECK(MtkMaliSocClose(&Owner)==STATUS_DEVICE_BUSY && SocHardwareReads==Reads && SocHardwareWrites==Writes);
    }
    InitOwner(0,0);StartOwner(TRUE);OpenOwner();Factory.Header.InterfaceReference(&Owner);
    CHECK(LifeRefs==2 && Owner.References==2);CHECK(Factory.Close(&Owner,OpenToken)==STATUS_SUCCESS);OpenToken=0;
    CHECK(MtkMaliSocWithdraw(&Owner)==STATUS_SUCCESS && MtkMaliSocClose(&Owner)==STATUS_DEVICE_BUSY);
    Factory.Header.InterfaceDereference(&Owner);CHECK(LifeRefs==1 && PdoObjectRefs==1);
    Factory.Header.InterfaceDereference(&Owner);CHECK(!LifeRefs && !PdoObjectRefs);
    CHECK(MtkMaliSocClose(&Owner)==STATUS_SUCCESS && !SocMapMask && !QualificationRefs);
}
static void OwnerAdmissionAndFailure(void) {
    InitOwner(0,0);StartOwner(TRUE);
    for(ULONG Kind=1;Kind<=6;Kind++) {
        IdKind=Kind;NTSTATUS Expected=Kind==3 || Kind==4?STATUS_DEVICE_CONFIGURATION_ERROR:
            Kind==5?STATUS_BUFFER_TOO_SMALL:Kind==2?STATUS_SUCCESS:STATUS_NO_SUCH_DEVICE;
        CHECK(MtkMaliSocGetFactory(&Owner,&PnpPdo,&Factory)==Expected);
        if(Expected==STATUS_SUCCESS)Factory.Header.InterfaceDereference(&Owner);
        CHECK(!LifeRefs && !PdoObjectRefs && !Owner.References);
    }
    IdKind=0;OpenOwner();MALI_BOARD_LEASE L={0};
    CHECK(OwnerConfig.Resources.Acquire(&Owner,&L)==STATUS_SUCCESS);
    DeniedProofs=MaliSocProofDirectDma;CHECK(OwnerConfig.Resources.Enter(&Owner,L.Cookie)==STATUS_DEVICE_NOT_READY);
    CHECK(!Owner.AccessThread && Owner.Mutex.Header.SignalState==1 && !SocHardwareReads && !SocHardwareWrites);
    DeniedProofs=0;CHECK(MtkMaliSocSuspend(&Owner)==STATUS_SUCCESS);DeniedProofs=MaliSocProofOwner;
    CHECK(MtkMaliSocResume(&Owner)==STATUS_DEVICE_NOT_READY && Owner.Suspended);
    CHECK(OwnerConfig.Resources.Enter(&Owner,L.Cookie)==STATUS_DEVICE_NOT_READY && !SocHardwareReads);
    DeniedProofs=0;CHECK(MtkMaliSocResume(&Owner)==STATUS_SUCCESS);
    CHECK(OwnerConfig.Resources.Release(&Owner,L.Cookie)==STATUS_SUCCESS);
    Owner.Generation=UINTPTR_MAX;CHECK(OwnerConfig.Resources.Acquire(&Owner,&L)==STATUS_INSUFFICIENT_RESOURCES);
    CloseOwner();
    InitOwner(0,0);StartOwner(TRUE);OpenOwner();RtlZeroMemory(&Provider,sizeof(Provider));
    CHECK(MtkMaliBoardProviderInitialize(&Provider,&OwnerConfig)==STATUS_SUCCESS);GetBoth();Stuck=1;
    CHECK(BoardBase.Acquire(BoardBase.Header.Context,&L)==STATUS_IO_TIMEOUT && L.Cookie && Owner.ResourceCookie);
    CHECK(Owner.Quarantined && Owner.Controller.Poisoned && Owner.Rails.Acquired==3 && SocMapMask==SOC_MAP_ALL);
    CHECK(SpmQuarantined && SpmTokenLive);
    ULONG Reads=SocHardwareReads,Writes=SocHardwareWrites;
    CHECK(MtkMaliSocWithdraw(&Owner)==STATUS_SUCCESS);
    /* The poisoned lease is retained with its token: the shared-region journal
       is uncertain and only the SoC power owner may hand it out again. */
    CHECK(Owner.SpmToken && Owner.SpmToken==SpmTokenLive && !SpmReleases);
    CHECK(BoardBase.Ready(BoardBase.Header.Context,L.Cookie)==STATUS_DEVICE_NOT_READY);
    CHECK(Factory.Close(&Owner,OpenToken)==STATUS_DEVICE_BUSY && MtkMaliSocClose(&Owner)==STATUS_DEVICE_BUSY);
    CHECK(SocHardwareReads==Reads && SocHardwareWrites==Writes && SocMapMask==SOC_MAP_ALL);
}
static MALI_BOARD_HOST RootHolder;
static void DeferredOwnerStart(void) {
    InitOwner(0,0);CHECK(MtkMaliBoardHostDriverEntry(&HostDriver,0)==STATUS_SUCCESS);QueryResult=STATUS_NOT_SUPPORTED;
    CHECK(MtkMaliBoardHostAddDevice(&HostDriver,&PnpPdo)==STATUS_SUCCESS && Attached && !HostStore.BoardInitialized);
    RtlZeroMemory(&RootHolder,sizeof(RootHolder));MALI_BOARD_LIFETIME Life={&LifeRefs,LifeReference,LifeDereference};
    CHECK(MtkMaliSocInitialize(&RootHolder.Soc,&Life)==STATUS_SUCCESS);
    CHECK(MtkMaliSocStart(&RootHolder.Soc,&OwnerRaw.List,&OwnerTranslated.List,&SpmFixture)==STATUS_SUCCESS);
    CHECK(MtkMaliSocSetQualification(&RootHolder.Soc,&Qualification)==STATUS_SUCCESS);
    CHECK(BhSocPublish(&RootHolder,TRUE)==STATUS_SUCCESS);ParentEvent=0;
    CHECK(HostPnp(IRP_MN_START_DEVICE)==STATUS_SUCCESS && HostStore.BoardInitialized && HostStore.Board.Pdo==&PnpPdo);
    CHECK(HostStore.Parent.Header.Context==&RootHolder.Soc && LifeRefs==1 && PdoObjectRefs==2);
    GetBoth();MALI_BOARD_LEASE L={0};CHECK(BoardBase.Acquire(BoardBase.Header.Context,&L)==STATUS_SUCCESS);
    CHECK(BoardBase.Release(BoardBase.Header.Context,L.Cookie)==STATUS_SUCCESS);
    BoardBase.Header.InterfaceDereference(BoardBase.Header.Context);BoardPower.Header.InterfaceDereference(BoardPower.Header.Context);
    InitPnpDispatch(IRP_MN_SURPRISE_REMOVAL);HostStore.PnpActive=1;
    CHECK(BhDeferredPnp(&HostStore,&PnpIrp)==STATUS_SUCCESS && Provider.Removed && Provider.Closing && !HostStore.PnpActive);
    CHECK(HostPnp(IRP_MN_REMOVE_DEVICE)==STATUS_SUCCESS);RunHostWork();
    CHECK(Deleted && !LifeRefs && !RootHolder.Soc.References && !RootHolder.Soc.OpenCookie);
    CHECK(BhSocPublish(&RootHolder,FALSE)==STATUS_SUCCESS);
    CHECK(MtkMaliSocClose(&RootHolder.Soc)==STATUS_SUCCESS && !SocMapMask && !QualificationRefs && !SpmTokenLive);
}
static NTSTATUS RootPnp(UCHAR Minor,BOOLEAN Pending,NTSTATUS Status) {
    InitPnpDispatch(Minor);PnpPending=Pending;PnpLowerResult=Status;ParentEvent=0;
    PnpStack.Parameters.StartDevice.AllocatedResources=&OwnerRaw.List;
    PnpStack.Parameters.StartDevice.AllocatedResourcesTranslated=&OwnerTranslated.List;
    return MtkMaliBoardHostDispatch(&HostDevice,&PnpIrp);
}
static NTSTATUS RootPower(DEVICE_POWER_STATE State,BOOLEAN Pending,NTSTATUS Status) {
    RtlZeroMemory(&PassIrp,sizeof(PassIrp));RtlZeroMemory(PassStacks,sizeof(PassStacks));
    PassIrp.Tail.Overlay.CurrentStackLocation=&PassStacks[1];PassIrp.CurrentLocation=2;PassIrp.StackCount=2;
    PassStacks[1].MajorFunction=IRP_MJ_POWER;PassStacks[1].MinorFunction=IRP_MN_SET_POWER;
    PassStacks[1].Parameters.Power.Type=DevicePowerState;PassStacks[1].Parameters.Power.State.DeviceState=State;
    PassPending=Pending;PassStatus=Status;ParentEvent=0;
    return MtkMaliBoardHostDispatch(&HostDevice,&PassIrp);
}
static void RootHostLifecycle(void) {
    for(ULONG Pending=0;Pending<2;Pending++) {
        InitOwner(0,0);IdKind=6;
        CHECK(MtkMaliBoardHostDriverEntry(&HostDriver,0)==STATUS_SUCCESS);
        CHECK(MtkMaliBoardHostAddDevice(&HostDriver,&PnpPdo)==STATUS_SUCCESS && HostStore.Role && HostStore.SocInitialized);
        CHECK(!ParentQueries && !ParentRefs && Attached && (HostDevice.Flags&DO_POWER_PAGABLE));
        CHECK(RootPnp(IRP_MN_START_DEVICE,(BOOLEAN)Pending,STATUS_UNSUCCESSFUL)==STATUS_UNSUCCESSFUL && !SocMapCalls && !BhSocOwner && !SpmFileRefs);
        CHECK(RootPnp(IRP_MN_START_DEVICE,(BOOLEAN)Pending,STATUS_TIMEOUT)==STATUS_UNSUCCESSFUL && !SocMapCalls && !BhSocOwner);
        /* The published SoC power owner must be discoverable and well-formed. */
        SpmListResult=STATUS_OBJECT_NAME_NOT_FOUND;
        CHECK(RootPnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_OBJECT_NAME_NOT_FOUND && !SocMapCalls && !SpmFileRefs);
        SpmListResult=STATUS_SUCCESS;SpmListEmpty=1;
        CHECK(RootPnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_DEVICE_NOT_READY && !SpmFileRefs && SpmListFrees==SpmListAllocs);
        SpmListEmpty=0;SpmOpenResult=STATUS_OBJECT_PATH_NOT_FOUND;
        CHECK(RootPnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_OBJECT_PATH_NOT_FOUND && !SpmFileRefs && SpmListFrees==SpmListAllocs);
        SpmOpenResult=STATUS_SUCCESS;SpmQueryResult=STATUS_NOT_SUPPORTED;
        CHECK(RootPnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_NOT_SUPPORTED && !SpmFileRefs && !SpmPins && !HostStore.SpmHeld);
        SpmQueryResult=STATUS_SUCCESS;
        for(ULONG Bad=1;Bad<=4;Bad++) {
            SpmMalformed=Bad;
            CHECK(RootPnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_DRIVER_INTERNAL_ERROR && !SpmFileRefs && !HostStore.SpmHeld);
        }
        SpmMalformed=0;SpmAcquireResult=STATUS_DEVICE_BUSY;
        CHECK(RootPnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_DEVICE_BUSY && !SpmFileRefs && !SpmPins && !SocMapMask && !BhSocOwner);
        SpmAcquireResult=STATUS_SUCCESS;
        for(ULONG Cycle=0;Cycle<3;Cycle++) {
            ULONG Invalidated=SpmInvalidations;
            CHECK(RootPnp(IRP_MN_START_DEVICE,(BOOLEAN)Pending,STATUS_SUCCESS)==STATUS_SUCCESS && BhSocOwner==&HostStore && SocMapMask==SOC_MAP_ALL);
            CHECK(HostStore.SpmHeld && SpmFileRefs==1 && SpmPins==1 && HostStore.Soc.SpmToken==SpmTokenLive && SpmTokenLive);
            CHECK(SpmInvalidations==Invalidated+1 && SpmListFrees==SpmListAllocs);
            CHECK(RootPower(PowerDeviceD3,(BOOLEAN)Pending,STATUS_SUCCESS)==STATUS_SUCCESS && HostStore.Soc.Suspended && LockCount==1);
            CHECK(RootPower(PowerDeviceD0,(BOOLEAN)Pending,STATUS_UNSUCCESSFUL)==STATUS_UNSUCCESSFUL && HostStore.Soc.Suspended);
            CHECK(RootPower(PowerDeviceD0,(BOOLEAN)Pending,STATUS_TIMEOUT)==STATUS_UNSUCCESSFUL && HostStore.Soc.Suspended);
            CHECK(RootPower(PowerDeviceD0,(BOOLEAN)Pending,STATUS_SUCCESS)==STATUS_SUCCESS && !HostStore.Soc.Suspended);
            CHECK(RootPower(PowerDeviceD3,(BOOLEAN)Pending,STATUS_UNSUCCESSFUL)==STATUS_UNSUCCESSFUL && !HostStore.Soc.Suspended);
            CHECK(RootPower(PowerDeviceD2,FALSE,STATUS_SUCCESS)==STATUS_NOT_SUPPORTED && LockCount==1);
            CHECK(RootPnp(IRP_MN_QUERY_STOP_DEVICE,(BOOLEAN)Pending,STATUS_SUCCESS)==STATUS_SUCCESS && HostStore.Soc.Stopping==IRP_MN_QUERY_STOP_DEVICE);
            CHECK(RootPnp(IRP_MN_CANCEL_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && HostStore.Soc.Stopping);
            CHECK(RootPnp(IRP_MN_CANCEL_STOP_DEVICE,TRUE,STATUS_UNSUCCESSFUL)==STATUS_UNSUCCESSFUL && HostStore.Soc.Stopping);
            CHECK(RootPnp(IRP_MN_CANCEL_STOP_DEVICE,TRUE,STATUS_SUCCESS)==STATUS_SUCCESS && !HostStore.Soc.Stopping);
            CHECK(RootPnp(IRP_MN_STOP_DEVICE,(BOOLEAN)Pending,STATUS_SUCCESS)==STATUS_SUCCESS && !BhSocOwner && !SocMapMask);
            CHECK(!HostStore.SpmHeld && !HostStore.SpmFile && !SpmFileRefs && !SpmPins && !SpmTokenLive);
        }
        CHECK(RootPnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);IdKind=0;
        MALI_BOARD_HOST Client={0};Client.Pdo=&PnpPdo;CHECK(BhSocLookup(&Client)==STATUS_SUCCESS && HostObjectRefs==1 && PdoObjectRefs==2);
        IdKind=6;CHECK(RootPnp(IRP_MN_QUERY_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_DEVICE_BUSY && !HostStore.Soc.Stopping);
        CHECK(RootPnp(IRP_MN_REMOVE_DEVICE,TRUE,STATUS_SUCCESS)==STATUS_SUCCESS && !BhSocOwner && Detached && WorkQueued);
        /* Withdraw already gave the clean lease back at surprise/remove time. */
        CHECK(!HostStore.Soc.SpmToken && !SpmTokenLive && HostStore.SpmHeld && SpmPins==1);
        RunHostWork();CHECK(!Deleted && HostStore.Quarantined && SocMapMask==SOC_MAP_ALL && HostStore.SpmHeld);
        Client.Parent.Header.InterfaceDereference(Client.Parent.Header.Context);CHECK(WorkQueued && !HostObjectRefs && PdoObjectRefs==1);
        RunHostWork();CHECK(Deleted && !SocMapMask && !PdoObjectRefs && !WorkObjectRefs && WorkFreed==1);
        CHECK(!SpmFileRefs && !SpmPins);
    }
}
static void SocLeaseLifecycle(void) {
    /* A failed provider-gate Enter unwinds the client bracket completely. */
    InitOwner(0,0);StartOwner(TRUE);OpenOwner();MALI_BOARD_LEASE L={0};
    CHECK(OwnerConfig.Resources.Acquire(&Owner,&L)==STATUS_SUCCESS);
    SpmEnterResult=STATUS_DEVICE_NOT_READY;
    CHECK(OwnerConfig.Resources.Enter(&Owner,L.Cookie)==STATUS_DEVICE_NOT_READY);
    CHECK(!Owner.AccessThread && Owner.Mutex.Header.SignalState==1 && !SpmEntered && !Owner.Quarantined);
    SpmEnterResult=STATUS_SUCCESS;
    CHECK(OwnerConfig.Resources.Enter(&Owner,L.Cookie)==STATUS_SUCCESS && SpmEntered);
    OwnerConfig.Resources.Leave(&Owner,L.Cookie,FALSE);
    CHECK(!SpmEntered && !SpmQuarantined && !Owner.Quarantined);
    /* A clean D3 keeps the held lease; only hardware brackets are fenced. */
    CHECK(MtkMaliSocSuspend(&Owner)==STATUS_SUCCESS && Owner.SpmToken && SpmTokenLive);
    ULONG Enters=SpmEnters;
    CHECK(OwnerConfig.Resources.Enter(&Owner,L.Cookie)==STATUS_DEVICE_NOT_READY && SpmEnters==Enters);
    CHECK(MtkMaliSocResume(&Owner)==STATUS_SUCCESS);
    /* A client-poisoned bracket propagates into the lease, which is retained. */
    CHECK(OwnerConfig.Resources.Enter(&Owner,L.Cookie)==STATUS_SUCCESS);
    OwnerConfig.Resources.Leave(&Owner,L.Cookie,TRUE);
    CHECK(Owner.Quarantined && SpmQuarantined && !SpmEntered);
    CHECK(MtkMaliSocWithdraw(&Owner)==STATUS_SUCCESS && Owner.SpmToken && Owner.SpmToken==SpmTokenLive && !SpmReleases);
    CHECK(MtkMaliSocClose(&Owner)==STATUS_DEVICE_BUSY && SocMapMask==SOC_MAP_ALL);
}
int TestMain(void) {
    ResourceMapping();if(Failure)return (int)Failure;
    ResourceLayoutTolerance();if(Failure)return (int)Failure;
    MandatoryQualification();if(Failure)return (int)Failure;
    CalibratedQualification();if(Failure)return (int)Failure;
    ControllerThroughOwner();if(Failure)return (int)Failure;
    ColdStockBringUp();if(Failure)return (int)Failure;
    CacheAndFaultLifetime();if(Failure)return (int)Failure;
    OwnerAdmissionAndFailure();if(Failure)return (int)Failure;
    SocLeaseLifecycle();if(Failure)return (int)Failure;
    RootHostLifecycle();if(Failure)return (int)Failure;
    DeferredOwnerStart();return (int)Failure;
}
