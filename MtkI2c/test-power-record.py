#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the source power callbacks against stubbed ACPI, core and WDF."""
from pathlib import Path
import subprocess
import tempfile

here = Path(__file__).resolve().parent
source = (here / "Driver.c").read_text()
callbacks = source[source.index("enum I2C_POWER_STAGE"):source.index("NTSTATUS ReleaseHardware(WDFDEVICE Device,")]
preamble = r"""
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
typedef int32_t NTSTATUS;
typedef uint32_t ULONG;
typedef uint64_t ULONGLONG;
typedef int BOOLEAN, WDF_POWER_DEVICE_STATE;
typedef void VOID, *WDFKEY;
typedef const wchar_t *UNICODE_STRING;
typedef struct { int64_t QuadPart; } LARGE_INTEGER;
typedef struct { void *D, *Read, *Write, *Now, *Delay, *Barrier, *Cancel, *Wait; } MI_IO;
typedef struct { MI_IO Io; int DmaSafe, Ready; } CORE;
typedef struct {
  void *Device, *Registers, *DmaRegisters, *Buffer, *Interrupt, *Lock;
  int Active;
  CORE Core;
} DEVICE_CONTEXT, *WDFDEVICE;
#define C_ASSERT(c) _Static_assert(c, #c)
#define STATUS_SUCCESS 0
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xc0000184)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xc00000a3)
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)0xc0000034)
#define BAD ((NTSTATUS)0xc000000d)
#define TRUE 1
#define FALSE 0
#define NT_SUCCESS(s) ((s)>=0)
#define MAXULONG UINT32_MAX
#define PLUGPLAY_REGKEY_DEVICE 1
#define KEY_SET_VALUE 2
#define REG_BINARY 3
#define WDF_NO_OBJECT_ATTRIBUTES NULL
#define T70_TRACE_POWER(s) ((void)(s))
#define T70_TRACE_STAGE(a,b,c) ((void)0)
#define T70_TRACE_RESULT(s) (s)
#define DeviceContext(d) (d)
#define ReadRegister NULL
#define WriteRegister NULL
#define NowUs NULL
#define DelayUs NULL
#define Fence NULL
#define IsCancelled NULL
#define WaitForEvent NULL
static NTSTATUS acpi[3], init, stop;
static ULONG values[3];
static int calls, held, writes, closes, deny_key;
static uint8_t stored[56];
static const wchar_t *last_name;
static void KeQuerySystemTime(LARGE_INTEGER *t) { t->QuadPart=456; }
static ULONGLONG KeQueryInterruptTime(void) { return 123; }
static void RtlInitUnicodeString(UNICODE_STRING *out, const wchar_t *s) { *out=s; }
static NTSTATUS WdfDeviceOpenRegistryKey(void *d,int key,int access,void *o,WDFKEY *out) {
  (void)o; assert(d && !held && key==1 && access==2);
  if (deny_key) return BAD;
  *out=d; return 0;
}
static NTSTATUS WdfRegistryAssignValue(WDFKEY key,UNICODE_STRING *name,int type,size_t n,void *p) {
  assert(key && type==3 && n==sizeof(stored) && !held);
  memcpy(stored,p,n); last_name=*name; ++writes; return BAD; /* Don't change callback result. */
}
static void WdfRegistryClose(WDFKEY key) { assert(key); ++closes; }
static NTSTATUS FirmwareInteger(DEVICE_CONTEXT *d,const char *method,ULONG *out) {
  (void)d; int i=!strcmp(method,"IRDY")?0:!strcmp(method,"IRCK")?1:2;
  assert(i==calls++); if (NT_SUCCESS(acpi[i])) *out=values[i]; return acpi[i];
}
static void WdfWaitLockAcquire(void *lock,void *timeout) { (void)lock;(void)timeout; assert(!held);++held; }
static void WdfWaitLockRelease(void *lock) { (void)lock; assert(held==1);--held; }
static NTSTATUS Convert(NTSTATUS s) { return s; }
static NTSTATUS MiInitialize(CORE *core,MI_IO *io,ULONG clock,ULONG rate) {
  assert(io->D && clock==26000000 && rate==400000);
  core->Io.Read=(void*)1;core->DmaSafe=NT_SUCCESS(init);return init;
}
static NTSTATUS MiStop(CORE *core) { assert(core->Io.Read && held); return stop; }
"""
cases = r"""
static void check(ULONG phase, NTSTATUS result, NTSTATUS raw, ULONG ready, ULONG clock,
                  const wchar_t *name) {
  I2C_POWER_RECORD r; memcpy(&r,stored,sizeof(r));
  assert(writes==closes && !held && !wcscmp(last_name,name));
  assert(r.Version==1 && r.Bytes==56 && r.Stage==phase && r.PowerState==4);
  assert(r.Status==(ULONG)result && r.RawStatus==(ULONG)raw && r.Ready==ready && r.Clock==clock);
  assert(r.SystemTime==456 && r.InterruptTime==123);
}
int main(void) {
  DEVICE_CONTEXT d={0}; d.Device=d.Registers=d.DmaRegisters=d.Buffer=d.Interrupt=&d;
  const wchar_t *fail=L"MtkI2cD0EntryFailDiag";
  values[0]=1; values[1]=26000000;
  acpi[0]=BAD; assert(D0Entry(&d,4)==STATUS_DEVICE_NOT_READY && calls==1);
  check(I2cProviderReady,STATUS_DEVICE_NOT_READY,BAD,MAXULONG,MAXULONG,fail);
  calls=0; acpi[0]=0; acpi[1]=BAD; assert(D0Entry(&d,4)==BAD && calls==2);
  check(I2cClockRead,BAD,BAD,1,MAXULONG,fail);
  calls=0; acpi[1]=0; values[1]=0; acpi[2]=STATUS_OBJECT_NAME_NOT_FOUND;
  assert(D0Entry(&d,4)==STATUS_DEVICE_NOT_READY && calls==3);
  check(I2cClockRestore,STATUS_DEVICE_NOT_READY,STATUS_OBJECT_NAME_NOT_FOUND,1,0,fail);
  calls=0; acpi[2]=0; values[2]=1; assert(D0Entry(&d,4)==STATUS_DEVICE_NOT_READY);
  check(I2cClockRange,STATUS_DEVICE_NOT_READY,0,1,1,fail);
  /* Success touches no registry key. */
  int count=writes; calls=0; values[2]=26000000;
  assert(D0Entry(&d,4)==0 && d.Active && writes==count);
  /* A stop that failed is recorded and does not fail the transition (MSDN,
   * Reporting Device Failures); the next entry asks IRRS for a gated clock. */
  stop=BAD; assert(D0Exit(&d,4)==0 && !d.Active);
  check(I2cControllerStop,BAD,BAD,MAXULONG,MAXULONG,L"MtkI2cD0ExitFailDiag");
  count=writes; calls=0; values[1]=0; d.Core.DmaSafe=0;
  assert(D0Entry(&d,4)==0 && calls==3 && d.Active && d.Core.DmaSafe && writes==count);
  assert(D0Exit(&d,4)==0 && !d.Active && writes==count+1);
  count=writes; calls=0; values[1]=26000000;
  assert(D0Entry(&d,4)==0 && d.Active && d.Core.DmaSafe);
  stop=0; assert(D0Exit(&d,4)==0 && !d.Active && writes==count);
  calls=0; init=BAD; assert(D0Entry(&d,4)==BAD && !d.Active && writes==count+1);
  check(I2cControllerInit,BAD,BAD,1,26000000,fail);
  count=writes; calls=0; acpi[0]=BAD; deny_key=1;
  assert(D0Entry(&d,4)==STATUS_DEVICE_NOT_READY && writes==count);
  return 0;
}
"""
with tempfile.TemporaryDirectory(prefix="t70-i2c-diag-") as work:
    c = Path(work) / "test.c"
    binary = Path(work) / "test"
    c.write_text(preamble + callbacks + cases)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", str(c), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("I2C D0 source callbacks: passed")
