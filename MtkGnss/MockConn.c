// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Model of the CONN radio supplier (MtkConnRadioIo.h and
 * Platforms/Teclast/t70proPkg/Docs/CONN-RADIO-CLIENT-INTERFACE.md) behind
 * the WDF local I/O target, for DriverTest.c:
 *   - QUERY_INFO: generation 0, RESETTING and no functions before the first
 *     attach; the mask only while READY;
 *   - OPEN/CLOSE: exact lengths, functions of this PDO only, one holder per
 *     function, a new Session for every OPEN, CLOSE matching Function and
 *     Session and ignoring Generation, so a stale CLOSE never closes a newer
 *     open;
 *   - Session checks on every later request: INVALID_HANDLE for an unknown
 *     session, CONNECTION_RESET for an old generation or while resetting;
 *   - WRITE: 1..MaxWrite bytes, kept in submission order; DEVICE_BUSY after
 *     the supplier's own WRITE_TIMEOUT_MS wait for an STP window;
 *   - READ: queued bytes, DATA_OVERRUN after an exhausted buffer, otherwise
 *     it pends until the caller's WDF timeout cancels it;
 *   - WAIT_EVENT: one pending request, ULONG 24 input, events per file
 *     object starting at the sequence current when the file opened;
 *   - reset start/end/fail and stopping, with generations.
 * The includer defines CHECK, Clock, the lock bookkeeping and the handles.
 */
#define MC_FUNCTIONS 8U
#define MC_RX 1024U
#define MC_CODES 12U

typedef struct {
  BOOLEAN Open, Other, Overrun;
  ULONG Session;
  ULONGLONG Generation;
  UCHAR Rx[MC_RX];
  ULONG RxLength;
  NTSTATUS OpenFail;
  ULONG OpenFailTimes;
  NTSTATUS CloseFail;
  ULONG CloseFailTimes;
} MC_FUNCTION;

typedef struct {
  ULONG State, Functions, MaxWrite, OpenMaxWrite, MaxRead, NextSession;
  ULONGLONG Generation, Sequence;
  MC_FUNCTION Fn[MC_FUNCTIONS];
  BOOLEAN TargetOpen, DropEvents;
  ULONG TargetOpens, TargetCloses;
  NTSTATUS TargetOpenStatus;
  MTK_RADIO_EVENT Events[16];
  ULONG EventCount;
  /* WAIT_EVENT */
  ULONG *EventIn;
  MTK_RADIO_EVENT *EventOut;
  ULONG Memories;
  BOOLEAN Formatted, Waiting;
  PFN_WDF_REQUEST_COMPLETION_ROUTINE Completion;
  WDFCONTEXT CompletionContext;
  ULONG Sends, SendFailures, Cancelled;
  NTSTATUS SendStatus;
  /* fault injection */
  ULONG BusyWrites, WriteOkChunks, ReadFailTimes;
  BOOLEAN FailWrites, Pending, ResetOnRead;
  NTSTATUS WriteStatus, ReadStatus, QueryStatus;
  ULONG QueryVariant;
  LONG WmtStatus;
  /* records */
  ULONG Calls[MC_CODES], MaxTimeoutMs[MC_CODES], MinTimeoutMs[MC_CODES];
  ULONG Chunks[64], ChunkFunction[64], ChunkCount;
  UCHAR Written[16384];
  ULONG WrittenLength;
  ULONG Opens[MC_FUNCTIONS], Closes[MC_FUNCTIONS], StaleCloses, BadFunctions, ReadTimeouts;
  ULONG LastSuspend, LastLna, EmiInits, Asserts;
} MOCK_CONN;
static MOCK_CONN Mc;

static ULONG McIndex(ULONG Code) { return ((Code>>2)&0xFFFU)-0xA00U; }
static VOID McInit(void) {
  memset(&Mc,0,sizeof(Mc));
  Mc.State=MTK_RADIO_STATE_RESETTING; Mc.MaxWrite=MTK_RADIO_V1_MAX_WRITE; Mc.OpenMaxWrite=MTK_RADIO_V1_MAX_WRITE;
  Mc.MaxRead=MTK_RADIO_MAX_READ; Mc.NextSession=100; Mc.SendStatus=STATUS_INSUFFICIENT_RESOURCES;
}

