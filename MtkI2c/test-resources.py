#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the production PnP and SPB resource validators with host mocks."""
import os
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parent
source=(root/'Driver.c').read_text()
start=source.index('static BOOLEAN FunctionConfig(')
end=source.index('\nstatic void ReleaseResources(',start)
function=source[start:end]
connect=source[source.index('NTSTATUS TargetConnect('):source.index('\n/* D->Buffer is an uncached DMA common buffer')]
descriptor=source[source.index('#pragma pack(push,1)'):source.index('#pragma pack(pop)')+len('#pragma pack(pop)')]
harness=r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint32_t ULONG; typedef uint64_t ULONGLONG; typedef int32_t NTSTATUS; typedef uint8_t BOOLEAN;
typedef void *WDFCMRESLIST;
#define STATUS_SUCCESS 0
#define STATUS_DEVICE_CONFIGURATION_ERROR (-1)
#define STATUS_INVALID_PARAMETER (-2)
#define STATUS_NOT_SUPPORTED (-3)
typedef uint8_t UCHAR;
typedef uint16_t USHORT;
#define RH_QUERY_CONNECTION_PROPERTIES_OUTPUT_VERSION 1
#define SERIAL_BUS_DESCRIPTOR 0x8e
#define SERIAL_BUS_DESCRIPTOR_REVISION_V2 2
#define SERIAL_BUS_I2C_DESCRIPTOR_TYPE 1
#define SERIAL_BUS_DESCRIPTOR_REVISION 1
#define DbgPrintEx(...) ((void)0)
#define RtlEqualMemory(A,B,N) (memcmp((A),(B),(N))==0)

