// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#include <wdf.h>
#include <wdfminiport.h>
#include "AudioHardware.h"
#include "AwSpbResources.h"
#include "AwPairProfile.h"
#include "AwStart.h"
#include "../Tools/T70Delay.h"
#define MTK_AMP_TAG 0x706d4154u
#define MTK_ACF_TAG 0x66634154u
#define MTK_ACF_MAX 0x10000u
struct _MTK_AUDIO_AMPLIFIERS {
  WDFDEVICE Device;
  MTK_AW_SPB_RESOURCES Pair;
  BOOLEAN Powered;
  UCHAR StopPending; /* Channels whose last stop failed, independent of stream state. */
  BOOLEAN Profiled;  /* register profile 0 applied to both amplifiers */
  /* Validated aw882xx_acf.bin and its profile 0 view, kept from Open (only
   * when Profiled) so Restore never reads a file in the resume path. */
  void *Acf;
  MTK_AW_PAIR_PROFILE_VIEW View;
  /* Diagnostics only: Open/PowerUp results and the state found at Open. */
  MTK_RENDER_DIAG_AMP_INFO Info[2];
  MTK_RENDER_DIAG_AMP Found[2];
};
static int32_t AmpRead(void *Target,uint16_t Register,uint16_t *Value){
  USHORT V=0;NTSTATUS S=AwSpbReadRegister((WDFIOTARGET)Target,Register,&V);
  if(S==STATUS_SUCCESS)*Value=V;return S==STATUS_SUCCESS?0:(NT_SUCCESS(S)?STATUS_DEVICE_DATA_ERROR:S);
}
static int32_t AmpWrite(void *Target,uint16_t Register,uint16_t Value){
  NTSTATUS S=AwSpbWriteRegister((WDFIOTARGET)Target,Register,Value);
  return S==STATUS_SUCCESS?0:(NT_SUCCESS(S)?STATUS_DEVICE_DATA_ERROR:S);
}
static void AmpDelay(void *Unused,uint32_t Microseconds){
  LARGE_INTEGER Due;(void)Unused;
  Due.QuadPart=-(LONGLONG)Microseconds*10;
  (void)T70DelayThread(KernelMode,FALSE,&Due);
}
static int32_t ObserveRead(void *Target,uint16_t Register,uint16_t *Value){return AmpRead(Target,Register,Value);}
/* Bounded diagnostic reads of one leased target; never writes. */
static void Observe(MTK_AUDIO_AMPLIFIERS *A,unsigned Channel,MTK_RENDER_DIAG_AMP *Out){
  NTSTATUS S=AwSpbTargetBegin(&A->Pair.Target[Channel]);
  if(S!=STATUS_SUCCESS){MtkRenderDiagReadAmp(NULL,NULL,Out);Out->Status=(uint32_t)S;Out->Ms=MTK_RENDER_DIAG_NO_TIME;return;}
  MtkRenderDiagReadAmp(A->Pair.Target[Channel].Target,ObserveRead,Out);
  S=AwSpbTargetEnd(&A->Pair.Target[Channel]);
  if(S!=STATUS_SUCCESS&&!Out->Status)Out->Status=(uint32_t)S;
  Out->Ms=MTK_RENDER_DIAG_NO_TIME;
}
static void Keep(MTK_RENDER_DIAG_AMP_INFO *I,int Kind,const MTK_AW_START_RESULT *R){
  if(Kind==3){I->ResetCode=(uint16_t)R->Code;I->ResetValue=R->Value;}
  else if(Kind==0){I->ProfileCode=(uint16_t)R->Code;I->ProfileWritten=(uint16_t)R->Written;I->ProfileSkipped=(uint16_t)R->Skipped;}
  else if(Kind==1){
    I->PowerCode=(uint16_t)R->Code;I->PowerRegister=R->Register;I->PowerValue=R->Value;
    I->PowerStatus=(uint32_t)R->Status;if(R->Code==AwStartDone)I->PowerUps++;
  }
}
static NTSTATUS StartStatus(const MTK_AW_START_RESULT *R){
  if(R->Code==AwStartDone)return STATUS_SUCCESS;
  if(R->Code==AwStartIoFailed&&R->Status&&!NT_SUCCESS(R->Status))return R->Status;
  return R->Code==AwStartBadProfile?STATUS_INVALID_IMAGE_FORMAT:STATUS_DEVICE_NOT_READY;
}
static void Note(MTK_AUDIO_AMP_RESULT *Out,NTSTATUS S,ULONG Stage,ULONG Channel,ULONG Detail){
  if(Out){Out->Status=S;Out->Stage=Stage;Out->Channel=Channel;Out->Detail=Detail;}
}
/* Kind 0 applies Bin, 1 powers up, 2 powers down, 3 soft-resets, on one
 * leased target. */
