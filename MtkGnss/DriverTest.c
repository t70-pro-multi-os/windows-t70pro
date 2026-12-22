// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * MtkGnss provider tests: the production Nmea.c, Lower.c and Driver.c in
 * one translation unit with mocks of WDF (this file), the CONN radio
 * supplier (MockConn.c) and the MNL engine host (MockEngine.c), plus the
 * NMEA fixtures (NmeaTest.c). Windows/test-request.py runs the ARM64 image
 * in an emulator; the image has no imports, so the Win32 calls of the
 * production code are redirected here.
 *
 * A failed check reports line + 100000 * file: 0 DriverTest.c,
 * 1 MockConn.c, 2 MockEngine.c, 3 NmeaTest.c.
 */
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <winioctl.h>
#include <wdf.h>

ULONGLONG TestTick(void);
VOID TestSleep(DWORD Ms);
LONG TestRegFlushKey(HKEY Key);
BOOL TestMitigation(HANDLE Process,PROCESS_MITIGATION_POLICY Policy,PVOID Buffer,SIZE_T Length);
HANDLE TestCurrentProcess(void);
BOOL TestModuleHandle(DWORD Flags,LPCWSTR Name,HMODULE *Module);
DWORD TestModuleFileName(HMODULE Module,LPWSTR Buffer,DWORD Size);
HANDLE TestCreateFile(LPCWSTR Name,DWORD Access,DWORD Share,LPSECURITY_ATTRIBUTES Security,DWORD Disposition,DWORD Flags,HANDLE Template);
BOOL TestFileSize(HANDLE File,PLARGE_INTEGER Size);
BOOL TestReadFile(HANDLE File,LPVOID Buffer,DWORD Length,LPDWORD Done,LPOVERLAPPED Overlapped);
BOOL TestCloseHandle(HANDLE Handle);
HANDLE TestProcessHeap(void);
LPVOID TestHeapAlloc(HANDLE Heap,DWORD Flags,SIZE_T Bytes);
BOOL TestHeapFree(HANDLE Heap,DWORD Flags,LPVOID Memory);
int TestWideToUtf8(UINT CodePage,DWORD Flags,LPCWCH Wide,int WideLength,LPSTR Out,int OutLength,LPCCH Default,LPBOOL Used);
BOOL TestQpc(LARGE_INTEGER *Count);
BOOL TestQpf(LARGE_INTEGER *Frequency);
#define GetTickCount64 TestTick
#define Sleep TestSleep
#define RegFlushKey TestRegFlushKey
#define GetProcessMitigationPolicy TestMitigation
#define GetCurrentProcess TestCurrentProcess
#define GetModuleHandleExW TestModuleHandle
#define GetModuleFileNameW TestModuleFileName
#define CreateFileW TestCreateFile
#define GetFileSizeEx TestFileSize
#define ReadFile TestReadFile
#define CloseHandle TestCloseHandle
#define GetProcessHeap TestProcessHeap
#define HeapAlloc TestHeapAlloc
#define HeapFree TestHeapFree
#define WideCharToMultiByte TestWideToUtf8
#define QueryPerformanceCounter TestQpc
#define QueryPerformanceFrequency TestQpf

#include "Nmea.c"
#include "Lower.c"
/* The emulated harness is deliberately import-free. */
static VOID TestDebugString(LPCSTR Text) { (void)Text; }
#define OutputDebugStringA TestDebugString
#include "Driver.c"
#undef OutputDebugStringA

static WDFFUNC Table[WdfFunctionTableNumEntries];
const WDFFUNC *WdfFunctions=Table;
static WDF_DRIVER_GLOBALS Globals;
PWDF_DRIVER_GLOBALS WdfDriverGlobals=&Globals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfFunctionCount=WdfFunctionTableNumEntries;
ULONG WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;
int _fltused=0x9875;
__declspec(dllexport) unsigned MtkGnssAssertionCount;
__declspec(dllexport) UCHAR MtkGnssDiagCapture[sizeof(GN_DIAG)];
static unsigned Failure;
#define TEST_FILE 0U
#define CHECK(X) do { MtkGnssAssertionCount++; if (!(X) && !Failure) Failure=(unsigned)__LINE__+TEST_FILE*100000U; } while (0)

#pragma function(memcpy,memset)
void *memcpy(void *To,const void *From,size_t N) {
  volatile UCHAR *A=To; const volatile UCHAR *B=From;
  if (!(((ULONG_PTR)A|(ULONG_PTR)B)&7U)) for (;N>=8;N-=8,A+=8,B+=8) *(volatile uint64_t *)A=*(const volatile uint64_t *)B;
  while (N--) *A++=*B++;
  return To;
}
void *memset(void *To,int Value,size_t N) {
  volatile UCHAR *A=To; uint64_t W=(UCHAR)Value*UINT64_C(0x0101010101010101);
  while (N && ((ULONG_PTR)A&7U)) { *A++=(UCHAR)Value; N--; }
  for (;N>=8;N-=8,A+=8) *(volatile uint64_t *)A=W;
  while (N--) *A++=(UCHAR)Value;
  return To;
}
void *memmove(void *To,const void *From,size_t N) {
  volatile UCHAR *A=To; const volatile UCHAR *B=From;
  if (A<B) { while (N--) *A++=*B++; } else { A+=N; B+=N; while (N--) *--A=*--B; }
  return To;
}
int memcmp(const void *X,const void *Y,size_t N) {
  const volatile UCHAR *A=X,*B=Y;
  for (;N;N--,A++,B++) if (*A!=*B) return *A<*B?-1:1;
  return 0;
}
void __cdecl __security_init_cookie(void) {}

#define DEV ((WDFDEVICE)(ULONG_PTR)0x1000)
#define DRIVER ((WDFDRIVER)(ULONG_PTR)0x1100)
#define INIT ((PWDFDEVICE_INIT)(ULONG_PTR)0x1200)
#define TARGET ((WDFIOTARGET)(ULONG_PTR)0x2000)
#define GATE ((WDFWAITLOCK)(ULONG_PTR)0x3000)
#define ENGINE ((WDFWAITLOCK)(ULONG_PTR)0x3100)
#define FIXLOCK ((WDFSPINLOCK)(ULONG_PTR)0x3200)
#define LOWERLOCK ((WDFSPINLOCK)(ULONG_PTR)0x3300)
#define WAITERS ((WDFQUEUE)(ULONG_PTR)0x4000)
#define LISTENERS ((WDFQUEUE)(ULONG_PTR)0x4100)
#define CONTROL ((WDFQUEUE)(ULONG_PTR)0x5000)
#define TIMER ((WDFTIMER)(ULONG_PTR)0x6000)
#define WORK ((WDFWORKITEM)(ULONG_PTR)0x6100)
#define FILE1 ((WDFFILEOBJECT)(ULONG_PTR)0x7000)
#define FILE2 ((WDFFILEOBJECT)(ULONG_PTR)0x7100)
#define EVENTREQ ((WDFREQUEST)(ULONG_PTR)0x8000)
#define MEMIN ((WDFMEMORY)(ULONG_PTR)0x8100)
#define MEMOUT ((WDFMEMORY)(ULONG_PTR)0x8200)
#define KEY ((WDFKEY)(ULONG_PTR)0x9000)
#define WDMKEY ((HANDLE)(ULONG_PTR)0x9001)
#define STRING ((WDFSTRING)(ULONG_PTR)0x9100)
#define MODULE ((HMODULE)(ULONG_PTR)0x40000000)
#define IMAGEFILE ((HANDLE)(ULONG_PTR)0xF11E)
#define HEAP ((HANDLE)(ULONG_PTR)0x4EA9)
#define FIX_ID 42U
#define NOT_FOUND 0xFFFFFFFFU

/* ---- clock and lock order ---- */
static ULONGLONG Clock;
enum { LockGate, LockEngine, LockFix, LockLower, LockCount };
static ULONG Held[LockCount];
static BOOLEAN EngineBusy;
static BOOLEAN LocksHeld(void) { return Held[LockGate] || Held[LockEngine] || Held[LockFix] || Held[LockLower]; }
static BOOLEAN GateOrSpinHeld(void) { return Held[LockGate] || Held[LockFix] || Held[LockLower]; }
static BOOLEAN OnlyEngineHeld(void) { return Held[LockEngine]==1 && !GateOrSpinHeld(); }
ULONGLONG TestTick(void) { return Clock; }
/* The engine's monotonic clock: a 10 MHz counter that runs with Clock. */
BOOL TestQpc(LARGE_INTEGER *Count) { Count->QuadPart=(LONGLONG)(Clock*10000U+1234U); return TRUE; }
BOOL TestQpf(LARGE_INTEGER *Frequency) { Frequency->QuadPart=10000000; return TRUE; }
VOID TestSleep(DWORD Ms) { CHECK(!GateOrSpinHeld() && Ms<=GN_LOWER_BACKOFF_MAX_MS); Clock+=Ms; }

/* ---- device creation ---- */
static GN_DEVICE Device;
static unsigned AddStep,AddFailure,WaitLocks,SpinLocks;
static WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
static WDF_FILEOBJECT_CONFIG FileConfig;
static WDF_IO_QUEUE_CONFIG ControlConfig;
static ULONG ManualQueues;
static BOOLEAN AddFails(void) { return ++AddStep==AddFailure; }

/* ---- registry record ---- */
typedef struct {
  ULONG Attempt,Stage,Status,Detail,Poison,Flushes,FlushedAttempt,DiagWrites,Opens,EnableL5;
  ULONG Log[128],LogCount,Details[64],DetailCount;
  BOOLEAN HavePoison,HaveEnableL5;
  NTSTATUS OpenStatus;
} MOCK_REG;
static MOCK_REG Reg;

/* ---- image and paths ---- */
static const WCHAR TestModulePath[]=L"C:\\Windows\\System32\\DriverStore\\FileRepository\\mtkgnss.inf_arm64_5f1d\\MtkGnss.dll";
static const WCHAR TestImagePath[]=L"C:\\Windows\\System32\\DriverStore\\FileRepository\\mtkgnss.inf_arm64_5f1d\\libmnl.so";
static const char TestConfigUtf8[]="C:\\Windows\\System32\\DriverStore\\FileRepository\\mtkgnss.inf_arm64_5f1d";
static const WCHAR TestData[]=L"C:\\Windows\\System32\\drivers\\DriverData\\MtkGnss";
static const char TestDataUtf8[]="C:\\Windows\\System32\\drivers\\DriverData\\MtkGnss";
static UCHAR TestImageBytes[4096],TestHeap[4096];
#define TestImage ((const void *)TestHeap)
static BOOLEAN HeapInUse,NoImage,DataFails;
static ULONG Mitigation,FileOpens,FileCloses,HeapAllocs,HeapFrees;

/* Fixtures and models; each reports its own file number. */
#undef TEST_FILE
#define TEST_FILE 3U
#include "NmeaTest.c"
#undef TEST_FILE
#define TEST_FILE 1U
#include "MockConn.c"
#undef TEST_FILE
#define TEST_FILE 2U
#include "MockEngine.c"
#undef TEST_FILE
#define TEST_FILE 0U

/* ---- requests and queues ---- */
typedef struct {
  UCHAR Buffer[8192];
  size_t In,Out;
  ULONG Complete;
  NTSTATUS Status;
  ULONG_PTR Bytes;
  WDFFILEOBJECT File;
} REQUEST;
C_ASSERT(sizeof(GNSS_EVENT_2)<=8192 && sizeof(GNSS_AGNSS_INJECT)<=8192);
static REQUEST Requests[16];
typedef struct { REQUEST *Items[16]; ULONG Count; } MQUEUE;
static MQUEUE Waiters,Listeners;
static MQUEUE *QueueOf(WDFQUEUE Q) { return Q==WAITERS?&Waiters:Q==LISTENERS?&Listeners:NULL; }

/* ---- timer and work item ---- */
static BOOLEAN TimerArmed,WorkQueued;
static ULONGLONG TimerDue;
static ULONG TimerStarts,WorkRuns,FailedCalls;
static WDF_DEVICE_FAILED_ACTION FailedAction;

