/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Spm.h"
#include "PmicPrm.h"
#include "PmicInterface.h"
#include "ResourceList.h"
#include <Library/MtkDvfsrc.h>
#include "../Tools/T70Delay.h"
#define SPM_SIGNATURE 0x53504d30u
static const uint64_t SpmBases[MTK_SPM_REGIONS]={0x10006000,0x10001000,0x10000000,0x1000c000,MTK_DVFSRC_BASE};
static NTSTATUS SpmExact(NTSTATUS S) {return S!=STATUS_SUCCESS && NT_SUCCESS(S)?STATUS_UNSUCCESSFUL:S;}
static int SpmRange(const void *P,size_t N) {return P && N && (uintptr_t)P<=UINTPTR_MAX-N;}
static int SpmOverlap(const void *A,size_t An,const void *B,size_t Bn) {
    return (uintptr_t)A<(uintptr_t)B+Bn && (uintptr_t)B<(uintptr_t)A+An;
}
static NTSTATUS SpmLock(MTK_SPM_PROVIDER *S) {
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !SpmRange(S,sizeof(*S)) || ((uintptr_t)S&7u) || S->Signature!=SPM_SIGNATURE)
        return STATUS_INVALID_PARAMETER;
    return SpmExact(KeWaitForSingleObject(&S->Mutex,Executive,KernelMode,FALSE,0));
}
static NTSTATUS SpmUnlock(MTK_SPM_PROVIDER *S,NTSTATUS Result) {
    KeReleaseMutex(&S->Mutex,FALSE);return SpmExact(Result);
}
static NTSTATUS SpmReady(const MTK_SPM_PROVIDER *S) {
    if(S->Closing || S->Removed)return STATUS_DEVICE_REMOVED;
    if(!S->Started || S->Stopping || S->Suspended)return STATUS_DEVICE_NOT_READY;
    return STATUS_SUCCESS;
}
/* MT6789 SCP A direct IPI (stock scp_awake.c). This provider already owns
 * INFRACFG_AO. The cleared operation bit and intact signature acknowledge
 * the request. Always clear the command on the AP side, even on failure. */
#define SCP_AWAKE_REQUEST 0xB14u
#define SCP_AWAKE_CLEAR 0xB18u
#define SCP_AWAKE_SIGNATURE 0xA0u
#define SCP_AWAKE_LOCK 0x01u
#define SCP_AWAKE_UNLOCK 0x02u
#define SCP_AWAKE_TIMEOUT_100NS 10000000ULL

static NTSTATUS SpmScpRequest(MTK_SPM_PROVIDER *S, ULONG Operation)
{
    volatile ULONG *Request = (volatile ULONG *)((UCHAR *)S->Mappings[1] + SCP_AWAKE_REQUEST);
    volatile ULONG *Clear = (volatile ULONG *)((UCHAR *)S->Mappings[1] + SCP_AWAKE_CLEAR);
    const ULONG Command = SCP_AWAKE_SIGNATURE | Operation;
    ULONGLONG Counter;
    const ULONGLONG Start = KeQueryInterruptTimePrecise(&Counter);
    LARGE_INTEGER Delay;
    Delay.QuadPart = -10000; /* 1 ms at PASSIVE_LEVEL */
    NTSTATUS Status;
    WRITE_REGISTER_ULONG(Request, Command);
    for (;;) {
        ULONG State = READ_REGISTER_ULONG(Request);
        if (State == MAXULONG || (State & SCP_AWAKE_SIGNATURE) != SCP_AWAKE_SIGNATURE) {
            Status = STATUS_DEVICE_HARDWARE_ERROR;
            break;
        }
        if (!(State & Operation)) {
            Status = STATUS_SUCCESS;
            break;
        }
        if (KeQueryInterruptTimePrecise(&Counter) - Start >= SCP_AWAKE_TIMEOUT_100NS) {
            Status = STATUS_IO_TIMEOUT;
            break;
        }
        Status = T70DelayThread(KernelMode, FALSE, &Delay);
        if (Status != STATUS_SUCCESS) break;
    }
    WRITE_REGISTER_ULONG(Clear, Command);
    return Status;
}

static NTSTATUS SpmScpReleasePending(MTK_SPM_PROVIDER *S)
{
    if (!S->ScpAwakeReleasePending) return STATUS_SUCCESS;
    NTSTATUS Status = SpmScpRequest(S, SCP_AWAKE_UNLOCK);
    if (Status == STATUS_SUCCESS) S->ScpAwakeReleasePending = FALSE;
    return Status;
}

NTSTATUS MtkSpmScpAwake(MTK_SPM_PROVIDER *S, PFILE_OBJECT File, MTK_SCP_AWAKE_OPERATION Operation)
{
    if (!File) return STATUS_INVALID_PARAMETER;
    NTSTATUS Status = SpmLock(S);
    if (Status != STATUS_SUCCESS) return Status;

    if (Operation == MtkScpAwakeAcquire) {
        Status = SpmReady(S);
        if (Status != STATUS_SUCCESS) return SpmUnlock(S, Status);
        if (File->Flags & FO_CLEANUP_COMPLETE) return SpmUnlock(S, STATUS_FILE_CLOSED);
        if (S->ScpAwakeOwner)
            return SpmUnlock(S, S->ScpAwakeOwner == File ? STATUS_SUCCESS : STATUS_DEVICE_BUSY);
        Status = SpmScpReleasePending(S);
        if (Status == STATUS_SUCCESS) Status = SpmScpRequest(S, SCP_AWAKE_LOCK);
        if (Status == STATUS_SUCCESS) S->ScpAwakeOwner = File;
        return SpmUnlock(S, Status);
    }

    if (Operation != MtkScpAwakeRelease && Operation != MtkScpAwakeCleanup)
        return SpmUnlock(S, STATUS_INVALID_PARAMETER);
    if (S->ScpAwakeOwner && S->ScpAwakeOwner != File)
        return SpmUnlock(S, Operation == MtkScpAwakeCleanup ? STATUS_SUCCESS : STATUS_ACCESS_DENIED);
    if (S->ScpAwakeOwner) {
        S->ScpAwakeOwner = NULL;
        S->ScpAwakeReleasePending = TRUE;
    }
    if (!S->Started || S->Closing || S->Removed || S->Suspended)
        return SpmUnlock(S, STATUS_SUCCESS);
    /* Unlike an acquire, a release must be able to drain during PnP stop. */
    return SpmUnlock(S, SpmScpReleasePending(S));
}

/* From MtkConnPower.c. The all-ones bus error is tested before masking. */
enum {
    ConnControl,ConnStatus,ConnStatusSecond,ConnProtect,ConnProtectAck,
    ConnProtectSecond,ConnProtectSecondAck,ConnGate,ConnEmi,ConnPeripheral,ConnMdDirect,ConnBtifGate,ConnScoIrqMask
};
static const struct {
    MTK_CONN_REGION Region;
    ULONG Offset,Mask,OffValue;
} SpmConnFields[MTK_SPM_CONN_FIELDS]={
    {MtkConnSpm,0x304,0x1f,0x12},
    {MtkConnSpm,0x16c,0x02,0},
    {MtkConnSpm,0x170,0x02,0},
    {MtkConnInfra,0x220,0x46000,0x46000},
    {MtkConnInfra,0x228,0x46000,0x46000},
    {MtkConnInfra,0x250,0x00400,0x00400},
    {MtkConnInfra,0x258,0x00400,0x00400},
    {MtkConnInfra,0x0c8,1u<<28,0},
    {MtkConnInfra,0x380,0xfffff,0},
    {MtkConnInfra,0x388,0xfffff,0},
    {MtkConnInfra,MTK_CONN_MD_DIRECT_OFFSET,MTK_CONN_MD_DIRECT_MASK,0},
    {MtkConnInfra,MTK_CONN_BTIF_GATE_STATUS,MTK_CONN_BTIF_GATE_MASK,0},
    /* Stock BTCVSD IRQ source mask; only this bit is borrower-owned. */
    {MtkConnInfra,0x0f00U,0x00000800U,0x00000800U}
};
static volatile ULONG *SpmConnRegister(MTK_SPM_PROVIDER *S,MTK_CONN_REGION Region,ULONG Offset) {
    return (volatile ULONG *)((UCHAR *)S->Mappings[Region==MtkConnSpm?0:1]+Offset);
}
static NTSTATUS SpmConnReadMasked(MTK_SPM_PROVIDER *S,MTK_CONN_REGION Region,ULONG Offset,ULONG Mask,PULONG Value) {
    ULONG Live=READ_REGISTER_ULONG(SpmConnRegister(S,Region,Offset));
    if(Live==MAXULONG)return STATUS_DEVICE_HARDWARE_ERROR;
    *Value=Live&Mask;
    return STATUS_SUCCESS;
}
static NTSTATUS SpmConnReadField(MTK_SPM_PROVIDER *S,ULONG Field,PULONG Value) {
    return SpmConnReadMasked(S,SpmConnFields[Field].Region,SpmConnFields[Field].Offset,SpmConnFields[Field].Mask,Value);
}
static ULONG SpmConnMdDirectEncoded(const MTK_SPM_PROVIDER *S) {
    return (ULONG)(S->ConnMdDirectBase>>16)&MTK_CONN_MD_DIRECT_MASK;
}
static NTSTATUS SpmConnMdDirectWriteLocked(MTK_SPM_PROVIDER *S,ULONG Value) {
    const ULONG Mask=MTK_CONN_MD_DIRECT_MASK;
    if(!S->ConnMdDirectBase || !S->ConnDirectLease)return STATUS_NOT_SUPPORTED;
    const ULONG Target=SpmConnMdDirectEncoded(S);
    if((Value&~Mask) || (Value!=S->ConnSaved[ConnMdDirect] && Value!=Target))
        return STATUS_ACCESS_DENIED;
    volatile ULONG *Register=SpmConnRegister(S,MtkConnInfra,MTK_CONN_MD_DIRECT_OFFSET);
    ULONG Live=READ_REGISTER_ULONG(Register);
    if(Live==MAXULONG)return STATUS_DEVICE_HARDWARE_ERROR;
    const ULONG Updated=(Live&~Mask)|Value;
    if(Updated!=Live)WRITE_REGISTER_ULONG(Register,Updated);
    Live=READ_REGISTER_ULONG(Register);
    if(Live==MAXULONG)return STATUS_DEVICE_HARDWARE_ERROR;
    return (Live&Mask)==Value?STATUS_SUCCESS:STATUS_DEVICE_HARDWARE_ERROR;
}
static NTSTATUS SpmConnLease(const MTK_SPM_PROVIDER *S,ULONGLONG Token) {
    NTSTATUS Result=SpmReady(S);
    if(Result!=STATUS_SUCCESS)return Result;
    return Token && S->ConnToken==Token?STATUS_SUCCESS:STATUS_ACCESS_DENIED;
}
static BOOLEAN SpmConnAlias(ULONG Offset,ULONG Value);
static NTSTATUS SpmConnEnableSpmClock(MTK_SPM_PROVIDER *S,ULONG Value);

typedef struct {
    MTK_SPM_PROVIDER *Spm;
    ULONGLONG Started;
    NTSTATUS WaitStatus;
} SPM_CONN_OFF;

static int SpmConnOffRead(void *Context,MTK_CONN_REGION Region,unsigned Offset,unsigned *Value) {
    SPM_CONN_OFF *Off=Context;
    ULONG Live;
    NTSTATUS Status=SpmConnReadMasked(Off->Spm,Region,Offset,MAXULONG,&Live);
    if(Status!=STATUS_SUCCESS)return 1;
    *Value=Live;
    return 0;
}
static int SpmConnOffWrite(void *Context,MTK_CONN_REGION Region,unsigned Offset,unsigned Value) {
    SPM_CONN_OFF *Off=Context;
    volatile ULONG *Register=SpmConnRegister(Off->Spm,Region,Offset);
    /* The SET aliases of the stock CONN protection steps, and the control bits
       of an island that was left on. */
    if(Region==MtkConnSpm) {
        if(Offset!=SpmConnFields[ConnControl].Offset ||
           ((READ_REGISTER_ULONG(Register)^Value)&~SpmConnFields[ConnControl].Mask))return 1;
    } else if((Offset!=0x2a0 && Offset!=0x2a8) || !SpmConnAlias(Offset,Value))return 1;
    WRITE_REGISTER_ULONG(Register,Value);
    return 0;
}
static int SpmConnOffWait(void *Context,unsigned Microseconds) {
    SPM_CONN_OFF *Off=Context;
    ULONGLONG Counter;
    (void)Microseconds;
    if(KeQueryInterruptTimePrecise(&Counter)-Off->Started>=10000000ULL) {
        Off->WaitStatus=STATUS_IO_TIMEOUT;
        return 1;
    }
    LARGE_INTEGER Delay={.QuadPart=-10000};
    Off->WaitStatus=T70DelayThread(KernelMode,FALSE,&Delay);
    return Off->WaitStatus!=STATUS_SUCCESS;
}
static void SpmConnOffBarrier(void *Context) {
    (void)Context;
    KeMemoryBarrier();
}
static NTSTATUS SpmPrepareConnOff(MTK_SPM_PROVIDER *S) {
    ULONGLONG Counter;
    SPM_CONN_OFF Off={S,KeQueryInterruptTimePrecise(&Counter),STATUS_SUCCESS};
    const MTK_CONN_POWER_IO Io={&Off,SpmConnOffRead,SpmConnOffWrite,SpmConnOffWait,SpmConnOffBarrier,0};
    MTK_CONN_POWER_STATUS Result=MtkConnPowerPrepareOff(&Io);
    if(Result==MtkConnPowerNotReady) {
        /* On without an owner. Stock uses the domain in any state it finds
           (MTK_SCPD_BYPASS_INIT_ON, mtk-scpsys-mt6789.c); the next owner here
           starts it from off, so switch it off once as scpsys_power_off does. */
        MTK_CONN_POWER Left={.Io=Io,.State=MtkConnFault,.IslandOwned=1};
        ULONG Config;
        NTSTATUS Status=SpmConnReadMasked(S,MtkConnSpm,0,0xffff,&Config);
        if(Status==STATUS_SUCCESS)Status=SpmConnEnableSpmClock(S,0x0b160000|Config|1);
        if(Status!=STATUS_SUCCESS)return Status;
        Result=MtkConnPowerStop(&Left);
    }
    if(Off.WaitStatus!=STATUS_SUCCESS)return SpmExact(Off.WaitStatus);
    switch(Result) {
    case MtkConnPowerOk:return STATUS_SUCCESS;
    case MtkConnPowerBusy:case MtkConnPowerNotReady:return STATUS_DEVICE_BUSY;
    case MtkConnPowerTimeout:return STATUS_IO_TIMEOUT;
    default:return STATUS_DEVICE_HARDWARE_ERROR;
    }
}