static MTK_AW_START_RESULT Step(MTK_AUDIO_AMPLIFIERS *A,unsigned Channel,int Kind,const void *Bin,size_t Bytes){
  MTK_AW_START_RESULT R={AwStartInvalid,0,0,0,0,0,0};
  NTSTATUS S=AwSpbTargetBegin(&A->Pair.Target[Channel]);
  if(S!=STATUS_SUCCESS){R.Code=AwStartIoFailed;R.Status=S;return R;}
  MTK_AW_START_IO Io={A->Pair.Target[Channel].Target,AmpRead,AmpWrite,AmpDelay};
  R=Kind==0?Aw88261ApplyProfile(&Io,Bin,Bytes):Kind==1?Aw88261PowerUp(&Io):
    Kind==2?Aw88261PowerDown(&Io):Aw88261SoftReset(&Io);
  S=AwSpbTargetEnd(&A->Pair.Target[Channel]);
  if(S!=STATUS_SUCCESS&&R.Code==AwStartDone){R.Code=AwStartIoFailed;R.Status=S;}
  if(Kind!=2)Keep(&A->Info[Channel],Kind,&R);
  return R;
}
/* Optional stock firmware blob staged with the package (see MtkAudio.inf),
 * read the same way MtkConn reads its ROMs: relative to the driver image
 * directory. *Absent is set only when that directory has no such file; any
 * other failure (including a present but unreadable or oversized file) is an
 * error. */