/* ---- WDF ---- */
static PVOID MockContext(PWDF_DRIVER_GLOBALS G,WDFOBJECT O,PCWDF_OBJECT_CONTEXT_TYPE_INFO I) { (void)G; (void)I; CHECK(O==(WDFOBJECT)DEV); return &Device; }
static NTSTATUS MockWaitLockCreate(PWDF_DRIVER_GLOBALS G,PWDF_OBJECT_ATTRIBUTES A,WDFWAITLOCK *L) {
  (void)G; CHECK(A && A->ParentObject==(WDFOBJECT)DEV);
  if (AddFails()) return STATUS_INSUFFICIENT_RESOURCES;
  *L=WaitLocks++==0?GATE:ENGINE; return STATUS_SUCCESS;
}
static NTSTATUS MockWaitAcquire(PWDF_DRIVER_GLOBALS G,WDFWAITLOCK L,PLONGLONG Timeout) {
  (void)G;
  CHECK(!Held[LockFix] && !Held[LockLower]);
  if (L==ENGINE) {
    /* Bounded, and first in the lock order. */
    CHECK(Timeout && *Timeout==WDF_REL_TIMEOUT_IN_MS(GN_ENGINE_LOCK_MS) && !Held[LockGate] && !Held[LockEngine]);
    if (EngineBusy) { Clock+=GN_ENGINE_LOCK_MS; return STATUS_TIMEOUT; }
    Held[LockEngine]++; return STATUS_SUCCESS;
  }
  CHECK(L==GATE && !Timeout && !Held[LockGate]);
  Held[LockGate]++; return STATUS_SUCCESS;
}
static VOID MockWaitRelease(PWDF_DRIVER_GLOBALS G,WDFWAITLOCK L) {
  ULONG I=L==ENGINE?LockEngine:LockGate;
  (void)G; CHECK((L==ENGINE || L==GATE) && Held[I]==1); Held[I]--;
}
static NTSTATUS MockSpinCreate(PWDF_DRIVER_GLOBALS G,PWDF_OBJECT_ATTRIBUTES A,WDFSPINLOCK *L) {
  (void)G; CHECK(A && A->ParentObject==(WDFOBJECT)DEV);
  if (AddFails()) return STATUS_INSUFFICIENT_RESOURCES;
  *L=SpinLocks++==0?FIXLOCK:LOWERLOCK; return STATUS_SUCCESS;
}
/* Spin locks are leaves. */
static VOID MockSpinAcquire(PWDF_DRIVER_GLOBALS G,WDFSPINLOCK L) {
  (void)G; CHECK((L==FIXLOCK || L==LOWERLOCK) && !Held[LockFix] && !Held[LockLower]);
  Held[L==FIXLOCK?LockFix:LockLower]++;
}
static VOID MockSpinRelease(PWDF_DRIVER_GLOBALS G,WDFSPINLOCK L) {
  ULONG I=L==FIXLOCK?LockFix:LockLower;
  (void)G; CHECK(Held[I]==1); Held[I]--;
}
static WDFDEVICE MockQueueDevice(PWDF_DRIVER_GLOBALS G,WDFQUEUE Q) { (void)G; CHECK(Q==CONTROL); return DEV; }
static WDFOBJECT MockTimerParent(PWDF_DRIVER_GLOBALS G,WDFTIMER T) { (void)G; CHECK(T==TIMER); return (WDFOBJECT)DEV; }
static WDFOBJECT MockWorkParent(PWDF_DRIVER_GLOBALS G,WDFWORKITEM W) { (void)G; CHECK(W==WORK); return (WDFOBJECT)DEV; }
static WDFDEVICE MockFileDevice(PWDF_DRIVER_GLOBALS G,WDFFILEOBJECT F) { (void)G; CHECK(F==FILE1 || F==FILE2); return DEV; }
static WDFFILEOBJECT MockRequestFile(PWDF_DRIVER_GLOBALS G,WDFREQUEST R) { (void)G; return ((REQUEST *)R)->File; }
static NTSTATUS MockInput(PWDF_DRIVER_GLOBALS G,WDFREQUEST R,size_t Minimum,PVOID *P,size_t *Length) {
  REQUEST *Q=(REQUEST *)R; (void)G;
  if (Q->In<Minimum || !Q->In) return STATUS_BUFFER_TOO_SMALL;
  *P=Q->Buffer; if (Length) *Length=Q->In; return STATUS_SUCCESS;
}
static NTSTATUS MockOutput(PWDF_DRIVER_GLOBALS G,WDFREQUEST R,size_t Minimum,PVOID *P,size_t *Length) {
  REQUEST *Q=(REQUEST *)R; (void)G;
  if (Q->Out<Minimum || !Q->Out) return STATUS_BUFFER_TOO_SMALL;
  *P=Q->Buffer; if (Length) *Length=Q->Out; return STATUS_SUCCESS;
}
static VOID MockCompleteInfo(PWDF_DRIVER_GLOBALS G,WDFREQUEST R,NTSTATUS S,ULONG_PTR Bytes) {
  REQUEST *Q=(REQUEST *)R; (void)G;
  CHECK(!GateOrSpinHeld() && !Q->Complete && Bytes<=Q->Out);
  Q->Complete++; Q->Status=S; Q->Bytes=Bytes;
}
static VOID MockComplete(PWDF_DRIVER_GLOBALS G,WDFREQUEST R,NTSTATUS S) { MockCompleteInfo(G,R,S,0); }
static NTSTATUS MockForward(PWDF_DRIVER_GLOBALS G,WDFREQUEST R,WDFQUEUE Q) {
  MQUEUE *M=QueueOf(Q); (void)G;
  CHECK(M && Held[LockGate]==1 && M->Count<16);
  if (!M || M->Count>=16) return STATUS_INSUFFICIENT_RESOURCES;
  M->Items[M->Count++]=(REQUEST *)R; return STATUS_SUCCESS;
}
static NTSTATUS MockNext(PWDF_DRIVER_GLOBALS G,WDFQUEUE Q,WDFREQUEST *R) {
  MQUEUE *M=QueueOf(Q); ULONG I; (void)G;
  CHECK(M && Held[LockGate]==1);
  if (!M || !M->Count) return STATUS_NO_MORE_ENTRIES;
  *R=(WDFREQUEST)M->Items[0];
  for (I=1;I<M->Count;I++) M->Items[I-1]=M->Items[I];
  M->Count--;
  return STATUS_SUCCESS;
}
static WDF_IO_QUEUE_STATE MockQueueState(PWDF_DRIVER_GLOBALS G,WDFQUEUE Q,PULONG Queued,PULONG Owned) {
  MQUEUE *M=QueueOf(Q); (void)G;
  CHECK(M && Held[LockGate]==1);
  if (Queued) *Queued=M?M->Count:0;
  if (Owned) *Owned=0;
  return WdfIoQueueAcceptRequests|WdfIoQueueDispatchRequests;
}
/* WdfTimerStart on a queued timer replaces its due time. */
static BOOLEAN MockTimerStart(PWDF_DRIVER_GLOBALS G,WDFTIMER T,LONGLONG Due) {
  BOOLEAN Was=TimerArmed; (void)G;
  CHECK(T==TIMER && Due<0 && Due>=WDF_REL_TIMEOUT_IN_MS(GN_POLL_MS));
  TimerStarts++; TimerDue=Clock+(ULONGLONG)(-Due/10000); TimerArmed=TRUE;
  return Was;
}
static BOOLEAN MockTimerStop(PWDF_DRIVER_GLOBALS G,WDFTIMER T,BOOLEAN Wait) {
  (void)G; CHECK(T==TIMER && (!Wait || !LocksHeld()));
  TimerArmed=FALSE; return TRUE;
}
static NTSTATUS MockTimerCreate(PWDF_DRIVER_GLOBALS G,PWDF_TIMER_CONFIG T,PWDF_OBJECT_ATTRIBUTES A,WDFTIMER *O) {
  (void)G;
  CHECK(T->EvtTimerFunc==GnPoll && !T->Period && !T->AutomaticSerialization && A->ParentObject==(WDFOBJECT)DEV &&
        A->ExecutionLevel==WdfExecutionLevelPassive);
  if (AddFails()) return STATUS_INSUFFICIENT_RESOURCES;
  *O=TIMER; return STATUS_SUCCESS;
}
static NTSTATUS MockWorkCreate(PWDF_DRIVER_GLOBALS G,PWDF_WORKITEM_CONFIG W,PWDF_OBJECT_ATTRIBUTES A,WDFWORKITEM *O) {
  (void)G; CHECK(W->EvtWorkItemFunc==GnWork && !W->AutomaticSerialization && A->ParentObject==(WDFOBJECT)DEV);
  if (AddFails()) return STATUS_INSUFFICIENT_RESOURCES;
  *O=WORK; return STATUS_SUCCESS;
}
static VOID MockWorkEnqueue(PWDF_DRIVER_GLOBALS G,WDFWORKITEM W) { (void)G; CHECK(W==WORK); WorkQueued=TRUE; }
static VOID RunWork(void) {
  ULONG I;
  for (I=0;I<16 && WorkQueued;I++) { WorkQueued=FALSE; WorkRuns++; GnWork(WORK); CHECK(!LocksHeld()); }
  CHECK(!WorkQueued);
}
static VOID MockWorkFlush(PWDF_DRIVER_GLOBALS G,WDFWORKITEM W) { (void)G; CHECK(W==WORK && !LocksHeld()); RunWork(); }
static VOID MockPnp(PWDF_DRIVER_GLOBALS G,PWDFDEVICE_INIT Init,PWDF_PNPPOWER_EVENT_CALLBACKS P) { (void)G; CHECK(Init==INIT); memcpy(&Pnp,P,sizeof(Pnp)); }
static VOID MockFileConfig(PWDF_DRIVER_GLOBALS G,PWDFDEVICE_INIT Init,PWDF_FILEOBJECT_CONFIG F,PWDF_OBJECT_ATTRIBUTES A) {
  (void)G; CHECK(Init==INIT && !A); memcpy(&FileConfig,F,sizeof(FileConfig));
}
static NTSTATUS MockDeviceCreate(PWDF_DRIVER_GLOBALS G,PWDFDEVICE_INIT *Init,PWDF_OBJECT_ATTRIBUTES A,WDFDEVICE *D) {
  (void)G;
  CHECK(*Init==INIT && A->ExecutionLevel==WdfExecutionLevelPassive && A->SynchronizationScope==WdfSynchronizationScopeNone &&
        A->EvtCleanupCallback==GnDeviceCleanup);
  if (AddFails()) return STATUS_INSUFFICIENT_RESOURCES;
  *Init=NULL; *D=DEV; return STATUS_SUCCESS;
}
static NTSTATUS MockQueueCreate(PWDF_DRIVER_GLOBALS G,WDFDEVICE D,PWDF_IO_QUEUE_CONFIG Q,PWDF_OBJECT_ATTRIBUTES A,WDFQUEUE *O) {
  (void)G; (void)A; CHECK(D==DEV && Q->PowerManaged==WdfFalse);
  if (AddFails()) return STATUS_INSUFFICIENT_RESOURCES;
  if (Q->DispatchType==WdfIoQueueDispatchManual) { CHECK(O!=NULL); *O=ManualQueues++==0?WAITERS:LISTENERS; }
  else { CHECK(Q->DispatchType==WdfIoQueueDispatchSequential && Q->DefaultQueue && !O); memcpy(&ControlConfig,Q,sizeof(ControlConfig)); }
  return STATUS_SUCCESS;
}
static NTSTATUS MockInterface(PWDF_DRIVER_GLOBALS G,WDFDEVICE D,const GUID *Guid,PCUNICODE_STRING Reference) {
  (void)G; CHECK(D==DEV && !memcmp(Guid,&GUID_DEVINTERFACE_GNSS,sizeof(GUID)) && !Reference);
  return AddFails()?STATUS_INSUFFICIENT_RESOURCES:STATUS_SUCCESS;
}
static NTSTATUS MockDriverCreate(PWDF_DRIVER_GLOBALS G,PDRIVER_OBJECT D,PCUNICODE_STRING Path,PWDF_OBJECT_ATTRIBUTES A,PWDF_DRIVER_CONFIG C,WDFDRIVER *Out) {
  (void)G; (void)D; (void)Path; CHECK(!A && !Out && C->EvtDriverDeviceAdd==GnDeviceAdd); return STATUS_SUCCESS;
}
static VOID MockSetFailed(PWDF_DRIVER_GLOBALS G,WDFDEVICE D,WDF_DEVICE_FAILED_ACTION Action) {
  (void)G; CHECK(D==DEV); FailedCalls++; FailedAction=Action;
}
/* Registry: the record is written only under EngineLock. */
static BOOLEAN Named(PCUNICODE_STRING N,PCWSTR S) {
  ULONG I;
  for (I=0;S[I];I++) if (I>=N->Length/sizeof(WCHAR) || N->Buffer[I]!=S[I]) return FALSE;
  return I==N->Length/sizeof(WCHAR) && N->MaximumLength==N->Length+sizeof(WCHAR);
}
static NTSTATUS MockOpenKey(PWDF_DRIVER_GLOBALS G,WDFDEVICE D,ULONG Type,ACCESS_MASK Access,PWDF_OBJECT_ATTRIBUTES A,WDFKEY *K) {
  (void)G;
  CHECK(D==DEV && Type==(PLUGPLAY_REGKEY_DEVICE|WDF_REGKEY_DEVICE_SUBKEY) && Access==(KEY_READ|KEY_SET_VALUE) && !A && Held[LockEngine]==1);
  Reg.Opens++;
  if (Reg.OpenStatus) return Reg.OpenStatus;
  *K=KEY; return STATUS_SUCCESS;
}
static NTSTATUS MockAssignULong(PWDF_DRIVER_GLOBALS G,WDFKEY K,PCUNICODE_STRING N,ULONG V) {
  (void)G; CHECK(K==KEY && Held[LockEngine]==1);
  if (Named(N,L"Attempt")) { Reg.Attempt=V; if (Reg.LogCount<RTL_NUMBER_OF(Reg.Log)) Reg.Log[Reg.LogCount++]=V; }
  else if (Named(N,L"Stage")) Reg.Stage=V;
  else if (Named(N,L"Status")) Reg.Status=V;
  else if (Named(N,L"Detail")) { Reg.Detail=V; if (Reg.DetailCount<RTL_NUMBER_OF(Reg.Details)) Reg.Details[Reg.DetailCount++]=V; }
  else if (Named(N,L"PoisonCount")) { Reg.Poison=V; Reg.HavePoison=TRUE; }
  else CHECK(0);
  return STATUS_SUCCESS;
}
static NTSTATUS MockQueryULong(PWDF_DRIVER_GLOBALS G,WDFKEY K,PCUNICODE_STRING N,PULONG V) {
  (void)G; CHECK(K==KEY && Held[LockEngine]==1);
  if (Named(N,L"EnableL5")) { if (!Reg.HaveEnableL5) return STATUS_OBJECT_NAME_NOT_FOUND; *V=Reg.EnableL5; return STATUS_SUCCESS; }
  CHECK(Named(N,L"PoisonCount"));
  if (!Reg.HavePoison) return STATUS_OBJECT_NAME_NOT_FOUND;
  *V=Reg.Poison; return STATUS_SUCCESS;
}
static NTSTATUS MockAssignValue(PWDF_DRIVER_GLOBALS G,WDFKEY K,PCUNICODE_STRING N,ULONG Type,ULONG Length,PVOID Value) {
  const GN_DIAG *R=Value; (void)G;
  CHECK(K==KEY && Named(N,L"Diag") && Type==REG_BINARY && Length==sizeof(GN_DIAG) && Held[LockEngine]==1);
  CHECK(R->Magic==GN_DIAG_MAGIC && R->Version==GN_DIAG_VERSION && R->Size==sizeof(GN_DIAG) && R->Host.Size==sizeof(MNL_HOST_DIAG));
  memcpy(MtkGnssDiagCapture,Value,sizeof(MtkGnssDiagCapture)); Reg.DiagWrites++;
  return STATUS_SUCCESS;
}
static HANDLE MockWdmKey(PWDF_DRIVER_GLOBALS G,WDFKEY K) { (void)G; CHECK(K==KEY); return WDMKEY; }
LONG TestRegFlushKey(HKEY K) { CHECK((HANDLE)K==WDMKEY && Held[LockEngine]==1); Reg.Flushes++; Reg.FlushedAttempt=Reg.Attempt; return ERROR_SUCCESS; }
/* Engine image and directories. */
static NTSTATUS MockStringCreate(PWDF_DRIVER_GLOBALS G,PCUNICODE_STRING U,PWDF_OBJECT_ATTRIBUTES A,WDFSTRING *S) { (void)G; CHECK(!U && !A); *S=STRING; return STATUS_SUCCESS; }
static NTSTATUS MockDataDirectory(PWDF_DRIVER_GLOBALS G,WDFDRIVER D,WDFSTRING S) { (void)G; CHECK(D==DRIVER && S==STRING); return DataFails?STATUS_NOT_SUPPORTED:STATUS_SUCCESS; }
static VOID MockStringGet(PWDF_DRIVER_GLOBALS G,WDFSTRING S,PUNICODE_STRING U) {
  (void)G; CHECK(S==STRING);
  U->Buffer=(PWSTR)TestData; U->Length=sizeof(TestData)-sizeof(WCHAR); U->MaximumLength=sizeof(TestData);
}
static VOID MockDelete(PWDF_DRIVER_GLOBALS G,WDFOBJECT O) { (void)G; CHECK(O==(WDFOBJECT)STRING); }
BOOL TestModuleHandle(DWORD Flags,LPCWSTR Name,HMODULE *Module) {
  CHECK(Flags==(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT) && Name==(LPCWSTR)(ULONG_PTR)&GnDeviceAdd);
  *Module=MODULE; return TRUE;
}
DWORD TestModuleFileName(HMODULE Module,LPWSTR Buffer,DWORD Size) {
  DWORD I; CHECK(Module==MODULE && Size==GN_PATH);
  for (I=0;TestModulePath[I];I++) Buffer[I]=TestModulePath[I];
  Buffer[I]=0; return I;
}
HANDLE TestCreateFile(LPCWSTR Name,DWORD Access,DWORD Share,LPSECURITY_ATTRIBUTES Security,DWORD Disposition,DWORD Flags,HANDLE Template) {
  ULONG I;
  for (I=0;TestImagePath[I] && Name[I]==TestImagePath[I];I++) {}
  CHECK(!TestImagePath[I] && !Name[I] && Access==GENERIC_READ && Share==FILE_SHARE_READ && !Security &&
        Disposition==OPEN_EXISTING && Flags==FILE_ATTRIBUTE_NORMAL && !Template);
  if (NoImage) return INVALID_HANDLE_VALUE;
  FileOpens++; return IMAGEFILE;
}
BOOL TestFileSize(HANDLE File,PLARGE_INTEGER Size) { CHECK(File==IMAGEFILE); Size->QuadPart=sizeof(TestImageBytes); return TRUE; }
BOOL TestReadFile(HANDLE File,LPVOID Buffer,DWORD Length,LPDWORD Done,LPOVERLAPPED Overlapped) {
  CHECK(File==IMAGEFILE && Length==sizeof(TestImageBytes) && !Overlapped && Done);
  memcpy(Buffer,TestImageBytes,Length); *Done=Length; return TRUE;
}
BOOL TestCloseHandle(HANDLE Handle) { CHECK(Handle==IMAGEFILE); FileCloses++; return TRUE; }
HANDLE TestProcessHeap(void) { return HEAP; }
LPVOID TestHeapAlloc(HANDLE Heap,DWORD Flags,SIZE_T Bytes) {
  CHECK(Heap==HEAP && !Flags && !HeapInUse && Bytes==sizeof(TestHeap));
  HeapInUse=TRUE; HeapAllocs++; return TestHeap;
}
BOOL TestHeapFree(HANDLE Heap,DWORD Flags,LPVOID Memory) {
  CHECK(Heap==HEAP && !Flags && Memory==TestHeap && HeapInUse); HeapInUse=FALSE; HeapFrees++; return TRUE;
}
int TestWideToUtf8(UINT CodePage,DWORD Flags,LPCWCH Wide,int WideLength,LPSTR Out,int OutLength,LPCCH Default,LPBOOL Used) {
  int I; CHECK(CodePage==CP_UTF8 && !Flags && WideLength>0 && !Default && !Used);
  if (WideLength>OutLength) return 0;
  for (I=0;I<WideLength;I++) { CHECK(Wide[I]<0x80); Out[I]=(char)Wide[I]; }
  return WideLength;
}
HANDLE TestCurrentProcess(void) { return (HANDLE)(LONG_PTR)-1; }
BOOL TestMitigation(HANDLE Process,PROCESS_MITIGATION_POLICY Policy,PVOID Buffer,SIZE_T Length) {
  PROCESS_MITIGATION_DYNAMIC_CODE_POLICY *P=Buffer;
  CHECK(Process==(HANDLE)(LONG_PTR)-1 && Policy==ProcessDynamicCodePolicy && Length==sizeof(*P));
  if (Mitigation==2) return FALSE;
  P->ProhibitDynamicCode=Mitigation==1; return TRUE;
}