static NTSTATUS SpmConnAcquireCore(PVOID Context,ULONGLONG EmiBase,PULONGLONG Token,BOOLEAN Direct) {
    MTK_SPM_PROVIDER *S=Context;
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SpmRange(Token,sizeof(*Token)) || SpmOverlap(S,sizeof(*S),Token,sizeof(*Token)) ||
       !EmiBase || (EmiBase&(MTK_CONN_EMI_ALIGN-1U)) || EmiBase>MTK_CONN_EMI_LIMIT-MTK_CONN_EMI_SIZE)
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    Result=SpmReady(S);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    if(S->ConnReferences<=0 || S->Quarantined || S->ReferenceFault)
        return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->ConnToken)return SpmUnlock(S,STATUS_DEVICE_BUSY);
    if(S->ConnGeneration==UINT64_MAX)return SpmUnlock(S,STATUS_INSUFFICIENT_RESOURCES);
    Result=SpmPrepareConnOff(S);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    for(ULONG Field=0;Field<MTK_SPM_CONN_FIELDS;Field++) {
        if(Field==ConnMdDirect && (!Direct || !S->ConnMdDirectBase)) {
            S->ConnSaved[Field]=0;
            continue;
        }
        Result=SpmConnReadField(S,Field,&S->ConnSaved[Field]);
        if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
        if(Field<ConnGate && S->ConnSaved[Field]!=SpmConnFields[Field].OffValue)
            return SpmUnlock(S,STATUS_DEVICE_BUSY);
    }
    S->ConnEmiBase=EmiBase;
    S->ConnDirectLease=Direct && S->ConnMdDirectBase!=0;
    S->ConnToken=++S->ConnGeneration;
    S->Lifetime.Reference(S->Lifetime.Context);
    *Token=S->ConnToken;
    return SpmUnlock(S,STATUS_SUCCESS);
}
static NTSTATUS NTAPI SpmConnAcquire(PVOID Context,ULONGLONG EmiBase,PULONGLONG Token) {
    return SpmConnAcquireCore(Context,EmiBase,Token,FALSE);
}
static NTSTATUS NTAPI SpmConnAcquireV2(PVOID Context,ULONGLONG EmiBase,PULONGLONG Token) {
    return SpmConnAcquireCore(Context,EmiBase,Token,TRUE);
}
static NTSTATUS NTAPI SpmConnRead(PVOID Context,ULONGLONG Token,MTK_CONN_REGION Region,ULONG Offset,PULONG Value) {
    MTK_SPM_PROVIDER *S=Context;
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SpmRange(Value,sizeof(*Value)) || SpmOverlap(S,sizeof(*S),Value,sizeof(*Value)))
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    Result=SpmConnLease(S,Token);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    if(Region==MtkConnSpm && Offset==0)
        return SpmUnlock(S,SpmConnReadMasked(S,Region,Offset,0xffff,Value));
    for(ULONG Field=0;Field<MTK_SPM_CONN_FIELDS;Field++) {
        if(Region==SpmConnFields[Field].Region && Offset==SpmConnFields[Field].Offset) {
            if(Field==ConnMdDirect)return SpmUnlock(S,STATUS_ACCESS_DENIED);
            return SpmUnlock(S,SpmConnReadField(S,Field,Value));
        }
    }
    return SpmUnlock(S,STATUS_ACCESS_DENIED);
}
static NTSTATUS NTAPI SpmConnReadV2(PVOID Context,ULONGLONG Token,MTK_CONN_REGION Region,ULONG Offset,PULONG Value) {
    MTK_SPM_PROVIDER *S=Context;
    if(Region!=MtkConnInfra || Offset!=MTK_CONN_MD_DIRECT_OFFSET)
        return SpmConnRead(Context,Token,Region,Offset,Value);
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SpmRange(Value,sizeof(*Value)) || SpmOverlap(S,sizeof(*S),Value,sizeof(*Value)))
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    Result=SpmConnLease(S,Token);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    if(!S->ConnMdDirectBase || !S->ConnDirectLease)return SpmUnlock(S,STATUS_NOT_SUPPORTED);
    return SpmUnlock(S,SpmConnReadField(S,ConnMdDirect,Value));
}
static BOOLEAN SpmConnAlias(ULONG Offset,ULONG Value) {
    switch(Offset) {
    case 0x0c0:case 0x0c4:return Value==SpmConnFields[ConnGate].Mask;
    case 0x2a0:case 0x2a4:return Value==0x42000 || Value==0x04000;
    case 0x2a8:case 0x2ac:return Value==SpmConnFields[ConnProtectSecond].Mask;
    case 0xc14:return Value==0; /* CONN status clear during reset. */
    default:return FALSE;
    }
}
/* The SPM register-control clock is shared. The stock key can only set
   bit 0 while preserving every other low-half field. */
static NTSTATUS SpmConnEnableSpmClock(MTK_SPM_PROVIDER *S,ULONG Value) {
    const ULONG Key=0x0b160000;
    if((Value&0xffff0001)!= (Key|1))return STATUS_ACCESS_DENIED;
    volatile ULONG *Register=SpmConnRegister(S,MtkConnSpm,0);
    ULONG Live=READ_REGISTER_ULONG(Register);
    if(Live==MAXULONG)return STATUS_DEVICE_HARDWARE_ERROR;
    if(Value!= (Key|(Live&0xffff)|1))return STATUS_ACCESS_DENIED;
    if(!(Live&1))WRITE_REGISTER_ULONG(Register,Value);
    return STATUS_SUCCESS;
}
/* The stock DT binds btifc and apdmac to INFRACFG_AO clock IDs 18 and 61.
   clk-mt6789-bus.ko also puts the APDMA pseudo gate on their AXI parent.
   The I2C controllers share APDMA, so only the dedicated BTIF gate is written. */
static NTSTATUS SpmConnBtifParentsReady(MTK_SPM_PROVIDER *S) {
    volatile ULONG *AxiRegister=(volatile ULONG *)((PUCHAR)S->Mappings[2]+0x10);
    ULONG Axi=READ_REGISTER_ULONG(AxiRegister);
    ULONG Dma=READ_REGISTER_ULONG(SpmConnRegister(S,MtkConnInfra,0xd8));
    ULONG Pseudo=READ_REGISTER_ULONG(SpmConnRegister(S,MtkConnInfra,0x90));
    if(Axi==MAXULONG || Dma==MAXULONG || Pseudo==MAXULONG)return STATUS_DEVICE_HARDWARE_ERROR;
    ULONG Parent=Axi&7u;
    if(Parent>5 || (Dma&(1u<<31)) || (Pseudo&(1u<<12)))return STATUS_DEVICE_NOT_READY;
    if(Parent) {
        volatile ULONG *Pll=(volatile ULONG *)((PUCHAR)S->Mappings[3]+0x340);
        ULONG Control=READ_REGISTER_ULONG(Pll);
        ULONG Setting=READ_REGISTER_ULONG(Pll+1);
        ULONG Power=READ_REGISTER_ULONG(Pll+3);
        if(Control==MAXULONG || Setting==MAXULONG || Power==MAXULONG)return STATUS_DEVICE_HARDWARE_ERROR;
        ULONGLONG Vco=(26000000ull*(Setting&0x3fffffu))>>14;
        if((Control&0xff800001u)!=0xff800001u || (Power&3u)!=1 ||
           Vco<1500000000ull || Vco>3800000000ull)return STATUS_DEVICE_NOT_READY;
    }
    return READ_REGISTER_ULONG(AxiRegister)==Axi?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
}

static NTSTATUS SpmConnSetBtifGate(MTK_SPM_PROVIDER *S,ULONG Offset,ULONG Value) {
    BOOLEAN Gated=Offset==MTK_CONN_BTIF_GATE_SET;
    if(Value!=MTK_CONN_BTIF_GATE_MASK || (Gated && !S->ConnSaved[ConnBtifGate]))
        return STATUS_ACCESS_DENIED;
    if(!Gated) {
        NTSTATUS Status=SpmConnBtifParentsReady(S);
        if(Status!=STATUS_SUCCESS)return Status;
    }
    ULONG Live,Target=Gated?MTK_CONN_BTIF_GATE_MASK:0;
    NTSTATUS Status=SpmConnReadField(S,ConnBtifGate,&Live);
    if(Status!=STATUS_SUCCESS || Live==Target)return Status;
    WRITE_REGISTER_ULONG(SpmConnRegister(S,MtkConnInfra,Offset),Value);
    Status=SpmConnReadField(S,ConnBtifGate,&Live);
    if(Status!=STATUS_SUCCESS)return Status;
    return Live==Target?STATUS_SUCCESS:STATUS_DEVICE_HARDWARE_ERROR;
}
static NTSTATUS NTAPI SpmConnWrite(PVOID Context,ULONGLONG Token,MTK_CONN_REGION Region,ULONG Offset,ULONG Value) {
    MTK_SPM_PROVIDER *S=Context;
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    Result=SpmConnLease(S,Token);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    if(Region==MtkConnSpm && Offset==0)
        return SpmUnlock(S,SpmConnEnableSpmClock(S,Value));
    if(Region==MtkConnInfra && (Offset==MTK_CONN_BTIF_GATE_SET || Offset==MTK_CONN_BTIF_GATE_CLEAR))
        return SpmUnlock(S,SpmConnSetBtifGate(S,Offset,Value));
    if(Region==MtkConnInfra && Offset==SpmConnFields[ConnScoIrqMask].Offset) {
        const ULONG Mask=SpmConnFields[ConnScoIrqMask].Mask;
        if((Value&~Mask) ||
           (Value!=S->ConnSaved[ConnScoIrqMask] &&
            Value!=(S->ConnSaved[ConnScoIrqMask]^Mask)))
            return SpmUnlock(S,STATUS_ACCESS_DENIED);
        volatile ULONG *Register=SpmConnRegister(S,Region,Offset);
        ULONG Live=READ_REGISTER_ULONG(Register);
        if(Live==MAXULONG)return SpmUnlock(S,STATUS_DEVICE_HARDWARE_ERROR);
        ULONG Updated=(Live&~Mask)|Value;
        if(Updated!=Live)WRITE_REGISTER_ULONG(Register,Updated);
        Live=READ_REGISTER_ULONG(Register);
        if(Live==MAXULONG)return SpmUnlock(S,STATUS_DEVICE_HARDWARE_ERROR);
        return SpmUnlock(S,(Live&Mask)==Value?STATUS_SUCCESS:STATUS_DEVICE_HARDWARE_ERROR);
    }
    if(Region==MtkConnInfra && SpmConnAlias(Offset,Value)) {
        WRITE_REGISTER_ULONG(SpmConnRegister(S,Region,Offset),Value);
        return SpmUnlock(S,STATUS_SUCCESS);
    }

    ULONG Field;
    if(Region==MtkConnSpm && Offset==SpmConnFields[ConnControl].Offset)Field=ConnControl;
    else if(Region==MtkConnInfra && Offset==SpmConnFields[ConnEmi].Offset)Field=ConnEmi;
    else if(Region==MtkConnInfra && Offset==SpmConnFields[ConnPeripheral].Offset)Field=ConnPeripheral;
    else return SpmUnlock(S,STATUS_ACCESS_DENIED);
    ULONG Mask=SpmConnFields[Field].Mask;
    if((Value&~Mask) ||
       (Field==ConnEmi && Value!=S->ConnSaved[Field] && Value!= (ULONG)(S->ConnEmiBase>>16)) ||
       (Field==ConnPeripheral && Value!=S->ConnSaved[Field] && Value!=0x1000))
        return SpmUnlock(S,STATUS_ACCESS_DENIED);
    volatile ULONG *Register=SpmConnRegister(S,Region,Offset);
    ULONG Live=READ_REGISTER_ULONG(Register);
    if(Live==MAXULONG)return SpmUnlock(S,STATUS_DEVICE_HARDWARE_ERROR);
    WRITE_REGISTER_ULONG(Register,(Live&~Mask)|Value);
    return SpmUnlock(S,STATUS_SUCCESS);
}
static NTSTATUS NTAPI SpmConnWriteV2(PVOID Context,ULONGLONG Token,MTK_CONN_REGION Region,ULONG Offset,ULONG Value) {
    MTK_SPM_PROVIDER *S=Context;
    if(Region!=MtkConnInfra || Offset!=MTK_CONN_MD_DIRECT_OFFSET)
        return SpmConnWrite(Context,Token,Region,Offset,Value);
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    Result=SpmConnLease(S,Token);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    return SpmUnlock(S,SpmConnMdDirectWriteLocked(S,Value));
}
static NTSTATUS NTAPI SpmConnRelease(PVOID Context,ULONGLONG Token) {
    MTK_SPM_PROVIDER *S=Context;
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    Result=SpmConnLease(S,Token);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    for(ULONG Field=0;Field<MTK_SPM_CONN_FIELDS;Field++) {
        if(Field==ConnMdDirect && !S->ConnDirectLease)continue;
        ULONG Live;
        Result=SpmConnReadField(S,Field,&Live);
        if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
        if(Live!=S->ConnSaved[Field])return SpmUnlock(S,STATUS_DEVICE_BUSY);
    }
    MTK_SPM_LIFETIME Life=S->Lifetime;
    S->ConnToken=0;
    S->ConnDirectLease=FALSE;
    SpmUnlock(S,STATUS_SUCCESS);
    Life.Dereference(Life.Context);
    return STATUS_SUCCESS;
}
static void SpmConnHold(MTK_SPM_PROVIDER *S) {
    ++S->ConnReferences;
    S->Lifetime.Reference(S->Lifetime.Context);
}
static VOID NTAPI SpmConnReference(PVOID Context) {
    MTK_SPM_PROVIDER *S=Context;
    if(SpmLock(S)!=STATUS_SUCCESS)return;
    if(S->ConnReferences>0 && S->ConnReferences<MAXLONG)SpmConnHold(S);
    else S->ReferenceFault=1;
    SpmUnlock(S,STATUS_SUCCESS);
}
static VOID NTAPI SpmConnDereference(PVOID Context) {
    MTK_SPM_PROVIDER *S=Context;
    if(SpmLock(S)!=STATUS_SUCCESS)return;
    if(S->ConnReferences<=0) {
        S->ReferenceFault=1;
        SpmUnlock(S,STATUS_DRIVER_INTERNAL_ERROR);
        return;
    }
    --S->ConnReferences;
    MTK_SPM_LIFETIME Life=S->Lifetime;
    SpmUnlock(S,STATUS_SUCCESS);
    Life.Dereference(Life.Context);
}
NTSTATUS MtkSpmGetConnPower(MTK_SPM_PROVIDER *S,MTK_CONN_POWER_INTERFACE *Out) {
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SpmRange(Out,sizeof(*Out)) || SpmOverlap(S,sizeof(*S),Out,sizeof(*Out)))
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    Result=SpmReady(S);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    if(S->Quarantined || S->ReferenceFault)return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->ConnReferences==MAXLONG)return SpmUnlock(S,STATUS_INSUFFICIENT_RESOURCES);
    MTK_CONN_POWER_INTERFACE Interface={
        {sizeof(Interface),MTK_CONN_POWER_INTERFACE_VERSION,S,SpmConnReference,SpmConnDereference},
        SpmConnAcquire,SpmConnRead,SpmConnWrite,SpmConnRelease
    };
    SpmConnHold(S);
    *Out=Interface;
    return SpmUnlock(S,STATUS_SUCCESS);
}
NTSTATUS MtkSpmGetConnPowerV2(MTK_SPM_PROVIDER *S,MTK_CONN_POWER_INTERFACE_V2 *Out) {
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SpmRange(Out,sizeof(*Out)) || SpmOverlap(S,sizeof(*S),Out,sizeof(*Out)))
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    Result=SpmReady(S);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    if(S->Quarantined || S->ReferenceFault)return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->ConnReferences==MAXLONG)return SpmUnlock(S,STATUS_INSUFFICIENT_RESOURCES);
    MTK_CONN_POWER_INTERFACE_V2 Interface={
        {
            {sizeof(Interface),MTK_CONN_POWER_DIRECT_VERSION,S,SpmConnReference,SpmConnDereference},
            SpmConnAcquireV2,SpmConnReadV2,SpmConnWriteV2,SpmConnRelease
        },
        S->ConnMdDirectBase
    };
    SpmConnHold(S);
    *Out=Interface;
    return SpmUnlock(S,STATUS_SUCCESS);
}