/* ---- events ---- */
static VOID McComplete(NTSTATUS Status,ULONG_PTR Information) {
  WDF_REQUEST_COMPLETION_PARAMS P;
  /* WdfIoTargetClose waits for the cancelled request, possibly under EngineLock. */
  CHECK(Mc.Waiting && Mc.Completion && !GateOrSpinHeld());
  memset(&P,0,sizeof(P)); P.Size=sizeof(P); P.Type=WdfRequestTypeDeviceControl;
  P.IoStatus.Status=Status; P.IoStatus.Information=Information;
  Mc.Waiting=FALSE;
  Mc.Completion(EVENTREQ,TARGET,&P,Mc.CompletionContext);
}
/* Completes the pending WAIT_EVENT for every queued event; the client
 * re-arms from its completion routine. */
static VOID McPump(void) {
  ULONG Guard;
  for (Guard=0;Guard<32 && Mc.Waiting && Mc.EventCount;Guard++) {
    memcpy(Mc.EventOut,&Mc.Events[0],sizeof(*Mc.EventOut));
    memmove(&Mc.Events[0],&Mc.Events[1],(Mc.EventCount-1U)*sizeof(Mc.Events[0]));
    Mc.EventCount--;
    McComplete(STATUS_SUCCESS,sizeof(MTK_RADIO_EVENT));
  }
}
static VOID McQueue(ULONG Type) {
  MTK_RADIO_EVENT *E;
  Mc.Sequence++;
  if (!Mc.TargetOpen || Mc.DropEvents || Mc.EventCount>=16U) return;
  E=&Mc.Events[Mc.EventCount++];
  E->Size=sizeof(*E); E->Type=Type; E->Generation=Mc.Generation; E->Sequence=Mc.Sequence;
}
static VOID McEvent(ULONG Type) { McQueue(Type); McPump(); }
static VOID McAttach(ULONG Functions) {
  Mc.Generation++; Mc.State=MTK_RADIO_STATE_READY; Mc.Functions=Functions;
  McEvent(MTK_RADIO_EVENT_RESET_END);
}
static VOID McResetStart(void) { Mc.State=MTK_RADIO_STATE_RESETTING; McEvent(MTK_RADIO_EVENT_RESET_START); }
static VOID McResetEnd(void) { Mc.Generation++; Mc.State=MTK_RADIO_STATE_READY; McEvent(MTK_RADIO_EVENT_RESET_END); }
static VOID McResetFail(void) { Mc.State=MTK_RADIO_STATE_FAILED; McEvent(MTK_RADIO_EVENT_RESET_FAIL); }
static VOID McStopping(void) {
  ULONG I;
  McEvent(MTK_RADIO_EVENT_STOPPING);
  for (I=0;I<MC_FUNCTIONS;I++) Mc.Fn[I].Open=FALSE;
  Mc.State=MTK_RADIO_STATE_RESETTING;
}
static VOID McRx(ULONG Function,const char *Data,ULONG Length) {
  MC_FUNCTION *F=&Mc.Fn[Function];
  CHECK(F->RxLength+Length<=MC_RX);
  memcpy(F->Rx+F->RxLength,Data,Length); F->RxLength+=Length;
}