static VOID Setup(void) {
#define SET(N,F) Table[N##TableIndex]=(WDFFUNC)F
  SET(WdfObjectGetTypedContextWorker,MockContext); SET(WdfWaitLockCreate,MockWaitLockCreate); SET(WdfWaitLockAcquire,MockWaitAcquire);
  SET(WdfWaitLockRelease,MockWaitRelease); SET(WdfSpinLockCreate,MockSpinCreate); SET(WdfSpinLockAcquire,MockSpinAcquire);
  SET(WdfSpinLockRelease,MockSpinRelease); SET(WdfIoQueueGetDevice,MockQueueDevice); SET(WdfTimerGetParentObject,MockTimerParent);
  SET(WdfWorkItemGetParentObject,MockWorkParent); SET(WdfFileObjectGetDevice,MockFileDevice); SET(WdfRequestGetFileObject,MockRequestFile);
  SET(WdfRequestRetrieveInputBuffer,MockInput); SET(WdfRequestRetrieveOutputBuffer,MockOutput); SET(WdfRequestComplete,MockComplete);
  SET(WdfRequestCompleteWithInformation,MockCompleteInfo); SET(WdfRequestForwardToIoQueue,MockForward); SET(WdfIoQueueRetrieveNextRequest,MockNext);
  SET(WdfIoQueueGetState,MockQueueState); SET(WdfTimerStart,MockTimerStart); SET(WdfTimerStop,MockTimerStop); SET(WdfTimerCreate,MockTimerCreate);
  SET(WdfWorkItemCreate,MockWorkCreate); SET(WdfWorkItemEnqueue,MockWorkEnqueue); SET(WdfWorkItemFlush,MockWorkFlush);
  SET(WdfIoTargetSendIoctlSynchronously,MockSendSync); SET(WdfIoTargetCreate,MockTargetCreate); SET(WdfIoTargetOpen,MockTargetOpen);
  SET(WdfIoTargetClose,MockTargetClose); SET(WdfRequestCreate,MockRequestCreate); SET(WdfMemoryCreatePreallocated,MockMemory);
  SET(WdfRequestReuse,MockReuse); SET(WdfIoTargetFormatRequestForIoctl,MockFormat); SET(WdfRequestSetCompletionRoutine,MockCompletion);
  SET(WdfRequestSend,MockSend); SET(WdfRequestGetStatus,MockRequestStatus); SET(WdfDeviceInitSetPnpPowerEventCallbacks,MockPnp);
  SET(WdfDeviceInitSetFileObjectConfig,MockFileConfig); SET(WdfDeviceCreate,MockDeviceCreate); SET(WdfIoQueueCreate,MockQueueCreate);
  SET(WdfDeviceCreateDeviceInterface,MockInterface); SET(WdfDriverCreate,MockDriverCreate); SET(WdfDeviceOpenRegistryKey,MockOpenKey);
  SET(WdfRegistryAssignULong,MockAssignULong); SET(WdfRegistryQueryULong,MockQueryULong); SET(WdfRegistryAssignValue,MockAssignValue);
  SET(WdfRegistryWdmGetHandle,MockWdmKey); SET(WdfDeviceSetFailed,MockSetFailed); SET(WdfStringCreate,MockStringCreate);
  SET(WdfDriverRetrieveDriverDataDirectoryString,MockDataDirectory); SET(WdfStringGetUnicodeString,MockStringGet); SET(WdfObjectDelete,MockDelete);
#undef SET
  Globals.Driver=DRIVER;
}

/* ---- scenario helpers ---- */
static VOID Blank(void) {
  ULONG I;
  CHECK(!LocksHeld());
  memset(Held,0,sizeof(Held));
  memset(&Device,0,sizeof(Device)); memset(&Waiters,0,sizeof(Waiters)); memset(&Listeners,0,sizeof(Listeners));
  memset(&Reg,0,sizeof(Reg)); McInit(); MeInit();
  Clock=5000000; AddStep=AddFailure=WaitLocks=SpinLocks=ManualQueues=0; EngineBusy=FALSE;
  TimerArmed=WorkQueued=FALSE; TimerDue=0; TimerStarts=WorkRuns=FailedCalls=0; FailedAction=WdfDeviceFailedUndefined;
  HeapInUse=NoImage=DataFails=FALSE; Mitigation=0; FileOpens=FileCloses=HeapAllocs=HeapFrees=0;
  for (I=0;I<sizeof(TestImageBytes);I++) TestImageBytes[I]=(UCHAR)(I^0x5AU);
}
/* Runs supplier events, queued work and the timer as they fall due, for Ms. */
static VOID Advance(ULONG Ms) {
  ULONGLONG End=Clock+Ms; ULONG Guard;
  for (Guard=0;Guard<100000;Guard++) {
    McPump(); RunWork();
    if (!TimerArmed || TimerDue>End) break;
    if (TimerDue>Clock) Clock=TimerDue;
    TimerArmed=FALSE; GnPoll(TIMER); CHECK(!LocksHeld());
  }
  CHECK(Guard<100000);
  if (Clock<End) Clock=End;
  McPump(); RunWork();
}
static VOID AddDevice(void) {
  CHECK(GnDeviceAdd(DRIVER,INIT)==STATUS_SUCCESS);
  CHECK(Pnp.EvtDeviceD0Entry==GnD0Entry && Pnp.EvtDeviceD0Exit==GnD0Exit &&
        Pnp.EvtDeviceReleaseHardware==GnReleaseHardware && Pnp.EvtDeviceSurpriseRemoval==GnRemoved);
  CHECK(FileConfig.EvtDeviceFileCreate==GnFileCreate && FileConfig.EvtFileCleanup==GnFileCleanup && ControlConfig.EvtIoDeviceControl==GnIoctl);
  CHECK(Device.Device==DEV && Device.Gate==GATE && Device.EngineLock==ENGINE && Device.FixLock==FIXLOCK && Device.Lower.Lock==LOWERLOCK);
}
static REQUEST *Prepare(unsigned Slot,WDFFILEOBJECT File,const void *Input,size_t In,size_t Out) {
  REQUEST *R=&Requests[Slot];
  R->In=In; R->Out=Out; R->File=File; R->Complete=0; R->Status=STATUS_PENDING; R->Bytes=0;
  if (In) memcpy(R->Buffer,Input,In);
  return R;
}
static REQUEST *Issue(unsigned Slot,WDFFILEOBJECT File,ULONG Code,const void *Input,size_t In,size_t Out) {
  REQUEST *R=Prepare(Slot,File,Input,In,Out);
  GnIoctl(CONTROL,(WDFREQUEST)R,Out,In,Code); CHECK(!LocksHeld());
  return R;
}
static NTSTATUS OpenHandle(WDFFILEOBJECT File) {
  REQUEST *R=Prepare(15,File,NULL,0,0);
  GnFileCreate(DEV,(WDFREQUEST)R,File);
  CHECK(R->Complete==1);
  return R->Status;
}
/* Started device with its handle open. Attach: functions of a transport
 * that came online before the target opened (its RESET_END never reaches
 * this driver); 0 leaves the supplier before its first attach. */