/* The exclusive MFG power lease. Acquire/Release only account; Enter owns the
   provider mutex across the client's complete serialized hardware operation,
   so CONN lease operations and the MFG sequence never interleave inside one
   register read-modify-write. The provider itself writes nothing here: the
   client owns the stock MFG sequencing and its authorization proofs. An
   out-of-contract access poisons only this lease; the CONN lease and its
   masked fields stay available to their own client. */
static int SpmMfgEntered(MTK_SPM_PROVIDER *S,ULONGLONG Token) {
    return SpmRange(S,sizeof(*S)) && !((uintptr_t)S&7u) && S->Signature==SPM_SIGNATURE &&
        Token && S->MfgToken==Token && !S->MfgQuarantined && !S->CamEntered && !S->VcodecEntered &&
        S->AccessThread==KeGetCurrentThread() && SpmReady(S)==STATUS_SUCCESS;
}
static NTSTATUS NTAPI SpmMfgAcquire(PVOID Context,PULONGLONG Token) {
    MTK_SPM_PROVIDER *S=Context;
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SpmRange(Token,sizeof(*Token)) || SpmOverlap(S,sizeof(*S),Token,sizeof(*Token)))
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    Result=SpmReady(S);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    if(S->MfgReferences<=0 || S->Quarantined || S->ReferenceFault || S->MfgQuarantined)
        return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->MfgToken)return SpmUnlock(S,STATUS_DEVICE_BUSY);
    if(S->MfgGeneration==UINT64_MAX)return SpmUnlock(S,STATUS_INSUFFICIENT_RESOURCES);
    S->MfgToken=++S->MfgGeneration;
    S->Lifetime.Reference(S->Lifetime.Context);
    *Token=S->MfgToken;
    return SpmUnlock(S,STATUS_SUCCESS);
}
static NTSTATUS NTAPI SpmMfgEnter(PVOID Context,ULONGLONG Token) {
    MTK_SPM_PROVIDER *S=Context;
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    Result=SpmReady(S);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    if(!Token || S->MfgToken!=Token)return SpmUnlock(S,STATUS_ACCESS_DENIED);
    if(S->MfgQuarantined || S->Quarantined || S->ReferenceFault)return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->AccessThread)return SpmUnlock(S,STATUS_DEVICE_BUSY);
    S->AccessThread=KeGetCurrentThread();return STATUS_SUCCESS; /* mutex spans the whole hardware operation */
}
static NTSTATUS NTAPI SpmMfgRead32(PVOID Context,ULONGLONG Token,MTK_MFG_POWER_REGION Region,ULONG Offset,PULONG Value) {
    MTK_SPM_PROVIDER *S=Context;
    if(!SpmMfgEntered(S,Token) || (ULONG)Region>=MTK_MFG_POWER_REGIONS || Offset>4092 || (Offset&3) ||
       !SpmRange(Value,sizeof(*Value)) || SpmOverlap(S,sizeof(*S),Value,sizeof(*Value))) {
        if(SpmRange(S,sizeof(*S)) && !((uintptr_t)S&7u) && S->Signature==SPM_SIGNATURE)S->MfgQuarantined=1;
        return STATUS_ACCESS_DENIED;
    }
    *Value=READ_REGISTER_ULONG((volatile ULONG *)((UCHAR *)S->Mappings[Region]+Offset));
    return STATUS_SUCCESS;
}
static NTSTATUS NTAPI SpmMfgWrite32(PVOID Context,ULONGLONG Token,MTK_MFG_POWER_REGION Region,ULONG Offset,ULONG Value) {
    MTK_SPM_PROVIDER *S=Context;
    if(!SpmMfgEntered(S,Token) || (ULONG)Region>=MTK_MFG_POWER_REGIONS || Offset>4092 || (Offset&3)) {
        if(SpmRange(S,sizeof(*S)) && !((uintptr_t)S&7u) && S->Signature==SPM_SIGNATURE)S->MfgQuarantined=1;
        return STATUS_ACCESS_DENIED;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)((UCHAR *)S->Mappings[Region]+Offset),Value);
    return STATUS_SUCCESS;
}
/* Exact bidirectional MALI_RESULT mapping; the client recovers the original
   PRM client result from the status. */
static NTSTATUS SpmPmicStatus(MALI_RESULT Result) {
    switch(Result) {
    case MaliOk:return STATUS_SUCCESS;
    case MaliInvalid:return STATUS_INVALID_PARAMETER;
    case MaliUnsupported:return STATUS_NOT_SUPPORTED;
    case MaliBusy:return STATUS_DEVICE_BUSY;
    case MaliTimeout:return STATUS_IO_TIMEOUT;
    case MaliFault:return STATUS_DEVICE_HARDWARE_ERROR;
    default:return STATUS_DEVICE_NOT_READY; /* MaliOffline */
    }
}
static NTSTATUS NTAPI SpmMfgPmicRead16(PVOID Context,ULONGLONG Token,ULONG Address,PUSHORT Value) {
    MTK_SPM_PROVIDER *S=Context;
    if(!SpmMfgEntered(S,Token) ||
       !SpmRange(Value,sizeof(*Value)) || SpmOverlap(S,sizeof(*S),Value,sizeof(*Value))) {
        if(SpmRange(S,sizeof(*S)) && !((uintptr_t)S&7u) && S->Signature==SPM_SIGNATURE)S->MfgQuarantined=1;
        return STATUS_ACCESS_DENIED;
    }
    NTSTATUS Status=SpmExact(KeWaitForSingleObject(&S->PmicMutex,Executive,KernelMode,FALSE,0));
    if(Status!=STATUS_SUCCESS)return Status;
    MTK_PMIC_REQUEST Request={.Operation=MtkPmicRead16,.Data.Read={Address,Value}};
    Status=SpmPmicStatus(MtkPmicServiceExecute(&Request));
    KeReleaseMutex(&S->PmicMutex,FALSE);
    return Status;
}
static NTSTATUS NTAPI SpmMfgPmicWrite16(PVOID Context,ULONGLONG Token,ULONG Address,USHORT Value) {
    MTK_SPM_PROVIDER *S=Context;
    if(!SpmMfgEntered(S,Token)) {
        if(SpmRange(S,sizeof(*S)) && !((uintptr_t)S&7u) && S->Signature==SPM_SIGNATURE)S->MfgQuarantined=1;
        return STATUS_ACCESS_DENIED;
    }
    NTSTATUS Status=SpmExact(KeWaitForSingleObject(&S->PmicMutex,Executive,KernelMode,FALSE,0));
    if(Status!=STATUS_SUCCESS)return Status;
    MTK_PMIC_REQUEST Request={.Operation=MtkPmicWrite16,.Data.Write={Address,Value}};
    Status=SpmPmicStatus(MtkPmicServiceExecute(&Request));
    KeReleaseMutex(&S->PmicMutex,FALSE);
    return Status;
}
static VOID NTAPI SpmMfgLeave(PVOID Context,ULONGLONG Token,BOOLEAN Quarantine) {
    MTK_SPM_PROVIDER *S=Context;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !SpmRange(S,sizeof(*S)) || ((uintptr_t)S&7u) ||
       S->Signature!=SPM_SIGNATURE || !Token || S->MfgToken!=Token ||
       S->AccessThread!=KeGetCurrentThread() || S->CamEntered || S->VcodecEntered) {
        if(SpmRange(S,sizeof(*S)) && !((uintptr_t)S&7u) && S->Signature==SPM_SIGNATURE)S->MfgQuarantined=1;
        return; /* Never release another thread's or another lease's mutex. */
    }
    if(Quarantine)S->MfgQuarantined=1;
    S->AccessThread=0;KeReleaseMutex(&S->Mutex,FALSE);
}
static NTSTATUS NTAPI SpmMfgRelease(PVOID Context,ULONGLONG Token) {
    MTK_SPM_PROVIDER *S=Context;
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!Token || S->MfgToken!=Token)return SpmUnlock(S,STATUS_ACCESS_DENIED);
    /* A poisoned lease retains the token: the hardware journal is uncertain
       and only a provider restart may hand the regions to a new owner. */
    if(S->MfgQuarantined)return SpmUnlock(S,STATUS_DEVICE_BUSY);
    MTK_SPM_LIFETIME Life=S->Lifetime;
    S->MfgToken=0;
    SpmUnlock(S,STATUS_SUCCESS);
    Life.Dereference(Life.Context);
    return STATUS_SUCCESS;
}
static void SpmMfgHold(MTK_SPM_PROVIDER *S) {
    ++S->MfgReferences;
    S->Lifetime.Reference(S->Lifetime.Context);
}
static VOID NTAPI SpmMfgReference(PVOID Context) {
    MTK_SPM_PROVIDER *S=Context;
    if(SpmLock(S)!=STATUS_SUCCESS)return;
    if(S->MfgReferences>0 && S->MfgReferences<MAXLONG)SpmMfgHold(S);
    else S->ReferenceFault=1;
    SpmUnlock(S,STATUS_SUCCESS);
}
static VOID NTAPI SpmMfgDereference(PVOID Context) {
    MTK_SPM_PROVIDER *S=Context;
    if(SpmLock(S)!=STATUS_SUCCESS)return;
    if(S->MfgReferences<=0) {
        S->ReferenceFault=1;
        SpmUnlock(S,STATUS_DRIVER_INTERNAL_ERROR);
        return;
    }
    --S->MfgReferences;
    MTK_SPM_LIFETIME Life=S->Lifetime;
    SpmUnlock(S,STATUS_SUCCESS);
    Life.Dereference(Life.Context);
}
/* mt6789.dts selects mediatek,mt6853-fhctl at 0x1000ce00, MFGPLL
   hopper 6. clk-fhctl-pll.c OFFSET_6853_TOP maps both shared slopes.
   DATA_6853_TOP supplies the same slope pair for every PLL in the block. */
#define SPM_FHCTL_HP_EN        0xE00u
#define SPM_FHCTL_CLK_CON      0xE08u
#define SPM_FHCTL_RST_CON      0xE0Cu
#define SPM_FHCTL_SLOPE0       0xE10u
#define SPM_FHCTL_SLOPE1       0xE14u
#define SPM_FHCTL_SLOPE_VALUE  0x06003c97u
#define SPM_FHCTL_MFG_CFG      0xEB4u
#define SPM_FHCTL_MFG_DDS      0xEBCu
#define SPM_FHCTL_MFG_DVFS     0xEC0u
#define SPM_FHCTL_MFG_MON      0xEC4u
#define SPM_MFGPLL_CON0        0x268u
#define SPM_MFGPLL_CON1        0x26cu
#define SPM_MFGPLL_CON3        0x274u
#define SPM_FHCTL_DDS_MASK     0x3fffffu
#define SPM_FHCTL_TGL_ORG      0x80000000u
#define SPM_FHCTL_DVFS_TRI     0x80000000u
#define SPM_FHCTL_PCWCHG       0x80000000u
#define SPM_FHCTL_SFSTRX_EN    0x00000004u
#define SPM_FHCTL_FHCTLX_EN    0x00000001u
#define SPM_MFG_HOPPER_MFGPLL  6u