/* ---- WDF target, request and memory objects ---- */
static NTSTATUS MockTargetCreate(PWDF_DRIVER_GLOBALS G,WDFDEVICE D,PWDF_OBJECT_ATTRIBUTES A,WDFIOTARGET *T) {
  (void)G; CHECK(D==DEV && A && A->ParentObject==(WDFOBJECT)DEV);
  if (AddFails()) return STATUS_INSUFFICIENT_RESOURCES;
  *T=TARGET; return STATUS_SUCCESS;
}
static NTSTATUS MockTargetOpen(PWDF_DRIVER_GLOBALS G,WDFIOTARGET T,PWDF_IO_TARGET_OPEN_PARAMS P) {
  (void)G; CHECK(T==TARGET && !Mc.TargetOpen && P->Size==sizeof(*P) && P->Type==WdfIoTargetOpenLocalTargetByFile && !P->FileName.Buffer);
  CHECK(!LocksHeld() || OnlyEngineHeld());
  if (Mc.TargetOpenStatus) return Mc.TargetOpenStatus;
  /* A new file object starts at the current event sequence. */
  Mc.TargetOpen=TRUE; Mc.TargetOpens++; Mc.EventCount=0;
  return STATUS_SUCCESS;
}
static VOID MockTargetClose(PWDF_DRIVER_GLOBALS G,WDFIOTARGET T) {
  ULONG I;
  (void)G; CHECK(T==TARGET && Mc.TargetOpen);
  if (Mc.Waiting) { Mc.Cancelled++; McComplete(STATUS_CANCELLED,0); }
  /* File cleanup turns off every function the file still holds. */
  for (I=0;I<MC_FUNCTIONS;I++) if (Mc.Fn[I].Open && !Mc.Fn[I].Other) { Mc.Fn[I].Open=FALSE; Mc.Closes[I]++; }
  Mc.TargetOpen=FALSE; Mc.TargetCloses++; Mc.EventCount=0;
}
static NTSTATUS MockRequestCreate(PWDF_DRIVER_GLOBALS G,PWDF_OBJECT_ATTRIBUTES A,WDFIOTARGET T,WDFREQUEST *R) {
  (void)G; CHECK(T==TARGET && A && A->ParentObject==(WDFOBJECT)DEV);
  if (AddFails()) return STATUS_INSUFFICIENT_RESOURCES;
  *R=EVENTREQ; return STATUS_SUCCESS;
}
static NTSTATUS MockMemory(PWDF_DRIVER_GLOBALS G,PWDF_OBJECT_ATTRIBUTES A,PVOID Buffer,size_t Size,WDFMEMORY *M) {
  (void)G; CHECK(A && A->ParentObject==(WDFOBJECT)DEV && Buffer);
  if (AddFails()) return STATUS_INSUFFICIENT_RESOURCES;
  if (Mc.Memories++==0) { CHECK(Size==sizeof(ULONG)); Mc.EventIn=Buffer; *M=MEMIN; }
  else { CHECK(Size==sizeof(MTK_RADIO_EVENT)); Mc.EventOut=Buffer; *M=MEMOUT; }
  return STATUS_SUCCESS;
}
static NTSTATUS MockReuse(PWDF_DRIVER_GLOBALS G,WDFREQUEST R,PWDF_REQUEST_REUSE_PARAMS P) {
  (void)G; CHECK(R==EVENTREQ && !Mc.Waiting && P->Size==sizeof(*P) && P->Status==STATUS_SUCCESS);
  return STATUS_SUCCESS;
}
static NTSTATUS MockFormat(PWDF_DRIVER_GLOBALS G,WDFIOTARGET T,WDFREQUEST R,ULONG Code,WDFMEMORY In,PWDFMEMORY_OFFSET InOffset,WDFMEMORY Out,PWDFMEMORY_OFFSET OutOffset) {
  (void)G; CHECK(T==TARGET && R==EVENTREQ && Code==IOCTL_MTK_RADIO_WAIT_EVENT && In==MEMIN && Out==MEMOUT && !InOffset && !OutOffset);
  CHECK(Mc.EventIn && *Mc.EventIn==sizeof(MTK_RADIO_EVENT));
  Mc.Formatted=TRUE; return STATUS_SUCCESS;
}
static VOID MockCompletion(PWDF_DRIVER_GLOBALS G,WDFREQUEST R,PFN_WDF_REQUEST_COMPLETION_ROUTINE Routine,WDFCONTEXT Context) {
  (void)G; CHECK(R==EVENTREQ && Routine && Context);
  Mc.Completion=Routine; Mc.CompletionContext=Context;
}
static BOOLEAN MockSend(PWDF_DRIVER_GLOBALS G,WDFREQUEST R,WDFIOTARGET T,PWDF_REQUEST_SEND_OPTIONS Options) {
  (void)G; CHECK(R==EVENTREQ && T==TARGET && !Options && Mc.Formatted && Mc.TargetOpen);
  /* The supplier allows one WAIT_EVENT per PDO. */
  CHECK(!Mc.Waiting);
  Mc.Formatted=FALSE; Mc.Sends++;
  if (Mc.SendFailures) { Mc.SendFailures--; return FALSE; }
  Mc.Waiting=TRUE;
  return TRUE;
}
static NTSTATUS MockRequestStatus(PWDF_DRIVER_GLOBALS G,WDFREQUEST R) { (void)G; CHECK(R==EVENTREQ); return Mc.SendStatus; }