static NTSTATUS LoadAcf(PDRIVER_OBJECT Driver,void **Data,ULONG *Bytes,BOOLEAN *Absent){
  HANDLE Directory=NULL,File=NULL;IO_STATUS_BLOCK Io;OBJECT_ATTRIBUTES Attributes;
  UNICODE_STRING Name;FILE_STANDARD_INFORMATION Info;void *Buffer=NULL;
  *Absent=FALSE;
  NTSTATUS S=IoGetDriverDirectory(Driver,DriverDirectoryImage,0,&Directory);
  if(S!=STATUS_SUCCESS)return NT_SUCCESS(S)?STATUS_UNSUCCESSFUL:S;
  RtlInitUnicodeString(&Name,L"aw882xx_acf.bin");
  InitializeObjectAttributes(&Attributes,&Name,OBJ_CASE_INSENSITIVE|OBJ_KERNEL_HANDLE|OBJ_DONT_REPARSE,Directory,NULL);
  S=ZwOpenFile(&File,FILE_READ_DATA|FILE_READ_ATTRIBUTES|SYNCHRONIZE,&Attributes,&Io,FILE_SHARE_READ,
               FILE_SYNCHRONOUS_IO_NONALERT|FILE_NON_DIRECTORY_FILE);
  ZwClose(Directory);
  if(S==STATUS_OBJECT_NAME_NOT_FOUND){*Absent=TRUE;return S;}
  if(S!=STATUS_SUCCESS)return NT_SUCCESS(S)?STATUS_UNSUCCESSFUL:S;
  S=ZwQueryInformationFile(File,&Io,&Info,sizeof Info,FileStandardInformation);
  if(S==STATUS_SUCCESS&&(Info.Directory||Info.EndOfFile.QuadPart<=0||Info.EndOfFile.QuadPart>MTK_ACF_MAX))
    S=STATUS_INVALID_IMAGE_FORMAT;
  if(S==STATUS_SUCCESS){
    Buffer=ExAllocatePool2(POOL_FLAG_PAGED,(SIZE_T)Info.EndOfFile.QuadPart,MTK_ACF_TAG);
    if(!Buffer)S=STATUS_INSUFFICIENT_RESOURCES;
  }
  if(S==STATUS_SUCCESS){
    LARGE_INTEGER Offset;Offset.QuadPart=0;
    S=ZwReadFile(File,NULL,NULL,NULL,&Io,Buffer,(ULONG)Info.EndOfFile.QuadPart,&Offset,NULL);
    if(S==STATUS_SUCCESS&&Io.Information!=(ULONG_PTR)Info.EndOfFile.QuadPart)S=STATUS_END_OF_FILE;
  }
  ZwClose(File);
  if(S!=STATUS_SUCCESS){if(Buffer)ExFreePoolWithTag(Buffer,MTK_ACF_TAG);return NT_SUCCESS(S)?STATUS_IO_DEVICE_ERROR:S;}
  *Data=Buffer;*Bytes=(ULONG)Info.EndOfFile.QuadPart;return STATUS_SUCCESS;
}
static void Release(MTK_AUDIO_AMPLIFIERS *A){
  if(A->Acf)ExFreePoolWithTag(A->Acf,MTK_ACF_TAG);
  if(A->Pair.Open)(void)AwSpbResourcesRelease(&A->Pair);
  if(A->Device)WdfObjectDelete(A->Device);
  ExFreePoolWithTag(A,MTK_AMP_TAG);
}
NTSTATUS MtkAudioAmplifiersOpen(PDEVICE_OBJECT Fdo,PDEVICE_OBJECT Pdo,
  const CM_PARTIAL_RESOURCE_DESCRIPTOR *Channel0,const CM_PARTIAL_RESOURCE_DESCRIPTOR *Channel1,
  BOOLEAN BootDiagnostics,MTK_AUDIO_AMPLIFIERS **Out,MTK_AUDIO_AMP_RESULT *Result){
  Note(Result,STATUS_INVALID_PARAMETER,MtkAudioStageAmpOpen,2,0);
  if(!Fdo||!Pdo||!Channel0||!Channel1||!Out||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
  *Out=NULL;
  MTK_AUDIO_AMPLIFIERS *A=(MTK_AUDIO_AMPLIFIERS *)ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof *A,MTK_AMP_TAG);
  if(!A){Note(Result,STATUS_INSUFFICIENT_RESOURCES,MtkAudioStageAmpOpen,2,0);return STATUS_INSUFFICIENT_RESOURCES;}
  /* PortCls owns the FDO stack; this parent sends nothing down it, so it has
   * no attached device and no PDO (KMDF requires both or neither). The I2C
   * targets are opened by resource-hub name. */
  NTSTATUS S=WdfDeviceMiniportCreate(WdfGetDriver(),WDF_NO_OBJECT_ATTRIBUTES,Fdo,NULL,NULL,&A->Device);
  if(S!=STATUS_SUCCESS){A->Device=NULL;Release(A);S=NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;Note(Result,S,MtkAudioStageAmpOpen,2,0);return S;}
  MTK_AW_SPB_RESOURCE R[2]={{A->Device,Channel0,0x11e01000,0x34,0},{A->Device,Channel1,0x11e01000,0x35,1}};
  S=AwSpbResourcesAcquire(&A->Pair,R);
  if(S!=STATUS_SUCCESS){Release(A);Note(Result,S,MtkAudioStageAmpOpen,2,0);return S;}
  for(unsigned C=0;C<2;C++){
    USHORT Id=0;
    S=AwSpbTargetBegin(&A->Pair.Target[C]);
    if(S==STATUS_SUCCESS){
      S=AwSpbIdentify88261(A->Pair.Target[C].Target,&Id);
      NTSTATUS E=AwSpbTargetEnd(&A->Pair.Target[C]);if(S==STATUS_SUCCESS)S=E;
    }
    if(S!=STATUS_SUCCESS){Release(A);Note(Result,S,MtkAudioStageAmpIdentify,C,Id);return S;}
    A->Info[C].ChipId=Id;
  }
  /* These snapshots add up to 64 I2C reads to PnP start. Enable them
   * only for a boot diagnostic session. */
  for(unsigned C=0;C<2;C++){
    if(BootDiagnostics)Observe(A,C,&A->Found[C]);
    else{
      A->Found[C].Ms=MTK_RENDER_DIAG_NO_TIME;
      A->Found[C].Status=(uint32_t)STATUS_NOT_SUPPORTED;
    }
  }
  /* Both amplifiers keep battery power across a warm restart, with whatever
   * state an earlier OS session, driver or firmware left. Return both to
   * their power-on defaults before any profile or stop sequence, as Awinic's
   * aw88261_dev_init does, so every start begins from the same state. */
  for(unsigned C=0;C<2;C++){
    MTK_AW_START_RESULT P=Step(A,C,3,NULL,0);
    if(P.Code!=AwStartDone){
      S=StartStatus(&P);(void)Step(A,0,2,NULL,0);(void)Step(A,1,2,NULL,0);Release(A);
      Note(Result,S,MtkAudioStageAmpIdentify,C,((ULONG)P.Code<<24)|((ULONG)P.Register<<16)|P.Value);return S;
    }
  }
  /* Diagnostics only: which registers the reset changed, i.e. what the
   * earlier session left behind. */
  for(unsigned C=0;BootDiagnostics&&C<2;C++){
    MTK_RENDER_DIAG_AMP After;Observe(A,C,&After);
    uint32_t Both=A->Found[C].Valid&After.Valid,Changed=0;
    for(unsigned I=0;I<MTK_RENDER_DIAG_AMP_REGISTERS;I++)
      if((Both&(1u<<I))&&A->Found[C].Value[I]!=After.Value[I])Changed|=1u<<I;
    A->Found[C].Reset=Changed;
  }
  void *Acf=NULL;ULONG Bytes=0;BOOLEAN Absent=FALSE;MTK_AW_PAIR_PROFILE_VIEW View;
  S=LoadAcf(Fdo->DriverObject,&Acf,&Bytes,&Absent);
  if(Absent){
    /* aw882xx_acf.bin is optional. Awinic's AW88261 driver never powers an
     * amplifier without its register profile (no DAI hw_params/set_fmt: the
     * serial format, channel selection and gains come only from it), so
     * without the file both amplifiers get only the stock stop sequence
     * (mute, amppd, pwd; also the end state of aw88261_dev_init) and
     * PowerUp keeps them there. */
    for(unsigned C=0;C<2;C++){
      MTK_AW_START_RESULT P=Step(A,C,2,NULL,0);
      if(P.Code!=AwStartDone){
        S=StartStatus(&P);Release(A);
        Note(Result,S,MtkAudioStageAmpPower,C,((ULONG)P.Code<<24)|((ULONG)P.Register<<16)|P.Value);return S;
      }
    }
    Note(Result,STATUS_SUCCESS,MtkAudioStageFirmware,2,MTK_AUDIO_AMP_PROFILE_ABSENT);
    *Out=A;return STATUS_SUCCESS;
  }
  if(S==STATUS_SUCCESS&&!AwPairProfileView(Acf,Bytes,0x11e01000,0x34,0x35,0,&View))S=STATUS_INVALID_IMAGE_FORMAT;
  if(S!=STATUS_SUCCESS){
    if(Acf)ExFreePoolWithTag(Acf,MTK_ACF_TAG);
    Release(A);Note(Result,S,MtkAudioStageFirmware,2,Bytes);return S;
  }
  for(unsigned C=0;C<2;C++){
    MTK_AW_START_RESULT P=Step(A,C,0,View.Channel[C].Section.Data,View.Channel[C].Section.Length);
    if(P.Code!=AwStartDone){
      S=StartStatus(&P);ExFreePoolWithTag(Acf,MTK_ACF_TAG);
      (void)Step(A,C,2,NULL,0);if(C)(void)Step(A,0,2,NULL,0);
      Release(A);Note(Result,S,MtkAudioStageAmpProfile,C,((ULONG)P.Register<<16)|P.Value);return S;
    }
  }
  A->Acf=Acf;A->View=View;  /* retained for Restore; freed by Release */
  A->Profiled=TRUE;
  Note(Result,STATUS_SUCCESS,MtkAudioStageAmpProfile,2,MTK_AUDIO_AMP_PROFILE_APPLIED);
  *Out=A;return STATUS_SUCCESS;
}
void *MtkAudioAmplifiersFrameworkDevice(MTK_AUDIO_AMPLIFIERS *A){return A?A->Device:NULL;}
BOOLEAN MtkAudioAmplifiersProfiled(const MTK_AUDIO_AMPLIFIERS *A){return A&&A->Profiled;}
void MtkAudioAmplifiersDescribe(const MTK_AUDIO_AMPLIFIERS *A,MTK_RENDER_DIAG_AMP_INFO *Info,MTK_RENDER_DIAG_AMP *Found){
  for(unsigned C=0;C<2;C++){
    if(Info){if(A)Info[C]=A->Info[C];else RtlZeroMemory(&Info[C],sizeof Info[C]);}
    if(Found){if(A)Found[C]=A->Found[C];else MtkRenderDiagReadAmp(NULL,NULL,&Found[C]);}
  }
}
NTSTATUS MtkAudioAmplifiersObserve(MTK_AUDIO_AMPLIFIERS *A,unsigned Channel,MTK_RENDER_DIAG_AMP *Out){
  if(!Out)return STATUS_INVALID_PARAMETER;
  if(!A||Channel>1||KeGetCurrentIrql()!=PASSIVE_LEVEL){
    MtkRenderDiagReadAmp(NULL,NULL,Out);return STATUS_INVALID_PARAMETER;
  }
  Observe(A,Channel,Out);return (NTSTATUS)Out->Status;
}
NTSTATUS MtkAudioAmplifiersPowerUp(MTK_AUDIO_AMPLIFIERS *A,MTK_AUDIO_AMP_RESULT *Result){
  Note(Result,STATUS_INVALID_PARAMETER,MtkAudioStageAmpPower,2,0);
  if(!A||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
  if(!A->Profiled){
    /* No register profile: stay in the stop state set by Open (silent). */
    A->Powered=FALSE;Note(Result,STATUS_SUCCESS,MtkAudioStageAmpPower,2,MTK_AUDIO_AMP_PROFILE_ABSENT);
    return STATUS_SUCCESS;
  }
  for(unsigned C=0;C<2;C++){
    MTK_AW_START_RESULT P=Step(A,C,1,NULL,0);
    if(P.Code!=AwStartDone){
      NTSTATUS S=StartStatus(&P);
      if(C)(void)Step(A,0,2,NULL,0);  /* PowerUp already powered C down */
      A->Powered=FALSE;
      Note(Result,S,MtkAudioStageAmpPower,C,((ULONG)P.Code<<24)|((ULONG)P.Register<<16)|P.Value);
      return S;
    }
  }
  A->Powered=TRUE;Note(Result,STATUS_SUCCESS,MtkAudioStageAmpPower,2,0);return STATUS_SUCCESS;
}
NTSTATUS MtkAudioAmplifiersPowerDown(MTK_AUDIO_AMPLIFIERS *A){
  if(!A||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
  NTSTATUS First=STATUS_SUCCESS;
  A->StopPending=0;
  for(unsigned C=0;C<2;C++){
    MTK_AW_START_RESULT P=Step(A,C,2,NULL,0);
    if(P.Code!=AwStartDone){
      A->StopPending|=(UCHAR)(1u<<C);
      if(First==STATUS_SUCCESS)First=StartStatus(&P);
    }
  }
  A->Powered=FALSE;return First;
}
NTSTATUS MtkAudioAmplifiersRestore(MTK_AUDIO_AMPLIFIERS *A,MTK_AUDIO_AMP_RESULT *Result){
  Note(Result,STATUS_INVALID_PARAMETER,MtkAudioStageAmpProfile,2,0);
  if(!A||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
  if(A->Powered){Note(Result,STATUS_INVALID_DEVICE_STATE,MtkAudioStageAmpProfile,2,0);return STATUS_INVALID_DEVICE_STATE;}
  /* Soft reset first: a D0 without a power loss leaves the amplifiers as
   * they were, a power loss at their defaults; both end in the Open state. */
  for(unsigned C=0;C<2;C++){
    MTK_AW_START_RESULT P=Step(A,C,3,NULL,0);
    const BOOLEAN Reset=P.Code==AwStartDone;
    if(Reset)P=A->Profiled?
      Step(A,C,0,A->View.Channel[C].Section.Data,A->View.Channel[C].Section.Length):Step(A,C,2,NULL,0);
    if(P.Code!=AwStartDone){
      NTSTATUS S=StartStatus(&P);
      if(A->Profiled||!Reset){(void)Step(A,C,2,NULL,0);if(C)(void)Step(A,0,2,NULL,0);}
      Note(Result,S,!Reset?MtkAudioStageAmpIdentify:A->Profiled?MtkAudioStageAmpProfile:MtkAudioStageAmpPower,C,
           ((ULONG)P.Code<<24)|((ULONG)P.Register<<16)|P.Value);
      return S;
    }
  }
  A->StopPending=0; /* Both channels are back in the stopped state. */
  Note(Result,STATUS_SUCCESS,MtkAudioStageAmpProfile,2,
       A->Profiled?MTK_AUDIO_AMP_PROFILE_APPLIED:MTK_AUDIO_AMP_PROFILE_ABSENT);
  return STATUS_SUCCESS;
}
void MtkAudioAmplifiersClose(MTK_AUDIO_AMPLIFIERS *A){
  if(!A||KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
  if(A->Powered)(void)MtkAudioAmplifiersPowerDown(A);
  /* One last attempt while the targets are still open. */
  for(unsigned C=0;C<2;C++)
    if(A->StopPending&(1u<<C))(void)Step(A,C,2,NULL,0);
  Release(A);
}