/* clk-fhctl-ap.c ap_hopping_v1: DDS synced to CON1's PCW, the DVFS stopper
   and hopping control enabled in CFG, the hopper taken in HP_EN, the new
   PCW with the DVFS trigger, MON polled until it reads it (1 ms), CON1
   written back, the hopper released. No relock, no mux or post-divider
   change. Runs between Enter and Leave on the entering thread, under the
   provider mutex the Enter is holding. */
static NTSTATUS NTAPI SpmMfgPllHop(PVOID Context,ULONGLONG Token,ULONG Pcw) {
    MTK_SPM_PROVIDER *S=Context;
    NTSTATUS Result=SpmLock(S);
    if(Result!=STATUS_SUCCESS)return Result;
    if(!SpmMfgEntered(S,Token) || Pcw>SPM_FHCTL_DDS_MASK ||
       !S->Mappings[MtkMfgPowerApmixed])
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    volatile ULONG *Apmixed=(volatile ULONG *)((UCHAR *)S->Mappings[MtkMfgPowerApmixed]);
    ULONG Con0=READ_REGISTER_ULONG(Apmixed+SPM_MFGPLL_CON0/4);
    ULONG Con3=READ_REGISTER_ULONG(Apmixed+SPM_MFGPLL_CON3/4);
    /* Powered, enabled and not isolated: an out-of-contract hop is refused
       before anything moves. */
    if(!(Con0&1u) || !(Con3&1u) || (Con3&2u))
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    ULONG64 VcoKhz=(26000ULL*Pcw)>>14;
    if(VcoKhz<1500000ull || VcoKhz>3800000ull)
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    const ULONG MfgBit=1u<<SPM_MFG_HOPPER_MFGPLL;
    volatile ULONG *HpEn=Apmixed+SPM_FHCTL_HP_EN/4;
    volatile ULONG *Cfg=Apmixed+SPM_FHCTL_MFG_CFG/4;
    /* Linux initializes CLK_CON and releases RST_CON before the first hop.
       These registers are shared with MCUPM. Never reset a live controller. */
    if(!(READ_REGISTER_ULONG(Apmixed+SPM_FHCTL_CLK_CON/4)&MfgBit) ||
       !(READ_REGISTER_ULONG(Apmixed+SPM_FHCTL_RST_CON/4)&MfgBit))
        return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    if(READ_REGISTER_ULONG(HpEn)&MfgBit)return SpmUnlock(S,STATUS_DEVICE_BUSY);
    /* 1. sync CON1's PCW into the FHCTL DDS. */
    WRITE_REGISTER_ULONG(Apmixed+SPM_FHCTL_MFG_DDS/4,
        (READ_REGISTER_ULONG(Apmixed+SPM_MFGPLL_CON1/4)&SPM_FHCTL_DDS_MASK)|SPM_FHCTL_TGL_ORG);
    /* 2. enable the DVFS stopper and hopping control on this hopper. */
    WRITE_REGISTER_ULONG(Cfg,READ_REGISTER_ULONG(Cfg)|SPM_FHCTL_SFSTRX_EN|SPM_FHCTL_FHCTLX_EN);
    /* __hopping_hw_flow_v1 programs both slopes before handing over. */
    WRITE_REGISTER_ULONG(Apmixed+SPM_FHCTL_SLOPE0/4,SPM_FHCTL_SLOPE_VALUE);
    WRITE_REGISTER_ULONG(Apmixed+SPM_FHCTL_SLOPE1/4,SPM_FHCTL_SLOPE_VALUE);
    /* 3. switch MFGPLL to hopping control. */
    WRITE_REGISTER_ULONG(HpEn,READ_REGISTER_ULONG(HpEn)|MfgBit);
    /* 4. the target PCW with the DVFS trigger. */
    WRITE_REGISTER_ULONG(Apmixed+SPM_FHCTL_MFG_DVFS/4,Pcw|SPM_FHCTL_DVFS_TRI);
    /* 4.1 the DDS monitor reads the target within 1 ms. */
    ULONG Mon;
    for(ULONG Us=0;;Us+=10) {
        Mon=READ_REGISTER_ULONG(Apmixed+SPM_FHCTL_MFG_MON/4)&SPM_FHCTL_DDS_MASK;
        if(Mon==Pcw || Us>=1000)break;
        KeStallExecutionProcessor(10);
    }
    NTSTATUS Status=Mon==Pcw?STATUS_SUCCESS:STATUS_IO_TIMEOUT;
    /* 5. Copy back the attained rate only within the requested transition.
       A stuck or unreadable monitor must never program a zero or overshoot. */
    ULONG Con1=READ_REGISTER_ULONG(Apmixed+SPM_MFGPLL_CON1/4);
    ULONG Previous=Con1&SPM_FHCTL_DDS_MASK;
    if((Previous<=Mon && Mon<=Pcw) || (Pcw<=Mon && Mon<=Previous))
        WRITE_REGISTER_ULONG(Apmixed+SPM_MFGPLL_CON1/4,(Con1&~SPM_FHCTL_DDS_MASK)|Mon|SPM_FHCTL_PCWCHG);
    /* 6. back to APMIXEDSYS control. */
    WRITE_REGISTER_ULONG(HpEn,READ_REGISTER_ULONG(HpEn)&~MfgBit);
    return SpmUnlock(S,Status);
}

NTSTATUS MtkSpmGetMfgPower(MTK_SPM_PROVIDER *S,MTK_MFG_POWER_INTERFACE *Out,ULONG Size,BOOLEAN WithHop) {
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    const ULONG Needed=WithHop?sizeof(MTK_MFG_POWER_INTERFACE_V2):sizeof(*Out);
    if(Size<Needed || !SpmRange(Out,Needed) || SpmOverlap(S,sizeof(*S),Out,Needed))
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    Result=SpmReady(S);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    if(S->Quarantined || S->ReferenceFault || S->MfgQuarantined)return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->MfgReferences==MAXLONG)return SpmUnlock(S,STATUS_INSUFFICIENT_RESOURCES);
    MTK_MFG_POWER_INTERFACE Interface={
        {sizeof(Interface),MTK_MFG_POWER_INTERFACE_VERSION,S,SpmMfgReference,SpmMfgDereference},
        SpmMfgAcquire,SpmMfgEnter,SpmMfgRead32,SpmMfgWrite32,
        SpmMfgPmicRead16,SpmMfgPmicWrite16,SpmMfgLeave,SpmMfgRelease
    };
    SpmMfgHold(S);
    *Out=Interface;
    if(WithHop) {
        MTK_MFG_POWER_INTERFACE_V2 *V2=(MTK_MFG_POWER_INTERFACE_V2 *)Out;
        V2->V1.Header.Size=sizeof(*V2);
        V2->V1.Header.Version=MTK_MFG_POWER_INTERFACE_VERSION_2;
        V2->MfgPllHop=SpmMfgPllHop;
    }
    return SpmUnlock(S,STATUS_SUCCESS);
}

/* The exclusive CAM power and camera clock lease. The bracket is the same
   provider gate as MFG, so CONN, MFG and CAM hardware operations never
   interleave. Unlike MFG the provider checks every access against the camera
   policy below before any MMIO; a refused access performs no register write,
   poisons only this lease and leaves CONN and MFG available. */
#define SPM_CAM_PWR_CON 0x35cU
#define SPM_CAM_PWR_CON_CLIENT 0x11fU /* RST_B, ISO, ON, ON_2ND, CLK_DIS, SRAM_PDN */
#define SPM_CAM_PWR_CON_ACK (1U<<12)  /* SRAM_PDN_ACK, read-only */
#define SPM_CAM_RAWA_PWR_CON 0x360U
#define SPM_CAM_RAWB_PWR_CON 0x364U
#define SPM_CAM_PARENT_STATUS 0x16cU
#define SPM_CAM_PARENT_STATUS_2ND 0x170U
#define SPM_CAM_PARENT_STATUS_MASK (1U<<23)
static const struct {ULONG Offset,Mask;} SpmCamTopFields[]={
    {0x34,0x008f0000},{0x38,0x008f0000}, /* CFG_2: CAM_SEL [19:16], pdn 23 */
    {0x54,0x87000000},{0x58,0x87000000}, /* CFG_4: CAMTG [26:24], pdn 31 */
    {0x64,0x00878787},{0x68,0x00878787}, /* CFG_5: CAMTG2..4, pdn 7/15/23 */
    {0xb4,0x87870000},{0xb8,0x87870000}, /* CFG_10: SENINF, SENINF1 */
    {0xc4,0x00008787},{0xc8,0x00008787}, /* CFG_11: SENINF2, SENINF3 */
    {0x04,0x00780400},                   /* UPDATE: CAM 10, CAMTG..CAMTG4 19..22 */
    {0x08,0x00007800}                    /* UPDATE1: SENINF..SENINF3 11..14 */
};
static int SpmCamReadAllowed(MTK_CAM_POWER_REGION Region,ULONG Offset) {
    static const ULONG Spm[]={0x000,0x16c,0x170,0x354,0x35c,0x360,0x364};
    static const ULONG Infra[]={0x2d0,0x2ec};
    static const ULONG Top[]={0x004,0x008,0x030,0x050,0x060,0x0b0,0x0c0};
    const ULONG *List;ULONG Count;
    if(Region==MtkCamPowerSpm){List=Spm;Count=sizeof(Spm)/sizeof(Spm[0]);}
    else if(Region==MtkCamPowerInfra){List=Infra;Count=sizeof(Infra)/sizeof(Infra[0]);}
    else if(Region==MtkCamPowerTopckgen){List=Top;Count=sizeof(Top)/sizeof(Top[0]);}
    else return 0;
    for(ULONG I=0;I<Count;I++)if(List[I]==Offset)return 1;
    return 0;
}
static volatile ULONG *SpmCamRegister(MTK_SPM_PROVIDER *S,MTK_CAM_POWER_REGION Region,ULONG Offset) {
    return (volatile ULONG *)((UCHAR *)S->Mappings[Region]+Offset);
}
static int SpmCamEntered(MTK_SPM_PROVIDER *S,ULONGLONG Token) {
    return SpmRange(S,sizeof(*S)) && !((uintptr_t)S&7u) && S->Signature==SPM_SIGNATURE &&
        Token && S->CamToken==Token && !S->CamQuarantined && S->CamEntered &&
        S->AccessThread==KeGetCurrentThread() && SpmReady(S)==STATUS_SUCCESS;
}
static NTSTATUS SpmCamDeny(MTK_SPM_PROVIDER *S) {
    if(SpmRange(S,sizeof(*S)) && !((uintptr_t)S&7u) && S->Signature==SPM_SIGNATURE)S->CamQuarantined=1;
    return STATUS_ACCESS_DENIED;
}
static NTSTATUS NTAPI SpmCamAcquire(PVOID Context,PULONGLONG Token) {
    MTK_SPM_PROVIDER *S=Context;
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SpmRange(Token,sizeof(*Token)) || SpmOverlap(S,sizeof(*S),Token,sizeof(*Token)))
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    Result=SpmReady(S);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    if(S->CamReferences<=0 || S->Quarantined || S->ReferenceFault || S->CamQuarantined)
        return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->CamToken)return SpmUnlock(S,STATUS_DEVICE_BUSY);
    if(S->CamGeneration==UINT64_MAX)return SpmUnlock(S,STATUS_INSUFFICIENT_RESOURCES);
    S->CamToken=++S->CamGeneration;
    S->Lifetime.Reference(S->Lifetime.Context);
    *Token=S->CamToken;
    return SpmUnlock(S,STATUS_SUCCESS);
}
static NTSTATUS NTAPI SpmCamEnter(PVOID Context,ULONGLONG Token) {
    MTK_SPM_PROVIDER *S=Context;
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    Result=SpmReady(S);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    if(!Token || S->CamToken!=Token)return SpmUnlock(S,STATUS_ACCESS_DENIED);
    if(S->CamQuarantined || S->Quarantined || S->ReferenceFault)return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->AccessThread)return SpmUnlock(S,STATUS_DEVICE_BUSY);
    S->AccessThread=KeGetCurrentThread();S->CamEntered=1;
    return STATUS_SUCCESS; /* mutex spans the whole hardware operation */
}
static NTSTATUS NTAPI SpmCamRead32(PVOID Context,ULONGLONG Token,MTK_CAM_POWER_REGION Region,ULONG Offset,PULONG Value) {
    MTK_SPM_PROVIDER *S=Context;
    if(!SpmCamEntered(S,Token) || (ULONG)Region>=MTK_CAM_POWER_REGIONS || !SpmCamReadAllowed(Region,Offset) ||
       !SpmRange(Value,sizeof(*Value)) || SpmOverlap(S,sizeof(*S),Value,sizeof(*Value)))
        return SpmCamDeny(S);
    *Value=READ_REGISTER_ULONG(SpmCamRegister(S,Region,Offset));
    return STATUS_SUCCESS;
}
static NTSTATUS NTAPI SpmCamWrite32(PVOID Context,ULONGLONG Token,MTK_CAM_POWER_REGION Region,ULONG Offset,ULONG Value) {
    MTK_SPM_PROVIDER *S=Context;
    if(!SpmCamEntered(S,Token) || (ULONG)Region>=MTK_CAM_POWER_REGIONS)return SpmCamDeny(S);
    if(Region==MtkCamPowerSpm && Offset==0) {
        /* The shared register-control key: only bit 0 may be set. */
        NTSTATUS Result=SpmConnEnableSpmClock(S,Value);
        return Result==STATUS_ACCESS_DENIED?SpmCamDeny(S):Result;
    }
    if(Region==MtkCamPowerSpm && Offset==SPM_CAM_PWR_CON) {
        volatile ULONG *Register=SpmCamRegister(S,Region,Offset);
        ULONG Live=READ_REGISTER_ULONG(Register);
        if(Live==MAXULONG)return STATUS_DEVICE_HARDWARE_ERROR;
        if((Value^Live)&~(SPM_CAM_PWR_CON_CLIENT|SPM_CAM_PWR_CON_ACK))return SpmCamDeny(S);
        WRITE_REGISTER_ULONG(Register,(Value&~SPM_CAM_PWR_CON_ACK)|(Live&SPM_CAM_PWR_CON_ACK));
        return STATUS_SUCCESS;
    }
    if(Region==MtkCamPowerInfra && (Offset==0x2d4 || Offset==0x2d8)) {
        if(!Value || (Value&~0xfU))return SpmCamDeny(S);
        WRITE_REGISTER_ULONG(SpmCamRegister(S,Region,Offset),Value);
        return STATUS_SUCCESS;
    }
    if(Region==MtkCamPowerTopckgen) {
        for(ULONG I=0;I<sizeof(SpmCamTopFields)/sizeof(SpmCamTopFields[0]);I++) {
            if(SpmCamTopFields[I].Offset!=Offset)continue;
            if(!Value || (Value&~SpmCamTopFields[I].Mask))return SpmCamDeny(S);
            WRITE_REGISTER_ULONG(SpmCamRegister(S,Region,Offset),Value);
            return STATUS_SUCCESS;
        }
    }
    return SpmCamDeny(S);
}
static NTSTATUS NTAPI SpmCamUpdateRawPowerCon(PVOID Context,ULONGLONG Token,
    MTK_CAM_RAW_DOMAIN Domain,ULONG ClearMask,ULONG SetMask) {
    MTK_SPM_PROVIDER *S=Context;
    ULONG Offset,ParentStatus,ParentStatus2,Live,Updated;
    volatile ULONG *Register;
    if(!SpmCamEntered(S,Token))return SpmCamDeny(S);
    if(Domain==MtkCamRawA)Offset=SPM_CAM_RAWA_PWR_CON;
    else if(Domain==MtkCamRawB)Offset=SPM_CAM_RAWB_PWR_CON;
    else return SpmCamDeny(S);
    if(!(ClearMask|SetMask) || ((ClearMask|SetMask)&~SPM_CAM_PWR_CON_CLIENT) ||
       (ClearMask&SetMask))return SpmCamDeny(S);
    ParentStatus=READ_REGISTER_ULONG(SpmCamRegister(S,MtkCamPowerSpm,SPM_CAM_PARENT_STATUS));
    ParentStatus2=READ_REGISTER_ULONG(SpmCamRegister(S,MtkCamPowerSpm,SPM_CAM_PARENT_STATUS_2ND));
    if(ParentStatus==MAXULONG || ParentStatus2==MAXULONG)return STATUS_DEVICE_HARDWARE_ERROR;
    if((ParentStatus&SPM_CAM_PARENT_STATUS_MASK)!=SPM_CAM_PARENT_STATUS_MASK ||
       (ParentStatus2&SPM_CAM_PARENT_STATUS_MASK)!=SPM_CAM_PARENT_STATUS_MASK)
        return STATUS_DEVICE_NOT_READY;
    Register=SpmCamRegister(S,MtkCamPowerSpm,Offset);
    Live=READ_REGISTER_ULONG(Register);
    if(Live==MAXULONG)return STATUS_DEVICE_HARDWARE_ERROR;
    Updated=(Live&~ClearMask)|SetMask;
    WRITE_REGISTER_ULONG(Register,Updated);
    return STATUS_SUCCESS;
}
static VOID NTAPI SpmCamLeave(PVOID Context,ULONGLONG Token,BOOLEAN Quarantine) {
    MTK_SPM_PROVIDER *S=Context;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !SpmRange(S,sizeof(*S)) || ((uintptr_t)S&7u) ||
       S->Signature!=SPM_SIGNATURE || !Token || S->CamToken!=Token || !S->CamEntered ||
       S->AccessThread!=KeGetCurrentThread()) {
        (void)SpmCamDeny(S);
        return; /* Never release another thread's or another lease's mutex. */
    }
    if(Quarantine)S->CamQuarantined=1;
    S->CamEntered=0;S->AccessThread=0;KeReleaseMutex(&S->Mutex,FALSE);
}
static NTSTATUS NTAPI SpmCamRelease(PVOID Context,ULONGLONG Token) {
    MTK_SPM_PROVIDER *S=Context;
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!Token || S->CamToken!=Token)return SpmUnlock(S,STATUS_ACCESS_DENIED);
    /* An entered bracket keeps the gate; a poisoned lease retains the token
       because the hardware journal is uncertain until the provider restarts. */
    if(S->CamEntered || S->CamQuarantined)return SpmUnlock(S,STATUS_DEVICE_BUSY);
    MTK_SPM_LIFETIME Life=S->Lifetime;
    S->CamToken=0;
    SpmUnlock(S,STATUS_SUCCESS);
    Life.Dereference(Life.Context);
    return STATUS_SUCCESS;
}
static void SpmCamHold(MTK_SPM_PROVIDER *S) {
    ++S->CamReferences;
    S->Lifetime.Reference(S->Lifetime.Context);
}
static VOID NTAPI SpmCamReference(PVOID Context) {
    MTK_SPM_PROVIDER *S=Context;
    if(SpmLock(S)!=STATUS_SUCCESS)return;
    if(S->CamReferences>0 && S->CamReferences<MAXLONG)SpmCamHold(S);
    else S->ReferenceFault=1;
    SpmUnlock(S,STATUS_SUCCESS);
}
static VOID NTAPI SpmCamDereference(PVOID Context) {
    MTK_SPM_PROVIDER *S=Context;
    if(SpmLock(S)!=STATUS_SUCCESS)return;
    if(S->CamReferences<=0) {
        S->ReferenceFault=1;
        SpmUnlock(S,STATUS_DRIVER_INTERNAL_ERROR);
        return;
    }
    --S->CamReferences;
    MTK_SPM_LIFETIME Life=S->Lifetime;
    SpmUnlock(S,STATUS_SUCCESS);
    Life.Dereference(Life.Context);
}
NTSTATUS MtkSpmGetCamPower(MTK_SPM_PROVIDER *S,MTK_CAM_POWER_INTERFACE *Out) {
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SpmRange(Out,sizeof(*Out)) || SpmOverlap(S,sizeof(*S),Out,sizeof(*Out)))
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    Result=SpmReady(S);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    if(S->Quarantined || S->ReferenceFault || S->CamQuarantined)return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->CamReferences==MAXLONG)return SpmUnlock(S,STATUS_INSUFFICIENT_RESOURCES);
    MTK_CAM_POWER_INTERFACE Interface={
        {sizeof(Interface),MTK_CAM_POWER_INTERFACE_VERSION,S,SpmCamReference,SpmCamDereference},
        SpmCamAcquire,SpmCamEnter,SpmCamRead32,SpmCamWrite32,SpmCamLeave,SpmCamRelease
    };
    SpmCamHold(S);
    *Out=Interface;
    return SpmUnlock(S,STATUS_SUCCESS);
}

