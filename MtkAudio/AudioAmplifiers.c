// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#include <wdf.h>
#include <wdfminiport.h>
#include "AudioHardware.h"
#include "AwSpbResources.h"
#include "AwPairProfile.h"
#include "AwStart.h"
#define T70_AMP_TAG 0x706d4154u
#define T70_ACF_TAG 0x66634154u
#define T70_ACF_MAX 0x10000u
struct _T70_AUDIO_AMPLIFIERS {
  WDFDEVICE Device;
  T70_AW_SPB_RESOURCES Pair;
  BOOLEAN Powered;
  BOOLEAN Profiled;  /* register profile 0 applied to both amplifiers */
  /* Validated aw882xx_acf.bin and its profile 0 view, kept from Open (only
   * when Profiled) so Restore never reads a file in the resume path. */
  void *Acf;
  T70_AW_PAIR_PROFILE_VIEW View;
};
static int32_t AmpRead(void *Target,uint16_t Register,uint16_t *Value){
  USHORT V=0;NTSTATUS S=T70AwSpbReadRegister((WDFIOTARGET)Target,Register,&V);
  if(S==STATUS_SUCCESS)*Value=V;return S==STATUS_SUCCESS?0:(NT_SUCCESS(S)?STATUS_DEVICE_DATA_ERROR:S);
}
static int32_t AmpWrite(void *Target,uint16_t Register,uint16_t Value){
  NTSTATUS S=T70AwSpbWriteRegister((WDFIOTARGET)Target,Register,Value);
  return S==STATUS_SUCCESS?0:(NT_SUCCESS(S)?STATUS_DEVICE_DATA_ERROR:S);
}
static void AmpDelay(void *Unused,uint32_t Microseconds){
  LARGE_INTEGER Due;(void)Unused;
  Due.QuadPart=-(LONGLONG)Microseconds*10;
  (void)KeDelayExecutionThread(KernelMode,FALSE,&Due);
}
static NTSTATUS StartStatus(const T70_AW_START_RESULT *R){
  if(R->Code==T70AwStartDone)return STATUS_SUCCESS;
  if(R->Code==T70AwStartIoFailed&&R->Status&&!NT_SUCCESS(R->Status))return R->Status;
  return R->Code==T70AwStartBadProfile?STATUS_INVALID_IMAGE_FORMAT:STATUS_DEVICE_NOT_READY;
}
static void Note(T70_AUDIO_AMP_RESULT *Out,NTSTATUS S,ULONG Stage,ULONG Channel,ULONG Detail){
  if(Out){Out->Status=S;Out->Stage=Stage;Out->Channel=Channel;Out->Detail=Detail;}
}
/* Kind 0 applies Bin, 1 powers up, 2 powers down, on one leased target. */
static T70_AW_START_RESULT Step(T70_AUDIO_AMPLIFIERS *A,unsigned Channel,int Kind,const void *Bin,size_t Bytes){
  T70_AW_START_RESULT R={T70AwStartInvalid,0,0,0,0,0,0};
  NTSTATUS S=T70AwSpbTargetBegin(&A->Pair.Target[Channel]);
  if(S!=STATUS_SUCCESS){R.Code=T70AwStartIoFailed;R.Status=S;return R;}
  T70_AW_START_IO Io={A->Pair.Target[Channel].Target,AmpRead,AmpWrite,AmpDelay};
  R=Kind==0?T70Aw88261ApplyProfile(&Io,Bin,Bytes):Kind==1?T70Aw88261PowerUp(&Io):T70Aw88261PowerDown(&Io);
  S=T70AwSpbTargetEnd(&A->Pair.Target[Channel]);
  if(S!=STATUS_SUCCESS&&R.Code==T70AwStartDone){R.Code=T70AwStartIoFailed;R.Status=S;}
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
  if(S==STATUS_SUCCESS&&(Info.Directory||Info.EndOfFile.QuadPart<=0||Info.EndOfFile.QuadPart>T70_ACF_MAX))
    S=STATUS_INVALID_IMAGE_FORMAT;
  if(S==STATUS_SUCCESS){
    Buffer=ExAllocatePool2(POOL_FLAG_PAGED,(SIZE_T)Info.EndOfFile.QuadPart,T70_ACF_TAG);
    if(!Buffer)S=STATUS_INSUFFICIENT_RESOURCES;
  }
  if(S==STATUS_SUCCESS){
    LARGE_INTEGER Offset;Offset.QuadPart=0;
    S=ZwReadFile(File,NULL,NULL,NULL,&Io,Buffer,(ULONG)Info.EndOfFile.QuadPart,&Offset,NULL);
    if(S==STATUS_SUCCESS&&Io.Information!=(ULONG_PTR)Info.EndOfFile.QuadPart)S=STATUS_END_OF_FILE;
  }
  ZwClose(File);
  if(S!=STATUS_SUCCESS){if(Buffer)ExFreePoolWithTag(Buffer,T70_ACF_TAG);return NT_SUCCESS(S)?STATUS_IO_DEVICE_ERROR:S;}
  *Data=Buffer;*Bytes=(ULONG)Info.EndOfFile.QuadPart;return STATUS_SUCCESS;
}
static void Release(T70_AUDIO_AMPLIFIERS *A){
  if(A->Acf)ExFreePoolWithTag(A->Acf,T70_ACF_TAG);
  if(A->Pair.Open)(void)T70AwSpbResourcesRelease(&A->Pair);
  if(A->Device)WdfObjectDelete(A->Device);
  ExFreePoolWithTag(A,T70_AMP_TAG);
}
NTSTATUS T70AudioAmplifiersOpen(PDEVICE_OBJECT Fdo,PDEVICE_OBJECT Pdo,
  const CM_PARTIAL_RESOURCE_DESCRIPTOR *Channel0,const CM_PARTIAL_RESOURCE_DESCRIPTOR *Channel1,
  T70_AUDIO_AMPLIFIERS **Out,T70_AUDIO_AMP_RESULT *Result){
  Note(Result,STATUS_INVALID_PARAMETER,T70AudioStageAmpOpen,2,0);
  if(!Fdo||!Pdo||!Channel0||!Channel1||!Out||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
  *Out=NULL;
  T70_AUDIO_AMPLIFIERS *A=(T70_AUDIO_AMPLIFIERS *)ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof *A,T70_AMP_TAG);
  if(!A){Note(Result,STATUS_INSUFFICIENT_RESOURCES,T70AudioStageAmpOpen,2,0);return STATUS_INSUFFICIENT_RESOURCES;}
  /* PortCls owns the FDO stack; this parent sends nothing down it. */
  NTSTATUS S=WdfDeviceMiniportCreate(WdfGetDriver(),WDF_NO_OBJECT_ATTRIBUTES,Fdo,NULL,Pdo,&A->Device);
  if(S!=STATUS_SUCCESS){A->Device=NULL;Release(A);S=NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;Note(Result,S,T70AudioStageAmpOpen,2,0);return S;}
  T70_AW_SPB_RESOURCE R[2]={{A->Device,Channel0,0x11e01000,0x34,0},{A->Device,Channel1,0x11e01000,0x35,1}};
  S=T70AwSpbResourcesAcquire(&A->Pair,R);
  if(S!=STATUS_SUCCESS){Release(A);Note(Result,S,T70AudioStageAmpOpen,2,0);return S;}
  for(unsigned C=0;C<2;C++){
    USHORT Id=0;
    S=T70AwSpbTargetBegin(&A->Pair.Target[C]);
    if(S==STATUS_SUCCESS){
      S=T70AwSpbIdentify88261(A->Pair.Target[C].Target,&Id);
      NTSTATUS E=T70AwSpbTargetEnd(&A->Pair.Target[C]);if(S==STATUS_SUCCESS)S=E;
    }
    if(S!=STATUS_SUCCESS){Release(A);Note(Result,S,T70AudioStageAmpIdentify,C,Id);return S;}
  }
  void *Acf=NULL;ULONG Bytes=0;BOOLEAN Absent=FALSE;T70_AW_PAIR_PROFILE_VIEW View;
  S=LoadAcf(Fdo->DriverObject,&Acf,&Bytes,&Absent);
  if(Absent){
    /* aw882xx_acf.bin is optional. Awinic's AW88261 driver never powers an
     * amplifier without its register profile (no DAI hw_params/set_fmt: the
     * serial format, channel selection and gains come only from it), so
     * without the file both amplifiers get only the stock stop sequence
     * (mute, amppd, pwd; also the end state of aw88261_dev_init) and
     * PowerUp keeps them there. */
    for(unsigned C=0;C<2;C++){
      T70_AW_START_RESULT P=Step(A,C,2,NULL,0);
      if(P.Code!=T70AwStartDone){
        S=StartStatus(&P);Release(A);
        Note(Result,S,T70AudioStageAmpPower,C,((ULONG)P.Code<<24)|((ULONG)P.Register<<16)|P.Value);return S;
      }
    }
    Note(Result,STATUS_SUCCESS,T70AudioStageFirmware,2,T70_AUDIO_AMP_PROFILE_ABSENT);
    *Out=A;return STATUS_SUCCESS;
  }
  if(S==STATUS_SUCCESS&&!T70AwPairProfileView(Acf,Bytes,0x11e01000,0x34,0x35,0,&View))S=STATUS_INVALID_IMAGE_FORMAT;
  if(S!=STATUS_SUCCESS){
    if(Acf)ExFreePoolWithTag(Acf,T70_ACF_TAG);
    Release(A);Note(Result,S,T70AudioStageFirmware,2,Bytes);return S;
  }
  for(unsigned C=0;C<2;C++){
    T70_AW_START_RESULT P=Step(A,C,0,View.Channel[C].Section.Data,View.Channel[C].Section.Length);
    if(P.Code!=T70AwStartDone){
      S=StartStatus(&P);ExFreePoolWithTag(Acf,T70_ACF_TAG);
      (void)Step(A,C,2,NULL,0);if(C)(void)Step(A,0,2,NULL,0);
      Release(A);Note(Result,S,T70AudioStageAmpProfile,C,((ULONG)P.Register<<16)|P.Value);return S;
    }
  }
  A->Acf=Acf;A->View=View;  /* retained for Restore; freed by Release */
  A->Profiled=TRUE;
  Note(Result,STATUS_SUCCESS,T70AudioStageAmpProfile,2,T70_AUDIO_AMP_PROFILE_APPLIED);
  *Out=A;return STATUS_SUCCESS;
}
BOOLEAN T70AudioAmplifiersProfiled(const T70_AUDIO_AMPLIFIERS *A){return A&&A->Profiled;}
NTSTATUS T70AudioAmplifiersPowerUp(T70_AUDIO_AMPLIFIERS *A,T70_AUDIO_AMP_RESULT *Result){
  Note(Result,STATUS_INVALID_PARAMETER,T70AudioStageAmpPower,2,0);
  if(!A||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
  if(!A->Profiled){
    /* No register profile: stay in the stop state set by Open (silent). */
    A->Powered=FALSE;Note(Result,STATUS_SUCCESS,T70AudioStageAmpPower,2,T70_AUDIO_AMP_PROFILE_ABSENT);
    return STATUS_SUCCESS;
  }
  for(unsigned C=0;C<2;C++){
    T70_AW_START_RESULT P=Step(A,C,1,NULL,0);
    if(P.Code!=T70AwStartDone){
      NTSTATUS S=StartStatus(&P);
      if(C)(void)Step(A,0,2,NULL,0);  /* PowerUp already powered C down */
      A->Powered=FALSE;
      Note(Result,S,T70AudioStageAmpPower,C,((ULONG)P.Code<<24)|((ULONG)P.Register<<16)|P.Value);
      return S;
    }
  }
  A->Powered=TRUE;Note(Result,STATUS_SUCCESS,T70AudioStageAmpPower,2,0);return STATUS_SUCCESS;
}
NTSTATUS T70AudioAmplifiersPowerDown(T70_AUDIO_AMPLIFIERS *A){
  if(!A||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
  NTSTATUS First=STATUS_SUCCESS;
  for(unsigned C=0;C<2;C++){
    T70_AW_START_RESULT P=Step(A,C,2,NULL,0);
    if(P.Code!=T70AwStartDone&&First==STATUS_SUCCESS)First=StartStatus(&P);
  }
  A->Powered=FALSE;return First;
}
NTSTATUS T70AudioAmplifiersRestore(T70_AUDIO_AMPLIFIERS *A,T70_AUDIO_AMP_RESULT *Result){
  Note(Result,STATUS_INVALID_PARAMETER,T70AudioStageAmpProfile,2,0);
  if(!A||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
  if(A->Powered){Note(Result,STATUS_INVALID_DEVICE_STATE,T70AudioStageAmpProfile,2,0);return STATUS_INVALID_DEVICE_STATE;}
  for(unsigned C=0;C<2;C++){
    T70_AW_START_RESULT P=A->Profiled?
      Step(A,C,0,A->View.Channel[C].Section.Data,A->View.Channel[C].Section.Length):Step(A,C,2,NULL,0);
    if(P.Code!=T70AwStartDone){
      NTSTATUS S=StartStatus(&P);
      if(A->Profiled){(void)Step(A,C,2,NULL,0);if(C)(void)Step(A,0,2,NULL,0);}
      Note(Result,S,A->Profiled?T70AudioStageAmpProfile:T70AudioStageAmpPower,C,
           ((ULONG)P.Code<<24)|((ULONG)P.Register<<16)|P.Value);
      return S;
    }
  }
  Note(Result,STATUS_SUCCESS,T70AudioStageAmpProfile,2,
       A->Profiled?T70_AUDIO_AMP_PROFILE_APPLIED:T70_AUDIO_AMP_PROFILE_ABSENT);
  return STATUS_SUCCESS;
}
void T70AudioAmplifiersClose(T70_AUDIO_AMPLIFIERS *A){
  if(!A||KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
  if(A->Powered)(void)T70AudioAmplifiersPowerDown(A);
  Release(A);
}