static ULONG BringEnableL5;
static VOID Bring(ULONG Attach) {
  Blank();
  if (BringEnableL5) { Reg.HaveEnableL5=TRUE; Reg.EnableL5=BringEnableL5; }
  if (Attach) McAttach(Attach);
  AddDevice();
  CHECK(GnD0Entry(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS && Device.Ready && Mc.TargetOpen && Mc.Waiting);
  CHECK(OpenHandle(FILE1)==STATUS_SUCCESS && Device.Owner==FILE1);
}
/* Bring with EnableL5 set in the device's key. */
static VOID BringL5(ULONG Attach,ULONG EnableL5) { BringEnableL5=EnableL5; Bring(Attach); BringEnableL5=0; }
static NTSTATUS Platform(BOOL Agnss) {
  GNSS_PLATFORM_CAPABILITY P; memset(&P,0,sizeof(P)); P.Size=sizeof(P); P.Version=GNSS_DRIVER_VERSION_6; P.SupportAgnssInjection=Agnss;
  return Issue(0,FILE1,IOCTL_GNSS_SEND_PLATFORM_CAPABILITY,&P,sizeof(P),0)->Status;
}
static UCHAR CommandBuffer[FIELD_OFFSET(GNSS_DRIVERCOMMAND_PARAM,CommandData)+8];
static REQUEST *Command(ULONG Type,const void *Data,ULONG Size) {
  GNSS_DRIVERCOMMAND_PARAM *P=(void *)CommandBuffer; ULONG Length=FIELD_OFFSET(GNSS_DRIVERCOMMAND_PARAM,CommandData)+(Size?Size:4U);
  memset(CommandBuffer,0,sizeof(CommandBuffer));
  P->Size=Length; P->Version=GNSS_DRIVER_VERSION_6; P->CommandType=(GNSS_DRIVERCOMMAND_TYPE)Type; P->CommandDataSize=Size;
  if (Size) memcpy(P->CommandData,Data,Size);
  return Issue(0,FILE1,IOCTL_GNSS_SEND_DRIVERCOMMAND,P,Length,0);
}
static NTSTATUS Enable(BOOL On) { return Command(GNSS_SetLocationServiceEnabled,&On,sizeof(On))->Status; }
static GNSS_FIXSESSION_PARAM SessionParam;
static REQUEST *Session(ULONG Code,ULONG Id,ULONG Accuracy,ULONG Confidence,ULONG Response) {
  GNSS_FIXSESSION_PARAM *P=&SessionParam;
  memset(P,0,sizeof(*P)); P->Size=sizeof(*P); P->Version=GNSS_DRIVER_VERSION_6;
  P->FixSessionID=Id; P->SessionType=GNSS_FixSession_SingleShot;
  P->FixLevelOfDetails=GNSS_FIXDETAIL_BASIC|GNSS_FIXDETAIL_ACCURACY|GNSS_FIXDETAIL_SATELLITE;
  P->HorizontalAccuracy=Accuracy; P->HorizontalConfidence=Confidence;
  P->SingleShotParam.Size=sizeof(P->SingleShotParam); P->SingleShotParam.Version=GNSS_DRIVER_VERSION_6; P->SingleShotParam.ResponseTime=Response;
  return Issue(1,FILE1,Code,P,sizeof(*P),0);
}
static NTSTATUS Start(ULONG Accuracy,ULONG Confidence,ULONG Response) {
  return Session(IOCTL_GNSS_START_FIXSESSION,FIX_ID,Accuracy,Confidence,Response)->Status;
}
static NTSTATUS Modify(ULONG Id,ULONG Accuracy,ULONG Confidence) {
  return Session(IOCTL_GNSS_MODIFY_FIXSESSION,Id,Accuracy,Confidence,0)->Status;
}
static REQUEST *GetId(unsigned Slot,ULONG Id,size_t Out) { return Issue(Slot,FILE1,IOCTL_GNSS_GET_FIXDATA,&Id,sizeof(Id),Out); }
static REQUEST *Get(unsigned Slot) { return GetId(Slot,FIX_ID,sizeof(GNSS_EVENT_2)); }
static NTSTATUS Stop(ULONG Id) {
  GNSS_STOPFIXSESSION_PARAM P; memset(&P,0,sizeof(P)); P.Size=sizeof(P); P.Version=GNSS_DRIVER_VERSION_6; P.FixSessionID=Id;
  return Issue(1,FILE1,IOCTL_GNSS_STOP_FIXSESSION,&P,sizeof(P),0)->Status;
}
static REQUEST *Listen(unsigned Slot) { return Issue(Slot,FILE1,IOCTL_GNSS_LISTEN_AGNSS,NULL,0,sizeof(GNSS_EVENT_2)); }
static GNSS_AGNSS_INJECT Inject;
static VOID InjectHeader(GNSS_AGNSS_REQUEST_TYPE Type,ULONG DataSize) {
  memset(&Inject,0,sizeof(Inject)); Inject.Size=sizeof(Inject); Inject.Version=GNSS_DRIVER_VERSION_6;
  Inject.InjectionType=Type; Inject.InjectionStatus=STATUS_SUCCESS; Inject.InjectionDataSize=DataSize;
}
static NTSTATUS SendInject(size_t Length) { return Issue(2,FILE1,IOCTL_GNSS_INJECT_AGNSS,&Inject,Length,0)->Status; }
static VOID TimeData(int64_t UtcMs,ULONG Uncertainty) {
  ULONGLONG Stamp=GN_FILETIME_1970+(ULONGLONG)UtcMs*10000U;
  InjectHeader(GNSS_AGNSS_TimeInjection,sizeof(Inject.Time));
  Inject.Time.Size=sizeof(Inject.Time); Inject.Time.Version=GNSS_DRIVER_VERSION_6;
  Inject.Time.UtcTime.dwLowDateTime=(DWORD)Stamp; Inject.Time.UtcTime.dwHighDateTime=(DWORD)(Stamp>>32); Inject.Time.TimeUncertainty=Uncertainty;
}
static NTSTATUS InjectTime(int64_t UtcMs,ULONG Uncertainty) { TimeData(UtcMs,Uncertainty); return SendInject(sizeof(Inject)); }
static VOID PositionData(double Latitude,double Longitude,ULONG Accuracy,ULONG Confidence,ULONG Age) {
  InjectHeader(GNSS_AGNSS_PositionInjection,sizeof(Inject.Position));
  Inject.Position.Size=sizeof(Inject.Position); Inject.Position.Version=GNSS_DRIVER_VERSION_6; Inject.Position.Age=Age;
  Inject.Position.BasicData.Size=sizeof(Inject.Position.BasicData); Inject.Position.BasicData.Version=GNSS_DRIVER_VERSION_6;
  Inject.Position.BasicData.Latitude=Latitude; Inject.Position.BasicData.Longitude=Longitude;
  Inject.Position.AccuracyData.Size=sizeof(Inject.Position.AccuracyData); Inject.Position.AccuracyData.Version=GNSS_DRIVER_VERSION_6;
  Inject.Position.AccuracyData.HorizontalAccuracy=Accuracy; Inject.Position.AccuracyData.HorizontalConfidence=Confidence;
}
static NTSTATUS InjectPosition(double Latitude,double Longitude,ULONG Accuracy,ULONG Confidence,ULONG Age) {
  PositionData(Latitude,Longitude,Accuracy,Confidence,Age); return SendInject(sizeof(Inject));
}
/* One engine epoch at 12:35:Second on RMC date 120626 with the given ACCURACY
 * (68 percent) field; the provider takes it at a poll after the epoch gap. */
static char Gga[]="GNGGA,1235SS.00,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,";
static char Rmc[]="GNRMC,1235SS.00,A,4807.0380,N,01131.0000,E,022.4,084.4,120626,003.1,W,A";
static char Acc[32]="GNACCURACY,";
static VOID Digits(char *At,ULONG Value) { At[0]=(char)('0'+Value/10U); At[1]=(char)('0'+Value%10U); }
static VOID Epoch(ULONG Second,const char *Accuracy) {
  ULONG I;
  Digits(Gga+10,Second); Digits(Rmc+10,Second);
  for (I=0;Accuracy[I] && I<16U;I++) Acc[11+I]=Accuracy[I];
  Acc[11+I]=0;
  MeNmea(Gga); MeNmea(Rmc);
  MeNmea("GNGSA,A,3,04,05,09,12,,,,,,,,,2.5,1.3,2.1,1");
  MeNmea("GPGSV,1,1,04,04,45,120,40,05,30,200,35,09,10,045,20,12,60,300,45");
  MeNmea("GLGSV,1,1,01,65,20,100,30");
  MeNmea(Acc);
}
static BOOLEAN Near(double A,double B,double Tolerance) { double D=A-B; return D<=Tolerance && D>=-Tolerance; }
static BOOLEAN IsNan(double V) { uint64_t B=GnRaw(V); return (B&UINT64_C(0x7ff0000000000000))==UINT64_C(0x7ff0000000000000) && (B&UINT64_C(0xfffffffffffff)); }
static BOOLEAN AllZero(const void *P,size_t N) { const UCHAR *B=P; size_t I; for (I=0;I<N;I++) if (B[I]) return FALSE; return TRUE; }
static const GNSS_EVENT_2 *EventOf(const REQUEST *R) { return (const GNSS_EVENT_2 *)R->Buffer; }
static ULONG FindAttempt(ULONG Value,ULONG From) { ULONG I; for (I=From;I<Reg.LogCount;I++) if (Reg.Log[I]==Value) return I; return NOT_FOUND; }
/* The attempt marker was flushed before the stage and the bare stage was
 * written after it (nested stages may come between). */
static BOOLEAN Marked(ULONG Stage) { ULONG I=FindAttempt(GN_ATTEMPT_MARK|Stage,0); return I!=NOT_FOUND && FindAttempt(Stage,I+1)!=NOT_FOUND; }
static BOOLEAN DetailSeen(ULONG Detail) { ULONG I; for (I=0;I<Reg.DetailCount;I++) if (Reg.Details[I]==Detail) return TRUE; return FALSE; }
static const GN_DIAG *Record(void) { return (const GN_DIAG *)MtkGnssDiagCapture; }
static BOOLEAN Hardware(const GNSS_CHIPSETINFO *C,PCWSTR Text) { ULONG I; for (I=0;Text[I];I++) if (C->HardwareID[I]!=Text[I]) return FALSE; return !C->HardwareID[I]; }
static const GNSS_CHIPSETINFO *Chipset(void) {
  REQUEST *R=Issue(0,FILE1,IOCTL_GNSS_GET_CHIPSETINFO,NULL,0,sizeof(GNSS_CHIPSETINFO));
  CHECK(R->Status==STATUS_SUCCESS && R->Bytes==sizeof(GNSS_CHIPSETINFO));
  return (const GNSS_CHIPSETINFO *)R->Buffer;
}
static VOID Running(ULONG Functions,BOOL Agnss) {
  Bring(Functions);
  CHECK(Platform(Agnss)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS);
  Advance(0);
  CHECK(Me.Running && Device.Running && Device.EngineUp);
}

/* ---- tests ---- */
static VOID AccuracyTest(void) {
  ULONGLONG Stamp; double Inf,Nan;
  CHECK(Near(GnScale[68],1.5095921854516636,1e-12) && Near(GnScale[95],2.4477468306808161,1e-12));
  CHECK(Near(GnFrom68(1.0,95),1.6214623090066278,1e-12) && Near(GnFrom68(1.0,68),1.0,1e-12));
  CHECK(GnFrom68(1.0,0)==GnFrom68(1.0,95) && GnFrom68(1.0,100)==GnFrom68(1.0,95));
  CHECK(Near(GnFrom68(1.0,50),0.779952383075697,1e-9) && GnFrom68(1.0,99)>GnFrom68(1.0,95));
  CHECK(GnTimestamp(NT_EPOCH_UTC,&Stamp) && Stamp==GN_FILETIME_1970+(ULONGLONG)NT_EPOCH_UTC*10000U);
  CHECK(GnTimestamp(-1000,&Stamp) && Stamp==GN_FILETIME_1970-10000000U && !GnTimestamp(INT64_MIN,&Stamp));
  GnBits(&Inf,UINT64_C(0x7ff0000000000000)); GnBits(&Nan,GN_NAN);
  CHECK(GnFinite(1.0) && !GnFinite(Inf) && !GnFinite(Nan) && IsNan(Nan) && !IsNan(Inf));
  CHECK(GnMnlStatus(MNL_E_EXEC)==STATUS_DYNAMIC_CODE_BLOCKED && GnMnlStatus(MNL_E_RESET)==STATUS_CONNECTION_RESET &&
        GnMnlStatus(MNL_E_POISONED)==STATUS_INTERNAL_ERROR && GnMnlStatus(MNL_E_TIMEOUT)==STATUS_IO_TIMEOUT && GnMnlStatus(-99)==STATUS_UNSUCCESSFUL);
  CHECK(GnPermanent(MNL_E_IMAGE) && GnPermanent(MNL_E_EXEC) && !GnPermanent(MNL_E_TIMEOUT) && !GnPermanent(MNL_E_RESET) && !GnPermanent(MNL_E_LOWER));
}

static VOID CreationTest(void) {
  const GN_DIAG *R=Record(); unsigned I;
  CHECK(DriverEntry(NULL,NULL)==STATUS_SUCCESS && GnDllMain(NULL,DLL_PROCESS_ATTACH,NULL));
  for (I=1;I<=15;I++) { Blank(); AddFailure=I; CHECK(GnDeviceAdd(DRIVER,INIT)==STATUS_INSUFFICIENT_RESOURCES); }
  Blank(); AddDevice();
  /* No engine image: D0 fails and the record says where. */
  NoImage=TRUE;
  CHECK(GnD0Entry(DEV,WdfPowerDeviceD3)==STATUS_OBJECT_NAME_NOT_FOUND && !Device.Ready && !Mc.TargetOpen && !HeapInUse);
  CHECK(Reg.Stage==GN_STAGE_IMAGE_LOAD && Reg.Status==(ULONG)STATUS_OBJECT_NAME_NOT_FOUND && Reg.Attempt==GN_STAGE_IMAGE_LOAD);
  CHECK(Reg.Log[0]==(GN_ATTEMPT_MARK|GN_STAGE_IMAGE_LOAD) && Reg.Flushes>=2);
  NoImage=FALSE; DataFails=TRUE;
  CHECK(GnD0Entry(DEV,WdfPowerDeviceD3)==STATUS_NOT_SUPPORTED && !Device.Ready && !HeapInUse);
  DataFails=FALSE; Mc.TargetOpenStatus=STATUS_DEVICE_NOT_CONNECTED;
  CHECK(GnD0Entry(DEV,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_CONNECTED && Reg.Stage==GN_STAGE_LOWER_OPEN && Device.Image && HeapAllocs==1);
  CHECK(FileOpens==1 && FileCloses==1);
  Mc.TargetOpenStatus=STATUS_SUCCESS; Mc.QueryVariant=2;
  CHECK(GnD0Entry(DEV,WdfPowerDeviceD3)==STATUS_DEVICE_CONFIGURATION_ERROR && !Mc.TargetOpen && !Mc.Waiting && Mc.Cancelled==1);
  CHECK(Reg.Stage==GN_STAGE_LOWER_QUERY && Device.Lower.Stats.QueryFailures==1 && !Device.Ready);
  /* Before the first transport attach: generation 0, RESETTING, no functions. */
  Mc.QueryVariant=0;
  CHECK(GnD0Entry(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS && Device.Ready && HeapAllocs==1 && FileOpens==1);
  CHECK(Reg.Stage==GN_STAGE_LOWER_QUERY && !Reg.Status && Reg.Detail==GN_DETAIL_LOWER_NOT_READY && Marked(GN_STAGE_LOWER_QUERY));
  CHECK(Device.Lower.State==MTK_RADIO_STATE_RESETTING && !Device.Lower.Generation && !Device.Lower.Functions && !GnLowerUsable(&Device.Lower));
  CHECK(R->Stage==GN_STAGE_LOWER_QUERY && R->LowerState==MTK_RADIO_STATE_RESETTING && R->ImageBytes==sizeof(TestImageBytes) &&
        (R->Flags&(GN_DIAG_IMAGE|GN_DIAG_READY))==GN_DIAG_IMAGE &&
        (R->LowerFlags&(GN_LOWER_TARGET_OPEN|GN_LOWER_EVENT_ARMED))==(GN_LOWER_TARGET_OPEN|GN_LOWER_EVENT_ARMED));
  /* The first attach queues RESET_END for a file that was already open. */
  McAttach(0x44);
  CHECK(GnLowerUsable(&Device.Lower) && Device.Lower.Generation==1 && Device.Lower.Stats.Events==1 && Mc.Waiting && WorkQueued);
  CHECK(OpenHandle(FILE1)==STATUS_SUCCESS && OpenHandle(FILE2)==STATUS_DEVICE_NOT_READY);
  GnFileCleanup(FILE2); CHECK(Device.Owner==FILE1);
  GnFileCleanup(FILE1); CHECK(!Device.Owner && OpenHandle(FILE2)==STATUS_SUCCESS);
  GnDeviceCleanup((WDFOBJECT)DEV); CHECK(!HeapInUse && HeapFrees==1);
}

/* A transport that came online before the target opened sends this file no
 * RESET_END; QUERY_INFO after the open makes the channel usable. */
static VOID NoReplayTest(void) {
  Bring(0x04);
  CHECK(GnLowerUsable(&Device.Lower) && Device.Lower.Generation==1 && Device.Lower.Functions==0x04 && !Device.Lower.Stats.Events && !Mc.EventCount);
  CHECK(Reg.Stage==GN_STAGE_LOWER_QUERY && Reg.Detail==GN_DETAIL_NONE);
  CHECK(Platform(FALSE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS);
  Advance(0);
  CHECK(Me.Starts==1 && Me.Running && Me.CreateFlags[0]==0 && Mc.Opens[MTK_RADIO_FUNCTION_GPS]==1 && !Mc.Opens[MTK_RADIO_FUNCTION_GPS_L5]);
}

static VOID SessionTest(void) {
  static GNSS_DEVICE_CAPABILITY Capability; REQUEST *R,*G1,*G2,*L3; const GNSS_EVENT_2 *E; const GNSS_FIXDATA_2 *F;
  const GNSS_CHIPSETINFO *C; ULONG I,Seen=0;
  Bring(0x44);
  /* Capabilities: single-shot only, nothing claimed that is not done. */
  R=Issue(0,FILE1,IOCTL_GNSS_GET_DEVICE_CAPABILITY,NULL,0,sizeof(Capability));
  CHECK(R->Status==STATUS_SUCCESS && R->Bytes==sizeof(Capability));
  memcpy(&Capability,R->Buffer,sizeof(Capability));
  CHECK(Capability.Size==sizeof(Capability) && Capability.Version==GNSS_DRIVER_VERSION_6 &&
        Capability.GnssBreadCrumbPayloadVersion==BREADCRUMBING_UNSUPPORTED);
  Capability.Size=Capability.Version=0; CHECK(AllZero(&Capability,sizeof(Capability)));
  C=Chipset();
  CHECK(C->ManufacturerID[0]==L'M' && C->ManufacturerID[7]==L'k' && !C->ManufacturerID[8] && Hardware(C,L"MT6789 GNSS L1"));
  CHECK(C->FirmwareVersion[0]==L'0' && C->FirmwareVersion[1]==L'x' && C->FirmwareVersion[6]==L'8' && C->FirmwareVersion[7]==L'A' &&
        C->FirmwareVersion[8]==L'1' && C->FirmwareVersion[9]==L'0' && !C->FirmwareVersion[10]);
  /* Nothing before the platform handshake; the location switch starts off. */
  CHECK(Enable(TRUE)==STATUS_INVALID_DEVICE_STATE && Start(10,95,0)==STATUS_DEVICE_NOT_READY && Listen(3)->Status==STATUS_INVALID_DEVICE_STATE);
  CHECK(Platform(TRUE)==STATUS_SUCCESS && Device.AgnssPlatform && !Device.Enabled && Start(10,95,0)==STATUS_DEVICE_NOT_READY);
  { BOOL Bad=2; CHECK(Command(GNSS_SetLocationServiceEnabled,&Bad,sizeof(Bad))->Status==STATUS_INVALID_PARAMETER); }
  CHECK(Command(GNSS_SetSuplVersion,NULL,0)->Status==STATUS_NOT_SUPPORTED);
  CHECK(Enable(TRUE)==STATUS_SUCCESS && Device.Enabled);
  Advance(0); CHECK(!Me.Creates);
  /* A listener parks until the engine runs. */
  L3=Listen(3); CHECK(!L3->Complete && Listeners.Count==1);
  CHECK(Start(10,95,0)==STATUS_SUCCESS && Device.Active && Device.Lease==1 && Device.Sessions==1);
  CHECK(Start(10,95,0)==STATUS_DEVICE_BUSY);
  { GNSS_FIXSESSION_PARAM *P=&SessionParam; P->SessionType=GNSS_FixSession_ContinuousTracking;
    CHECK(Issue(1,FILE1,IOCTL_GNSS_START_FIXSESSION,P,sizeof(*P),0)->Status==STATUS_INVALID_PARAMETER); }
  G1=Get(4); CHECK(!G1->Complete && Waiters.Count==1 && FindAttempt(GN_ATTEMPT_MARK|GN_STAGE_ENGINE_CREATE,0)==NOT_FOUND);
  Advance(0);
  /* L1 only although function 6 is offered (EnableL5 unset), started hot,
   * each stage marked and flushed first. */
  CHECK(Marked(GN_STAGE_ENGINE_CREATE) && Marked(GN_STAGE_ENGINE_START));
  CHECK(Me.Creates==1 && Me.CreateFlags[0]==0 && Me.Starts==1 && Me.StartType==MNL_START_HOT && Me.Running);
  CHECK(Mc.Opens[MTK_RADIO_FUNCTION_GPS]==1 && !Mc.Opens[MTK_RADIO_FUNCTION_GPS_L5] && !Mc.BadFunctions);
  CHECK(Mc.Fn[MTK_RADIO_FUNCTION_GPS].Open && !Device.L5Running && !(Record()->Flags&(GN_DIAG_L5_ENABLED|GN_DIAG_HOST_L5)));
  /* The boot write goes out in order, split at MaxWrite 1996. */
  CHECK(Mc.ChunkCount==3 && Mc.Chunks[0]==1996 && Mc.Chunks[1]==1996 && Mc.Chunks[2]==108 && Mc.WrittenLength==ME_BOOT_BYTES);
  CHECK(!memcmp(Mc.Written,Me.Boot,ME_BOOT_BYTES) && Mc.MaxTimeoutMs[McIndex(IOCTL_MTK_RADIO_READ)]==100);
  /* AGNSS: time first, then position. */
  CHECK(L3->Complete==1 && L3->Status==STATUS_SUCCESS && L3->Bytes==sizeof(GNSS_EVENT_2));
  E=EventOf(L3);
  CHECK(E->Size==sizeof(GNSS_EVENT_2) && E->EventType==GNSS_Event_RequireAgnss && E->AgnssRequest.RequestType==GNSS_AGNSS_TimeInjection);
  R=Listen(3); CHECK(R->Status==STATUS_SUCCESS && EventOf(R)->AgnssRequest.RequestType==GNSS_AGNSS_PositionInjection);
  L3=Listen(3); CHECK(!L3->Complete);
  CHECK(Hardware(Chipset(),L"MT6789 GNSS L1"));
  /* Injection reaches the engine; a 95 percent radius goes in at 68 percent. */
  CHECK(InjectTime(NT_EPOCH_UTC,50)==STATUS_SUCCESS && Me.InjectTimes==1 && Me.TimeMs==NT_EPOCH_UTC &&
        Me.TimeReference==(int64_t)Clock && Me.TimeUncertainty==50 && Marked(GN_STAGE_INJECT));
  CHECK(InjectPosition(48.1,11.5,100,95,10)==STATUS_SUCCESS && Me.InjectLocations==1 && Near(Me.Accuracy,61.672725566630014,1e-9) &&
        Near(Me.Latitude,48.1,0) && Near(Me.Longitude,11.5,0));
  CHECK(InjectPosition(48.1,11.5,50,68,10)==STATUS_SUCCESS && Near(Me.Accuracy,50.0,1e-12));
  CHECK(InjectPosition(48.1,11.5,100,0,10)==STATUS_SUCCESS && Near(Me.Accuracy,61.672725566630014,1e-9) && Me.InjectLocations==3);
  /* 8 m at 68 percent is 12.97 m at 95 percent: not final for 10 m. */
  Epoch(19,"8.0"); CHECK(!G1->Complete);
  Advance(500);
  CHECK(G1->Complete==1 && G1->Status==STATUS_SUCCESS && G1->Bytes==sizeof(GNSS_EVENT_2));
  E=EventOf(G1); F=&E->FixData2;
  CHECK(E->Size==sizeof(*E) && E->Version==GNSS_DRIVER_VERSION_6 && E->EventType==GNSS_Event_FixAvailable_2 && E->EventDataSize==sizeof(*F));
  CHECK(F->FixSessionID==FIX_ID && !F->IsFinalFix && F->FixStatus==STATUS_SUCCESS &&
        F->FixLevelOfDetails==(GNSS_FIXDETAIL_BASIC|GNSS_FIXDETAIL_ACCURACY|GNSS_FIXDETAIL_SATELLITE));
  CHECK(Near(F->BasicData.Latitude,48.0+7.038/60.0,1e-9) && Near(F->BasicData.Longitude,11.0+31.0/60.0,1e-9));
  CHECK(Near(F->BasicData.Altitude,545.4,1e-9) && Near(F->BasicData.AltitudeEllipsoid,592.3,1e-9) &&
        Near(F->BasicData.Speed,22.4*1852.0/3600.0,1e-9) && Near(F->BasicData.Heading,84.4,1e-9));
  CHECK(Near(F->AccuracyData.HorizontalAccuracy,12.971698472053022,1e-9) && !F->AccuracyData.HorizontalConfidence &&
        !F->AccuracyData.HeadingConfidence && !F->AccuracyData.AltitudeConfidence && !F->AccuracyData.SpeedConfidence);
  CHECK(Near(F->AccuracyData.HorizontalDilutionOfPrecision,1.3,1e-9) && Near(F->AccuracyData.PositionDilutionOfPrecision,2.5,1e-9) &&
        IsNan(F->AccuracyData.GeometricDilutionOfPrecision) && IsNan(F->AccuracyData.AltitudeAccuracy) &&
        IsNan(F->AccuracyData.HorizontalErrorMajorAxis));
  CHECK(((ULONGLONG)F->FixTimeStamp.dwHighDateTime<<32|F->FixTimeStamp.dwLowDateTime)==GN_FILETIME_1970+(ULONGLONG)NT_EPOCH_UTC*10000U);
  CHECK(F->SatelliteData.SatelliteCount==5);
  for (I=0;I<F->SatelliteData.SatelliteCount && I<GNSS_MAXSATELLITE;I++) {
    const GNSS_SATELLITEINFO *S=&F->SatelliteData.SatelliteArray[I];
    if (S->SatelliteId==((GN_CONST_GPS<<16)|4U)) { Seen|=1; CHECK(S->UsedInPositiong && Near(S->SignalToNoiseRatio,40,0) && Near(S->Elevation,45,0) && Near(S->Azimuth,120,0)); }
    if (S->SatelliteId==((GN_CONST_GLONASS<<16)|1U)) { Seen|=2; CHECK(!S->UsedInPositiong && Near(S->SignalToNoiseRatio,30,0)); }
  }
  CHECK(Seen==3);
  /* 3 m at 68 percent is 4.86 m at 95 percent: final. */
  G2=Get(5); CHECK(!G2->Complete);
  Epoch(20,"3.0"); Advance(500);
  CHECK(G2->Complete==1 && G2->Status==STATUS_SUCCESS && EventOf(G2)->FixData2.IsFinalFix &&
        Near(EventOf(G2)->FixData2.AccuracyData.HorizontalAccuracy,4.864386927019884,1e-9));
  CHECK(Get(6)->Status==STATUS_NO_MORE_ENTRIES && Device.Fixes==2 && Device.FinalFixes==1);
  /* The engine lingers for a following session, then stops. */
  Advance(GN_ENGINE_LINGER_MS-1000); CHECK(Me.Running && !Me.Stops);
  Advance(1400);
  CHECK(!Me.Running && Me.Stops==1 && !Mc.Fn[MTK_RADIO_FUNCTION_GPS].Open && !Mc.Fn[MTK_RADIO_FUNCTION_GPS_L5].Open && !Device.EngineUp);
  CHECK(Reg.Stage==GN_STAGE_ENGINE_STOP && !TimerArmed && !L3->Complete);
  CHECK(Stop(43)==STATUS_INVALID_PARAMETER && Stop(FIX_ID)==STATUS_SUCCESS && !Device.Active && Stop(FIX_ID)==STATUS_INVALID_PARAMETER);
  /* The next session reuses the engine and serves the parked listener. */
  CHECK(Start(10,95,0)==STATUS_SUCCESS); Advance(0);
  CHECK(Me.Creates==1 && Me.Starts==2 && Me.Running && Mc.Opens[MTK_RADIO_FUNCTION_GPS]==2);
  CHECK(L3->Complete==1 && EventOf(L3)->AgnssRequest.RequestType==GNSS_AGNSS_TimeInjection);
  /* Modify restarts the wait; only the session's own lease is reported. */
  G1=Get(4);
  CHECK(Modify(FIX_ID,5,68)==STATUS_SUCCESS && G1->Complete==1 && G1->Status==STATUS_CANCELLED && Device.Lease==3);
  CHECK(Modify(43,5,68)==STATUS_DEVICE_BUSY);
  /* At 68 percent, 4.9 m meets 5 m; the report still gives the 95 percent radius. */
  G1=Get(4); Epoch(30,"4.9"); Advance(500);
  CHECK(G1->Complete==1 && EventOf(G1)->FixData2.IsFinalFix &&
        Near(EventOf(G1)->FixData2.AccuracyData.HorizontalAccuracy,7.945165314132477,1e-9));
  /* Another handle, malformed and unsupported requests. */
  CHECK(OpenHandle(FILE2)==STATUS_DEVICE_NOT_READY);
  CHECK(Issue(0,FILE2,IOCTL_GNSS_GET_DEVICE_CAPABILITY,NULL,0,sizeof(Capability))->Status==STATUS_DEVICE_NOT_READY);
  CHECK(GetId(0,FIX_ID,sizeof(GNSS_EVENT_2)-1)->Status==STATUS_BUFFER_TOO_SMALL && GetId(0,43,sizeof(GNSS_EVENT_2))->Status==STATUS_INVALID_DEVICE_STATE);
  CHECK(Issue(0,FILE1,IOCTL_GNSS_LISTEN_ERROR,NULL,0,64)->Status==STATUS_NOT_SUPPORTED);
  CHECK(Issue(0,FILE1,IOCTL_GNSS_GET_DEVICE_CAPABILITY,&I,sizeof(I),sizeof(Capability))->Status==STATUS_INVALID_PARAMETER);
  /* Location off ends the session; the engine stops without lingering. */
  CHECK(Stop(FIX_ID)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS);
  G1=Get(4); CHECK(!G1->Complete);
  CHECK(Enable(FALSE)==STATUS_SUCCESS && !Device.Active && G1->Status==STATUS_CANCELLED);
  Advance(0); CHECK(!Me.Running && Me.Stops==2 && Start(10,95,0)==STATUS_DEVICE_NOT_READY);
  /* Closing the handle leaves the device for the next owner. */
  GnFileCleanup(FILE1); CHECK(!Device.Owner && !Device.PlatformKnown && !Listeners.Count && OpenHandle(FILE1)==STATUS_SUCCESS);
}

static VOID DeadlineTest(void) {
  REQUEST *G1,*G2;
  Bring(0x04);
  CHECK(Platform(FALSE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS && Start(5,95,2)==STATUS_SUCCESS);
  Advance(0); G1=Get(4);
  Epoch(19,"20.0"); Advance(500);
  CHECK(G1->Complete==1 && !EventOf(G1)->FixData2.IsFinalFix);
  G2=Get(5); Advance(1000); CHECK(!G2->Complete);
  /* At the response time the latest fresh fix becomes final. */
  Advance(1000);
  CHECK(G2->Complete==1 && G2->Status==STATUS_SUCCESS && EventOf(G2)->FixData2.IsFinalFix && Device.FinalFixes==1 && Device.Fixes==1);
  /* A fix older than GN_FIX_MAX_AGE_MS is not reported. */
  CHECK(Stop(FIX_ID)==STATUS_SUCCESS && Start(5,95,0)==STATUS_SUCCESS); Advance(0);
  G1=Get(4); Epoch(40,"1.0");
  Clock+=GN_FIX_MAX_AGE_MS+1000; CHECK(TimerArmed); TimerDue=Clock; Advance(0);
  CHECK(!G1->Complete && !Device.HaveFix);
  /* No accuracy asked for: the first fix is final. */
  Epoch(41,"30.0"); CHECK(Modify(FIX_ID,0,0)==STATUS_SUCCESS);
  G1=Get(4); Epoch(42,"30.0"); Advance(500);
  CHECK(G1->Complete==1 && EventOf(G1)->FixData2.IsFinalFix);
}

static VOID NoFixDeadlineTest(void) {
  REQUEST *GetFix, *Other;
  const GNSS_FIXDATA_2 *Fix;
  Bring(0x04);
  CHECK(Platform(FALSE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS &&
        Start(5,95,2)==STATUS_SUCCESS);
  GetFix=Get(4);
  Other=Get(5);
  Advance(1800);
  CHECK(!GetFix->Complete && !Other->Complete && Me.Running);
  Advance(400);
  CHECK(GetFix->Complete==1 && GetFix->Status==STATUS_SUCCESS &&
        GetFix->Bytes==sizeof(GNSS_EVENT_2));
  Fix=&EventOf(GetFix)->FixData2;
  CHECK(EventOf(GetFix)->EventType==GNSS_Event_FixAvailable_2 &&
        Fix->FixSessionID==FIX_ID && Fix->IsFinalFix && Fix->FixStatus==STATUS_IO_TIMEOUT &&
        !Fix->FixLevelOfDetails && !Fix->FixTimeStamp.dwLowDateTime &&
        !Fix->FixTimeStamp.dwHighDateTime);
  CHECK(Other->Complete==1 && Other->Status==STATUS_NO_MORE_ENTRIES && !Device.FinalFixes);
  Advance(4000);
  CHECK(Me.Running);
  Advance(1200);
  CHECK(!Me.Running && Me.Stops==1 && !TimerArmed);
  CHECK(Stop(FIX_ID)==STATUS_SUCCESS);

  /* A late supplier does not outlive the location request. */
  Bring(0);
  CHECK(Platform(FALSE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS &&
        Start(5,95,2)==STATUS_SUCCESS);
  Advance(2500);
  CHECK(!Device.WaitLower && !TimerArmed && !Me.Starts);
  GetFix=Get(4);
  CHECK(GetFix->Complete==1 && GetFix->Status==STATUS_SUCCESS &&
        EventOf(GetFix)->FixData2.IsFinalFix &&
        EventOf(GetFix)->FixData2.FixStatus==STATUS_IO_TIMEOUT);
  McAttach(0x04);
  Advance(1000);
  CHECK(!Me.Creates && !Me.Running);

  /* An older intermediate location must not be promoted to a new fix. */
  Bring(0x04);
  CHECK(Platform(FALSE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS &&
        Start(5,95,8)==STATUS_SUCCESS);
  Advance(0);
  GetFix=Get(4);
  Epoch(19,"20.0");
  Advance(500);
  CHECK(GetFix->Complete==1 && !EventOf(GetFix)->FixData2.IsFinalFix);
  GetFix=Get(5);
  Advance(7800);
  CHECK(GetFix->Complete==1 && GetFix->Status==STATUS_SUCCESS &&
        EventOf(GetFix)->FixData2.IsFinalFix &&
        EventOf(GetFix)->FixData2.FixStatus==STATUS_IO_TIMEOUT &&
        !EventOf(GetFix)->FixData2.FixLevelOfDetails);
}

/* L5 only when enabled for the device, offered and opened; otherwise the
 * engine runs L1. */
static VOID L1OnlyTest(void) {
  REQUEST *G;
  Running(0x04,FALSE);
  CHECK(Me.CreateFlags[0]==0 && !Mc.Opens[MTK_RADIO_FUNCTION_GPS_L5] && !Device.HostL5 && Hardware(Chipset(),L"MT6789 GNSS L1"));
  /* Enabled and offered: built for L1+L5. */
  BringL5(0x44,1);
  CHECK(Platform(FALSE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS);
  Advance(0);
  CHECK(Me.CreateFlags[0]==MNL_HOST_ENABLE_L5 && Mc.Opens[MTK_RADIO_FUNCTION_GPS_L5]==1 && Device.HostL5 && Device.L5Running);
  CHECK(Hardware(Chipset(),L"MT6789 GNSS L1+L5") && (Record()->Flags&(GN_DIAG_L5_ENABLED|GN_DIAG_HOST_L5|GN_DIAG_L5_RUNNING))==
        (GN_DIAG_L5_ENABLED|GN_DIAG_HOST_L5|GN_DIAG_L5_RUNNING));
  /* Built with the flag, but the engine kept function 6 closed (libmnl
   * reports no L5): reported as L1. */
  Me.NoL5=TRUE; CHECK(Stop(FIX_ID)==STATUS_SUCCESS); Advance(GN_ENGINE_LINGER_MS+1000);
  CHECK(!Me.Running && Me.Stops==1 && !Device.L5Running && !(Record()->Flags&GN_DIAG_L5_RUNNING));
  CHECK(Start(10,95,0)==STATUS_SUCCESS); Advance(0);
  CHECK(Me.Starts==2 && Me.Running && Me.Creates==1 && Mc.Opens[MTK_RADIO_FUNCTION_GPS_L5]==1 && Device.HostL5 && !Device.L5Running);
  CHECK(Hardware(Chipset(),L"MT6789 GNSS L1") && !Device.L5Disabled);
  /* Values other than 1 leave L5 off. */
  BringL5(0x44,2);
  CHECK(Platform(FALSE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS);
  Advance(0); CHECK(Me.CreateFlags[0]==0 && !Device.EnableL5);
  /* Offered, but OPEN(6) times out: the engine runs L1, and later
   * sessions are built for L1. */
  BringL5(0x44,1);
  Mc.Fn[MTK_RADIO_FUNCTION_GPS_L5].OpenFail=STATUS_IO_TIMEOUT; Mc.Fn[MTK_RADIO_FUNCTION_GPS_L5].OpenFailTimes=1;
  CHECK(Platform(FALSE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS);
  Advance(0);
  CHECK(Me.Creates==1 && Me.CreateFlags[0]==MNL_HOST_ENABLE_L5 && !Me.Destroys && Me.Starts==1 && Me.Running);
  CHECK(Mc.Opens[MTK_RADIO_FUNCTION_GPS_L5]==1 && Mc.Opens[MTK_RADIO_FUNCTION_GPS]==1 && !Mc.BadFunctions && Device.L5Disabled && !Device.L5Running);
  CHECK(Device.Starts==1 && !Device.StartFailures && Device.Lower.Stats.OpenFailures==1 && DetailSeen(GN_DETAIL_L1_ONLY));
  CHECK((Record()->Flags&(GN_DIAG_L5_DISABLED|GN_DIAG_L5_RUNNING))==GN_DIAG_L5_DISABLED && Hardware(Chipset(),L"MT6789 GNSS L1"));
  G=Get(4); Epoch(19,"3.0"); Advance(500); CHECK(G->Complete==1 && EventOf(G)->FixData2.IsFinalFix);
  /* The next start rebuilds for L1; ResetEngine tries L5 again. */
  CHECK(Stop(FIX_ID)==STATUS_SUCCESS); Advance(GN_ENGINE_LINGER_MS+1000); CHECK(!Me.Running);
  CHECK(Start(10,95,0)==STATUS_SUCCESS); Advance(0);
  CHECK(Me.Creates==2 && Me.CreateFlags[1]==0 && Me.Destroys==1 && Mc.Opens[MTK_RADIO_FUNCTION_GPS_L5]==1 && !Device.HostL5 && Me.Running);
  CHECK(Command(GNSS_ResetEngine,NULL,0)->Status==STATUS_SUCCESS && !Device.L5Disabled && !Device.Host && Me.Destroys==2 && !Device.Active);
  CHECK(Start(10,95,0)==STATUS_SUCCESS); Advance(0);
  CHECK(Me.Creates==3 && Me.CreateFlags[2]==MNL_HOST_ENABLE_L5 && Mc.Opens[MTK_RADIO_FUNCTION_GPS_L5]==2 && Device.HostL5 && Device.L5Running && Me.Running);
  /* Function 6 held by another client. */
  BringL5(0x44,1);
  Mc.Fn[MTK_RADIO_FUNCTION_GPS_L5].Open=TRUE; Mc.Fn[MTK_RADIO_FUNCTION_GPS_L5].Other=TRUE;
  CHECK(Platform(FALSE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS);
  Advance(0);
  CHECK(Me.Running && Me.Creates==1 && Device.L5Disabled && !Device.L5Running && !Mc.BadFunctions);
}

/* READY without function 2: the session fails cleanly and the record says why. */
static VOID NoGpsTest(void) {
  REQUEST *G;
  Bring(0x20);
  CHECK(Reg.Stage==GN_STAGE_LOWER_QUERY && Reg.Detail==GN_DETAIL_NO_GPS_FUNCTION && Device.Ready);
  CHECK(Platform(FALSE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS);
  G=Get(4); Advance(0);
  CHECK(Reg.Stage==GN_STAGE_LOWER_QUERY && Reg.Status==(ULONG)STATUS_NOT_SUPPORTED && Reg.Detail==GN_DETAIL_NO_GPS_FUNCTION);
  CHECK(G->Complete==1 && G->Status==STATUS_NOT_SUPPORTED && !Me.Creates && Get(5)->Status==STATUS_NOT_SUPPORTED);
  CHECK(Record()->Functions==0x20 && Record()->LowerState==MTK_RADIO_STATE_READY && !Device.Faulted);
  Advance(GN_ENGINE_LINGER_MS); CHECK(!Me.Creates && Mc.Calls[0]==2 && !TimerArmed);
}

/* Generation 0 at start: the session waits on QUERY_INFO, with or without
 * the RESET_END event. */
static VOID WaitLowerTest(void) {
  REQUEST *G; ULONG Queries;
  Bring(0);
  CHECK(Platform(FALSE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS);
  G=Get(4); Advance(0);
  CHECK(Device.WaitLower && !Me.Creates && Reg.Detail==GN_DETAIL_LOWER_NOT_READY && Reg.Status==(ULONG)STATUS_DEVICE_NOT_READY);
  Queries=Mc.Calls[0];
  Advance(3500); CHECK(Mc.Calls[0]>=Queries+3 && Mc.Calls[0]<=Queries+4 && !Me.Creates && !G->Complete);
  /* Attach without an event reaching this file: the poll finds it. */
  Mc.DropEvents=TRUE; McAttach(0x04);
  Advance(1100);
  CHECK(Me.Starts==1 && Me.Running && !Device.WaitLower);
  /* With the event the start does not wait for the poll. */
  Bring(0);
  CHECK(Platform(FALSE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS);
  Advance(0); CHECK(Device.WaitLower);
  McAttach(0x04); Advance(0);
  CHECK(Me.Starts==1 && Device.Lower.Stats.Events==1 && Device.Lower.Generation==1);
  /* The session ends while waiting: polling stops. */
  Bring(0);
  CHECK(Platform(FALSE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS);
  Advance(1500); CHECK(Stop(FIX_ID)==STATUS_SUCCESS); Advance(1000); Queries=Mc.Calls[0];
  Advance(5000); CHECK(Mc.Calls[0]==Queries && !Device.WaitLower && !TimerArmed);
  /* RESET_FAIL keeps the channel failed until a later reset succeeds. */
  McAttach(0x04); McResetStart(); McResetFail();
  CHECK(Device.Lower.State==MTK_RADIO_STATE_FAILED && Device.Lower.ResetPhase==GN_RESET_FAILED && !GnLowerUsable(&Device.Lower));
  CHECK(Start(10,95,0)==STATUS_SUCCESS); Advance(1200); CHECK(!Me.Starts && Device.WaitLower);
  McResetEnd(); Advance(0); CHECK(Me.Starts==1 && Device.Lower.Generation==2 && !Device.WaitLower);
}

static VOID ResetTest(void) {
  REQUEST *G; ULONG I,Starts;
  Running(0x04,FALSE);
  G=Get(4);
  McResetStart(); Advance(0);
  CHECK(Me.Stops==1 && !Me.Running && Device.Recoveries==1 && Device.WaitLower && !G->Complete);
  CHECK(Mc.Closes[MTK_RADIO_FUNCTION_GPS]==1 && !Mc.StaleCloses && Reg.Stage==GN_STAGE_LOWER_QUERY);
  CHECK(Marked(GN_STAGE_RESET_RECOVERY) && DetailSeen(GN_DETAIL_LOWER_RESET));
  McResetEnd(); Advance(0);
  CHECK(Me.Starts==2 && Me.Running && Mc.Opens[MTK_RADIO_FUNCTION_GPS]==2 && Mc.Fn[MTK_RADIO_FUNCTION_GPS].Generation==2 && Me.Creates==1);
  Epoch(19,"3.0"); Advance(500);
  CHECK(G->Complete==1 && G->Status==STATUS_SUCCESS && EventOf(G)->FixData2.IsFinalFix);
  /* Every reset restarts the engine while the session runs, as init does
   * with stock mnld; the fix after the last one still completes it. */
  CHECK(Stop(FIX_ID)==STATUS_SUCCESS && Start(10,95,60)==STATUS_SUCCESS); Advance(0);
  G=Get(4); Starts=Me.Starts;
  for (I=1;I<=12;I++) {
    McResetStart(); Advance(0); CHECK(!Me.Running && Device.WaitLower);
    McResetEnd(); Advance(0); CHECK(Me.Running && Me.Starts==Starts+I && !G->Complete);
  }
  CHECK(Me.Creates==1 && Device.Recoveries==13 && !Device.Faulted && !FailedCalls);
  Epoch(20,"3.0"); Advance(500);
  CHECK(G->Complete==1 && G->Status==STATUS_SUCCESS && EventOf(G)->FixData2.IsFinalFix);
  /* A reset during each start: the poll paces the next one until the
   * session's response time ends it with the DDI's timeout event. */
  Bring(0x04); Me.StartResult=MNL_E_RESET;
  CHECK(Platform(FALSE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS && Start(10,95,10)==STATUS_SUCCESS);
  G=Get(4); Advance(0);
  CHECK(Me.Starts==1 && Me.Stops==1 && Device.WaitLower && !Mc.Fn[MTK_RADIO_FUNCTION_GPS].Open);
  Advance(5000); CHECK(Me.Starts>=5 && Me.Starts<=6 && Me.Stops==Me.Starts && !G->Complete && !Device.Faulted);
  Advance(5200);
  CHECK(G->Complete==1 && G->Status==STATUS_SUCCESS && EventOf(G)->FixData2.FixStatus==STATUS_IO_TIMEOUT);
  Starts=Me.Starts; Advance(5000); CHECK(Me.Starts==Starts && !Device.WaitLower && !TimerArmed);
  Me.StartResult=MNL_OK;
  CHECK(Stop(FIX_ID)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS); Advance(0); CHECK(Me.Running);
  /* STOPPING: the supplier turned the function off; the later CLOSE is stale. */
  Running(0x04,FALSE);
  McStopping(); Advance(0);
  CHECK(!Me.Running && Device.Lower.ResetPhase!=GN_RESET_NONE && Device.WaitLower && Mc.StaleCloses==1 && Device.Lower.Stats.CloseStale==1);
  McAttach(0x04); Advance(0); CHECK(Me.Running && Me.Starts==2);
  /* Engine events. A channel reset and a restart request: stop and start. */
  MeEvent(MNL_EVENT_RESET_NEEDED,MNL_RESET_CHANNEL); Advance(0);
  CHECK(Me.Starts==3 && Me.Stops==2 && Me.Creates==1 && Me.Running && Device.Diag.LastEvent==MNL_EVENT_RUNNING && DetailSeen(GN_DETAIL_RESET_NEEDED));
  MeEvent(MNL_EVENT_RESET_NEEDED,MNL_RESET_ENGINE); Advance(0);
  CHECK(Me.Starts==4 && Me.Stops==3 && Me.Running && DetailSeen(GN_DETAIL_ENGINE_RESTART) && !Mc.Asserts);
  /* A CONN assert: TRIGGER_ASSERT on the open session, then the engine
   * waits for the reset to end. */
  I=Device.Recoveries;
  MeEvent(MNL_EVENT_RESET_NEEDED,MNL_RESET_ASSERT|0x21U); Advance(0);
  CHECK(Mc.Asserts==1 && Mc.Calls[11]==1 && Me.Stops==4 && !Me.Running && Device.WaitLower && DetailSeen(GN_DETAIL_CONN_ASSERT));
  CHECK(Device.Diag.LastEventDetail==(MNL_RESET_ASSERT|0x21U) && Reg.Stage==GN_STAGE_LOWER_QUERY);
  McResetEnd(); Advance(0);
  /* The reset the assert caused is not counted as another one. */
  CHECK(Me.Starts==5 && Me.Running && Mc.Fn[MTK_RADIO_FUNCTION_GPS].Generation==Mc.Generation && Me.Creates==1 && Device.Recoveries==I+1U);
  /* Not offered by the supplier yet: the engine restarts all the same. */
  Mc.Pending=TRUE; MeEvent(MNL_EVENT_RESET_NEEDED,MNL_RESET_ASSERT|1U); Advance(0);
  CHECK(Mc.Asserts==1 && Mc.Calls[11]==2 && Me.Starts==6 && Me.Running && Device.Lower.Stats.LastStatus==STATUS_INVALID_DEVICE_REQUEST);
  Mc.Pending=FALSE;
  /* libmnl aborted: destroyed, and the device restarts in a new host
   * process; a clean destroy does not clear the count. */
  Reg.HavePoison=TRUE; Reg.Poison=1; Device.PoisonCount=1;
  MeEvent(MNL_EVENT_ASSERT,MNL_ASSERT_ABORT); Advance(0);
  CHECK(Me.Destroys==1 && Me.Creates==1 && !Device.Host && Device.Poisoned && Device.Faulted && Marked(GN_STAGE_ENGINE_DESTROY));
  CHECK(DetailSeen(GN_DETAIL_ASSERT) && FailedCalls==1 && FailedAction==WdfDeviceFailedAttemptRestart && Reg.Poison==2);
  CHECK(Device.EngineState==GN_ENGINE_FAILED && Record()->LastEvent==MNL_EVENT_ASSERT && Record()->LastEventDetail==MNL_ASSERT_ABORT);
  CHECK(Start(10,95,0)==STATUS_DEVICE_NOT_READY && Get(5)->Status==STATUS_INTERNAL_ERROR);
  GnDeviceCleanup((WDFOBJECT)DEV); CHECK(!HeapInUse);
  /* However many hosts were lost: the framework bounds the restarts. */
  Running(0x04,FALSE);
  Reg.HavePoison=TRUE; Reg.Poison=9; Device.PoisonCount=9;
  MeEvent(MNL_EVENT_ASSERT,MNL_ASSERT_HEAP); Advance(0);
  CHECK(FailedCalls==1 && FailedAction==WdfDeviceFailedAttemptRestart && Reg.Poison==10);
}

/* Stock mnld's 10 s NMEA monitor. */
static VOID SilenceTest(void) {
  REQUEST *G; ULONG I;
  Running(0x04,FALSE);
  G=Get(4);
  /* Not armed before the first epoch. */
  Advance(30000); CHECK(Me.Starts==1 && !Me.Stops);
  /* Epochs without a fix keep the engine and are not the last event. */
  for (I=0;I<30;I++) { MeEvent(MNL_EVENT_EPOCH,7); Advance(1000); }
  CHECK(Me.Starts==1 && !Me.Stops && Device.LastEvent==MNL_EVENT_RUNNING);
  MeEvent(MNL_EVENT_EPOCH,0);
  Advance(9800); CHECK(Me.Starts==1 && !Me.Stops);
  Advance(400);
  CHECK(Me.Starts==2 && Me.Stops==1 && Me.Creates==1 && Me.Running && Device.Recoveries==1 && !Mc.Asserts && !FailedCalls);
  CHECK(DetailSeen(GN_DETAIL_ENGINE_SILENT) && !DetailSeen(GN_DETAIL_RESET_NEEDED) && !G->Complete);
  /* The restarted engine is watched from its own first epoch, and the
   * session goes on to its fix. */
  Advance(30000); CHECK(Me.Starts==2);
  MeEvent(MNL_EVENT_EPOCH,0); Epoch(19,"3.0"); Advance(500);
  CHECK(G->Complete==1 && G->Status==STATUS_SUCCESS && EventOf(G)->FixData2.IsFinalFix);
  Advance(30000); CHECK(Me.Starts==2 && Me.Stops==2 && Device.Recoveries==1 && !TimerArmed);
}

static VOID PoisonTest(void) {
  REQUEST *G;
  Running(0x04,FALSE);
  G=Get(4); Epoch(19,"3.0"); Advance(500); CHECK(G->Complete==1);
  /* The engine threads do not stop: the device fails and restarts in a new host. */
  Me.StopResult=MNL_E_POISONED;
  Advance(GN_ENGINE_LINGER_MS+1000);
  CHECK(Me.Poisoned && Device.Poisoned && Device.Faulted && FailedCalls==1 && FailedAction==WdfDeviceFailedAttemptRestart);
  CHECK(Reg.HavePoison && Reg.Poison==1 && Device.EngineState==GN_ENGINE_POISONED && !Mc.Fn[MTK_RADIO_FUNCTION_GPS].Open && Device.Lower.AbortReads);
  CHECK(Record()->EngineState==GN_ENGINE_POISONED && (Record()->Flags&GN_DIAG_FAULTED));
  CHECK(Stop(FIX_ID)==STATUS_SUCCESS && Start(10,95,0)==STATUS_DEVICE_NOT_READY && Enable(TRUE)==STATUS_DEVICE_NOT_READY);
  CHECK(Command(GNSS_ResetEngine,NULL,0)->Status==STATUS_INTERNAL_ERROR && InjectTime(NT_EPOCH_UTC,10)==STATUS_DEVICE_NOT_READY);
  CHECK(Command(GNSS_ClearAgnssData,NULL,0)->Status==STATUS_DEVICE_NOT_READY);
  /* D0 exit, release and cleanup leave the poisoned engine and its image alone. */
  CHECK(GnD0Exit(DEV,WdfPowerDeviceD3Final)==STATUS_SUCCESS && GnReleaseHardware(DEV,NULL)==STATUS_SUCCESS && !Me.Destroys);
  GnDeviceCleanup((WDFOBJECT)DEV); CHECK(HeapInUse);
  /* Losses recorded in earlier host processes only count on. */
  Blank(); Reg.HavePoison=TRUE; Reg.Poison=2; McAttach(0x04); AddDevice();
  CHECK(GnD0Entry(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS && Device.PoisonCount==2 && OpenHandle(FILE1)==STATUS_SUCCESS);
  CHECK(Platform(FALSE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS);
  Me.StartResult=MNL_E_POISONED; Advance(0);
  CHECK(FailedAction==WdfDeviceFailedAttemptRestart && Reg.Poison==3 && Device.Faulted && Get(4)->Status==STATUS_INTERNAL_ERROR);
  /* A clean stop clears the count. */
  Blank(); Reg.HavePoison=TRUE; Reg.Poison=2; McAttach(0x04); AddDevice();
  CHECK(GnD0Entry(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS && OpenHandle(FILE1)==STATUS_SUCCESS);
  CHECK(Platform(FALSE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS);
  Advance(0); CHECK(Stop(FIX_ID)==STATUS_SUCCESS); Advance(GN_ENGINE_LINGER_MS+1000);
  CHECK(Me.Stops==1 && Reg.Poison==0 && !FailedCalls);
}

static VOID FailureTest(void) {
  REQUEST *G; const GN_DIAG *R=Record();
  /* The process refuses executable memory: permanent until ResetEngine. */
  Bring(0x04); Mitigation=1; Me.CreateResult=MNL_E_EXEC;
  CHECK(Platform(FALSE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS);
  G=Get(4); Advance(0);
  CHECK(G->Status==STATUS_DYNAMIC_CODE_BLOCKED && Device.Faulted && !Device.Host && Me.Creates==1);
  CHECK(R->Stage==GN_STAGE_ENGINE_CREATE && R->Status==(ULONG)STATUS_DYNAMIC_CODE_BLOCKED && R->Detail==MNL_E_EXEC &&
        (R->Flags&GN_DIAG_DYNAMIC_CODE_PROHIBITED) && R->EngineState==GN_ENGINE_FAILED);
  CHECK(Stop(FIX_ID)==STATUS_SUCCESS && Start(10,95,0)==STATUS_DEVICE_NOT_READY);
  Advance(1000); CHECK(Me.Creates==1);
  Me.CreateResult=MNL_OK; Mitigation=2;
  CHECK(Command(GNSS_ResetEngine,NULL,0)->Status==STATUS_SUCCESS && !Device.Faulted);
  CHECK(Start(10,95,0)==STATUS_SUCCESS); Advance(0);
  CHECK(Me.Running && (R->Flags&GN_DIAG_MITIGATION_UNKNOWN) && !(R->Flags&GN_DIAG_DYNAMIC_CODE_PROHIBITED));
  /* A start that times out fails the session, powers down and is not retried. */
  Bring(0x04); Me.StartResult=MNL_E_TIMEOUT;
  CHECK(Platform(FALSE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS);
  G=Get(4); Advance(0);
  CHECK(G->Status==STATUS_IO_TIMEOUT && !Device.Faulted && Me.Starts==1 && Me.Stops==1 && !Mc.Fn[MTK_RADIO_FUNCTION_GPS].Open);
  CHECK(Device.StartFailures==1 && !Device.EngineUp && Get(5)->Status==STATUS_IO_TIMEOUT);
  Advance(GN_ENGINE_LINGER_MS); CHECK(Me.Starts==1);
  Me.StartResult=MNL_OK;
  CHECK(Stop(FIX_ID)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS); Advance(0); CHECK(Me.Starts==2 && Me.Running);
  /* Waits for the engine lock are bounded. */
  Running(0x04,FALSE);
  EngineBusy=TRUE;
  CHECK(InjectTime(NT_EPOCH_UTC,10)==STATUS_DEVICE_BUSY && Command(GNSS_ResetEngine,NULL,0)->Status==STATUS_DEVICE_BUSY);
  G=Get(4); WorkQueued=TRUE; Advance(0);
  CHECK(G->Status==STATUS_IO_TIMEOUT);
  EngineBusy=FALSE;
  /* An unusable diagnostic key does not stop the driver. */
  Blank(); McAttach(0x04); Reg.OpenStatus=STATUS_ACCESS_DENIED; AddDevice();
  CHECK(GnD0Entry(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS && !Reg.DiagWrites && !Reg.Flushes);
  Blank(); McAttach(0x04); AddDevice(); EngineBusy=TRUE;
  CHECK(GnD0Entry(DEV,WdfPowerDeviceD3)==STATUS_IO_TIMEOUT && !Device.Ready);
  EngineBusy=FALSE;
}

static VOID AidingTest(void) {
  double Nan;
  /* Without an engine ClearAgnssData only makes the next start cold. */
  Bring(0x04);
  CHECK(Command(GNSS_ClearAgnssData,NULL,0)->Status==STATUS_INVALID_DEVICE_STATE);
  CHECK(Platform(TRUE)==STATUS_SUCCESS && Command(GNSS_ClearAgnssData,NULL,0)->Status==STATUS_SUCCESS && !Me.Deletes && Device.ColdNext);
  CHECK(InjectTime(NT_EPOCH_UTC,10)==STATUS_DEVICE_NOT_READY);
  CHECK(Enable(TRUE)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS); Advance(0);
  CHECK(Me.StartType==MNL_START_COLD && !Device.ColdNext);
  /* With an engine it deletes the aiding data now. */
  CHECK(Command(GNSS_ClearAgnssData,NULL,0)->Status==STATUS_SUCCESS && Me.Deletes==1 && Me.DeleteFlags==MNL_AIDING_ALL && Device.ColdNext);
  CHECK(Reg.Stage==GN_STAGE_DELETE_AIDING && Marked(GN_STAGE_DELETE_AIDING));
  /* Time. */
  CHECK(InjectTime(GN_NMEA_MIN_UTC_MS-1000,10)==STATUS_INVALID_PARAMETER && !Me.InjectTimes);
  TimeData(NT_EPOCH_UTC,10); Inject.InjectionStatus=STATUS_UNSUCCESSFUL;
  CHECK(SendInject(sizeof(Inject))==STATUS_SUCCESS && !Me.InjectTimes);
  TimeData(NT_EPOCH_UTC,10); Inject.Version=5; CHECK(SendInject(sizeof(Inject))==STATUS_INVALID_PARAMETER);
  TimeData(NT_EPOCH_UTC,10); Inject.Time.Size=0; CHECK(SendInject(sizeof(Inject))==STATUS_INVALID_PARAMETER);
  TimeData(NT_EPOCH_UTC,10); Inject.InjectionDataSize=4; CHECK(SendInject(sizeof(Inject))==STATUS_INVALID_PARAMETER);
  TimeData(NT_EPOCH_UTC,10); Inject.Size=FIELD_OFFSET(GNSS_AGNSS_INJECT,Time)+4; CHECK(SendInject(sizeof(Inject))==STATUS_INVALID_PARAMETER);
  CHECK(SendInject(8)==STATUS_INVALID_PARAMETER);
  InjectHeader(GNSS_AGNSS_BlobInjection,16); CHECK(SendInject(sizeof(Inject))==STATUS_NOT_SUPPORTED);
  CHECK(!Me.InjectTimes);
  /* Position. */
  CHECK(InjectPosition(91.0,11.5,100,95,10)==STATUS_INVALID_PARAMETER && InjectPosition(48.0,-180.5,100,95,10)==STATUS_INVALID_PARAMETER);
  CHECK(InjectPosition(48.0,11.5,0,95,10)==STATUS_INVALID_PARAMETER && InjectPosition(48.0,11.5,100,95,GN_INJECT_MAX_AGE_S+1)==STATUS_INVALID_PARAMETER);
  GnBits(&Nan,GN_NAN); CHECK(InjectPosition(Nan,11.5,100,95,10)==STATUS_INVALID_PARAMETER && !Me.InjectLocations);
  PositionData(48.0,11.5,100,95,10); Inject.InjectionStatus=STATUS_NOT_FOUND;
  CHECK(SendInject(sizeof(Inject))==STATUS_SUCCESS && !Me.InjectLocations);
  CHECK(InjectPosition(-33.8688,-151.2093,30,95,GN_INJECT_MAX_AGE_S)==STATUS_SUCCESS && Me.InjectLocations==1 &&
        Near(Me.Latitude,-33.8688,0) && Near(Me.Longitude,-151.2093,0) && Near(Me.Accuracy,30.0/1.6214623090066278,1e-9));
  /* Busy engine: the injection fails for now and the data is asked for again. */
  { REQUEST *L1,*L2;
    L1=Listen(3); L2=Listen(4); CHECK(L1->Complete==1 && L2->Complete==1 && !Listen(5)->Complete);
    Me.InjectResult=MNL_E_TIMEOUT;
    CHECK(InjectTime(NT_EPOCH_UTC,10)==STATUS_IO_TIMEOUT && !Device.Faulted);
    CHECK(Requests[5].Complete==1 && EventOf(&Requests[5])->AgnssRequest.RequestType==GNSS_AGNSS_TimeInjection);
    Me.InjectResult=MNL_OK; CHECK(InjectTime(NT_EPOCH_UTC,10)==STATUS_SUCCESS); }
  /* The reference time is when the request arrived, on the engine's clock. */
  EngineBusy=FALSE; CHECK(Me.TimeReference==(int64_t)Clock);
  /* Engine failures are reported and recorded. */
  Me.InjectResult=MNL_E_LOWER;
  CHECK(InjectTime(NT_EPOCH_UTC,10)==STATUS_IO_DEVICE_ERROR && Reg.Stage==GN_STAGE_INJECT && Reg.Detail==(ULONG)MNL_E_LOWER);
  /* Another handle cannot inject. */
  TimeData(NT_EPOCH_UTC,10); CHECK(Issue(2,FILE2,IOCTL_GNSS_INJECT_AGNSS,&Inject,sizeof(Inject),0)->Status==STATUS_DEVICE_NOT_READY);
}

/* The MNL_HOST_LOWER implementation against the supplier model. */
static VOID LowerCloseFailureTest(void) {
  MNL_HOST_LOWER L; GN_LOWER *W=&Device.Lower;
  Bring(0x44); GnLowerFill(W,&L);
  CHECK(L.Open(W,MTK_RADIO_FUNCTION_GPS)==MNL_OK);
  ULONG Session=W->Fn[0].Handle.Session, Opens=Mc.Calls[1], Closes=Mc.Calls[2];
  Mc.Fn[2].CloseFail=STATUS_DEVICE_BUSY; Mc.Fn[2].CloseFailTimes=2;
  CHECK(L.Close(W,MTK_RADIO_FUNCTION_GPS)==MNL_E_LOWER &&
        W->Fn[0].Open && W->Fn[0].Broken && W->Fn[0].Handle.Session==Session && Mc.Fn[2].Open);
  CHECK(L.Write(W,MTK_RADIO_FUNCTION_GPS,"x",1,100)==MNL_E_RESET && !Mc.Calls[3]);
  CHECK(L.Open(W,MTK_RADIO_FUNCTION_GPS)==MNL_E_LOWER && Mc.Calls[1]==Opens &&
        Mc.Calls[2]==Closes+2 && W->Fn[0].Handle.Session==Session && Mc.Fn[2].Open &&
        W->Stats.CloseFailures==2 && W->Stats.LastStatus==STATUS_DEVICE_BUSY);
  CHECK(L.Open(W,MTK_RADIO_FUNCTION_GPS)==MNL_OK && Mc.Calls[1]==Opens+1 &&
        Mc.Calls[2]==Closes+3 && Mc.Closes[2]==1 && W->Fn[0].Open &&
        !W->Fn[0].Broken && W->Fn[0].Handle.Session!=Session);
  Session=W->Fn[0].Handle.Session; Opens=Mc.Calls[1];
  /* STATUS_TIMEOUT is nonnegative, but is not a successful CLOSE. */
  Mc.Fn[2].CloseFail=STATUS_TIMEOUT; Mc.Fn[2].CloseFailTimes=1;
  CHECK(L.Open(W,MTK_RADIO_FUNCTION_GPS)==MNL_E_TIMEOUT && Mc.Calls[1]==Opens &&
        W->Fn[0].Handle.Session==Session && W->Fn[0].Broken &&
        W->Stats.LastStatus==STATUS_TIMEOUT);
  Mc.Fn[2].CloseFail=STATUS_DEVICE_REMOVED; Mc.Fn[2].CloseFailTimes=1;
  CHECK(L.Open(W,MTK_RADIO_FUNCTION_GPS)==MNL_E_LOWER && Mc.Calls[1]==Opens &&
        !W->Fn[0].Open && !W->Fn[0].Handle.Session);
  GnLowerCloseTarget(W);
  CHECK(!W->TargetOpen && !Mc.Fn[2].Open && L.Open(W,MTK_RADIO_FUNCTION_GPS)==MNL_E_RESET);
}

static VOID LowerTest(void) {
  MNL_HOST_LOWER L; GN_LOWER *W=&Device.Lower; static UCHAR Data[6000],Back[64]; MTK_RADIO_INFO Info; MTK_RADIO_HANDLE Old;
  GN_LOWER_FUNCTION Saved; ULONG I; ULONGLONG T; uint32_t Rx,Address; ULONG_PTR Bytes;
  Bring(0x44); GnLowerFill(W,&L);
  for (I=0;I<sizeof(Data);I++) Data[I]=(UCHAR)(I*13U);
  CHECK(L.Context==W && L.Query(W,&Info,sizeof(Info))==MNL_OK && Info.ChipId==0x6789 && L.Query(W,&Info,4)==MNL_E_INVALID);
  CHECK(L.Open(W,3)==MNL_E_INVALID && L.Open(W,11)==MNL_E_INVALID && !Mc.BadFunctions && !Mc.Calls[1]);
  /* Open, split writes, close. */
  CHECK(L.Open(W,MTK_RADIO_FUNCTION_GPS)==MNL_OK && W->Fn[0].Open && W->Fn[0].Handle.Session==101 && W->Fn[0].MaxWrite==1996);
  CHECK(L.Write(W,MTK_RADIO_FUNCTION_GPS,Data,5000,1000)==5000 && Mc.ChunkCount==3 && Mc.Chunks[0]==1996 && Mc.Chunks[2]==1008);
  CHECK(!memcmp(Mc.Written,Data,5000) && Mc.ChunkFunction[2]==MTK_RADIO_FUNCTION_GPS);
  CHECK(L.Write(W,MTK_RADIO_FUNCTION_GPS,Data,0,1000)==0 && L.Write(W,MTK_RADIO_FUNCTION_GPS,NULL,4,1000)==MNL_E_INVALID);
  CHECK(L.Write(W,MTK_RADIO_FUNCTION_GPS_L5,Data,4,1000)==MNL_E_INVALID && L.Write(W,4,Data,4,1000)==MNL_E_INVALID);
  CHECK(L.Close(W,MTK_RADIO_FUNCTION_GPS)==MNL_OK && !W->Fn[0].Open && Mc.Closes[2]==1);
  CHECK(L.Close(W,MTK_RADIO_FUNCTION_GPS)==MNL_OK && Mc.Closes[2]==1 && L.Close(W,3)==MNL_E_INVALID);
  /* A smaller MaxWrite from OPEN wins. */
  Mc.OpenMaxWrite=1000; Mc.ChunkCount=0; Mc.WrittenLength=0;
  CHECK(L.Open(W,MTK_RADIO_FUNCTION_GPS)==MNL_OK && W->Fn[0].Handle.Session==102 && W->Fn[0].MaxWrite==1000);
  CHECK(L.Write(W,MTK_RADIO_FUNCTION_GPS,Data,2500,1000)==2500 && Mc.ChunkCount==3 && Mc.Chunks[0]==1000 && Mc.Chunks[2]==500);
  Mc.OpenMaxWrite=MTK_RADIO_V1_MAX_WRITE;
  /* A stale CLOSE never closes the newer open. */
  Old=W->Fn[0].Handle; Old.Session=101;
  CHECK(GnLowerSend(W,IOCTL_MTK_RADIO_CLOSE,&Old,sizeof(Old),NULL,0,4000,&Bytes)==STATUS_INVALID_HANDLE && Mc.Fn[2].Open && Mc.StaleCloses==1);
  CHECK(!W->ResetObserved && W->Stats.InvalidHandles==1 && L.Write(W,MTK_RADIO_FUNCTION_GPS,Data,10,1000)==10);
  /* Reopening closes the held session first; sessions are never reused. */
  CHECK(L.Open(W,MTK_RADIO_FUNCTION_GPS)==MNL_OK && W->Fn[0].Handle.Session==103 && Mc.Closes[2]==2);
  /* A local record that no longer names the supplier's open is dropped
   * without touching the supplier's session. */
  Saved=W->Fn[0]; W->Fn[0].Handle.Session=99;
  CHECK(L.Close(W,MTK_RADIO_FUNCTION_GPS)==MNL_OK && W->Stats.CloseStale==1 && Mc.Fn[2].Open && Mc.Fn[2].Session==103 && !W->Fn[0].Open);
  W->Fn[0]=Saved;
  /* No STP window: bounded retries with backoff. */
  Mc.BusyWrites=2; T=Clock;
  CHECK(L.Write(W,MTK_RADIO_FUNCTION_GPS,Data,100,5000)==100 && W->Stats.WriteBusy==2 && Clock-T==2U*MTK_RADIO_WRITE_TIMEOUT_MS+1U+2U);
  Mc.BusyWrites=100; T=Clock;
  CHECK(L.Write(W,MTK_RADIO_FUNCTION_GPS,Data,100,3000)==MNL_E_TIMEOUT && Clock-T<=3000U+MTK_RADIO_WRITE_TIMEOUT_MS+GN_LOWER_BACKOFF_MAX_MS);
  T=Clock;
  CHECK(L.Write(W,MTK_RADIO_FUNCTION_GPS,Data,100,0xFFFFFFFFU)==MNL_E_TIMEOUT &&
        Clock-T<=GN_LOWER_WRITE_MAX_WAIT_MS+MTK_RADIO_WRITE_TIMEOUT_MS+GN_LOWER_BACKOFF_MAX_MS && W->Stats.WriteTimeouts==2);
  Mc.BusyWrites=0;
  /* A failure after the first chunk returns what was accepted. */
  Mc.FailWrites=TRUE; Mc.WriteOkChunks=1; Mc.WriteStatus=STATUS_IO_DEVICE_ERROR;
  CHECK(L.Write(W,MTK_RADIO_FUNCTION_GPS,Data,3000,1000)==1996);
  CHECK(L.Write(W,MTK_RADIO_FUNCTION_GPS,Data,3000,1000)==MNL_E_LOWER && !W->Fn[0].Broken);
  Mc.FailWrites=FALSE;
  /* Reads: data, then slices of at most GN_LOWER_READ_SLICE_MS. */
  McRx(2,"$GNGGA",6);
  CHECK(L.Read(W,MTK_RADIO_FUNCTION_GPS,Back,sizeof(Back),1000)==6 && !memcmp(Back,"$GNGGA",6));
  Mc.MaxTimeoutMs[4]=Mc.MinTimeoutMs[4]=0; T=Clock;
  CHECK(L.Read(W,MTK_RADIO_FUNCTION_GPS,Back,sizeof(Back),1200)==0 && Clock-T==1200 && Mc.MaxTimeoutMs[4]==500 && Mc.MinTimeoutMs[4]==200);
  T=Clock; CHECK(L.Read(W,MTK_RADIO_FUNCTION_GPS,Back,sizeof(Back),3)==0 && Clock-T==GN_LOWER_READ_MIN_MS);
  T=Clock; CHECK(L.Read(W,MTK_RADIO_FUNCTION_GPS,Back,sizeof(Back),0xFFFFFFFFU)==0 && Clock-T==GN_LOWER_READ_MAX_MS);
  GnLowerAbortReads(W,TRUE); T=Clock;
  CHECK(L.Read(W,MTK_RADIO_FUNCTION_GPS,Back,sizeof(Back),5000)==MNL_E_LOWER && Clock-T==GN_LOWER_READ_SLICE_MS);
  GnLowerAbortReads(W,FALSE);
  Mc.ReadFailTimes=2; Mc.ReadStatus=STATUS_CANCELLED; T=Clock;
  CHECK(L.Read(W,MTK_RADIO_FUNCTION_GPS,Back,sizeof(Back),600)==0 && Clock-T==600);
  Mc.ReadFailTimes=1; Mc.ReadStatus=STATUS_IO_DEVICE_ERROR;
  CHECK(L.Read(W,MTK_RADIO_FUNCTION_GPS,Back,sizeof(Back),600)==MNL_E_LOWER && !W->Fn[0].Broken);
  CHECK(L.Read(W,MTK_RADIO_FUNCTION_GPS,NULL,4,10)==MNL_E_INVALID && L.Read(W,MTK_RADIO_FUNCTION_GPS,Back,0,10)==0);
  /* An exhausted receive buffer fails the channel until CLOSE and OPEN. */
  Mc.Fn[2].Overrun=TRUE;
  CHECK(L.Read(W,MTK_RADIO_FUNCTION_GPS,Back,sizeof(Back),600)==MNL_E_RESET && W->Fn[0].Broken && W->ResetObserved && W->Stats.Overruns==1);
  I=Mc.Calls[3];
  CHECK(L.Write(W,MTK_RADIO_FUNCTION_GPS,Data,4,100)==MNL_E_RESET && Mc.Calls[3]==I);
  CHECK(GnLowerTakeReset(W) && !GnLowerTakeReset(W));
  CHECK(L.Open(W,MTK_RADIO_FUNCTION_GPS)==MNL_OK && !W->Fn[0].Broken && W->Fn[0].Handle.Session==104 &&
        L.Read(W,MTK_RADIO_FUNCTION_GPS,Back,sizeof(Back),10)==0);
  /* The supplier no longer knows the session. */
  Mc.Fn[2].Session=7;
  CHECK(L.Write(W,MTK_RADIO_FUNCTION_GPS,Data,4,100)==MNL_E_RESET && W->Stats.InvalidHandles==3 && GnLowerTakeReset(W) && W->Fn[0].Broken);
  Mc.Fn[2].Session=W->Fn[0].Handle.Session;
  CHECK(L.Close(W,MTK_RADIO_FUNCTION_GPS)==MNL_OK && !Mc.Fn[2].Open);
  /* Exclusive functions; a function not offered; a channel not ready. */
  Mc.Fn[2].Open=TRUE; Mc.Fn[2].Other=TRUE;
  CHECK(L.Open(W,MTK_RADIO_FUNCTION_GPS)==MNL_E_LOWER && W->Stats.LastStatus==STATUS_SHARING_VIOLATION && !W->Fn[0].Open);
  Mc.Fn[2].Open=FALSE; Mc.Fn[2].Other=FALSE;
  Mc.Functions=0x04; CHECK(GnLowerQuery(W,NULL)==STATUS_SUCCESS && !W->L5OpenFailed);
  CHECK(L.Open(W,MTK_RADIO_FUNCTION_GPS_L5)==MNL_E_INVALID && W->L5OpenFailed && !Mc.Opens[6]);
  GnLowerClearL5Failure(W); Mc.Functions=0x44; CHECK(GnLowerQuery(W,NULL)==STATUS_SUCCESS && !W->L5OpenFailed);
  Mc.State=MTK_RADIO_STATE_RESETTING; CHECK(GnLowerQuery(W,NULL)==STATUS_SUCCESS && !W->Functions && !GnLowerUsable(W));
  I=Mc.Opens[2];
  CHECK(L.Open(W,MTK_RADIO_FUNCTION_GPS)==MNL_E_RESET && L.Open(W,MTK_RADIO_FUNCTION_GPS_L5)==MNL_E_RESET && Mc.Opens[2]==I && !W->L5OpenFailed);
  Mc.State=MTK_RADIO_STATE_READY; CHECK(GnLowerQuery(W,NULL)==STATUS_SUCCESS && GnLowerUsable(W));
  Mc.Fn[2].OpenFail=STATUS_IO_TIMEOUT; Mc.Fn[2].OpenFailTimes=1;
  CHECK(L.Open(W,MTK_RADIO_FUNCTION_GPS)==MNL_E_TIMEOUT && !W->Fn[0].Open && !W->L5OpenFailed);
  /* A reset while a READ is pending. */
  CHECK(L.Open(W,MTK_RADIO_FUNCTION_GPS)==MNL_OK);
  Mc.ResetOnRead=TRUE;
  CHECK(L.Read(W,MTK_RADIO_FUNCTION_GPS,Back,sizeof(Back),600)==MNL_E_RESET && W->Fn[0].Broken && W->Stats.ConnectionResets==1);
  McPump(); CHECK(W->State==MTK_RADIO_STATE_RESETTING && W->ResetPhase==GN_RESET_STARTED && !GnLowerUsable(W));
  CHECK(L.Write(W,MTK_RADIO_FUNCTION_GPS,Data,4,100)==MNL_E_RESET);
  /* CLOSE ignores the old generation. */
  CHECK(L.Close(W,MTK_RADIO_FUNCTION_GPS)==MNL_OK && !Mc.Fn[2].Open);
  McResetEnd(); CHECK(GnLowerUsable(W) && W->Generation==2);
  CHECK(L.Open(W,MTK_RADIO_FUNCTION_GPS)==MNL_OK && W->Fn[0].Handle.Generation==2 && L.Open(W,MTK_RADIO_FUNCTION_GPS_L5)==MNL_OK);
  /* MCU, suspend, LNA and EMI, implemented and still pending in the supplier. */
  CHECK(L.McuCommand(W,MTK_RADIO_FUNCTION_GPS,"\x01\x02\x03",3,Back,2,&Rx)==MNL_OK && Rx==2 && Back[0]==1 && Back[1]==2);
  Mc.WmtStatus=-1;
  CHECK(L.McuCommand(W,MTK_RADIO_FUNCTION_GPS,"\x01",1,Back,8,&Rx)==MNL_E_LOWER && W->Stats.LastWmtStatus==-1);
  Mc.WmtStatus=0;
  CHECK(L.McuCommand(W,MTK_RADIO_FUNCTION_GPS,"\x01",0,Back,8,&Rx)==MNL_E_INVALID && L.McuCommand(W,MTK_RADIO_FUNCTION_GPS,"\x01",1,Back,8,NULL)==MNL_E_INVALID);
  CHECK(L.SetSuspend(W,MTK_RADIO_FUNCTION_GPS_L5,1)==MNL_OK && Mc.LastSuspend==(1U|(6U<<8)) && L.SetSuspend(W,MTK_RADIO_FUNCTION_GPS,2)==MNL_E_INVALID);
  CHECK(L.SetLna(W,MTK_RADIO_FUNCTION_GPS_L5,1)==MNL_OK && Mc.LastLna==0x101 && L.SetLna(W,MTK_RADIO_FUNCTION_GPS,1)==MNL_E_INVALID);
  CHECK(L.EmiInit(W,&Address)==MNL_OK && Address==0x9A400000U && L.EmiInit(W,NULL)==MNL_E_INVALID);
  Mc.Pending=TRUE;
  CHECK(L.McuCommand(W,MTK_RADIO_FUNCTION_GPS,"\x01",1,Back,8,&Rx)==MNL_E_LOWER && L.SetSuspend(W,MTK_RADIO_FUNCTION_GPS,0)==MNL_E_LOWER);
  CHECK(L.SetLna(W,MTK_RADIO_FUNCTION_GPS_L5,0)==MNL_E_LOWER && L.EmiInit(W,&Address)==MNL_E_LOWER && W->Stats.LastStatus==STATUS_INVALID_DEVICE_REQUEST);
  Mc.Pending=FALSE;
  /* Timeouts sit just above the supplier deadlines. */
  CHECK(Mc.MaxTimeoutMs[0]==GN_LOWER_QUERY_TIMEOUT_MS && Mc.MaxTimeoutMs[1]==MTK_RADIO_OPEN_TIMEOUT_MS+GN_LOWER_MARGIN_MS);
  CHECK(Mc.MaxTimeoutMs[2]==MTK_RADIO_CLOSE_TIMEOUT_MS+GN_LOWER_MARGIN_MS && Mc.MaxTimeoutMs[3]==MTK_RADIO_WRITE_TIMEOUT_MS+GN_LOWER_MARGIN_MS);
  CHECK(Mc.MaxTimeoutMs[6]==MTK_RADIO_MCU_TIMEOUT_MS+GN_LOWER_MARGIN_MS && Mc.MaxTimeoutMs[4]<=GN_LOWER_READ_SLICE_MS && !Mc.Calls[5] && !Mc.Calls[10] && !Mc.Calls[11]);
  /* Malformed QUERY_INFO replies. */
  for (I=1;I<=7;I++) { Mc.QueryVariant=I; CHECK(GnLowerQuery(W,NULL)==STATUS_DEVICE_CONFIGURATION_ERROR); }
  Mc.QueryVariant=0;
  /* Events: gaps are counted; STOPPING breaks held sessions. */
  Mc.Sequence+=3; McStopping();
  CHECK(W->Stats.EventGaps==1 && W->ResetPhase==GN_RESET_STOPPING && W->Fn[0].Broken && W->Fn[1].Broken);
  CHECK(L.Write(W,MTK_RADIO_FUNCTION_GPS,Data,4,100)==MNL_E_RESET);
  GnLowerCloseAll(W); CHECK(!W->Fn[0].Open && !W->Fn[1].Open && Mc.StaleCloses>=4);
  /* The watcher: a failed send leaves WAIT_EVENT idle until Revive. */
  Mc.SendFailures=1; McComplete(STATUS_UNSUCCESSFUL,0);
  CHECK(!Mc.Waiting && !W->EventArmed && !GnLowerWatching(W) && W->Stats.EventFailures==2);
  GnLowerRevive(W); CHECK(Mc.Waiting && GnLowerWatching(W));
  Mc.SendFailures=GN_LOWER_EVENT_FAILURES_MAX; McComplete(STATUS_UNSUCCESSFUL,0);
  for (I=0;I<GN_LOWER_EVENT_FAILURES_MAX && !W->WatcherDead;I++) GnLowerArm(W);
  CHECK(W->WatcherDead && !Mc.Waiting);
  GnLowerArm(W); CHECK(!Mc.Waiting);
  Mc.SendFailures=0; GnLowerRevive(W); CHECK(Mc.Waiting && !W->WatcherDead);
  /* A malformed event is a failure, not a state change. */
  I=W->Stats.Events; McComplete(STATUS_SUCCESS,8); CHECK(W->Stats.Events==I && Mc.Waiting);
  /* Closing the target cancels the wait without counting a failure. */
  I=W->Stats.EventFailures;
  GnLowerCloseTarget(W); CHECK(!Mc.Waiting && !W->TargetOpen && W->Stats.EventFailures==I && Mc.Cancelled==1);
  CHECK(L.Write(W,MTK_RADIO_FUNCTION_GPS,Data,4,100)==MNL_E_LOWER && L.Query(W,&Info,sizeof(Info))==MNL_E_LOWER);
  CHECK(L.Open(W,MTK_RADIO_FUNCTION_GPS)==MNL_E_RESET);
}

static VOID PowerTest(void) {
  REQUEST *G,*L;
  Running(0x44,TRUE);
  CHECK(Listen(3)->Status==STATUS_SUCCESS && Listen(3)->Status==STATUS_SUCCESS);
  L=Listen(3); G=Get(4);
  CHECK(!L->Complete && !G->Complete);
  CHECK(GnD0Exit(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(G->Status==STATUS_POWER_STATE_INVALID && L->Status==STATUS_POWER_STATE_INVALID && !Device.Ready);
  CHECK(Me.Stops==1 && !Me.Destroys && Device.Host && !Mc.TargetOpen && Mc.Cancelled==1 && Reg.Stage==GN_STAGE_D0_EXIT && !TimerArmed);
  CHECK(Marked(GN_STAGE_D0_EXIT) && !Mc.Fn[2].Open && !Mc.Fn[6].Open && Start(10,95,0)==STATUS_DEVICE_NOT_READY);
  /* Back in D0 the target reopens and QUERY_INFO is read again. */
  CHECK(GnD0Entry(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS && Mc.TargetOpens==2 && Mc.Waiting && HeapAllocs==1 && Mc.Calls[0]==4);
  CHECK(Start(10,95,0)==STATUS_SUCCESS); Advance(0);
  CHECK(Me.Starts==2 && Me.Creates==1 && Me.Running);
  CHECK(GnD0Exit(DEV,WdfPowerDeviceD3Final)==STATUS_SUCCESS && !Me.Destroys && Device.Host);
  CHECK(GnReleaseHardware(DEV,NULL)==STATUS_SUCCESS && Me.Destroys==1 && !Device.Host && Reg.Stage==GN_STAGE_ENGINE_DESTROY);
  CHECK(GnReleaseHardware(DEV,NULL)==STATUS_SUCCESS && Me.Destroys==1);
  GnDeviceCleanup((WDFOBJECT)DEV); CHECK(!HeapInUse);
  /* Removed while in D3: no second D0 exit, the release still destroys the engine. */
  Running(0x04,FALSE);
  CHECK(GnD0Exit(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS && !Me.Destroys);
  GnRemoved(DEV);
  CHECK(GnReleaseHardware(DEV,NULL)==STATUS_SUCCESS && Me.Destroys==1 && !Device.Host);
  GnDeviceCleanup((WDFOBJECT)DEV); CHECK(!HeapInUse);
  /* A stop that only failed towards CONN is recorded; the device stays. */
  Running(0x04,FALSE);
  Me.StopResult=MNL_E_RESET;
  CHECK(GnD0Exit(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS && !Device.Poisoned && !FailedCalls && !Mc.TargetOpen &&
        Reg.Stage==GN_STAGE_D0_EXIT && Reg.Detail==MNL_E_RESET && !NT_SUCCESS(Reg.Status));
  Me.StopResult=MNL_OK;
  CHECK(GnD0Entry(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS && Device.Ready);
  /* Surprise removal. */
  Running(0x04,FALSE);
  G=Get(4);
  GnRemoved(DEV); CHECK(G->Status==STATUS_DEVICE_REMOVED && Device.Faulted && !Device.Ready && !TimerArmed);
  CHECK(GnD0Exit(DEV,WdfPowerDeviceD3Final)==STATUS_SUCCESS && !Mc.TargetOpen);
  CHECK(GnReleaseHardware(DEV,NULL)==STATUS_SUCCESS && Me.Destroys==1);
  /* Handle cleanup. */
  Running(0x04,FALSE);
  G=Get(4); GnFileCleanup(FILE1);
  CHECK(G->Status==STATUS_CANCELLED && !Device.Owner && !Device.Enabled);
  Advance(0); CHECK(!Me.Running && Me.Stops==1);
}

static VOID PowerFailureTest(void) {
  Running(0x04,FALSE);
  Me.StopResult=MNL_E_TIMEOUT;
  CHECK(GnD0Exit(DEV,WdfPowerDeviceD3)==STATUS_IO_TIMEOUT);
  CHECK(Device.Poisoned && Device.Faulted && FailedCalls==1 &&
        FailedAction==WdfDeviceFailedAttemptRestart &&
        Reg.Stage==GN_STAGE_D0_EXIT && Reg.Status==STATUS_IO_TIMEOUT);

  Running(0x04,FALSE);
  EngineBusy=TRUE;
  CHECK(GnD0Exit(DEV,WdfPowerDeviceD3)==STATUS_IO_TIMEOUT &&
        !Device.Ready && FailedCalls==1 && FailedAction==WdfDeviceFailedAttemptRestart);
  EngineBusy=FALSE;
}

/* Leaves a known record in MtkGnssDiagCapture for DiagDecodeTest.py:
 * L1 only after OPEN(6) timed out, one final fix, one time injection,
 * then D0 exit. */
static VOID DecoderSample(void) {
  REQUEST *G; const GN_DIAG *R=Record();
  BringL5(0x44,1);
  Mc.Fn[MTK_RADIO_FUNCTION_GPS_L5].OpenFail=STATUS_IO_TIMEOUT; Mc.Fn[MTK_RADIO_FUNCTION_GPS_L5].OpenFailTimes=1;
  CHECK(Platform(TRUE)==STATUS_SUCCESS && Enable(TRUE)==STATUS_SUCCESS && Start(10,95,0)==STATUS_SUCCESS);
  Advance(0); G=Get(4); Epoch(19,"3.0"); Advance(500);
  CHECK(G->Complete==1 && InjectTime(NT_EPOCH_UTC,20)==STATUS_SUCCESS);
  CHECK(GnD0Exit(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(R->Stage==GN_STAGE_D0_EXIT && !R->Status && !R->Detail && R->Fixes==1 && R->FinalFixes==1 && R->InjectTime==1 &&
        R->Starts==1 && !R->StartFailures && R->Stops==1 && R->Sessions==1 && R->AgnssRequests==0);
  CHECK((R->Flags&(GN_DIAG_L5_DISABLED|GN_DIAG_AGNSS_PLATFORM|GN_DIAG_IMAGE|GN_DIAG_HOST_L5|GN_DIAG_ENABLED|GN_DIAG_READY|GN_DIAG_SESSION|
                   GN_DIAG_L5_ENABLED|GN_DIAG_L5_RUNNING))==
        (GN_DIAG_L5_DISABLED|GN_DIAG_AGNSS_PLATFORM|GN_DIAG_IMAGE|GN_DIAG_HOST_L5|GN_DIAG_ENABLED|GN_DIAG_L5_ENABLED));
  CHECK(R->Functions==0x44 && R->ChipId==0x6789 && R->AdieId==0x6635 && R->IcFwVersion==0x8A10 && R->Generation==1);
  CHECK(R->LowerState==MTK_RADIO_STATE_READY && R->MaxWrite==1996 && R->Lower.OpenFailures==1);
  CHECK(R->Lower.LastIoctl==IOCTL_MTK_RADIO_OPEN);
  CHECK(R->Lower.LastStatus==STATUS_IO_TIMEOUT);
  CHECK(R->Lower.ReadTimeouts==1 && R->Lower.Reads==1);
  CHECK(R->Host.Size==sizeof(MNL_HOST_DIAG) && R->Host.BootAttempts==1 && R->NmeaAccepted==6 && R->EngineState==GN_ENGINE_IDLE &&
        R->StartType==MNL_START_HOT && !R->PoisonCount && R->ImageBytes==sizeof(TestImageBytes));
}

int TestMain(void) {
  Setup();
  NmeaTests();
  AccuracyTest();
  CreationTest();
  NoReplayTest();
  SessionTest();
  DeadlineTest();
  NoFixDeadlineTest();
  L1OnlyTest();
  NoGpsTest();
  WaitLowerTest();
  ResetTest();
  SilenceTest();
  PoisonTest();
  FailureTest();
  AidingTest();
  LowerTest();
  LowerCloseFailureTest();
  PowerTest();
  PowerFailureTest();
  DecoderSample();
  return (int)Failure;
}