NTSTATUS MtkSpmGetCamPowerV2(MTK_SPM_PROVIDER *S,MTK_CAM_POWER_INTERFACE_V2 *Out) {
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SpmRange(Out,sizeof(*Out)) || SpmOverlap(S,sizeof(*S),Out,sizeof(*Out)))
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    Result=SpmReady(S);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    if(S->Quarantined || S->ReferenceFault || S->CamQuarantined)return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->CamReferences==MAXLONG)return SpmUnlock(S,STATUS_INSUFFICIENT_RESOURCES);
    MTK_CAM_POWER_INTERFACE_V2 Interface={
        {sizeof(Interface),MTK_CAM_POWER_INTERFACE_VERSION_2,S,SpmCamReference,SpmCamDereference},
        SpmCamAcquire,SpmCamEnter,SpmCamRead32,SpmCamWrite32,SpmCamLeave,SpmCamRelease,
        SpmCamUpdateRawPowerCon
    };
    SpmCamHold(S);
    *Out=Interface;
    return SpmUnlock(S,STATUS_SUCCESS);
}

/* IFRAO clock IDs 2 and 17 are gated by bits 8 and 27 in INFRA_AO +0x90.
   The aliases at +0x80/+0x84 set/clear only those gated-when-1 bits. */
#define SPM_VCODEC_GCE_GATE_MASK ((1u<<8)|(1u<<27))
#define SPM_VCODEC_GCE_SET_ALIAS 0x80u
#define SPM_VCODEC_GCE_CLEAR_ALIAS 0x84u
/* VDEC and VENC share one power lease with independent lifetime and revocation. */
static volatile ULONG *SpmVcodecRegister(MTK_SPM_PROVIDER *S,MTK_VCODEC_POWER_REGION Region,ULONG Offset) {
    return (volatile ULONG *)((UCHAR *)S->Mappings[Region]+Offset);
}
static int SpmVcodecEntered(MTK_SPM_PROVIDER *S,ULONGLONG Token) {
    return SpmRange(S,sizeof(*S)) && !((uintptr_t)S&7u) && S->Signature==SPM_SIGNATURE &&
        Token && S->VcodecToken==Token && !S->VcodecQuarantined && S->VcodecEntered &&
        S->AccessThread==KeGetCurrentThread() && SpmReady(S)==STATUS_SUCCESS;
}
static NTSTATUS SpmVcodecDeny(MTK_SPM_PROVIDER *S) {
    if(SpmRange(S,sizeof(*S)) && !((uintptr_t)S&7u) && S->Signature==SPM_SIGNATURE)S->VcodecQuarantined=1;
    return STATUS_ACCESS_DENIED;
}
static NTSTATUS NTAPI SpmVcodecAcquire(PVOID Context,PULONGLONG Token) {
    MTK_SPM_PROVIDER *S=Context;
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SpmRange(Token,sizeof(*Token)) || SpmOverlap(S,sizeof(*S),Token,sizeof(*Token)))
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    Result=SpmReady(S);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    if(S->VcodecReferences<=0 || S->Quarantined || S->ReferenceFault || S->VcodecQuarantined)
        return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->VcodecToken)return SpmUnlock(S,STATUS_DEVICE_BUSY);
    if(S->VcodecGeneration==UINT64_MAX)return SpmUnlock(S,STATUS_INSUFFICIENT_RESOURCES);
    S->VcodecToken=++S->VcodecGeneration;
    S->Lifetime.Reference(S->Lifetime.Context);
    *Token=S->VcodecToken;
    return SpmUnlock(S,STATUS_SUCCESS);
}
static NTSTATUS NTAPI SpmVcodecEnter(PVOID Context,ULONGLONG Token) {
    MTK_SPM_PROVIDER *S=Context;
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    Result=SpmReady(S);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    if(!Token || S->VcodecToken!=Token)return SpmUnlock(S,STATUS_ACCESS_DENIED);
    if(S->VcodecQuarantined || S->Quarantined || S->ReferenceFault)return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->AccessThread)return SpmUnlock(S,STATUS_DEVICE_BUSY);
    S->AccessThread=KeGetCurrentThread();S->VcodecEntered=1;
    return STATUS_SUCCESS; /* mutex spans the whole hardware operation */
}
static NTSTATUS NTAPI SpmVcodecRead32(PVOID Context,ULONGLONG Token,MTK_VCODEC_POWER_REGION Region,ULONG Offset,PULONG Value) {
    MTK_SPM_PROVIDER *S=Context;
    int Allowed=(Region==MtkVcodecPowerSpm && (Offset==0 || Offset==0x16c || Offset==0x170 ||
                    Offset==0x340 || Offset==0x348 || Offset==0x354)) ||
        (Region==MtkVcodecPowerInfra && (Offset==0x2d0 || Offset==0x2ec)) ||
        (Region==MtkVcodecPowerTopckgen && Offset==0xf0);
    if(!SpmVcodecEntered(S,Token) || !Allowed || !SpmRange(Value,sizeof(*Value)) ||
       SpmOverlap(S,sizeof(*S),Value,sizeof(*Value)))return SpmVcodecDeny(S);
    *Value=READ_REGISTER_ULONG(SpmVcodecRegister(S,Region,Offset));
    return *Value==MAXULONG?STATUS_DEVICE_HARDWARE_ERROR:STATUS_SUCCESS;
}
static NTSTATUS NTAPI SpmVcodecClockRead32(PVOID Context,ULONGLONG Token,MTK_VCODEC_POWER_REGION Region,
                                         ULONG Offset,PULONG Value) {
    MTK_SPM_PROVIDER *S=Context;
    if(Region!=MtkVcodecPowerApmixed)
        return SpmVcodecRead32(Context,Token,Region,Offset,Value);
    if(!SpmVcodecEntered(S,Token) || !S->VcodecParent ||
       (Offset!=0x340 && Offset!=0x344 && Offset!=0x34c) ||
       !SpmRange(Value,sizeof(*Value)) || SpmOverlap(S,sizeof(*S),Value,sizeof(*Value)))
        return SpmVcodecDeny(S);
    *Value=READ_REGISTER_ULONG(SpmVcodecRegister(S,Region,Offset));
    return *Value==MAXULONG?STATUS_DEVICE_HARDWARE_ERROR:STATUS_SUCCESS;
}
/* The active display owns DISP. Never toggle its domain under scanout.
   The two status registers and power control must agree. */