/* Resource Hub descriptor layout from reshub.h. */
#pragma pack(push,1)
typedef struct {
 UCHAR Tag;
 USHORT Length;
 UCHAR RevisionId, ResourceSourceIndex, SerialBusType, GeneralFlags;
 USHORT TypeSpecificFlags;
 UCHAR TypeSpecificRevisionId;
 USHORT TypeDataLength;
} PNP_SERIAL_BUS_DESCRIPTOR;
#pragma pack(pop)
typedef struct {
 ULONG Version, PropertiesLength;
 UCHAR ConnectionProperties[64];
} RH_PROPERTIES, *PRH_QUERY_CONNECTION_PROPERTIES_OUTPUT_BUFFER;
typedef struct { ULONG Address, Speed; } TARGET_CONTEXT;
typedef struct { BOOLEAN I2c6; } MOCK_DEVICE, *WDFDEVICE;
typedef struct { RH_PROPERTIES Properties; TARGET_CONTEXT Context; } MOCK_TARGET, *SPBTARGET;
typedef struct { void *ConnectionParameters; } SPB_CONNECTION_PARAMETERS;
#define SPB_CONNECTION_PARAMETERS_INIT(P) (*(P)=(SPB_CONNECTION_PARAMETERS){0})
#define DeviceContext(D) (D)
#define TargetContext(T) (&(T)->Context)
static void SpbTargetGetConnectionParameters(SPBTARGET T, SPB_CONNECTION_PARAMETERS *P) {
 P->ConnectionParameters=&T->Properties;
}
#define CmResourceTypeMemory 1
#define CmResourceTypeInterrupt 2
#define CmResourceTypeConnection 3
#define CM_RESOURCE_CONNECTION_CLASS_GPIO 1
#define CM_RESOURCE_CONNECTION_CLASS_FUNCTION_CONFIG 3
#define CM_RESOURCE_CONNECTION_TYPE_FUNCTION_CONFIG 1
#define CmResourceShareDeviceExclusive 1
#define CmResourceShareDriverExclusive 2
#define CM_RESOURCE_MEMORY_READ_WRITE 0
#define CM_RESOURCE_MEMORY_READ_ONLY 1
#define CM_RESOURCE_MEMORY_WRITE_ONLY 2
#define CM_RESOURCE_MEMORY_WRITEABILITY_MASK 3
#define CM_RESOURCE_INTERRUPT_LATCHED 1
#define CM_RESOURCE_INTERRUPT_MESSAGE 2
#define CM_RESOURCE_INTERRUPT_SECONDARY_INTERRUPT 4
struct Resource { unsigned Type,Flags,ShareDisposition; union {
 struct { struct { ULONGLONG QuadPart; } Start; ULONG Length; } Memory;
 struct { ULONG Vector,Level; ULONGLONG Affinity; } Interrupt;
 struct { unsigned char Class,Type; ULONG IdLowPart,IdHighPart; } Connection;
} u; };
typedef struct Resource *PCM_PARTIAL_RESOURCE_DESCRIPTOR;
#define I2C6_BASE 0x1101a000ULL
static struct Resource R[2][4]; static unsigned Count[2],Missing,Checks;
static ULONG WdfCmResourceListGetCount(WDFCMRESLIST L) {return Count[(uintptr_t)L-1];}
static PCM_PARTIAL_RESOURCE_DESCRIPTOR WdfCmResourceListGetDescriptor(WDFCMRESLIST L,ULONG I) {
 return Missing==((uintptr_t)L-1)*4+I+1?NULL:&R[(uintptr_t)L-1][I];
}
#define CHECK(X) do {Checks++;if(!(X)){fprintf(stderr,"line %d: %s\n",__LINE__,#X);abort();}}while(0)
'''
tests=r'''
#define INSTANCES 7
static void Setup(unsigned Instance) {
 const ULONGLONG Bases[INSTANCES]={0x11e00000,0x11e01000,0x1101a000,0x11eb1000,0x11eb2000,0x11eb0000,0x11017000};
 const ULONGLONG Dmas[INSTANCES]={0x10217080,0x10217100,0x10217480,0x10217300,0x10217600,0x10217180,0x10217400};
 const ULONG Gsis[INSTANCES]={176,177,182,180,184,178,181};
 memset(R,0,sizeof(R)); Count[0]=Count[1]=3; Missing=0;
 for(unsigned P=0;P<2;P++) {
  R[P][0].Type=R[P][1].Type=CmResourceTypeMemory;
  R[P][0].u.Memory.Start.QuadPart=Bases[Instance]; R[P][0].u.Memory.Length=0x1000;
  R[P][1].u.Memory.Start.QuadPart=Dmas[Instance]; R[P][1].u.Memory.Length=0x80;
  R[P][2].Type=CmResourceTypeInterrupt;R[P][2].ShareDisposition=CmResourceShareDeviceExclusive;
  R[P][2].u.Interrupt.Vector=P?0x1234:Gsis[Instance];
  R[P][3].Type=CmResourceTypeConnection;
  R[P][3].u.Connection.Class=CM_RESOURCE_CONNECTION_CLASS_FUNCTION_CONFIG;
  R[P][3].u.Connection.Type=CM_RESOURCE_CONNECTION_TYPE_FUNCTION_CONFIG;
 }
}
static void WithFunctionConfig(void) { Count[0]=Count[1]=4; }
static void CheckTarget(BOOLEAN I2c6, UCHAR Flags, USHORT Address, ULONG Speed,
                        const char *Source, NTSTATUS Expected) {
 const size_t SourceLength=strlen(Source)+1;
 I2C_DESCRIPTOR Descriptor={0};
 Descriptor.Bus.Tag=SERIAL_BUS_DESCRIPTOR;
 Descriptor.Bus.Length=(USHORT)(sizeof(Descriptor)+SourceLength-3);
 Descriptor.Bus.RevisionId=SERIAL_BUS_DESCRIPTOR_REVISION_V2;
 Descriptor.Bus.SerialBusType=SERIAL_BUS_I2C_DESCRIPTOR_TYPE;
 Descriptor.Bus.GeneralFlags=Flags;
 Descriptor.Bus.TypeSpecificRevisionId=SERIAL_BUS_DESCRIPTOR_REVISION;
 Descriptor.Bus.TypeDataLength=6;
 Descriptor.Speed=Speed;
 Descriptor.Address=Address;
 MOCK_DEVICE Device={.I2c6=I2c6};
 MOCK_TARGET Target={0};
 Target.Properties.Version=RH_QUERY_CONNECTION_PROPERTIES_OUTPUT_VERSION;
 Target.Properties.PropertiesLength=(ULONG)(sizeof(Descriptor)+SourceLength);
 memcpy(Target.Properties.ConnectionProperties,&Descriptor,sizeof(Descriptor));
 memcpy(Target.Properties.ConnectionProperties+sizeof(Descriptor),Source,SourceLength);
 CHECK(TargetConnect(&Device,&Target)==Expected);
 if (Expected==STATUS_SUCCESS) CHECK(Target.Context.Address==Address && Target.Context.Speed==Speed);
}
int main(void) {
 /* BAT0's current and older AML connection descriptors. */
 CheckTarget(1,6,0x6a,400000,"\\_SB.I2C6",STATUS_SUCCESS);
 CheckTarget(1,6,0x6a,400000,"\\_SB_.I2C6",STATUS_SUCCESS);
 CheckTarget(1,6,0x6a,100000,"\\_SB.I2C6",STATUS_SUCCESS);
 CheckTarget(1,6,0x4e,400000,"\\_SB.I2C6",STATUS_SUCCESS);
 CheckTarget(1,6,0x6a,400001,"\\_SB.I2C6",STATUS_NOT_SUPPORTED);
 CheckTarget(1,6,0x6a,400000,"\\_SB.I2C5",STATUS_NOT_SUPPORTED);
 CheckTarget(0,6,0x6a,400000,"\\_SB.I2C6",STATUS_NOT_SUPPORTED);
 CheckTarget(1,6,0x50,400000,"\\_SB.I2C6",STATUS_NOT_SUPPORTED);
 CheckTarget(0,2,0x50,400000,"\\_SB.I2C5",STATUS_SUCCESS);
 for(unsigned I=0;I<INSTANCES;I++) {
  Setup(I); CHECK(ResourcesValid((void*)1,(void*)2)==0);
  Setup(I);WithFunctionConfig();CHECK(ResourcesValid((void*)1,(void*)2)==0);
  for(unsigned M=1;M<=8;M++)if(M!=4){Setup(I);WithFunctionConfig();Missing=M;CHECK(ResourcesValid((void*)1,(void*)2)!=0);}
  for(unsigned P=0;P<2;P++) {
   Setup(I);WithFunctionConfig();R[P][3].u.Connection.Class=CM_RESOURCE_CONNECTION_CLASS_GPIO;CHECK(ResourcesValid((void*)1,(void*)2)!=0);
   Setup(I);WithFunctionConfig();R[P][3].u.Connection.Type=2;CHECK(ResourcesValid((void*)1,(void*)2)!=0);
   Setup(I);WithFunctionConfig();R[P][3].Type=CmResourceTypeMemory;CHECK(ResourcesValid((void*)1,(void*)2)!=0);
   Setup(I);Count[P]=4;CHECK(ResourcesValid((void*)1,(void*)2)!=0);
  }
  /* Each controller accepts only its own APDMA channel and GSI. */
  for(unsigned J=0;J<INSTANCES;J++) if(J!=I) {
   const ULONGLONG Dmas[INSTANCES]={0x10217080,0x10217100,0x10217480,0x10217300,0x10217600,0x10217180,0x10217400};
   const ULONG Gsis[INSTANCES]={176,177,182,180,184,178,181};
   Setup(I);R[0][1].u.Memory.Start.QuadPart=R[1][1].u.Memory.Start.QuadPart=Dmas[J];CHECK(ResourcesValid((void*)1,(void*)2)!=0);
   Setup(I);R[0][2].u.Interrupt.Vector=Gsis[J];CHECK(ResourcesValid((void*)1,(void*)2)!=0);
  }
  CHECK(ResourcesValid(NULL,(void*)2)!=0);CHECK(ResourcesValid((void*)1,NULL)!=0);
  for(unsigned M=1;M<=7;M++)if(M!=4){Missing=M;CHECK(ResourcesValid((void*)1,(void*)2)!=0);}
  Missing=0;
  for(unsigned P=0;P<2;P++) {
   for(unsigned C=0;C<6;C++)if(C!=3){Setup(I);Count[P]=C;CHECK(ResourcesValid((void*)1,(void*)2)!=0);}
   for(unsigned C=0;C<6;C++)if(C!=4){Setup(I);WithFunctionConfig();Count[P]=C;if(C!=3||P==1)CHECK(ResourcesValid((void*)1,(void*)2)!=0);}
   for(unsigned N=0;N<2;N++) for(unsigned F=0;F<5;F++) {
    Setup(I);
    if(F==0)R[P][N].u.Memory.Start.QuadPart++;
    if(F==1)R[P][N].u.Memory.Length--;
    if(F==2)R[P][N].Flags=1;
    if(F==3)R[P][N].Type=CmResourceTypeConnection;
    if(F==4)R[P][N].Flags=0x10; /* non-writeability attributes are allowed */
    CHECK((F==4)==(ResourcesValid((void*)1,(void*)2)==0));
   }
   for(unsigned Flag=1;Flag<=4;Flag<<=1){Setup(I);R[P][2].Flags=Flag;CHECK(ResourcesValid((void*)1,(void*)2)!=0);}
   Setup(I);R[P][2].ShareDisposition=3;CHECK(ResourcesValid((void*)1,(void*)2)!=0);
  }
  Setup(I);R[0][2].u.Interrupt.Vector++;CHECK(ResourcesValid((void*)1,(void*)2)!=0);
  Setup(I);R[1][2].u.Interrupt.Vector=0xabcd;CHECK(ResourcesValid((void*)1,(void*)2)==0);
 }
 printf("I2C resource validator: %u checks passed\n",Checks);
}
'''
with tempfile.TemporaryDirectory(prefix='woa-i2c-resources-') as d:
 c=Path(d)/'test.c';exe=Path(d)/'test';c.write_text('\n'.join((harness,descriptor,connect,function,tests)))
 subprocess.run([os.environ.get('CC','clang'),'-std=c11','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-fno-sanitize-recover=all',str(c),'-o',str(exe)],check=True)
 subprocess.run([str(exe)],check=True)