/* ---- synchronous requests ---- */
static NTSTATUS McSession(const MTK_RADIO_HANDLE *H) {
  MC_FUNCTION *F;
  if (H->Function>=MC_FUNCTIONS) return STATUS_INVALID_PARAMETER;
  F=&Mc.Fn[H->Function];
  if (!F->Open || F->Other || F->Session!=H->Session) return STATUS_INVALID_HANDLE;
  if (H->Generation!=Mc.Generation || F->Generation!=Mc.Generation || Mc.State!=MTK_RADIO_STATE_READY) return STATUS_CONNECTION_RESET;
  return STATUS_SUCCESS;
}
static BOOLEAN McOffered(ULONG Function) {
  return (Function==MTK_RADIO_FUNCTION_GPS || Function==MTK_RADIO_FUNCTION_GPS_L5) && (Mc.Functions&(1U<<Function));
}
static NTSTATUS MockSendSync(PWDF_DRIVER_GLOBALS G,WDFIOTARGET T,WDFREQUEST R,ULONG Code,PWDF_MEMORY_DESCRIPTOR In,
                             PWDF_MEMORY_DESCRIPTOR Out,PWDF_REQUEST_SEND_OPTIONS Options,PULONG_PTR Bytes) {
  PVOID I=In?In->u.BufferType.Buffer:NULL,O=Out?Out->u.BufferType.Buffer:NULL;
  ULONG InBytes=In?In->u.BufferType.Length:0,OutBytes=Out?Out->u.BufferType.Length:0,Index=McIndex(Code),TimeoutMs;
  (void)G;
  /* Bounded, on the local target, never under the DDI or spin locks. */
  CHECK(T==TARGET && !R && Bytes && Options && Options->Size==sizeof(*Options) &&
        Options->Flags==WDF_REQUEST_SEND_OPTION_TIMEOUT && Options->Timeout<0);
  CHECK(!LocksHeld() || OnlyEngineHeld());
  if (In) CHECK(In->Type==WdfMemoryDescriptorTypeBuffer && I);
  if (Out) CHECK(Out->Type==WdfMemoryDescriptorTypeBuffer && O);
  CHECK(Mc.TargetOpen && Index<MC_CODES);
  *Bytes=0;
  TimeoutMs=(ULONG)(-Options->Timeout/10000);
  if (Index<MC_CODES) {
    Mc.Calls[Index]++;
    if (TimeoutMs>Mc.MaxTimeoutMs[Index]) Mc.MaxTimeoutMs[Index]=TimeoutMs;
    if (!Mc.MinTimeoutMs[Index] || TimeoutMs<Mc.MinTimeoutMs[Index]) Mc.MinTimeoutMs[Index]=TimeoutMs;
  }
  switch (Code) {
    case IOCTL_MTK_RADIO_QUERY_INFO: {
      MTK_RADIO_INFO *Q=O;
      CHECK(!InBytes && OutBytes==sizeof(*Q));
      if (InBytes || OutBytes!=sizeof(*Q)) return STATUS_INVALID_PARAMETER;
      if (Mc.QueryStatus) return Mc.QueryStatus;
      memset(Q,0,sizeof(*Q));
      Q->Size=sizeof(*Q); Q->Version=MTK_RADIO_IO_VERSION; Q->State=Mc.State;
      Q->Functions=Mc.State==MTK_RADIO_STATE_READY?Mc.Functions:0; Q->Flags=MTK_RADIO_INFO_CO_CLOCK;
      Q->ChipId=0x6789; Q->AdieId=0x6635; Q->HwVersionSymbol=0x8A00; Q->IcHwVersion=0x8A00; Q->IcFwVersion=0x8A10;
      Q->CoClockFlag=1; Q->GpsLnaPin=0xFFFFFFFFU; Q->MaxWrite=Mc.MaxWrite; Q->MaxRead=Mc.MaxRead; Q->Generation=Mc.Generation;
      *Bytes=sizeof(*Q);
      switch (Mc.QueryVariant) {
        case 1: Q->Size--; break;
        case 2: Q->Version++; break;
        case 3: Q->MaxWrite=MTK_RADIO_MAX_WRITE+1U; break;
        case 4: Q->MaxRead=0; break;
        case 5: Q->State=9; break;
        case 6: Q->Generation=0; Q->State=MTK_RADIO_STATE_READY; break;
        case 7: *Bytes=sizeof(*Q)-4U; break;
        default: break;
      }
      return STATUS_SUCCESS;
    }
    case IOCTL_MTK_RADIO_OPEN: {
      MTK_RADIO_OPEN_PARAM *P=I; MTK_RADIO_SESSION *S=O; MC_FUNCTION *F;
      CHECK(InBytes==sizeof(*P) && OutBytes==sizeof(*S));
      if (InBytes!=sizeof(*P) || OutBytes!=sizeof(*S) || P->Size!=sizeof(*P) || P->Version!=MTK_RADIO_IO_VERSION) return STATUS_INVALID_PARAMETER;
      if (P->Function!=MTK_RADIO_FUNCTION_GPS && P->Function!=MTK_RADIO_FUNCTION_GPS_L5) Mc.BadFunctions++;
      if (!McOffered(P->Function)) return STATUS_INVALID_PARAMETER;
      F=&Mc.Fn[P->Function];
      if (Mc.State!=MTK_RADIO_STATE_READY) return STATUS_DEVICE_NOT_READY;
      if (F->Open) return STATUS_SHARING_VIOLATION;
      Mc.Opens[P->Function]++;
      if (F->OpenFailTimes) { F->OpenFailTimes--; return F->OpenFail; }
      F->Open=TRUE; F->Overrun=FALSE; F->RxLength=0; F->Session=++Mc.NextSession; F->Generation=Mc.Generation;
      memset(S,0,sizeof(*S));
      S->Handle.Function=P->Function; S->Handle.Session=F->Session; S->Handle.Generation=Mc.Generation;
      S->MaxWrite=Mc.OpenMaxWrite; S->MaxRead=Mc.MaxRead;
      *Bytes=sizeof(*S);
      return STATUS_SUCCESS;
    }
    case IOCTL_MTK_RADIO_CLOSE: {
      MTK_RADIO_HANDLE *H=I; MC_FUNCTION *F;
      CHECK(InBytes==sizeof(*H) && !OutBytes);
      if (InBytes!=sizeof(*H) || OutBytes || H->Function>=MC_FUNCTIONS) return STATUS_INVALID_PARAMETER;
      F=&Mc.Fn[H->Function];
      /* Function and Session; Generation is ignored. */
      if (!F->Open || F->Other || F->Session!=H->Session) { Mc.StaleCloses++; return STATUS_INVALID_HANDLE; }
      if (F->CloseFailTimes) {
        F->CloseFailTimes--;
        return F->CloseFail;
      }
      F->Open=FALSE; Mc.Closes[H->Function]++;
      return STATUS_SUCCESS;
    }
    case IOCTL_MTK_RADIO_WRITE: {
      MTK_RADIO_WRITE_HEADER *H=I; NTSTATUS S;
      CHECK(InBytes>sizeof(*H) && InBytes==sizeof(*H)+H->Length && OutBytes==sizeof(ULONG) && H->Length<=Mc.OpenMaxWrite && !H->Reserved);
      if (InBytes<=sizeof(*H) || InBytes!=sizeof(*H)+H->Length || OutBytes!=sizeof(ULONG) || !H->Length ||
          H->Length>Mc.OpenMaxWrite) return STATUS_INVALID_PARAMETER;
      S=McSession(&H->Handle); if (!NT_SUCCESS(S)) return S;
      if (Mc.BusyWrites) { Mc.BusyWrites--; Clock+=MTK_RADIO_WRITE_TIMEOUT_MS; return STATUS_DEVICE_BUSY; }
      if (Mc.FailWrites) { if (Mc.WriteOkChunks) Mc.WriteOkChunks--; else return Mc.WriteStatus; }
      if (Mc.ChunkCount<64) { Mc.Chunks[Mc.ChunkCount]=H->Length; Mc.ChunkFunction[Mc.ChunkCount]=H->Handle.Function; }
      Mc.ChunkCount++;
      if (Mc.WrittenLength+H->Length<=sizeof(Mc.Written)) { memcpy(Mc.Written+Mc.WrittenLength,H+1,H->Length); Mc.WrittenLength+=H->Length; }
      *(ULONG *)O=H->Length; *Bytes=sizeof(ULONG);
      return STATUS_SUCCESS;
    }
    case IOCTL_MTK_RADIO_READ: {
      MTK_RADIO_HANDLE *H=I; MC_FUNCTION *F; NTSTATUS S; ULONG N;
      CHECK(InBytes==sizeof(*H) && OutBytes && OutBytes<=MTK_RADIO_MAX_READ && TimeoutMs>=GN_LOWER_READ_MIN_MS && TimeoutMs<=GN_LOWER_READ_SLICE_MS);
      if (InBytes!=sizeof(*H) || !OutBytes || OutBytes>MTK_RADIO_MAX_READ) return STATUS_INVALID_PARAMETER;
      S=McSession(H); if (!NT_SUCCESS(S)) return S;
      F=&Mc.Fn[H->Function];
      if (F->Overrun) return STATUS_DATA_OVERRUN;
      /* WDF cancels a slice when its timeout expires. */
      if (Mc.ReadFailTimes) { Mc.ReadFailTimes--; if (Mc.ReadStatus==STATUS_CANCELLED) Clock+=TimeoutMs; return Mc.ReadStatus; }
      /* A reset completes the pending READ; the event follows. */
      if (Mc.ResetOnRead) { Mc.ResetOnRead=FALSE; Mc.State=MTK_RADIO_STATE_RESETTING; McQueue(MTK_RADIO_EVENT_RESET_START); return STATUS_CONNECTION_RESET; }
      if (!F->RxLength) { Clock+=TimeoutMs; Mc.ReadTimeouts++; return STATUS_IO_TIMEOUT; }
      N=F->RxLength<OutBytes?F->RxLength:OutBytes;
      memcpy(O,F->Rx,N); memmove(F->Rx,F->Rx+N,F->RxLength-N); F->RxLength-=N;
      *Bytes=N;
      return STATUS_SUCCESS;
    }
    case IOCTL_MTK_RADIO_MCU_COMMAND: {
      MTK_RADIO_MCU_REQUEST *Q=I; MTK_RADIO_MCU_REPLY *P=O; NTSTATUS S;
      if (Mc.Pending) return STATUS_INVALID_DEVICE_REQUEST;
      CHECK(InBytes==sizeof(*Q) && OutBytes==sizeof(*P));
      if (InBytes!=sizeof(*Q) || OutBytes!=sizeof(*P) || !Q->TxLength || Q->TxLength>MTK_RADIO_MCU_MAX || Q->RxMax>MTK_RADIO_MCU_MAX) return STATUS_INVALID_PARAMETER;
      S=McSession(&Q->Handle); if (!NT_SUCCESS(S)) return S;
      memset(P,0,sizeof(*P));
      P->RxLength=Q->RxMax<Q->TxLength?Q->RxMax:Q->TxLength; memcpy(P->Rx,Q->Tx,P->RxLength); P->WmtStatus=Mc.WmtStatus;
      *Bytes=sizeof(*P);
      return STATUS_SUCCESS;
    }
    case IOCTL_MTK_RADIO_SET_SUSPEND:
    case IOCTL_MTK_RADIO_SET_LNA: {
      MTK_RADIO_SUSPEND_PARAM *P=I; NTSTATUS S;
      if (Mc.Pending) return STATUS_INVALID_DEVICE_REQUEST;
      CHECK(InBytes==sizeof(*P) && !OutBytes && !P->Reserved);
      if (InBytes!=sizeof(*P) || OutBytes || P->Suspend>1U) return STATUS_INVALID_PARAMETER;
      if (Code==IOCTL_MTK_RADIO_SET_LNA && P->Handle.Function!=MTK_RADIO_FUNCTION_GPS_L5) return STATUS_INVALID_PARAMETER;
      S=McSession(&P->Handle); if (!NT_SUCCESS(S)) return S;
      if (Code==IOCTL_MTK_RADIO_SET_LNA) Mc.LastLna=P->Suspend|0x100U; else Mc.LastSuspend=P->Suspend|(P->Handle.Function<<8);
      return STATUS_SUCCESS;
    }
    case IOCTL_MTK_RADIO_EMI_INIT: {
      MTK_RADIO_EMI_INFO *E=O;
      if (Mc.Pending) return STATUS_INVALID_DEVICE_REQUEST;
      CHECK(!InBytes && OutBytes==sizeof(*E));
      if (InBytes || OutBytes!=sizeof(*E)) return STATUS_INVALID_PARAMETER;
      E->Size=sizeof(*E); E->Status=1; E->AdcCaptureAddress=0x9A400000U; E->WindowBytes=0xFFFFF; Mc.EmiInits++;
      *Bytes=sizeof(*E);
      return STATUS_SUCCESS;
    }
    case IOCTL_MTK_RADIO_TRIGGER_ASSERT: {
      const MTK_RADIO_HANDLE *H=I; NTSTATUS S;
      if (Mc.Pending) return STATUS_INVALID_DEVICE_REQUEST;
      CHECK(InBytes==sizeof(*H) && !OutBytes);
      if (InBytes!=sizeof(*H) || OutBytes) return STATUS_INVALID_PARAMETER;
      S=McSession(H); if (!NT_SUCCESS(S)) return S;
      /* WMT resets CONN; RESET_START reaches the client as an event. */
      Mc.Asserts++; Mc.State=MTK_RADIO_STATE_RESETTING; McQueue(MTK_RADIO_EVENT_RESET_START);
      return STATUS_SUCCESS;
    }
    default:
      CHECK(0);
      return STATUS_INVALID_DEVICE_REQUEST;
  }
}