static NTSTATUS NTAPI SpmVcodecParentGet(PVOID Context,ULONGLONG Token) {
    MTK_SPM_PROVIDER *S=Context;
    ULONG A,B,Power;
    if(!SpmVcodecEntered(S,Token))return SpmVcodecDeny(S);
    if(S->VcodecParent)return STATUS_DEVICE_BUSY;
    if(SpmVcodecRead32(S,Token,MtkVcodecPowerSpm,0x16c,&A)!=STATUS_SUCCESS ||
       SpmVcodecRead32(S,Token,MtkVcodecPowerSpm,0x170,&B)!=STATUS_SUCCESS ||
       SpmVcodecRead32(S,Token,MtkVcodecPowerSpm,0x354,&Power)!=STATUS_SUCCESS)
        return STATUS_DEVICE_HARDWARE_ERROR;
    if(!(A&B&(1u<<21)) || (Power&0x111fu)!=0xdu)return STATUS_DEVICE_NOT_READY;
    S->VcodecParent=1;
    return STATUS_SUCCESS;
}
static NTSTATUS NTAPI SpmVcodecParentPut(PVOID Context,ULONGLONG Token) {
    MTK_SPM_PROVIDER *S=Context;
    if(!SpmVcodecEntered(S,Token) || !S->VcodecParent)return SpmVcodecDeny(S);
    if(S->VcoreHeld || S->VcodecGceActive || S->VcodecGceSaved)return STATUS_DEVICE_BUSY;
    S->VcodecParent=0;
    return STATUS_SUCCESS;
}
static NTSTATUS SpmVcodecGceDenied(MTK_SPM_PROVIDER *S) {
    if(SpmRange(S,sizeof(*S)) && !((uintptr_t)S&7u) && S->Signature==SPM_SIGNATURE &&
       (InterlockedCompareExchange(&S->Closing,0,0) || InterlockedCompareExchange(&S->Removed,0,0)))
        return STATUS_DEVICE_REMOVED;
    return SpmVcodecDeny(S);
}
static NTSTATUS SpmVcodecGceReadState(MTK_SPM_PROVIDER *S,PULONG State) {
    ULONG Live=READ_REGISTER_ULONG(SpmVcodecRegister(S,MtkVcodecPowerInfra,0x90));
    if(Live==MAXULONG)return STATUS_DEVICE_HARDWARE_ERROR;
    *State=Live&SPM_VCODEC_GCE_GATE_MASK;
    return STATUS_SUCCESS;
}
static VOID SpmVcodecGceWrite(MTK_SPM_PROVIDER *S,ULONG Offset,ULONG Mask) {
    if(Mask)WRITE_REGISTER_ULONG(SpmVcodecRegister(S,MtkVcodecPowerInfra,Offset),Mask);
}
static NTSTATUS NTAPI SpmVcodecSetGceClocks(PVOID Context,ULONGLONG Token,BOOLEAN Enable) {
    MTK_SPM_PROVIDER *S=Context;
    if(!SpmVcodecEntered(S,Token))return SpmVcodecGceDenied(S);
    if(!S->VcodecParent)return SpmVcodecDeny(S);
    if(!S->VcodecGceActive && S->VcodecGceSaved) {
        S->VcodecQuarantined=1;
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    if(!Enable && !S->VcodecGceActive)return STATUS_SUCCESS;

    ULONG Live=0;
    NTSTATUS Status=SpmVcodecGceReadState(S,&Live);
    if(Status!=STATUS_SUCCESS) {
        if(S->VcodecGceActive)S->VcodecQuarantined=1;
        return Status;
    }
    if(Enable) {
        if(S->VcodecGceActive) {
            if(Live) {
                S->VcodecQuarantined=1;
                return STATUS_DEVICE_HARDWARE_ERROR;
            }
            return STATUS_SUCCESS;
        }
        ULONG Snapshot=Live,After=0;
        SpmVcodecGceWrite(S,SPM_VCODEC_GCE_CLEAR_ALIAS,Snapshot);
        if(SpmVcodecGceReadState(S,&After)!=STATUS_SUCCESS || After) {
            SpmVcodecGceWrite(S,SPM_VCODEC_GCE_SET_ALIAS,Snapshot);
            if(SpmVcodecGceReadState(S,&After)!=STATUS_SUCCESS || After!=Snapshot)
                S->VcodecQuarantined=1;
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        S->VcodecGceSaved=Snapshot;
        S->VcodecGceActive=1;
        return STATUS_SUCCESS;
    }

    ULONG Snapshot=S->VcodecGceSaved,After=0;
    if(Live&~Snapshot) {
        S->VcodecQuarantined=1;
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    SpmVcodecGceWrite(S,SPM_VCODEC_GCE_SET_ALIAS,Snapshot);
    if(SpmVcodecGceReadState(S,&After)!=STATUS_SUCCESS || After!=Snapshot) {
        SpmVcodecGceWrite(S,SPM_VCODEC_GCE_CLEAR_ALIAS,Snapshot);
        if(SpmVcodecGceReadState(S,&After)!=STATUS_SUCCESS || After)
            S->VcodecQuarantined=1;
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    S->VcodecGceSaved=0;
    S->VcodecGceActive=0;
    return STATUS_SUCCESS;
}

static volatile ULONG *SpmDvfsrcRegister(MTK_SPM_PROVIDER *S,ULONG Offset) {
    return (volatile ULONG *)((UCHAR *)S->Mappings[MTK_SPM_DVFSRC_REGION]+Offset);
}

static ULONG SpmVcoreSelector(ULONG Request) {
    return (Request&MTK_DVFSRC_VCORE_MASK)>>MTK_DVFSRC_VCORE_SHIFT;
}

/* Stock MT6789 uses the MT6873 LP4 OPP ordering. The one-hot register
   starts with the highest composite OPP; Vcore and DRAM vary independently. */
static BOOLEAN SpmVcoreReached(ULONG Register,ULONG Selector) {
    static const UCHAR Vcore[MTK_DVFSRC_OPP_COUNT]={
        0,1,2,3, 0,1,2,3, 0,1,2,3, 1,2,3, 1,2,3, 2,3, 3
    };
    ULONG Bit=0;
    if(!Register || (Register&(Register-1u)) || Register>=(1u<<MTK_DVFSRC_OPP_COUNT))
        return FALSE;
    for(;Register>1;Register>>=1)++Bit;
    return (BOOLEAN)(Vcore[MTK_DVFSRC_OPP_COUNT-1u-Bit]>=Selector);
}

static NTSTATUS SpmDvfsrcReady(MTK_SPM_PROVIDER *S) {
    ULONG Misc=READ_REGISTER_ULONG(SpmVcodecRegister(S,MtkVcodecPowerSpm,MTK_SPM_DVFS_MISC));
    ULONG Control=READ_REGISTER_ULONG(SpmDvfsrcRegister(S,MTK_DVFSRC_BASIC_CONTROL));
    if(Misc==MAXULONG || Control==MAXULONG)return STATUS_DEVICE_HARDWARE_ERROR;
    if((Misc&(MTK_SPM_DVFSRC_ENABLED|MTK_SPM_DVFS_FORCED))!=MTK_SPM_DVFSRC_ENABLED ||
       (Control&MTK_DVFSRC_FORCED))return STATUS_DEVICE_NOT_READY;
    return STATUS_SUCCESS;
}

static NTSTATUS SpmWaitVcore(MTK_SPM_PROVIDER *S,ULONG Selector) {
    /* Stock allows at least 1 us for request sampling and 1 ms to settle.
       A higher OPP from another voter can satisfy this floor. */
    KeStallExecutionProcessor(1);
    for(ULONG Attempt=0;Attempt<1000;Attempt++) {
        ULONG Target=READ_REGISTER_ULONG(SpmDvfsrcRegister(S,MTK_DVFSRC_TARGET));
        ULONG Level=READ_REGISTER_ULONG(SpmDvfsrcRegister(S,MTK_DVFSRC_LEVEL));
        if(Target==MAXULONG || Level==MAXULONG)return STATUS_DEVICE_HARDWARE_ERROR;
        if(!Target && SpmVcoreReached(Level,Selector)) {
            ULONG Request=READ_REGISTER_ULONG(SpmDvfsrcRegister(S,MTK_DVFSRC_SW_REQ));
            if(Request==MAXULONG || SpmVcoreSelector(Request)!=Selector)
                return STATUS_DEVICE_HARDWARE_ERROR;
            return SpmDvfsrcReady(S);
        }
        KeStallExecutionProcessor(1);
    }
    return STATUS_IO_TIMEOUT;
}

static VOID SpmWriteVcore(MTK_SPM_PROVIDER *S,ULONG Live,ULONG Selector) {
    WRITE_REGISTER_ULONG(SpmDvfsrcRegister(S,MTK_DVFSRC_SW_REQ),
        (Live&~MTK_DVFSRC_VCORE_MASK)|(Selector<<MTK_DVFSRC_VCORE_SHIFT));
}

/* An error after a posted write may still have changed the AP vote. Revert
   only a field we own, using the current value of all the other fields. */
static VOID SpmRollbackVcore(MTK_SPM_PROVIDER *S,ULONG Previous,ULONG Attempted) {
    ULONG Live=READ_REGISTER_ULONG(SpmDvfsrcRegister(S,MTK_DVFSRC_SW_REQ));
    if(Live!=MAXULONG && SpmVcoreSelector(Live)==Previous)return;
    if(Live!=MAXULONG && SpmVcoreSelector(Live)==Attempted && SpmDvfsrcReady(S)==STATUS_SUCCESS) {
        SpmWriteVcore(S,Live,Previous);
        if(SpmWaitVcore(S,Previous)==STATUS_SUCCESS)return;
    }
    S->VcodecQuarantined=1;
}

static NTSTATUS NTAPI SpmVcodecSetVcoreFloor(PVOID Context,ULONGLONG Token,ULONG Microvolts) {
    static const ULONG Voltages[]={550000,600000,650000,725000};
    MTK_SPM_PROVIDER *S=Context;
    if(!SpmVcodecEntered(S,Token) || !S->VcodecParent)return SpmVcodecDeny(S);
    if(!Microvolts && !S->VcoreHeld)return STATUS_SUCCESS;
    if(!S->Mappings[MTK_SPM_DVFSRC_REGION])return STATUS_NOT_SUPPORTED;
    ULONG Selector=0;
    while(Selector<RTL_NUMBER_OF(Voltages) && Voltages[Selector]<Microvolts)++Selector;
    if(Selector==RTL_NUMBER_OF(Voltages))return STATUS_NOT_SUPPORTED;

    NTSTATUS Status=SpmDvfsrcReady(S);
    if(Status!=STATUS_SUCCESS)return Status;
    ULONG Live=READ_REGISTER_ULONG(SpmDvfsrcRegister(S,MTK_DVFSRC_SW_REQ));
    if(Live==MAXULONG)return STATUS_DEVICE_HARDWARE_ERROR;
    ULONG Previous=SpmVcoreSelector(Live);
    if(Previous>=RTL_NUMBER_OF(Voltages))return STATUS_DEVICE_NOT_READY;
    if(S->VcoreHeld && Previous!=S->VcoreVote)return SpmVcodecDeny(S);

    ULONG Baseline=S->VcoreHeld?S->VcoreBaseline:Previous;
    if(Selector<Baseline)Selector=Baseline;
    if(Selector!=Previous)SpmWriteVcore(S,Live,Selector);
    Status=SpmWaitVcore(S,Selector);
    if(Status!=STATUS_SUCCESS) {
        if(Selector!=Previous)SpmRollbackVcore(S,Previous,Selector);
        return Status;
    }
    S->VcoreHeld=Microvolts!=0;
    S->VcoreBaseline=S->VcoreHeld?Baseline:0;
    S->VcoreVote=S->VcoreHeld?Selector:0;
    return STATUS_SUCCESS;
}
static NTSTATUS NTAPI SpmVcodecWrite32(PVOID Context,ULONGLONG Token,MTK_VCODEC_POWER_REGION Region,ULONG Offset,ULONG Value) {
    MTK_SPM_PROVIDER *S=Context;
    ULONG Mask=0;
    if(!SpmVcodecEntered(S,Token) || !S->VcodecParent)return SpmVcodecDeny(S);
    if(Region==MtkVcodecPowerSpm && Offset==0) {
        NTSTATUS Result=SpmConnEnableSpmClock(S,Value);
        return Result==STATUS_ACCESS_DENIED?SpmVcodecDeny(S):Result;
    }
    if(Region==MtkVcodecPowerSpm && (Offset==0x340 || Offset==0x348)) {
        volatile ULONG *Reg=SpmVcodecRegister(S,Region,Offset);
        ULONG Live=READ_REGISTER_ULONG(Reg);
        if(Live==MAXULONG)return STATUS_DEVICE_HARDWARE_ERROR;
        if((Value^Live)&~0x111fu)return SpmVcodecDeny(S);
        WRITE_REGISTER_ULONG(Reg,(Value&~0x1000u)|(Live&0x1000u));
        return STATUS_SUCCESS;
    }
    if(Region==MtkVcodecPowerInfra && (Offset==0x2d4 || Offset==0x2d8))Mask=0x0f000000u;
    /* Only the two gates and update strobes. Retain the selected parents. */
    if(Region==MtkVcodecPowerTopckgen) {
        if(Offset==0xf4 || Offset==0xf8)Mask=0x8080u;
        if(Offset==0x08)Mask=0x06000000u;
    }
    if(!Value || (Value&~Mask))return SpmVcodecDeny(S);
    WRITE_REGISTER_ULONG(SpmVcodecRegister(S,Region,Offset),Value);
    return STATUS_SUCCESS;
}
static NTSTATUS NTAPI SpmVcodecClockWrite32(PVOID Context,ULONGLONG Token,MTK_VCODEC_POWER_REGION Region,
                                          ULONG Offset,ULONG Value) {
    const ULONG Selectors=0x0f0fu;
    MTK_SPM_PROVIDER *S=Context;
    if(Region!=MtkVcodecPowerTopckgen || (Offset!=0xf4 && Offset!=0xf8) || !(Value&Selectors))
        return SpmVcodecWrite32(Context,Token,Region,Offset,Value);
    if(!SpmVcodecEntered(S,Token) || !S->VcodecParent || (Value&~Selectors))
        return SpmVcodecDeny(S);
    ULONG Mux=READ_REGISTER_ULONG(SpmVcodecRegister(S,Region,0xf0));
    if(Mux==MAXULONG)return STATUS_DEVICE_HARDWARE_ERROR;
    if(((Value&0x000fu) && !(Mux&0x0080u)) || ((Value&0x0f00u) && !(Mux&0x8000u)))
        return STATUS_DEVICE_BUSY;
    WRITE_REGISTER_ULONG(SpmVcodecRegister(S,Region,Offset),Value);
    return STATUS_SUCCESS;
}
static VOID NTAPI SpmVcodecLeave(PVOID Context,ULONGLONG Token,BOOLEAN Quarantine) {
    MTK_SPM_PROVIDER *S=Context;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !SpmRange(S,sizeof(*S)) || ((uintptr_t)S&7u) ||
       S->Signature!=SPM_SIGNATURE || !Token || S->VcodecToken!=Token || !S->VcodecEntered ||
       S->AccessThread!=KeGetCurrentThread()) {
        (void)SpmVcodecDeny(S);
        return; /* Never release another thread's or another lease's mutex. */
    }
    if(Quarantine)S->VcodecQuarantined=1;
    S->VcodecEntered=0;S->AccessThread=0;KeReleaseMutex(&S->Mutex,FALSE);
}
static NTSTATUS NTAPI SpmVcodecRelease(PVOID Context,ULONGLONG Token) {
    MTK_SPM_PROVIDER *S=Context;
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!Token || S->VcodecToken!=Token)return SpmUnlock(S,STATUS_ACCESS_DENIED);
    /* An entered bracket keeps the gate; a poisoned lease retains the token
       because the hardware journal is uncertain until the provider restarts. */
    if(S->VcodecEntered || S->VcodecParent || S->VcoreHeld || S->VcodecGceActive ||
       S->VcodecGceSaved || S->VcodecQuarantined)
        return SpmUnlock(S,STATUS_DEVICE_BUSY);
    MTK_SPM_LIFETIME Life=S->Lifetime;
    S->VcodecToken=0;
    SpmUnlock(S,STATUS_SUCCESS);
    Life.Dereference(Life.Context);
    return STATUS_SUCCESS;
}
static void SpmVcodecHold(MTK_SPM_PROVIDER *S) {
    ++S->VcodecReferences;
    S->Lifetime.Reference(S->Lifetime.Context);
}
static VOID NTAPI SpmVcodecReference(PVOID Context) {
    MTK_SPM_PROVIDER *S=Context;
    if(SpmLock(S)!=STATUS_SUCCESS)return;
    if(S->VcodecReferences>0 && S->VcodecReferences<MAXLONG)SpmVcodecHold(S);
    else S->ReferenceFault=1;
    SpmUnlock(S,STATUS_SUCCESS);
}
static VOID NTAPI SpmVcodecDereference(PVOID Context) {
    MTK_SPM_PROVIDER *S=Context;
    if(SpmLock(S)!=STATUS_SUCCESS)return;
    if(S->VcodecReferences<=0) {
        S->ReferenceFault=1;
        SpmUnlock(S,STATUS_DRIVER_INTERNAL_ERROR);
        return;
    }
    --S->VcodecReferences;
    MTK_SPM_LIFETIME Life=S->Lifetime;
    SpmUnlock(S,STATUS_SUCCESS);
    Life.Dereference(Life.Context);
}
NTSTATUS MtkSpmGetVcodecPower(MTK_SPM_PROVIDER *S,USHORT Version,MTK_VCODEC_POWER_INTERFACE *Out) {
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(Version!=MTK_VCODEC_POWER_INTERFACE_VERSION && Version!=MTK_VCODEC_POWER_CLOCK_VERSION &&
       Version!=MTK_VCODEC_POWER_GCE_VERSION)return SpmUnlock(S,STATUS_NOT_SUPPORTED);
    ULONG OutSize=Version==MTK_VCODEC_POWER_GCE_VERSION?
        sizeof(MTK_VCODEC_POWER_GCE_INTERFACE):sizeof(*Out);
    if(!SpmRange(Out,OutSize) || SpmOverlap(S,sizeof(*S),Out,OutSize))
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    Result=SpmReady(S);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    if(S->Quarantined || S->ReferenceFault || S->VcodecQuarantined)return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->VcodecReferences==MAXLONG)return SpmUnlock(S,STATUS_INSUFFICIENT_RESOURCES);
    MTK_VCODEC_POWER_INTERFACE Interface={
        {Version==MTK_VCODEC_POWER_GCE_VERSION?sizeof(MTK_VCODEC_POWER_GCE_INTERFACE):sizeof(Interface),
         Version,S,SpmVcodecReference,SpmVcodecDereference},
        SpmVcodecAcquire,SpmVcodecEnter,
        Version>=MTK_VCODEC_POWER_CLOCK_VERSION?SpmVcodecClockRead32:SpmVcodecRead32,
        Version>=MTK_VCODEC_POWER_CLOCK_VERSION?SpmVcodecClockWrite32:SpmVcodecWrite32,
        SpmVcodecParentGet,SpmVcodecParentPut,SpmVcodecSetVcoreFloor,SpmVcodecLeave,SpmVcodecRelease
    };
    SpmVcodecHold(S);
    if(Version==MTK_VCODEC_POWER_GCE_VERSION) {
        MTK_VCODEC_POWER_GCE_INTERFACE GceInterface={Interface,SpmVcodecSetGceClocks};
        RtlCopyMemory(Out,&GceInterface,sizeof(GceInterface));
    } else *Out=Interface;
    return SpmUnlock(S,STATUS_SUCCESS);
}

/* The exclusive MD1 (modem) power lease: a masked whitelist like the CONN
   lease, held only around one client power sequence. Acquire and Release do
   no MMIO; the client owns the stock order. Fields: md_sys1_platform.c
   srclken_o1_on/off (stock power-flow-config 0x22 sets TOP_CLK_GEN_ON, so
   md1_topclkgen_on/off never run and TOPCKGEN+0 is not leased);
   mtk-scpsys-mt6789.c MD domain
   (control 0x300, status bit 0, external buck isolation 0x398 bits 0..1 and
   the two BUS_PROT_IGN steps); clk-mt6789-bus.c CCIF/CCIF1/CCIF4/CCIF5 and
   DPMAIF_MAIN gates named by the stock ccifdriver and dpmaif nodes;
   clk-mt6789.c dpmaif_main_sel; ccci_dpmaif_com.c dpmaif_wakeup_source_init. */
enum {
    MdSrclkenO1,MdControl,MdStatus,MdStatusSecond,MdBuckIso,
    MdProtect,MdProtectAck,MdProtectSecond,MdProtectSecondAck,
    MdGateFirst,MdGateThird,MdDpmaifControl,MdDpmaifMux,MdFieldCount
};
static const struct {
    MTK_MD_POWER_REGION Region;
    ULONG Offset,Mask,WriteMask;
} SpmMdFields[MdFieldCount]={
    {MtkMdPowerSpm,0x008,0x00200000,0x00200000}, /* SPM_POWER_ON_VAL1, DT srclken-o1 */
    {MtkMdPowerSpm,0x300,0x0000001f,0x00000005}, /* MD1_PWR_CON: PWR_RST_B, PWR_ON */
    {MtkMdPowerSpm,0x16c,0x00000001,0},
    {MtkMdPowerSpm,0x170,0x00000001,0},
    {MtkMdPowerSpm,0x398,0x00000003,0x00000003},
    {MtkMdPowerInfra,0x220,0x00000080,0},        /* MT6789_TOP_AXI_PROT_EN_MD */
    {MtkMdPowerInfra,0x228,0x00000080,0},
    {MtkMdPowerInfra,0xb80,0x00008421,0},        /* MT6789_TOP_AXI_PROT_EN_INFRA_VDNR_MD */
    {MtkMdPowerInfra,0xb90,0x00008421,0},
    {MtkMdPowerInfra,0x094,0x04803000,0},        /* CG1: CCIF1_AP/MD 12/13, CCIF_AP 23, CCIF_MD 26 */
    {MtkMdPowerInfra,0x0c8,0x24000400,0},        /* CG3: CCIF5_MD 10, DPMAIF_MAIN 26, CCIF4_MD 29 */
    {MtkMdPowerInfra,0xc00,0x00003000,0x00003000}, /* INFRA_DPMAIF_CTRL_REG IP busy/wakeup */
    {MtkMdPowerTopckgen,0x0e0,0x87000000,0}      /* CLK_CFG_13 dpmaif_main_sel mux and pdn */
};
static volatile ULONG *SpmMdRegister(MTK_SPM_PROVIDER *S,MTK_MD_POWER_REGION Region,ULONG Offset) {
    return (volatile ULONG *)((UCHAR *)S->Mappings[Region]+Offset);
}
static ULONG SpmMdField(MTK_MD_POWER_REGION Region,ULONG Offset) {
    ULONG Field=0;
    while(Field<MdFieldCount && (Region!=SpmMdFields[Field].Region || Offset!=SpmMdFields[Field].Offset))++Field;
    return Field;
}
/* Set/clear aliases accept only the stock values: one bus-protection mask
   per step, nonzero subsets of the leased gates, the dpmaif_main pdn bit
   (clk-mux.c mtk_clk_mux_enable_setclr writes clr alone; MtkMdm up to
   12/22/2026 also writes the CLK_CFG_UPDATE1 bit of a parent change), and the
   single reset bits of ccci_hif_ccif.c ccci_reset_ccif_hw (CCIF0,
   ccif_hw_reset_ver 0) and ccci_dpmaif_v1_6789.c drv1_hw_reset_for_6789
   (DPMAIF PD and AO domains) in INFRA_RST0/RST1. */
static BOOLEAN SpmMdAlias(MTK_MD_POWER_REGION Region,ULONG Offset,ULONG Value) {
    if(Region==MtkMdPowerInfra)switch(Offset) {
    case 0x2a0:case 0x2a4:return Value==SpmMdFields[MdProtect].Mask;
    case 0xb84:case 0xb88:return Value==0x8401u || Value==0x20u; /* MD1 domain or DPMAIF reset */
    case 0x088:case 0x08c:return Value && !(Value&~SpmMdFields[MdGateFirst].Mask);
    case 0x0c0:case 0x0c4:return Value && !(Value&~SpmMdFields[MdGateThird].Mask);
    case 0x150:case 0x154:return Value==1u<<8 || Value==1u<<2; /* PD: CCIF0, DPMAIF */
    case 0x140:case 0x144:return Value==1u<<6;                 /* AO: DPMAIF */
    default:return FALSE;
    }
    if(Region==MtkMdPowerTopckgen)switch(Offset) {
    case 0x0e4:case 0x0e8:return Value==0x80000000u;
    case 0x008:return Value==1u<<24;
    default:return FALSE;
    }
    return FALSE;
}
static NTSTATUS SpmMdLease(const MTK_SPM_PROVIDER *S,ULONGLONG Token) {
    NTSTATUS Result=SpmReady(S);
    if(Result!=STATUS_SUCCESS)return Result;
    return Token && S->MdToken==Token?STATUS_SUCCESS:STATUS_ACCESS_DENIED;
}
static NTSTATUS NTAPI SpmMdAcquire(PVOID Context,PULONGLONG Token) {
    MTK_SPM_PROVIDER *S=Context;
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SpmRange(Token,sizeof(*Token)) || SpmOverlap(S,sizeof(*S),Token,sizeof(*Token)))
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    Result=SpmReady(S);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    if(S->MdReferences<=0 || S->Quarantined || S->ReferenceFault)return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->MdToken)return SpmUnlock(S,STATUS_DEVICE_BUSY);
    if(S->MdGeneration==UINT64_MAX)return SpmUnlock(S,STATUS_INSUFFICIENT_RESOURCES);
    S->MdToken=++S->MdGeneration;
    S->Lifetime.Reference(S->Lifetime.Context);
    *Token=S->MdToken;
    return SpmUnlock(S,STATUS_SUCCESS);
}
static NTSTATUS NTAPI SpmMdRead(PVOID Context,ULONGLONG Token,MTK_MD_POWER_REGION Region,ULONG Offset,PULONG Value) {
    MTK_SPM_PROVIDER *S=Context;
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SpmRange(Value,sizeof(*Value)) || SpmOverlap(S,sizeof(*S),Value,sizeof(*Value)))
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    Result=SpmMdLease(S,Token);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    ULONG Mask;
    if(Region==MtkMdPowerSpm && Offset==0)Mask=0xffff; /* shared keyed enable */
    else {
        ULONG Field=SpmMdField(Region,Offset);
        if(Field==MdFieldCount)return SpmUnlock(S,STATUS_ACCESS_DENIED);
        Mask=SpmMdFields[Field].Mask;
    }
    ULONG Live=READ_REGISTER_ULONG(SpmMdRegister(S,Region,Offset));
    if(Live==MAXULONG)return SpmUnlock(S,STATUS_DEVICE_HARDWARE_ERROR);
    *Value=Live&Mask;
    return SpmUnlock(S,STATUS_SUCCESS);
}
static NTSTATUS NTAPI SpmMdWrite(PVOID Context,ULONGLONG Token,MTK_MD_POWER_REGION Region,ULONG Offset,ULONG Value) {
    MTK_SPM_PROVIDER *S=Context;
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    Result=SpmMdLease(S,Token);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    /* md_sys1_platform.c srclken_o1_on writes the same stock key as CONN. */
    if(Region==MtkMdPowerSpm && Offset==0)return SpmUnlock(S,SpmConnEnableSpmClock(S,Value));
    if(SpmMdAlias(Region,Offset,Value)) {
        WRITE_REGISTER_ULONG(SpmMdRegister(S,Region,Offset),Value);
        return SpmUnlock(S,STATUS_SUCCESS);
    }
    ULONG Field=SpmMdField(Region,Offset);
    if(Field==MdFieldCount || !SpmMdFields[Field].WriteMask || (Value&~SpmMdFields[Field].WriteMask))
        return SpmUnlock(S,STATUS_ACCESS_DENIED);
    volatile ULONG *Register=SpmMdRegister(S,Region,Offset);
    ULONG Live=READ_REGISTER_ULONG(Register);
    if(Live==MAXULONG)return SpmUnlock(S,STATUS_DEVICE_HARDWARE_ERROR);
    ULONG Updated=(Live&~SpmMdFields[Field].WriteMask)|Value;
    if(Updated!=Live)WRITE_REGISTER_ULONG(Register,Updated);
    return SpmUnlock(S,STATUS_SUCCESS);
}
static NTSTATUS NTAPI SpmMdRelease(PVOID Context,ULONGLONG Token) {
    MTK_SPM_PROVIDER *S=Context;
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    Result=SpmMdLease(S,Token);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    MTK_SPM_LIFETIME Life=S->Lifetime;
    S->MdToken=0;
    SpmUnlock(S,STATUS_SUCCESS);
    Life.Dereference(Life.Context);
    return STATUS_SUCCESS;
}
static void SpmMdHold(MTK_SPM_PROVIDER *S) {
    ++S->MdReferences;
    S->Lifetime.Reference(S->Lifetime.Context);
}
static VOID NTAPI SpmMdReference(PVOID Context) {
    MTK_SPM_PROVIDER *S=Context;
    if(SpmLock(S)!=STATUS_SUCCESS)return;
    if(S->MdReferences>0 && S->MdReferences<MAXLONG)SpmMdHold(S);
    else S->ReferenceFault=1;
    SpmUnlock(S,STATUS_SUCCESS);
}
static VOID NTAPI SpmMdDereference(PVOID Context) {
    MTK_SPM_PROVIDER *S=Context;
    if(SpmLock(S)!=STATUS_SUCCESS)return;
    if(S->MdReferences<=0) {
        S->ReferenceFault=1;
        SpmUnlock(S,STATUS_DRIVER_INTERNAL_ERROR);
        return;
    }
    --S->MdReferences;
    MTK_SPM_LIFETIME Life=S->Lifetime;
    SpmUnlock(S,STATUS_SUCCESS);
    Life.Dereference(Life.Context);
}
NTSTATUS MtkSpmGetMdPower(MTK_SPM_PROVIDER *S,MTK_MD_POWER_INTERFACE *Out) {
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SpmRange(Out,sizeof(*Out)) || SpmOverlap(S,sizeof(*S),Out,sizeof(*Out)))
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    Result=SpmReady(S);if(Result!=STATUS_SUCCESS)return SpmUnlock(S,Result);
    if(S->Quarantined || S->ReferenceFault)return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->MdReferences==MAXLONG)return SpmUnlock(S,STATUS_INSUFFICIENT_RESOURCES);
    MTK_MD_POWER_INTERFACE Interface={
        {sizeof(Interface),MTK_MD_POWER_INTERFACE_VERSION,S,SpmMdReference,SpmMdDereference},
        SpmMdAcquire,SpmMdRead,SpmMdWrite,SpmMdRelease
    };
    SpmMdHold(S);
    *Out=Interface;
    return SpmUnlock(S,STATUS_SUCCESS);
}

