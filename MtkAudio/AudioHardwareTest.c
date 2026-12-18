// SPDX-License-Identifier: BSD-2-Clause-Patent
/* Actual AudioAmplifiers/AudioPlatformMap/AudioDiagnostic code against fake
 * WDF/SPB/file/registry/MMIO edges. AwStart and the register-bin decoder are
 * real; the ACF pair selection is replaced by synthetic register bins. */
#include <ntddk.h>
#include <wdfminiport.h>
#include "AudioHardware.h"
#include "AwSpbResources.h"
#include "AwPairProfile.h"
#include "AwStart.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
static unsigned Checks;
#define C(X) do{Checks++;assert(X);}while(0)
static unsigned char Irql;
unsigned char KeGetCurrentIrql(void){return Irql;}
static unsigned Allocs,AllocCalls,Frees,FailAllocAt;
void *ExAllocatePool2(uint64_t Flags,size_t N,ULONG Tag){(void)Flags;(void)Tag;if(++AllocCalls==FailAllocAt)return NULL;Allocs++;return calloc(1,N);}
void ExFreePoolWithTag(void *P,ULONG Tag){(void)Tag;C(P);Frees++;free(P);}
ULONG DbgPrintEx(ULONG A,ULONG B,const char *F,...){(void)A;(void)B;(void)F;return 0;}
/* ---- platform pages ---- */
static uint32_t Pages[MtkAudioRegions][0x400];static unsigned Maps,Unmaps,FailMapAt;
static const uint64_t Bases[MtkAudioRegions]={0x10006000,0x10001000,0x10000000,0x1000c000,0x10005000};
void *MmMapIoSpaceEx(PHYSICAL_ADDRESS P,size_t N,ULONG F){
  C(N==0x1000&&F==(PAGE_READONLY|PAGE_NOCACHE));
  for(unsigned R=0;R<MtkAudioRegions;R++)if((uint64_t)P.QuadPart==Bases[R]){if(++Maps==FailMapAt)return NULL;return Pages[R];}
  C(0);return NULL;
}
void MmUnmapIoSpace(void *V,size_t N){C(N==0x1000);int Ok=0;for(unsigned R=0;R<MtkAudioRegions;R++)Ok|=V==(void *)Pages[R];C(Ok);Unmaps++;}
ULONG READ_REGISTER_ULONG(volatile ULONG *P){
  for(unsigned R=0;R<MtkAudioRegions;R++)if((uint32_t *)P>=Pages[R]&&(uint32_t *)P<Pages[R]+0x400)return *P;
  C(0);return 0;
}
static void GoodPlatform(void){
  memset(Pages,0,sizeof Pages);
  Pages[0][0x16c/4]=Pages[0][0x170/4]=1u<<22;Pages[0][0x358/4]=0xdu;
  Pages[3][0x32c/4]=1;Pages[3][0x33c/4]=1;Pages[3][0x330/4]=4u<<24;
  Pages[3][0x334/4]=(uint32_t)((UINT64_C(3145728000)<<24)/UINT64_C(26000000));
  Pages[2][0xe0/4]=0x100;Pages[2][0xd0/4]=0x300;Pages[4][0x360/4]=0x22200;
}
/* ---- WDF parent and SPB pair ---- */
static unsigned Creates,Deletes,FailCreate,Acquires,Releases,Leases;static NTSTATUS AcquireStatus;
static const CM_PARTIAL_RESOURCE_DESCRIPTOR *Expected[2];
static struct _DEVICE_OBJECT Fdo,Pdo;static DRIVER_OBJECT Driver;
WDFDRIVER WdfGetDriver(void){return (WDFDRIVER)(uintptr_t)0x1234;}
NTSTATUS WdfDeviceMiniportCreate(WDFDRIVER D,WDF_OBJECT_ATTRIBUTES *A,PDEVICE_OBJECT F,PDEVICE_OBJECT L,PDEVICE_OBJECT P,WDFDEVICE *Out){
  /* KMDF bugchecks (0x10D, 4) unless the attached device and PDO are both
   * NULL or both set; this parent has neither. */
  C((L==NULL)==(P==NULL));
  C(D==WdfGetDriver()&&!A&&F==&Fdo&&!L&&!P);if(FailCreate)return STATUS_INSUFFICIENT_RESOURCES;
  Creates++;*Out=(WDFDEVICE)(uintptr_t)0x5678;return STATUS_SUCCESS;
}
void WdfObjectDelete(void *O){C(O==(void *)(uintptr_t)0x5678);Deletes++;}
NTSTATUS AwSpbResourcesAcquire(MTK_AW_SPB_RESOURCES *O,const MTK_AW_SPB_RESOURCE R[2]){
  C(!O->Open);
  for(unsigned I=0;I<2;I++)C(R[I].Device==(WDFDEVICE)(uintptr_t)0x5678&&R[I].Connection==Expected[I]&&
    R[I].ControllerBase==0x11e01000&&R[I].Address==0x34+I&&R[I].Channel==I);
  if(AcquireStatus)return AcquireStatus;
  O->Target[0].Target=(WDFIOTARGET)(uintptr_t)0xa0;O->Target[1].Target=(WDFIOTARGET)(uintptr_t)0xa1;O->Open=1;Acquires++;return 0;
}
NTSTATUS AwSpbResourcesRelease(MTK_AW_SPB_RESOURCES *O){C(O->Open&&!O->Target[0].ActiveUses&&!O->Target[1].ActiveUses);O->Open=0;Releases++;return 0;}
NTSTATUS AwSpbTargetBegin(MTK_AW_SPB_TARGET_OWNER *O){C(O->Target&&!O->ActiveUses);O->ActiveUses++;Leases++;return 0;}
NTSTATUS AwSpbTargetEnd(MTK_AW_SPB_TARGET_OWNER *O){C(O->ActiveUses==1);O->ActiveUses--;return 0;}
static unsigned BadId;
NTSTATUS AwSpbIdentify88261(WDFIOTARGET T,USHORT *Id){
  unsigned Ch=(unsigned)((uintptr_t)T-0xa0);C(Ch<2&&Id);
  if(BadId==Ch+1)return STATUS_NO_SUCH_DEVICE;*Id=0x2113;return 0;
}
/* Fake AW88261 register file. 0x55aa to the ID register restores the fake
 * power-on defaults (unless NoReset); the ID register always reads the chip
 * ID, or 0x55aa from a chip that ignored the reset. */
