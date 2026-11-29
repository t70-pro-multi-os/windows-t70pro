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
static uint32_t Pages[T70AudioRegions][0x400];static unsigned Maps,Unmaps,FailMapAt;
static const uint64_t Bases[T70AudioRegions]={0x10006000,0x10001000,0x10000000,0x1000c000,0x10005000};
void *MmMapIoSpaceEx(PHYSICAL_ADDRESS P,size_t N,ULONG F){
  C(N==0x1000&&F==(PAGE_READONLY|PAGE_NOCACHE));
  for(unsigned R=0;R<T70AudioRegions;R++)if((uint64_t)P.QuadPart==Bases[R]){if(++Maps==FailMapAt)return NULL;return Pages[R];}
  C(0);return NULL;
}
void MmUnmapIoSpace(void *V,size_t N){C(N==0x1000);int Ok=0;for(unsigned R=0;R<T70AudioRegions;R++)Ok|=V==(void *)Pages[R];C(Ok);Unmaps++;}
ULONG READ_REGISTER_ULONG(volatile ULONG *P){
  for(unsigned R=0;R<T70AudioRegions;R++)if((uint32_t *)P>=Pages[R]&&(uint32_t *)P<Pages[R]+0x400)return *P;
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
  C(D==WdfGetDriver()&&!A&&F==&Fdo&&!L&&P==&Pdo);if(FailCreate)return STATUS_INSUFFICIENT_RESOURCES;
  Creates++;*Out=(WDFDEVICE)(uintptr_t)0x5678;return STATUS_SUCCESS;
}
void WdfObjectDelete(void *O){C(O==(void *)(uintptr_t)0x5678);Deletes++;}
NTSTATUS T70AwSpbResourcesAcquire(T70_AW_SPB_RESOURCES *O,const T70_AW_SPB_RESOURCE R[2]){
  C(!O->Open);
  for(unsigned I=0;I<2;I++)C(R[I].Device==(WDFDEVICE)(uintptr_t)0x5678&&R[I].Connection==Expected[I]&&
    R[I].ControllerBase==0x11e01000&&R[I].Address==0x34+I&&R[I].Channel==I);
  if(AcquireStatus)return AcquireStatus;
  O->Target[0].Target=(WDFIOTARGET)(uintptr_t)0xa0;O->Target[1].Target=(WDFIOTARGET)(uintptr_t)0xa1;O->Open=1;Acquires++;return 0;
}
NTSTATUS T70AwSpbResourcesRelease(T70_AW_SPB_RESOURCES *O){C(O->Open&&!O->Target[0].ActiveUses&&!O->Target[1].ActiveUses);O->Open=0;Releases++;return 0;}
NTSTATUS T70AwSpbTargetBegin(T70_AW_SPB_TARGET_OWNER *O){C(O->Target&&!O->ActiveUses);O->ActiveUses++;Leases++;return 0;}
NTSTATUS T70AwSpbTargetEnd(T70_AW_SPB_TARGET_OWNER *O){C(O->ActiveUses==1);O->ActiveUses--;return 0;}
static unsigned BadId;
NTSTATUS T70AwSpbIdentify88261(WDFIOTARGET T,USHORT *Id){
  unsigned Ch=(unsigned)((uintptr_t)T-0xa0);C(Ch<2&&Id);
  if(BadId==Ch+1)return STATUS_NO_SUCH_DEVICE;*Id=0x2113;return 0;
}
static uint16_t Chip[2][256];static unsigned FailWrite[2],WritesTo[2],PllNever[2];
NTSTATUS T70AwSpbReadRegister(WDFIOTARGET T,USHORT R,USHORT *V){
  unsigned Ch=(unsigned)((uintptr_t)T-0xa0);C(Ch<2&&R<256&&Irql==0);
  if(R==1){*V=PllNever[Ch]?0x0200:0x0311;return 0;}*V=Chip[Ch][R];return 0;
}
NTSTATUS T70AwSpbWriteRegister(WDFIOTARGET T,USHORT R,USHORT V){
  unsigned Ch=(unsigned)((uintptr_t)T-0xa0);C(Ch<2&&R<256);
  if(++WritesTo[Ch]==FailWrite[Ch])return STATUS_IO_TIMEOUT;Chip[Ch][R]=V;return 0;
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
NTSTATUS ZwClose(HANDLE H){C(H);Closed++;return 0;}
int T70AwPairProfileView(const void *Acf,size_t Bytes,uint64_t Base,uint16_t A0,uint16_t A1,uint16_t Profile,T70_AW_PAIR_PROFILE_VIEW *V){
  C(Bytes==(size_t)FileSize&&!memcmp(Acf,AcfFile,Bytes)&&Base==0x11e01000&&A0==0x34&&A1==0x35&&Profile==0&&V);
  if(PairFail)return 0;memset(V,0,sizeof *V);
  for(unsigned I=0;I<2;I++){V->Channel[I].Section.Data=Bins[I];V->Channel[I].Section.Length=BinBytes[I];}
  V->RegisterProfileCount=2;return 1;
}
NTSTATUS IoOpenDeviceRegistryKey(PDEVICE_OBJECT D,ULONG T,ULONG A,HANDLE *K){
  C(D==&Pdo&&T==PLUGPLAY_REGKEY_DEVICE&&A==KEY_SET_VALUE);if(KeyFail)return STATUS_UNSUCCESSFUL;
  KeysOpened++;Handles++;*K=(HANDLE)(uintptr_t)0xe1;return 0;
}
NTSTATUS ZwSetValueKey(HANDLE K,UNICODE_STRING *N,ULONG Title,ULONG Type,void *Data,ULONG Size){
  static const char *Names[4]={"T70StartStage","T70StartStatus","T70StartLocation","T70StartValue"};
  C(K==(HANDLE)(uintptr_t)0xe1&&!Title&&Type==REG_DWORD&&Size==4&&Sets<4);
  NamesOk&=NameIs(N,Names[Sets]);memcpy(&SetValues[Sets],Data,4);Sets++;return 0;
}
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
  PllNever[0]=PllNever[1]=0;Sleeps=0;FileSize=sizeof AcfFile;Handles=Closed=FailOpen=FailDir=ShortRead=Directory=PairFail=0;
}
static NTSTATUS Open(T70_AUDIO_AMPLIFIERS **A,T70_AUDIO_AMP_RESULT *R,CM_PARTIAL_RESOURCE_DESCRIPTOR *Conn){
  Expected[0]=&Conn[0];Expected[1]=&Conn[1];return T70AudioAmplifiersOpen(&Fdo,&Pdo,&Conn[0],&Conn[1],A,R);
}
static void Released(void){C(Allocs==Frees&&Creates==Deletes&&Acquires==Releases&&Handles==Closed);}
int main(void){
  Fdo.DriverObject=&Driver;
  /* Read-only platform verification maps five pages and unmaps them all. */
  T70_AUDIO_PLATFORM_RESULT P;
  Reset();GoodPlatform();C(T70AudioPlatformVerify(&P)==STATUS_SUCCESS&&P.Code==T70AudioPlatformReady&&Maps==5&&Unmaps==5);
  Reset();GoodPlatform();Pages[0][0x170/4]=0;C(T70AudioPlatformVerify(&P)==STATUS_DEVICE_NOT_READY&&P.Code==T70AudioPlatformDomainOff&&P.Offset==0x170&&Unmaps==5);
  Reset();GoodPlatform();Pages[4][0x360/4]=0;C(T70AudioPlatformVerify(&P)==STATUS_DEVICE_NOT_READY&&P.Code==T70AudioPlatformPinmux&&P.Region==4);
  for(unsigned K=1;K<=5;K++){Reset();GoodPlatform();FailMapAt=K;C(T70AudioPlatformVerify(&P)==STATUS_INSUFFICIENT_RESOURCES&&Unmaps==K-1);}
  Reset();Irql=2;C(T70AudioPlatformVerify(&P)==STATUS_INVALID_PARAMETER&&!Maps);Irql=0;
  C(T70AudioPlatformVerify(NULL)==STATUS_INVALID_PARAMETER);
  /* Amplifier owner: identify, stage ACF from the driver directory, apply both profiles. */
  static const uint16_t Rec0[][2]={{0x04,0x0000},{0x06,0x04e8},{0x08,0x0076},{0x50,0x1111},{0x05,0x0018}};
  static const uint16_t Rec1[][2]={{0x04,0x0002},{0x06,0x08e8},{0x08,0x0077},{0x05,0x0030}};
  BinBytes[0]=MakeBin(Bins[0],Rec0,5);BinBytes[1]=MakeBin(Bins[1],Rec1,4);
  for(unsigned I=0;I<sizeof AcfFile;I++)AcfFile[I]=(uint8_t)(I*7);
  CM_PARTIAL_RESOURCE_DESCRIPTOR Conn[2]={0};T70_AUDIO_AMPLIFIERS *A=NULL;T70_AUDIO_AMP_RESULT R;
  Reset();C(Open(&A,&R,Conn)==STATUS_SUCCESS&&A&&R.Status==0);
  C(R.Stage==T70AudioStageAmpProfile&&R.Detail==T70_AUDIO_AMP_PROFILE_APPLIED&&T70AudioAmplifiersProfiled(A));
  C(Creates==1&&Acquires==1&&Handles==2&&Closed==2&&Allocs==2&&Frees==0); /* ACF kept for Restore */
  C(Chip[0][4]==0x4103&&Chip[0][6]==0x04e8&&Chip[0][8]==0x0036&&Chip[0][0x50]==0&&Chip[0][5]==0x18);
  C(Chip[1][4]==0x4103&&Chip[1][6]==0x08e8&&Chip[1][8]==0x0037&&Chip[1][5]==0x30);
  C(T70AudioAmplifiersPowerUp(A,&R)==STATUS_SUCCESS&&Chip[0][4]==0&&Chip[1][4]==0&&Sleeps==4);
  C(T70AudioAmplifiersPowerDown(A)==STATUS_SUCCESS&&Chip[0][4]==0x0103&&Chip[1][4]==0x0103);
  /* Restore after a power loss (Fast Startup/hibernate): refused while the
   * amplifiers are up; once down, profile 0 is re-applied from the retained
   * copy with no file access, leaving both powered down and muted. */
  C(T70AudioAmplifiersPowerUp(A,&R)==STATUS_SUCCESS);
  C(T70AudioAmplifiersRestore(A,&R)==STATUS_INVALID_DEVICE_STATE&&R.Status==STATUS_INVALID_DEVICE_STATE);
  C(T70AudioAmplifiersPowerDown(A)==STATUS_SUCCESS);
  { unsigned H=Handles,Al=AllocCalls;memset(Chip,0,sizeof Chip);
    C(T70AudioAmplifiersRestore(A,&R)==STATUS_SUCCESS&&R.Status==0&&R.Stage==T70AudioStageAmpProfile&&R.Channel==2);
    C(R.Detail==T70_AUDIO_AMP_PROFILE_APPLIED&&Handles==H&&AllocCalls==Al);
    C(Chip[0][4]==0x4103&&Chip[0][6]==0x04e8&&Chip[0][8]==0x0036&&Chip[0][0x50]==0&&Chip[0][5]==0x18);
    C(Chip[1][4]==0x4103&&Chip[1][6]==0x08e8&&Chip[1][8]==0x0037&&Chip[1][5]==0x30);
    C(T70AudioAmplifiersPowerUp(A,&R)==STATUS_SUCCESS&&Chip[0][4]==0&&Chip[1][4]==0);
    C(T70AudioAmplifiersPowerDown(A)==STATUS_SUCCESS); }
  /* A NACK during the second channel's profile: both left down, channel named. */
  WritesTo[0]=WritesTo[1]=0;FailWrite[1]=2;
  C(T70AudioAmplifiersRestore(A,&R)==STATUS_IO_TIMEOUT&&R.Stage==T70AudioStageAmpProfile&&R.Channel==1);
  C((Chip[0][4]&0x0103)==0x0103&&(Chip[1][4]&0x0103)==0x0103);FailWrite[1]=0;
  C(T70AudioAmplifiersRestore(A,&R)==STATUS_SUCCESS);
  Irql=2;C(T70AudioAmplifiersRestore(A,&R)==STATUS_INVALID_PARAMETER);Irql=0;
  C(T70AudioAmplifiersRestore(NULL,&R)==STATUS_INVALID_PARAMETER);
  C(T70AudioAmplifiersPowerUp(A,&R)==STATUS_SUCCESS);
  T70AudioAmplifiersClose(A);C(Chip[0][4]==0x0103&&Chip[1][4]==0x0103);Released();
  /* No aw882xx_acf.bin in the driver directory: Start-time Open succeeds
   * without a profile. Both amplifiers get only the stock stop sequence
   * (mute, amppd, pwd), and PowerUp keeps them down without any I/O. */
  Reset();FailOpen=1;Chip[0][4]=Chip[1][4]=0x4000;Chip[0][6]=Chip[1][6]=0x1234;
  C(Open(&A,&R,Conn)==STATUS_SUCCESS&&A&&R.Status==0&&R.Stage==T70AudioStageFirmware&&R.Channel==2);
  C(R.Detail==T70_AUDIO_AMP_PROFILE_ABSENT&&!T70AudioAmplifiersProfiled(A));
  C(Chip[0][4]==0x4103&&Chip[1][4]==0x4103&&Chip[0][6]==0x1234&&Chip[1][6]==0x1234);
  C(WritesTo[0]==3&&WritesTo[1]==3&&Handles==1&&Closed==1&&Allocs==1&&!Frees&&Leases==4);
  { unsigned W0=WritesTo[0],W1=WritesTo[1],L=Leases,Z=Sleeps;
    C(T70AudioAmplifiersPowerUp(A,&R)==STATUS_SUCCESS&&R.Status==0&&R.Stage==T70AudioStageAmpPower);
    C(R.Detail==T70_AUDIO_AMP_PROFILE_ABSENT&&WritesTo[0]==W0&&WritesTo[1]==W1&&Leases==L&&Sleeps==Z);
    C(Chip[0][4]==0x4103&&Chip[1][4]==0x4103);
    C(T70AudioAmplifiersPowerDown(A)==STATUS_SUCCESS&&Chip[0][4]==0x4103&&Chip[1][4]==0x4103); }
  /* Restore without a profile re-applies only the stop sequence, no file. */
  { unsigned H=Handles;Chip[0][4]=Chip[1][4]=0;WritesTo[0]=WritesTo[1]=0;
    C(T70AudioAmplifiersRestore(A,&R)==STATUS_SUCCESS&&R.Detail==T70_AUDIO_AMP_PROFILE_ABSENT&&Handles==H);
    C(Chip[0][4]==0x0103&&Chip[1][4]==0x0103&&WritesTo[0]==3&&WritesTo[1]==3);
    FailWrite[0]=1;WritesTo[0]=0;
    C(T70AudioAmplifiersRestore(A,&R)==STATUS_IO_TIMEOUT&&R.Stage==T70AudioStageAmpPower&&R.Channel==0);FailWrite[0]=0; }
  T70AudioAmplifiersClose(A);Released();C(!T70AudioAmplifiersProfiled(NULL));
  /* A failed stop-sequence write fails Open, names the channel, frees all. */
  for(unsigned Ch=0;Ch<2;Ch++){
    Reset();FailOpen=1;FailWrite[Ch]=Ch?2:1;A=(T70_AUDIO_AMPLIFIERS *)(uintptr_t)1;
    C(Open(&A,&R,Conn)==STATUS_IO_TIMEOUT&&!A&&R.Status==STATUS_IO_TIMEOUT&&R.Stage==T70AudioStageAmpPower);
    C(R.Channel==Ch&&(R.Detail>>24)==T70AwStartIoFailed&&((R.Detail>>16)&0xff)==4);Released();
  }
  /* Second channel never locks: both left down, stage/channel/code reported. */
  Reset();C(Open(&A,&R,Conn)==STATUS_SUCCESS);PllNever[1]=1;
  C(T70AudioAmplifiersPowerUp(A,&R)==STATUS_DEVICE_NOT_READY&&R.Stage==T70AudioStageAmpPower&&R.Channel==1);
  C((R.Detail>>24)==T70AwStartPllUnlocked&&(Chip[0][4]&0x0103)==0x0103&&(Chip[1][4]&0x0103)==0x0103);
  T70AudioAmplifiersClose(A);Released();
  /* Each Open failure releases everything it created and names its stage. */
  struct {int Case;NTSTATUS Status;ULONG Stage;} Cases[]={
    {0,STATUS_INSUFFICIENT_RESOURCES,T70AudioStageAmpOpen},{1,STATUS_INSUFFICIENT_RESOURCES,T70AudioStageAmpOpen},
    {2,STATUS_NO_SUCH_DEVICE,T70AudioStageAmpOpen},{3,STATUS_NO_SUCH_DEVICE,T70AudioStageAmpIdentify},
    {4,STATUS_NO_SUCH_DEVICE,T70AudioStageAmpIdentify},{5,STATUS_UNSUCCESSFUL,T70AudioStageFirmware},
    {6,STATUS_IO_DEVICE_ERROR,T70AudioStageFirmware},{7,STATUS_INVALID_IMAGE_FORMAT,T70AudioStageFirmware},
    {8,STATUS_INVALID_IMAGE_FORMAT,T70AudioStageFirmware},{9,STATUS_INVALID_IMAGE_FORMAT,T70AudioStageFirmware},
    {10,STATUS_INSUFFICIENT_RESOURCES,T70AudioStageFirmware},{11,STATUS_END_OF_FILE,T70AudioStageFirmware},
    {12,STATUS_INVALID_IMAGE_FORMAT,T70AudioStageFirmware},{13,STATUS_IO_TIMEOUT,T70AudioStageAmpProfile},
    {14,STATUS_IO_TIMEOUT,T70AudioStageAmpProfile}};
  for(unsigned I=0;I<sizeof Cases/sizeof Cases[0];I++){
    Reset();
    switch(Cases[I].Case){
      case 0:FailAllocAt=1;break;case 1:FailCreate=1;break;case 2:AcquireStatus=STATUS_NO_SUCH_DEVICE;break;
      case 3:BadId=1;break;case 4:BadId=2;break;case 5:FailDir=1;break;case 6:FailOpen=2;break;
      case 7:FileSize=0;break;case 8:FileSize=0x10001;break;case 9:Directory=1;break;
      case 10:FailAllocAt=2;break;case 11:ShortRead=1;break;case 12:PairFail=1;break;
      case 13:FailWrite[0]=2;break;case 14:FailWrite[1]=1;break;
    }
    A=(T70_AUDIO_AMPLIFIERS *)(uintptr_t)1;
    C(Open(&A,&R,Conn)==Cases[I].Status&&!A&&R.Status==Cases[I].Status&&R.Stage==Cases[I].Stage);
    Released();
    if(Cases[I].Case==13)C((Chip[0][4]&0x0103)==0x0103&&R.Channel==0);
    if(Cases[I].Case==14)C((Chip[0][4]&0x0103)==0x0103&&(Chip[1][4]&0x0103)==0x0103&&R.Channel==1);
  }
  Reset();Irql=2;C(Open(&A,&R,Conn)==STATUS_INVALID_PARAMETER&&!AllocCalls);Irql=0;
  C(T70AudioAmplifiersOpen(&Fdo,&Pdo,NULL,&Conn[1],&A,&R)==STATUS_INVALID_PARAMETER);
  C(T70AudioAmplifiersPowerUp(NULL,&R)==STATUS_INVALID_PARAMETER&&T70AudioAmplifiersPowerDown(NULL)==STATUS_INVALID_PARAMETER);
  T70AudioAmplifiersClose(NULL);
  /* Diagnostic record: four DWORDs under Device Parameters, key closed. */
  Reset();Sets=0;T70AudioRecordStart(&Pdo,2,STATUS_DEVICE_NOT_READY,0x03000170u,0x12u);
  C(KeysOpened==1&&Sets==4&&NamesOk&&SetValues[0]==2&&SetValues[1]==(ULONG)STATUS_DEVICE_NOT_READY&&
    SetValues[2]==0x03000170u&&SetValues[3]==0x12u&&Handles==Closed);
  Sets=0;KeyFail=1;T70AudioRecordStart(&Pdo,0,0,0,0);C(!Sets);KeyFail=0;
  Irql=2;T70AudioRecordStart(&Pdo,0,0,0,0);C(!Sets);Irql=0;T70AudioRecordStart(NULL,0,0,0,0);C(!Sets);
  printf("Audio hardware services (platform map, amplifiers, optional ACF staging, diagnostics): %u checks\n",Checks);
  return 0;
}