NTSTATUS MtkSpmInitialize(MTK_SPM_PROVIDER *S,const MTK_SPM_LIFETIME *Life) {
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !SpmRange(S,sizeof(*S)) || ((uintptr_t)S&7u) ||
       !SpmRange(Life,sizeof(*Life)) || SpmOverlap(S,sizeof(*S),Life,sizeof(*Life)) ||
       !Life->Reference || !Life->Dereference)return STATUS_INVALID_PARAMETER;
    if(S->Signature || S->Started || S->Closing || S->Removed ||
       S->ConnReferences || S->ConnToken || S->MfgReferences || S->MfgToken || S->AccessThread ||
       S->MdReferences || S->MdToken || S->CamReferences || S->CamToken || S->CamEntered ||
       S->VcodecReferences || S->VcodecToken || S->VcodecEntered || S->VcodecQuarantined || S->VcodecParent ||
       S->VcodecGceSaved || S->VcodecGceActive ||
       S->Quarantined || S->ReferenceFault || S->MfgQuarantined || S->CamQuarantined)return STATUS_DEVICE_BUSY;
    S->Lifetime=*Life;KeInitializeMutex(&S->Mutex,0);KeInitializeMutex(&S->PmicMutex,0);
    S->Signature=SPM_SIGNATURE;return STATUS_SUCCESS;
}
NTSTATUS MtkSpmStart(MTK_SPM_PROVIDER *S,const CM_RESOURCE_LIST *Raw,const CM_RESOURCE_LIST *Translated) {
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(S->Closing || S->Removed || S->Quarantined || S->ReferenceFault)return SpmUnlock(S,STATUS_DELETE_PENDING);
    if(S->Started || S->ConnReferences || S->ConnToken || S->MfgReferences || S->MfgToken ||
       S->MdReferences || S->MdToken || S->CamReferences || S->CamToken || S->CamEntered ||
       S->VcodecReferences || S->VcodecToken || S->VcodecEntered || S->VcodecQuarantined || S->VcodecParent ||
       S->VcodecGceSaved || S->VcodecGceActive || S->AccessThread || S->MfgQuarantined || S->CamQuarantined)
        return SpmUnlock(S,STATUS_DEVICE_BUSY);
    /* Content, not layout: Version/Revision and descriptors of other types or
       unrelated addresses do not decide START. Raw and translated lists stay
       parallel; the four base regions are required and the DVFSRC range is optional. */
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *RawItems[MALI_RESOURCE_MAX_PARTIAL],*TranslatedItems[MALI_RESOURCE_MAX_PARTIAL];
    ULONG Count=MaliResourceFlatten(Raw,RawItems,MALI_RESOURCE_MAX_PARTIAL);
    if(!Count || MaliResourceFlatten(Translated,TranslatedItems,MALI_RESOURCE_MAX_PARTIAL)!=Count)
        return SpmUnlock(S,STATUS_DEVICE_CONFIGURATION_ERROR);
    ULONG Seen=0;
    for(ULONG I=0;I<Count;I++) {
        const CM_PARTIAL_RESOURCE_DESCRIPTOR *A=RawItems[I],*B=TranslatedItems[I];
        if(A->Type!=B->Type)return SpmUnlock(S,STATUS_DEVICE_CONFIGURATION_ERROR);
        if(A->Type!=CmResourceTypeMemory)continue;
        ULONG Index=0;while(Index<MTK_SPM_REGIONS && (uint64_t)A->u.Memory.Start.QuadPart!=SpmBases[Index])++Index;
        if(Index==MTK_SPM_REGIONS)continue;
        if((Seen&(1u<<Index)) ||
           A->ShareDisposition!=CmResourceShareDeviceExclusive || B->ShareDisposition!=CmResourceShareDeviceExclusive ||
           (A->Flags&CM_RESOURCE_MEMORY_WRITEABILITY_MASK)!=CM_RESOURCE_MEMORY_READ_WRITE ||
           (B->Flags&CM_RESOURCE_MEMORY_WRITEABILITY_MASK)!=CM_RESOURCE_MEMORY_READ_WRITE ||
           A->u.Memory.Length!=4096 || B->u.Memory.Length!=4096 || A->u.Memory.Start.QuadPart!=B->u.Memory.Start.QuadPart)
            return SpmUnlock(S,STATUS_DEVICE_CONFIGURATION_ERROR);
        Seen|=1u<<Index;S->Raw[Index]=*A;S->Translated[Index]=*B;
    }
    const ULONG Required=(1u<<MTK_SPM_REQUIRED_REGIONS)-1u;
    if((Seen&Required)!=Required)return SpmUnlock(S,STATUS_DEVICE_CONFIGURATION_ERROR);
    for(ULONG I=0;I<MTK_SPM_REGIONS;I++) {
        if(!(Seen&(1u<<I)))continue;
        S->Mappings[I]=MmMapIoSpaceEx(S->Translated[I].u.Memory.Start,4096,PAGE_READWRITE|PAGE_NOCACHE);
        if(!S->Mappings[I] && I<MTK_SPM_REQUIRED_REGIONS) {
            for(ULONG J=I;J-->0;)if(S->Mappings[J]){MmUnmapIoSpace(S->Mappings[J],4096);S->Mappings[J]=0;}
            return SpmUnlock(S,STATUS_INSUFFICIENT_RESOURCES);
        }
    }
    ULONGLONG MdDirectBase=MtkSpmMdDirectBase();
    S->ConnMdDirectBase=MdDirectBase<MTK_CONN_DIRECT_LIMIT &&
                        (MdDirectBase&(MTK_CONN_DIRECT_ALIGN-1U))==0 ? MdDirectBase : 0;
    S->ConnDirectLease=FALSE;
    S->Started=1;S->Stopping=0;S->Suspended=0;
    return SpmUnlock(S,STATUS_SUCCESS);
}
static int SpmIdle(const MTK_SPM_PROVIDER *S) {
    return !S->ScpAwakeOwner && !S->ConnReferences && !S->ConnToken && !S->ConnDirectLease && !S->MfgReferences && !S->MfgToken &&
        !S->MdReferences && !S->MdToken && !S->CamReferences && !S->CamToken && !S->CamEntered &&
        !S->VcodecReferences && !S->VcodecToken && !S->VcodecEntered && !S->VcodecParent && !S->VcodecQuarantined &&
        !S->VcodecGceSaved && !S->VcodecGceActive &&
        !S->AccessThread && !S->VcoreHeld && !S->Quarantined && !S->ReferenceFault &&
        !S->MfgQuarantined && !S->CamQuarantined;
}
NTSTATUS MtkSpmSetStopping(MTK_SPM_PROVIDER *S,ULONG Minor) {
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(Minor!=IRP_MN_QUERY_STOP_DEVICE && Minor!=IRP_MN_QUERY_REMOVE_DEVICE && Minor!=IRP_MN_STOP_DEVICE)
        return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    if(S->Closing || S->Removed)return SpmUnlock(S,STATUS_DELETE_PENDING);
    if(!SpmIdle(S) || (S->Stopping && S->Stopping!=Minor &&
        !(Minor==IRP_MN_STOP_DEVICE && S->Stopping==IRP_MN_QUERY_STOP_DEVICE)))return SpmUnlock(S,STATUS_DEVICE_BUSY);
    S->Stopping=Minor;return SpmUnlock(S,STATUS_SUCCESS);
}
NTSTATUS MtkSpmCancelStopping(MTK_SPM_PROVIDER *S,ULONG Minor) {
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(Minor!=IRP_MN_CANCEL_STOP_DEVICE && Minor!=IRP_MN_CANCEL_REMOVE_DEVICE)return SpmUnlock(S,STATUS_INVALID_PARAMETER);
    if(!S->Closing && !S->Removed &&
       ((Minor==IRP_MN_CANCEL_STOP_DEVICE && S->Stopping==IRP_MN_QUERY_STOP_DEVICE) ||
        (Minor==IRP_MN_CANCEL_REMOVE_DEVICE && S->Stopping==IRP_MN_QUERY_REMOVE_DEVICE)))S->Stopping=0;
    return SpmUnlock(S,STATUS_SUCCESS);
}
static void SpmUnmap(MTK_SPM_PROVIDER *S) {
    if (S->Started && !S->Removed && !S->Suspended) (void)SpmScpReleasePending(S);
    for(ULONG I=MTK_SPM_REGIONS;I-->0;)if(S->Mappings[I]){MmUnmapIoSpace(S->Mappings[I],4096);S->Mappings[I]=0;}
    S->Started=0;
}
NTSTATUS MtkSpmStop(MTK_SPM_PROVIDER *S) {
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!SpmIdle(S))return SpmUnlock(S,STATUS_DEVICE_BUSY);
    SpmUnmap(S);S->Stopping=IRP_MN_STOP_DEVICE;return SpmUnlock(S,STATUS_SUCCESS);
}
NTSTATUS MtkSpmWithdraw(MTK_SPM_PROVIDER *S) {
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !S || S->Signature!=SPM_SIGNATURE)return STATUS_INVALID_PARAMETER;
    InterlockedExchange(&S->Closing,1);
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    InterlockedExchange(&S->Removed,1);
    ULONG Revoked=(S->ConnToken?1u:0u)+(S->MfgToken?1u:0u)+(S->CamToken?1u:0u)+(S->VcodecToken?1u:0u)+(S->MdToken?1u:0u);
    MTK_SPM_LIFETIME Life=S->Lifetime;
    S->ScpAwakeOwner=NULL;S->ScpAwakeReleasePending=FALSE;
    S->ConnToken=0;S->ConnDirectLease=FALSE;S->MfgToken=0;S->CamToken=0;S->VcodecToken=0;S->VcodecParent=0;S->MdToken=0;
    /* Revoke without touching hardware after withdrawal; the mappings stay
       until references drain, but no client may perform a late GCE restore. */
    S->VcodecGceSaved=0;S->VcodecGceActive=0;
    /* The removed device no longer owns I/O. Do not lower a live rail
       while an interrupted codec transaction can still be using it. */
    S->VcoreHeld=S->VcoreBaseline=S->VcoreVote=0;
    SpmUnlock(S,STATUS_SUCCESS);
    while(Revoked--)Life.Dereference(Life.Context);
    return STATUS_SUCCESS;
}
NTSTATUS MtkSpmClose(MTK_SPM_PROVIDER *S) {
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;S->Closing=1;
    if(!SpmIdle(S))return SpmUnlock(S,STATUS_DEVICE_BUSY);
    SpmUnmap(S);return SpmUnlock(S,STATUS_SUCCESS);
}