static uint16_t Chip[2][256],Defaults[256];static unsigned FailWrite[2],WritesTo[2],PllNever[2],NoReset[2],Resets[2],FailRead[2];
NTSTATUS AwSpbReadRegister(WDFIOTARGET T,USHORT R,USHORT *V){
  unsigned Ch=(unsigned)((uintptr_t)T-0xa0);C(Ch<2&&R<256&&Irql==0);
  if(FailRead[Ch]&&R==FailRead[Ch])return STATUS_IO_DEVICE_ERROR;
  if(R==0){*V=NoReset[Ch]?0x55aa:0x2113;return 0;}
  if(R==1){*V=PllNever[Ch]?0x0200:0x0311;return 0;}*V=Chip[Ch][R];return 0;
}
NTSTATUS AwSpbWriteRegister(WDFIOTARGET T,USHORT R,USHORT V){
  unsigned Ch=(unsigned)((uintptr_t)T-0xa0);C(Ch<2&&R<256);
  if(++WritesTo[Ch]==FailWrite[Ch])return STATUS_IO_TIMEOUT;
  if(R==0){C(V==0x55aa);if(!NoReset[Ch]){memcpy(Chip[Ch],Defaults,sizeof Defaults);Resets[Ch]++;}return 0;}
  Chip[Ch][R]=V;return 0;
}
static unsigned Sleeps;
NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE M,BOOLEAN A,LARGE_INTEGER *T){C(M==KernelMode&&!A&&T->QuadPart<0&&T->QuadPart>=-20000);Sleeps++;return 0;}
/* ---- driver-directory file ---- */
static uint8_t Bins[2][128];static size_t BinBytes[2];static uint8_t AcfFile[200];
static int64_t FileSize;static unsigned Handles,Closed,FailOpen,FailDir,ShortRead,Directory,PairFail;
NTSTATUS IoGetDriverDirectory(PDRIVER_OBJECT D,DRIVER_DIRECTORY_TYPE T,ULONG F,HANDLE *H){
  C(D==&Driver&&T==DriverDirectoryImage&&!F&&Irql==0);if(FailDir)return STATUS_UNSUCCESSFUL;
  Handles++;*H=(HANDLE)(uintptr_t)0xd1;return 0;
}
static int NameIs(const UNICODE_STRING *N,const char *S){
  size_t L=strlen(S);if(N->Length!=L*2)return 0;for(size_t I=0;I<L;I++)if(N->Buffer[I]!=(WCHAR)S[I])return 0;return 1;
}
void RtlInitUnicodeString(UNICODE_STRING *U,PCWSTR S){size_t L=0;while(S[L])L++;U->Buffer=(WCHAR *)S;U->Length=(USHORT)(L*2);U->MaximumLength=(USHORT)(L*2+2);}
NTSTATUS ZwOpenFile(HANDLE *H,ULONG A,OBJECT_ATTRIBUTES *O,IO_STATUS_BLOCK *I,ULONG S,ULONG Opt){
  C(A==(FILE_READ_DATA|FILE_READ_ATTRIBUTES|SYNCHRONIZE)&&O->RootDirectory==(HANDLE)(uintptr_t)0xd1&&
    NameIs(O->ObjectName,"aw882xx_acf.bin")&&O->Attributes==(OBJ_CASE_INSENSITIVE|OBJ_KERNEL_HANDLE|OBJ_DONT_REPARSE)&&
    I&&S==FILE_SHARE_READ&&Opt==(FILE_SYNCHRONOUS_IO_NONALERT|FILE_NON_DIRECTORY_FILE));
  if(FailOpen)return FailOpen==1?STATUS_OBJECT_NAME_NOT_FOUND:STATUS_IO_DEVICE_ERROR;Handles++;*H=(HANDLE)(uintptr_t)0xf1;return 0;
}
NTSTATUS ZwQueryInformationFile(HANDLE H,IO_STATUS_BLOCK *I,void *Info,ULONG L,FILE_INFORMATION_CLASS K){
  C(H==(HANDLE)(uintptr_t)0xf1&&I&&L==sizeof(FILE_STANDARD_INFORMATION)&&K==FileStandardInformation);
  FILE_STANDARD_INFORMATION *F=Info;memset(F,0,sizeof *F);F->EndOfFile.QuadPart=FileSize;F->Directory=(BOOLEAN)Directory;return 0;
}
NTSTATUS ZwReadFile(HANDLE H,HANDLE E,void *A,void *Ctx,IO_STATUS_BLOCK *I,void *B,ULONG L,LARGE_INTEGER *O,ULONG *K){
  C(H==(HANDLE)(uintptr_t)0xf1&&!E&&!A&&!Ctx&&O&&O->QuadPart==0&&!K&&L==(ULONG)FileSize);
  memcpy(B,AcfFile,L);I->Information=ShortRead?L-1:L;return 0;
}
static unsigned KeysOpened,KeyFail,Sets;static ULONG SetValues[4];static int NamesOk=1;
static unsigned MarkerPresent,MarkerBadType,Flushes;static ULONG Marker;
static unsigned CleanupSets;static ULONG CleanupValues[2];
static unsigned RenderSets;static uint8_t RenderValue[sizeof(MTK_RENDER_DIAG_RECORD)];static NTSTATUS RenderSetStatus;
NTSTATUS ZwClose(HANDLE H){C(H);Closed++;return 0;}
int AwPairProfileView(const void *Acf,size_t Bytes,uint64_t Base,uint16_t A0,uint16_t A1,uint16_t Profile,MTK_AW_PAIR_PROFILE_VIEW *V){
  C(Bytes==(size_t)FileSize&&!memcmp(Acf,AcfFile,Bytes)&&Base==0x11e01000&&A0==0x34&&A1==0x35&&Profile==0&&V);
  if(PairFail)return 0;memset(V,0,sizeof *V);
  for(unsigned I=0;I<2;I++){V->Channel[I].Section.Data=Bins[I];V->Channel[I].Section.Length=BinBytes[I];}
  V->RegisterProfileCount=2;return 1;
}
NTSTATUS IoOpenDeviceRegistryKey(PDEVICE_OBJECT D,ULONG T,ULONG A,HANDLE *K){
  C(D==&Pdo&&T==PLUGPLAY_REGKEY_DEVICE&&(A==KEY_SET_VALUE||A==KEY_QUERY_VALUE));if(KeyFail)return STATUS_UNSUCCESSFUL;
  KeysOpened++;Handles++;*K=(HANDLE)(uintptr_t)0xe1;return 0;
}
/* System clock (100 ns units since 1601) and the record's time value. */
static int64_t Now;static unsigned TimeSets;static ULONG TimeValue;
void KeQuerySystemTimePrecise(LARGE_INTEGER *T){C(T);T->QuadPart=Now;}
NTSTATUS ZwSetValueKey(HANDLE K,UNICODE_STRING *N,ULONG Title,ULONG Type,void *Data,ULONG Size){
  static const char *Names[4]={"MtkStartStage","MtkStartStatus","MtkStartLocation","MtkStartValue"};
  C(K==(HANDLE)(uintptr_t)0xe1&&!Title&&Data);
  if(NameIs(N,"MtkRenderDiag")){
    C(Type==REG_BINARY&&Size==sizeof RenderValue);if(RenderSetStatus)return RenderSetStatus;
    memcpy(RenderValue,Data,Size);RenderSets++;return 0;
  }
  C(Type==REG_DWORD&&Size==4);
  if(NameIs(N,"MtkAudioStartOriginalStatus")||NameIs(N,"MtkAudioStartCleanupStatus")){
    memcpy(&CleanupValues[NameIs(N,"MtkAudioStartCleanupStatus")],Data,4);CleanupSets++;return 0;
  }
  if(NameIs(N,"MtkStartTime")){C(Sets==4);memcpy(&TimeValue,Data,4);TimeSets++;return 0;}
  if(NameIs(N,"MtkStartAttempt")){memcpy(&Marker,Data,4);MarkerPresent=1;return 0;}
  C(Sets<4);NamesOk&=NameIs(N,Names[Sets]);memcpy(&SetValues[Sets],Data,4);Sets++;return 0;
}
NTSTATUS ZwQueryValueKey(HANDLE K,UNICODE_STRING *N,KEY_VALUE_INFORMATION_CLASS Class,void *Out,ULONG Length,ULONG *Result){
  C(K==(HANDLE)(uintptr_t)0xe1&&NameIs(N,"MtkStartAttempt")&&Class==KeyValuePartialInformation&&Out&&Result&&
    Length>=sizeof(KEY_VALUE_PARTIAL_INFORMATION)+sizeof(ULONG)-1);
  if(!MarkerPresent)return STATUS_OBJECT_NAME_NOT_FOUND;
  KEY_VALUE_PARTIAL_INFORMATION *I=(KEY_VALUE_PARTIAL_INFORMATION *)Out;
  I->TitleIndex=0;I->Type=MarkerBadType?1u:REG_DWORD;I->DataLength=4;memcpy(I->Data,&Marker,4);
  *Result=(ULONG)(offsetof(KEY_VALUE_PARTIAL_INFORMATION,Data)+4);return 0;
}
NTSTATUS ZwDeleteValueKey(HANDLE K,UNICODE_STRING *N){
  C(K==(HANDLE)(uintptr_t)0xe1&&NameIs(N,"MtkStartAttempt"));
  if(!MarkerPresent)return STATUS_OBJECT_NAME_NOT_FOUND;MarkerPresent=0;return 0;
}
NTSTATUS ZwFlushKey(HANDLE K){C(K==(HANDLE)(uintptr_t)0xe1);Flushes++;return 0;}
static void Put32(uint8_t *P,uint32_t V){P[0]=(uint8_t)V;P[1]=(uint8_t)(V>>8);P[2]=(uint8_t)(V>>16);P[3]=(uint8_t)(V>>24);}
static size_t MakeBin(uint8_t *B,const uint16_t (*Rec)[2],uint32_t N){
  size_t Bytes=64+4*(size_t)N;uint32_t Sum=0;memset(B,0,Bytes);
  Put32(B+4,0x01000000u);Put32(B+12,1);Put32(B+16,(uint32_t)Bytes-60);memcpy(B+24,"aw88261",8);
  Put32(B+32,2);Put32(B+36,2);Put32(B+60,N);
  for(uint32_t I=0;I<N;I++){uint8_t *P=B+64+4*I;P[0]=(uint8_t)Rec[I][0];P[1]=0;P[2]=(uint8_t)Rec[I][1];P[3]=(uint8_t)(Rec[I][1]>>8);}
  for(size_t I=4;I<Bytes;I++)Sum+=B[I];Put32(B,Sum);return Bytes;
}
static void Reset(void){
  Allocs=AllocCalls=Frees=FailAllocAt=Maps=Unmaps=FailMapAt=Creates=Deletes=FailCreate=Acquires=Releases=Leases=0;
  AcquireStatus=0;BadId=0;memset(Chip,0,sizeof Chip);FailWrite[0]=FailWrite[1]=WritesTo[0]=WritesTo[1]=0;
  NoReset[0]=NoReset[1]=Resets[0]=Resets[1]=FailRead[0]=FailRead[1]=0;
  PllNever[0]=PllNever[1]=0;Sleeps=0;FileSize=sizeof AcfFile;Handles=Closed=FailOpen=FailDir=ShortRead=Directory=PairFail=0;
}
static NTSTATUS Open(MTK_AUDIO_AMPLIFIERS **A,MTK_AUDIO_AMP_RESULT *R,CM_PARTIAL_RESOURCE_DESCRIPTOR *Conn){
  Expected[0]=&Conn[0];Expected[1]=&Conn[1];return MtkAudioAmplifiersOpen(&Fdo,&Pdo,&Conn[0],&Conn[1],A,R);
}
static void Released(void){C(Allocs==Frees&&Creates==Deletes&&Acquires==Releases&&Handles==Closed);}
static void TestStopRetry(CM_PARTIAL_RESOURCE_DESCRIPTOR *Conn){
  MTK_AUDIO_AMPLIFIERS *A=NULL;MTK_AUDIO_AMP_RESULT R;
  /* Lose one SYSCTRL write on either channel. The other channel must
   * still stop, and Close must finish the incomplete stop before release. */
  static const uint16_t Bits[]={0x0100,0x0002,0x0001};
  for(unsigned Ch=0;Ch<2;Ch++)for(unsigned I=0;I<3;I++){
    Reset();C(Open(&A,&R,Conn)==STATUS_SUCCESS);
    C(MtkAudioAmplifiersPowerUp(A,&R)==STATUS_SUCCESS);
    FailWrite[Ch]=WritesTo[Ch]+I+1;
    C(MtkAudioAmplifiersPowerDown(A)==STATUS_IO_TIMEOUT);
    C(Chip[Ch][4]==(0x0103^Bits[I])&&Chip[1-Ch][4]==0x0103);
    unsigned Bad=WritesTo[Ch],Good=WritesTo[1-Ch];
    MtkAudioAmplifiersClose(A);
    C(Chip[0][4]==0x0103&&Chip[1][4]==0x0103);
    C(WritesTo[Ch]==Bad+3&&WritesTo[1-Ch]==Good);
    Released();
  }
  /* Close can also be the first stop. Both channels can need a retry. */
  Reset();C(Open(&A,&R,Conn)==STATUS_SUCCESS);
  C(MtkAudioAmplifiersPowerUp(A,&R)==STATUS_SUCCESS);
  FailWrite[0]=WritesTo[0]+2;FailWrite[1]=WritesTo[1]+3;
  unsigned L=Leases;
  MtkAudioAmplifiersClose(A);
  C(Leases==L+4&&Chip[0][4]==0x0103&&Chip[1][4]==0x0103);
  Released();

  /* Persistent bus errors: retain the first error and bound the final
   * attempt even if the failed channel still cannot be read. */
  Reset();C(Open(&A,&R,Conn)==STATUS_SUCCESS);
  C(MtkAudioAmplifiersPowerUp(A,&R)==STATUS_SUCCESS);
  FailRead[0]=4;FailWrite[1]=WritesTo[1]+1;
  C(MtkAudioAmplifiersPowerDown(A)==STATUS_IO_DEVICE_ERROR);
  L=Leases;MtkAudioAmplifiersClose(A);
  C(Leases==L+2&&Chip[0][4]==0&&Chip[1][4]==0x0103);
  Released();

  /* A later successful stop or a complete profile restore settles the
   * earlier failure. Close must not issue any further bus operations. */
  for(unsigned Restore=0;Restore<2;Restore++){
    Reset();C(Open(&A,&R,Conn)==STATUS_SUCCESS);
    C(MtkAudioAmplifiersPowerUp(A,&R)==STATUS_SUCCESS);
    FailWrite[1]=WritesTo[1]+3;
    C(MtkAudioAmplifiersPowerDown(A)==STATUS_IO_TIMEOUT);
    if(Restore)C(MtkAudioAmplifiersRestore(A,&R)==STATUS_SUCCESS);
    else C(MtkAudioAmplifiersPowerDown(A)==STATUS_SUCCESS);
    C((Chip[0][4]&0x0103)==0x0103&&(Chip[1][4]&0x0103)==0x0103);
    L=Leases;MtkAudioAmplifiersClose(A);C(Leases==L);Released();
  }
}
int main(void){
  Fdo.DriverObject=&Driver;Defaults[4]=0x4003;Defaults[0x60]=0x0123;
  /* Read-only platform verification maps five pages and unmaps them all. */
  MTK_AUDIO_PLATFORM_RESULT P;
  Reset();GoodPlatform();C(MtkAudioPlatformVerify(&P)==STATUS_SUCCESS&&P.Code==MtkAudioPlatformReady&&Maps==5&&Unmaps==5);
  Reset();GoodPlatform();Pages[0][0x170/4]=0;C(MtkAudioPlatformVerify(&P)==STATUS_DEVICE_NOT_READY&&P.Code==MtkAudioPlatformDomainOff&&P.Offset==0x170&&Unmaps==5);
  Reset();GoodPlatform();Pages[4][0x360/4]=0;C(MtkAudioPlatformVerify(&P)==STATUS_DEVICE_NOT_READY&&P.Code==MtkAudioPlatformPinmux&&P.Region==4);
  for(unsigned K=1;K<=5;K++){Reset();GoodPlatform();FailMapAt=K;C(MtkAudioPlatformVerify(&P)==STATUS_INSUFFICIENT_RESOURCES&&Unmaps==K-1);}
  Reset();Irql=2;C(MtkAudioPlatformVerify(&P)==STATUS_INVALID_PARAMETER&&!Maps);Irql=0;
  C(MtkAudioPlatformVerify(NULL)==STATUS_INVALID_PARAMETER);
  /* Amplifier owner: identify, stage ACF from the driver directory, apply both profiles. */
  static const uint16_t Rec0[][2]={{0x04,0x0000},{0x06,0x04e8},{0x08,0x0076},{0x50,0x1111},{0x05,0x0018}};
  static const uint16_t Rec1[][2]={{0x04,0x0002},{0x06,0x08e8},{0x08,0x0077},{0x05,0x0030}};
  BinBytes[0]=MakeBin(Bins[0],Rec0,5);BinBytes[1]=MakeBin(Bins[1],Rec1,4);
  for(unsigned I=0;I<sizeof AcfFile;I++)AcfFile[I]=(uint8_t)(I*7);
  CM_PARTIAL_RESOURCE_DESCRIPTOR Conn[2]={0};MTK_AUDIO_AMPLIFIERS *A=NULL;MTK_AUDIO_AMP_RESULT R;
  TestStopRetry(Conn);
  Reset();C(Open(&A,&R,Conn)==STATUS_SUCCESS&&A&&R.Status==0);
  C(R.Stage==MtkAudioStageAmpProfile&&R.Detail==MTK_AUDIO_AMP_PROFILE_APPLIED&&MtkAudioAmplifiersProfiled(A));
  C(Creates==1&&Acquires==1&&Handles==2&&Closed==2&&Allocs==2&&Frees==0); /* ACF kept for Restore */
  C(Resets[0]==1&&Resets[1]==1&&Sleeps==2&&Chip[0][0x60]==0x0123&&Chip[1][0x60]==0x0123); /* soft reset, 2 ms each */
  C(Chip[0][4]==0x4103&&Chip[0][6]==0x04e8&&Chip[0][8]==0x0036&&Chip[0][0x50]==0&&Chip[0][5]==0x18);
  C(Chip[1][4]==0x4103&&Chip[1][6]==0x08e8&&Chip[1][8]==0x0037&&Chip[1][5]==0x30);
  C(MtkAudioAmplifiersPowerUp(A,&R)==STATUS_SUCCESS&&Chip[0][4]==0&&Chip[1][4]==0&&Sleeps==6);
  C(MtkAudioAmplifiersPowerDown(A)==STATUS_SUCCESS&&Chip[0][4]==0x0103&&Chip[1][4]==0x0103);
  /* Restore after a power loss (Fast Startup/hibernate): refused while the
   * amplifiers are up; once down, profile 0 is re-applied from the retained
   * copy with no file access, leaving both powered down and muted. */
  C(MtkAudioAmplifiersPowerUp(A,&R)==STATUS_SUCCESS);
  C(MtkAudioAmplifiersRestore(A,&R)==STATUS_INVALID_DEVICE_STATE&&R.Status==STATUS_INVALID_DEVICE_STATE);
  C(MtkAudioAmplifiersPowerDown(A)==STATUS_SUCCESS);
  { unsigned H=Handles,Al=AllocCalls;memset(Chip,0,sizeof Chip);
    C(MtkAudioAmplifiersRestore(A,&R)==STATUS_SUCCESS&&R.Status==0&&R.Stage==MtkAudioStageAmpProfile&&R.Channel==2);
    C(R.Detail==MTK_AUDIO_AMP_PROFILE_APPLIED&&Handles==H&&AllocCalls==Al&&Resets[0]==2&&Resets[1]==2);
    C(Chip[0][4]==0x4103&&Chip[0][6]==0x04e8&&Chip[0][8]==0x0036&&Chip[0][0x50]==0&&Chip[0][5]==0x18);
    C(Chip[1][4]==0x4103&&Chip[1][6]==0x08e8&&Chip[1][8]==0x0037&&Chip[1][5]==0x30);
    C(MtkAudioAmplifiersPowerUp(A,&R)==STATUS_SUCCESS&&Chip[0][4]==0&&Chip[1][4]==0);
    C(MtkAudioAmplifiersPowerDown(A)==STATUS_SUCCESS); }
  /* A NACK during the second channel's profile (write 1 is its soft reset):
   * both left down, channel named. */
  WritesTo[0]=WritesTo[1]=0;FailWrite[1]=2;
  C(MtkAudioAmplifiersRestore(A,&R)==STATUS_IO_TIMEOUT&&R.Stage==MtkAudioStageAmpProfile&&R.Channel==1);
  C((Chip[0][4]&0x0103)==0x0103&&(Chip[1][4]&0x0103)==0x0103);FailWrite[1]=0;
  /* A failed soft reset is named as the identify stage, register 0. */
  WritesTo[0]=WritesTo[1]=0;FailWrite[1]=1;
  C(MtkAudioAmplifiersRestore(A,&R)==STATUS_IO_TIMEOUT&&R.Stage==MtkAudioStageAmpIdentify&&R.Channel==1);
  C((R.Detail>>24)==AwStartIoFailed&&((R.Detail>>16)&0xff)==0&&(Chip[0][4]&0x0103)==0x0103);FailWrite[1]=0;
  NoReset[0]=1;
  C(MtkAudioAmplifiersRestore(A,&R)==STATUS_DEVICE_NOT_READY&&R.Stage==MtkAudioStageAmpIdentify&&R.Channel==0);
  C((R.Detail>>24)==AwStartResetFailed&&(R.Detail&0xffff)==0x55aa);NoReset[0]=0;
  C(MtkAudioAmplifiersRestore(A,&R)==STATUS_SUCCESS);
  Irql=2;C(MtkAudioAmplifiersRestore(A,&R)==STATUS_INVALID_PARAMETER);Irql=0;
  C(MtkAudioAmplifiersRestore(NULL,&R)==STATUS_INVALID_PARAMETER);
  C(MtkAudioAmplifiersPowerUp(A,&R)==STATUS_SUCCESS);
  MtkAudioAmplifiersClose(A);C(Chip[0][4]==0x0103&&Chip[1][4]==0x0103);Released();
  /* No aw882xx_acf.bin in the driver directory: Start-time Open succeeds
   * without a profile. Both amplifiers get only the stock stop sequence
   * (mute, amppd, pwd), and PowerUp keeps them down without any I/O. */
  Reset();FailOpen=1;Chip[0][4]=Chip[1][4]=0x4000;Chip[0][6]=Chip[1][6]=0x1234;
  C(Open(&A,&R,Conn)==STATUS_SUCCESS&&A&&R.Status==0&&R.Stage==MtkAudioStageFirmware&&R.Channel==2);
  C(R.Detail==MTK_AUDIO_AMP_PROFILE_ABSENT&&!MtkAudioAmplifiersProfiled(A));
  /* The soft reset discarded the stale 0x06 left by an earlier session. */
  C(Chip[0][4]==0x4103&&Chip[1][4]==0x4103&&!Chip[0][6]&&!Chip[1][6]&&Resets[0]==1&&Resets[1]==1);
  C(WritesTo[0]==4&&WritesTo[1]==4&&Handles==1&&Closed==1&&Allocs==1&&!Frees&&Leases==10);
  { unsigned W0=WritesTo[0],W1=WritesTo[1],L=Leases,Z=Sleeps;
    C(MtkAudioAmplifiersPowerUp(A,&R)==STATUS_SUCCESS&&R.Status==0&&R.Stage==MtkAudioStageAmpPower);
    C(R.Detail==MTK_AUDIO_AMP_PROFILE_ABSENT&&WritesTo[0]==W0&&WritesTo[1]==W1&&Leases==L&&Sleeps==Z);
    C(Chip[0][4]==0x4103&&Chip[1][4]==0x4103);
    C(MtkAudioAmplifiersPowerDown(A)==STATUS_SUCCESS&&Chip[0][4]==0x4103&&Chip[1][4]==0x4103); }
  /* Restore without a profile re-applies only the stop sequence, no file. */
  { unsigned H=Handles;Chip[0][4]=Chip[1][4]=0;WritesTo[0]=WritesTo[1]=0;
    C(MtkAudioAmplifiersRestore(A,&R)==STATUS_SUCCESS&&R.Detail==MTK_AUDIO_AMP_PROFILE_ABSENT&&Handles==H);
    C(Chip[0][4]==0x4103&&Chip[1][4]==0x4103&&WritesTo[0]==4&&WritesTo[1]==4);
    FailWrite[0]=2;WritesTo[0]=0;
    C(MtkAudioAmplifiersRestore(A,&R)==STATUS_IO_TIMEOUT&&R.Stage==MtkAudioStageAmpPower&&R.Channel==0);
    FailWrite[0]=1;WritesTo[0]=0;
    C(MtkAudioAmplifiersRestore(A,&R)==STATUS_IO_TIMEOUT&&R.Stage==MtkAudioStageAmpIdentify&&R.Channel==0);
    C((Chip[0][4]&0x0103)==0x0103);FailWrite[0]=0; }
  MtkAudioAmplifiersClose(A);Released();C(!MtkAudioAmplifiersProfiled(NULL));
  /* A failed stop-sequence write fails Open, names the channel, frees all. */
  for(unsigned Ch=0;Ch<2;Ch++){
    Reset();FailOpen=1;FailWrite[Ch]=Ch?3:2;A=(MTK_AUDIO_AMPLIFIERS *)(uintptr_t)1;
    C(Open(&A,&R,Conn)==STATUS_IO_TIMEOUT&&!A&&R.Status==STATUS_IO_TIMEOUT&&R.Stage==MtkAudioStageAmpPower);
    C(R.Channel==Ch&&(R.Detail>>24)==AwStartIoFailed&&((R.Detail>>16)&0xff)==4);Released();
  }
  /* Second channel never locks: both left down, stage/channel/code reported. */
  Reset();C(Open(&A,&R,Conn)==STATUS_SUCCESS);PllNever[1]=1;
  C(MtkAudioAmplifiersPowerUp(A,&R)==STATUS_DEVICE_NOT_READY&&R.Stage==MtkAudioStageAmpPower&&R.Channel==1);
  C((R.Detail>>24)==AwStartPllUnlocked&&(Chip[0][4]&0x0103)==0x0103&&(Chip[1][4]&0x0103)==0x0103);
  MtkAudioAmplifiersClose(A);Released();
  /* Whatever state an earlier OS session, driver or firmware left (the
   * amplifiers keep battery power across a warm restart), Open ends in the
   * same register state as from power-on defaults, and PowerUp/Restore
   * behave the same: 0 cold, 1 already booted (powered, unmuted, other
   * volume, TX on, channels swapped, registers outside profile 0 changed),
   * 2 powered down, 3 muted. */
  { static uint16_t Cold[2][256];
    for(unsigned Prior=0;Prior<4;Prior++){
      Reset();memcpy(Chip[0],Defaults,sizeof Defaults);memcpy(Chip[1],Defaults,sizeof Defaults);
      for(unsigned Ch=0;Ch<2&&Prior;Ch++){
        Chip[Ch][0x60]=0xbeef;Chip[Ch][0x50]=0x1111;Chip[Ch][0x13]=0x2142;
        if(Prior==1){Chip[Ch][4]=0x0000;Chip[Ch][5]=0x0200;Chip[Ch][6]=Ch?0x04e8:0x08e8;Chip[Ch][8]=0x0076;}
        if(Prior==2)Chip[Ch][4]=0x0003;
        if(Prior==3)Chip[Ch][4]=0x4100;
      }
      C(Open(&A,&R,Conn)==STATUS_SUCCESS&&R.Status==0&&MtkAudioAmplifiersProfiled(A));
      C(Resets[0]==1&&Resets[1]==1&&Chip[0][4]==0x4103&&Chip[1][4]==0x4103);
      /* The render record's view: the state found before the reset and the
       * registers the reset changed (I2SCFG1 always; SYSCTRL, SYSCTRL2,
       * I2SCTRL1 and I2SCTRL3 when already booted). */
      { static const uint32_t Changed[4]={0,0x0370,0x0210,0x0210};
        static const uint16_t Ctrl[4]={0x4003,0x0000,0x0003,0x4100};
        MTK_RENDER_DIAG_AMP_INFO Info[2];MTK_RENDER_DIAG_AMP Found[2];MtkAudioAmplifiersDescribe(A,Info,Found);
        for(unsigned Ch=0;Ch<2;Ch++){
          C(Found[Ch].Status==0&&Found[Ch].Valid==0xffff&&Found[Ch].Ms==MTK_RENDER_DIAG_NO_TIME&&Found[Ch].Reset==Changed[Prior]);
          C(Found[Ch].Value[0]==0x2113&&Found[Ch].Value[1]==0x0311&&Found[Ch].Value[4]==Ctrl[Prior]&&Found[Ch].Value[9]==(Prior?0x2142:0));
          C(Info[Ch].ChipId==0x2113&&Info[Ch].ResetCode==AwStartDone&&Info[Ch].ProfileCode==AwStartDone&&Info[Ch].ProfileWritten);
          C(!Info[Ch].PowerUps&&(Changed[Prior]&MTK_RENDER_DIAG_AMP_CONFIG_MASK)==Changed[Prior]);
        }
      }
      C(Chip[0][6]==0x04e8&&Chip[1][6]==0x08e8&&Chip[0][0x60]==0x0123&&!Chip[0][0x50]&&!Chip[1][0x13]);
      if(!Prior)memcpy(Cold,Chip,sizeof Cold);else C(!memcmp(Chip,Cold,sizeof Cold));
      C(MtkAudioAmplifiersPowerUp(A,&R)==STATUS_SUCCESS&&Chip[0][4]==0&&Chip[1][4]==0);
      { MTK_RENDER_DIAG_AMP_INFO Info[2];MtkAudioAmplifiersDescribe(A,Info,NULL);
        C(Info[0].PowerUps==1&&Info[1].PowerUps==1&&Info[1].PowerCode==AwStartDone&&!Info[1].PowerStatus); }
      C(MtkAudioAmplifiersPowerDown(A)==STATUS_SUCCESS);
      /* The same prior states met by Restore (D0 without a power loss). */
      for(unsigned Ch=0;Ch<2&&Prior;Ch++){Chip[Ch][0x60]=0xbeef;Chip[Ch][4]=Prior==1?0:Prior==2?3:0x4100;}
      C(MtkAudioAmplifiersRestore(A,&R)==STATUS_SUCCESS&&!memcmp(Chip,Cold,sizeof Cold));
      MtkAudioAmplifiersClose(A);Released();
    }
  }
  /* Diagnostic reads: one leased target, the fixed register list, no write;
   * a failing read is reported in the snapshot and changes nothing else. */
  { MTK_RENDER_DIAG_AMP O;MTK_RENDER_DIAG_AMP_INFO Info[2];MTK_RENDER_DIAG_AMP Found[2];
    Reset();memcpy(Chip[0],Defaults,sizeof Defaults);memcpy(Chip[1],Defaults,sizeof Defaults);FailRead[0]=FailRead[1]=0x22;
    C(Open(&A,&R,Conn)==STATUS_SUCCESS&&R.Status==0&&R.Detail==MTK_AUDIO_AMP_PROFILE_APPLIED&&Chip[0][4]==0x4103&&Chip[1][6]==0x08e8);
    MtkAudioAmplifiersDescribe(A,Info,Found);
    C(Found[0].Status==(uint32_t)STATUS_IO_DEVICE_ERROR&&Found[0].Valid==0x1fff&&!Found[0].Reset&&Found[1].Valid==0x1fff);
    FailRead[0]=FailRead[1]=0;
    unsigned W0=WritesTo[0],W1=WritesTo[1],L=Leases;
    C(MtkAudioAmplifiersObserve(A,1,&O)==STATUS_SUCCESS&&O.Status==0&&O.Valid==0xffff&&O.Ms==MTK_RENDER_DIAG_NO_TIME);
    C(O.Value[0]==0x2113&&O.Value[1]==0x0311&&O.Value[4]==0x4103&&O.Value[6]==0x08e8&&!O.Reset&&Leases==L+1);
    FailRead[0]=0x22;
    C(MtkAudioAmplifiersObserve(A,0,&O)==STATUS_IO_DEVICE_ERROR&&O.Status==(uint32_t)STATUS_IO_DEVICE_ERROR&&O.Valid==0x1fff);
    FailRead[0]=0;
    C(MtkAudioAmplifiersObserve(A,2,&O)==STATUS_INVALID_PARAMETER&&O.Status==0xc000000du&&!O.Valid);
    Irql=2;C(MtkAudioAmplifiersObserve(A,0,&O)==STATUS_INVALID_PARAMETER&&!O.Valid);Irql=0;
    C(MtkAudioAmplifiersObserve(NULL,0,&O)==STATUS_INVALID_PARAMETER&&MtkAudioAmplifiersObserve(A,0,NULL)==STATUS_INVALID_PARAMETER);
    C(Leases==L+2&&WritesTo[0]==W0&&WritesTo[1]==W1);
    C(MtkAudioAmplifiersPowerUp(A,&R)==STATUS_SUCCESS&&Chip[0][4]==0&&Chip[1][4]==0);
    MtkAudioAmplifiersClose(A);Released();
    MtkAudioAmplifiersDescribe(NULL,Info,Found);
    C(!Info[1].ChipId&&!Info[0].PowerUps&&Found[0].Status==0xc000000du&&!Found[1].Valid); }
  /* Each Open failure releases everything it created and names its stage. */
  struct {int Case;NTSTATUS Status;ULONG Stage;} Cases[]={
    {0,STATUS_INSUFFICIENT_RESOURCES,MtkAudioStageAmpOpen},{1,STATUS_INSUFFICIENT_RESOURCES,MtkAudioStageAmpOpen},
    {2,STATUS_NO_SUCH_DEVICE,MtkAudioStageAmpOpen},{3,STATUS_NO_SUCH_DEVICE,MtkAudioStageAmpIdentify},
    {4,STATUS_NO_SUCH_DEVICE,MtkAudioStageAmpIdentify},{5,STATUS_UNSUCCESSFUL,MtkAudioStageFirmware},
    {6,STATUS_IO_DEVICE_ERROR,MtkAudioStageFirmware},{7,STATUS_INVALID_IMAGE_FORMAT,MtkAudioStageFirmware},
    {8,STATUS_INVALID_IMAGE_FORMAT,MtkAudioStageFirmware},{9,STATUS_INVALID_IMAGE_FORMAT,MtkAudioStageFirmware},
    {10,STATUS_INSUFFICIENT_RESOURCES,MtkAudioStageFirmware},{11,STATUS_END_OF_FILE,MtkAudioStageFirmware},
    {12,STATUS_INVALID_IMAGE_FORMAT,MtkAudioStageFirmware},{13,STATUS_IO_TIMEOUT,MtkAudioStageAmpProfile},
    {14,STATUS_IO_TIMEOUT,MtkAudioStageAmpProfile},{15,STATUS_IO_TIMEOUT,MtkAudioStageAmpIdentify},
    {16,STATUS_DEVICE_NOT_READY,MtkAudioStageAmpIdentify}};
  for(unsigned I=0;I<sizeof Cases/sizeof Cases[0];I++){
    Reset();
    switch(Cases[I].Case){
      case 0:FailAllocAt=1;break;case 1:FailCreate=1;break;case 2:AcquireStatus=STATUS_NO_SUCH_DEVICE;break;
      case 3:BadId=1;break;case 4:BadId=2;break;case 5:FailDir=1;break;case 6:FailOpen=2;break;
      case 7:FileSize=0;break;case 8:FileSize=0x10001;break;case 9:Directory=1;break;
      case 10:FailAllocAt=2;break;case 11:ShortRead=1;break;case 12:PairFail=1;break;
      case 13:FailWrite[0]=2;break;case 14:FailWrite[1]=2;break;
      case 15:FailWrite[0]=1;break;case 16:NoReset[1]=1;break;
    }
    A=(MTK_AUDIO_AMPLIFIERS *)(uintptr_t)1;
    C(Open(&A,&R,Conn)==Cases[I].Status&&!A&&R.Status==Cases[I].Status&&R.Stage==Cases[I].Stage);
    Released();
    if(Cases[I].Case==13)C((Chip[0][4]&0x0103)==0x0103&&R.Channel==0);
    if(Cases[I].Case==14)C((Chip[0][4]&0x0103)==0x0103&&(Chip[1][4]&0x0103)==0x0103&&R.Channel==1);
    /* Reset failures: no profile, no file access, both given the stop sequence. */
    if(Cases[I].Case==15)C(R.Channel==0&&(R.Detail>>24)==AwStartIoFailed&&!Resets[0]&&!Resets[1]&&Handles==0);
    if(Cases[I].Case==16)C(R.Channel==1&&(R.Detail>>24)==AwStartResetFailed&&(R.Detail&0xffff)==0x55aa&&
                         Resets[0]==1&&(Chip[0][4]&0x0103)==0x0103&&Handles==0);
  }
  Reset();Irql=2;C(Open(&A,&R,Conn)==STATUS_INVALID_PARAMETER&&!AllocCalls);Irql=0;
  C(MtkAudioAmplifiersOpen(&Fdo,&Pdo,NULL,&Conn[1],&A,&R)==STATUS_INVALID_PARAMETER);
  C(MtkAudioAmplifiersPowerUp(NULL,&R)==STATUS_INVALID_PARAMETER&&MtkAudioAmplifiersPowerDown(NULL)==STATUS_INVALID_PARAMETER);
  MtkAudioAmplifiersClose(NULL);
  /* Diagnostic record: four DWORDs, then the time in whole seconds since
   * 1970, under Device Parameters, key closed. */
  Reset();Sets=0;Flushes=0;Now=116444736000000000LL+INT64_C(1700000000)*10000000+9999999;
  MtkAudioRecordStart(&Pdo,2,STATUS_DEVICE_NOT_READY,0x03000170u,0x12u);
  C(KeysOpened==1&&Sets==4&&NamesOk&&SetValues[0]==2&&SetValues[1]==(ULONG)STATUS_DEVICE_NOT_READY&&
    SetValues[2]==0x03000170u&&SetValues[3]==0x12u&&Handles==Closed&&TimeSets==1&&TimeValue==1700000000u);
  C(Flushes==1); /* flushed: on disk before a hang or reset */
  Sets=0;Now=1;MtkAudioRecordStart(&Pdo,0,0,0,0);C(Sets==4&&TimeSets==2&&!TimeValue&&Flushes==2); /* clock before 1970 */
  Sets=0;KeyFail=1;MtkAudioRecordStart(&Pdo,0,0,0,0);C(!Sets);KeyFail=0;
  Irql=2;MtkAudioRecordStart(&Pdo,0,0,0,0);C(!Sets);Irql=0;MtkAudioRecordStart(NULL,0,0,0,0);C(!Sets&&TimeSets==2&&Flushes==2);
  MtkAudioRecordStartCleanup(&Pdo,STATUS_IO_TIMEOUT,STATUS_DEVICE_NOT_READY);
  C(CleanupSets==2&&CleanupValues[0]==(ULONG)STATUS_IO_TIMEOUT&&CleanupValues[1]==(ULONG)STATUS_DEVICE_NOT_READY&&
    !Sets&&TimeSets==2&&Flushes==3&&Handles==Closed);
  Irql=2;MtkAudioRecordStartCleanup(&Pdo,STATUS_IO_TIMEOUT,STATUS_DEVICE_NOT_READY);Irql=0;
  C(CleanupSets==2&&Flushes==3);
  /* Render record: one REG_BINARY under Device Parameters, flushed, key
   * closed; nothing at DISPATCH, without a PDO or record, or without the key. */
  { MTK_RENDER_DIAG_RECORD D;memset(&D,0,sizeof D);D.Magic=MTK_RENDER_DIAG_MAGIC;D.Size=sizeof D;D.Sequence=9;
    Reset();Flushes=RenderSets=KeysOpened=0;
    MtkAudioRecordRender(&Pdo,&D,sizeof D);
    C(RenderSets==1&&Flushes==1&&KeysOpened==1&&Handles==Closed&&!memcmp(RenderValue,&D,sizeof D));
    RenderSetStatus=STATUS_INSUFFICIENT_RESOURCES;MtkAudioRecordRender(&Pdo,&D,sizeof D);
    C(RenderSets==1&&Flushes==1&&KeysOpened==2&&Handles==Closed);RenderSetStatus=0;
    KeyFail=1;MtkAudioRecordRender(&Pdo,&D,sizeof D);C(RenderSets==1);KeyFail=0;
    Irql=2;MtkAudioRecordRender(&Pdo,&D,sizeof D);Irql=0;
    MtkAudioRecordRender(NULL,&D,sizeof D);MtkAudioRecordRender(&Pdo,NULL,sizeof D);MtkAudioRecordRender(&Pdo,&D,0);
    C(RenderSets==1&&KeysOpened==2&&Flushes==1&&Handles==Closed); }
  /* No record touches the attempt marker (AudioAttemptTest.c). */
  C(!MarkerPresent&&!MarkerBadType&&!Marker);
  printf("Audio hardware services (platform map, amplifiers, optional ACF staging, diagnostics): %u checks\n",Checks);
  return 0;
}