NTSTATUS MtkSpmSuspend(MTK_SPM_PROVIDER *S) {
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!S->Started || S->Closing || S->Removed || S->Quarantined || S->ReferenceFault)
        return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    /* Clients may retain their software interfaces and the unentered MFG and
       CAM leases, but no active CONN or MD1 lease or entered hardware operation may
       cross the owner's power boundary. */
    if(S->ScpAwakeOwner || S->ConnToken || S->MdToken || S->AccessThread || S->VcodecParent ||
       S->VcodecGceActive || S->VcodecGceSaved)
        return SpmUnlock(S,STATUS_DEVICE_BUSY);
    if (!S->Suspended) (void)SpmScpReleasePending(S);
    S->Suspended=1;return SpmUnlock(S,STATUS_SUCCESS);
}
NTSTATUS MtkSpmResume(MTK_SPM_PROVIDER *S) {
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!S->Started || S->Closing || S->Removed || S->Quarantined || S->ReferenceFault)
        return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->AccessThread)return SpmUnlock(S,STATUS_DEVICE_BUSY);
    S->Suspended=0;return SpmUnlock(S,STATUS_SUCCESS);
}
NTSTATUS MtkSpmFencePower(MTK_SPM_PROVIDER *S) {
    NTSTATUS Result=SpmLock(S);if(Result!=STATUS_SUCCESS)return Result;
    if(!S->Started || S->Closing || S->Removed || S->Quarantined || S->ReferenceFault)
        return SpmUnlock(S,STATUS_DEVICE_NOT_READY);
    if(S->ScpAwakeOwner || S->ConnToken || S->MdToken || S->AccessThread || S->VcodecParent ||
       S->VcodecGceActive || S->VcodecGceSaved)
        return SpmUnlock(S,STATUS_DEVICE_BUSY);
    if (!S->Suspended) (void)SpmScpReleasePending(S);
    S->Suspended=1;return SpmUnlock(S,STATUS_SUCCESS);
}
