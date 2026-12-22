// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * MnlHost.h for DriverTest.c. Start drives the provider's MNL_HOST_LOWER
 * the way an engine host does (QUERY, OPEN of GPS and, when enabled, L5,
 * a boot write larger than one STP frame and a bounded read); Stop and
 * Destroy close what Start opened. Every call checks that the provider
 * holds its engine lock and nothing else, and that the attempt marker for
 * the stage was flushed first. Results can be forced per call.
 * The includer defines CHECK, the lock bookkeeping and Reg.
 */
#define ME_BOOT_BYTES 4100U

struct MNL_HOST { uint32_t Magic; };
typedef struct {
  MNL_HOST Host;
  BOOLEAN Created, Running, Poisoned, NoL5, L5Open;
  MNL_HOST_CONFIG Config;
  MNL_HOST_LOWER Lower;
  MNL_HOST_OUTPUT Output;
  CHAR DataDirectory[256], ConfigDirectory[256];
  const void *Image;
  size_t ImageSize;
  int CreateResult, StartResult, StopResult, DestroyResult, InjectResult, DeleteResult, LastLower;
  ULONG Creates, Starts, Stops, Destroys, InjectTimes, InjectLocations, Deletes, Diags;
  uint32_t StartType, DeleteFlags, TimeUncertainty, CreateFlags[8];
  int64_t TimeMs, TimeReference;
  double Latitude, Longitude, Accuracy;
  UCHAR Boot[ME_BOOT_BYTES];
} MOCK_ENGINE;
static MOCK_ENGINE Me;

static VOID MeInit(void) {
  ULONG I;
  memset(&Me,0,sizeof(Me));
  Me.Host.Magic=0x4D4E4C48U;
  for (I=0;I<ME_BOOT_BYTES;I++) Me.Boot[I]=(UCHAR)(I*7U+3U);
}
/* Provider rules for every MnlHost* call. */
static VOID MeCall(ULONG Stage) {
  CHECK(OnlyEngineHeld());
  if (Stage) CHECK(Reg.FlushedAttempt==(GN_ATTEMPT_MARK|Stage));
}
static BOOLEAN MeSame(const char *A,const char *B) {
  while (*A && *A==*B) { A++; B++; }
  return *A==*B;
}

int MnlHostCreate(const void *Image,size_t ImageSize,const MNL_HOST_CONFIG *Config,
                  const MNL_HOST_LOWER *Lower,const MNL_HOST_OUTPUT *Output,MNL_HOST **Host) {
  MeCall(GN_STAGE_ENGINE_CREATE);
  CHECK(Host && Image==TestImage && ImageSize==sizeof(TestImageBytes) && !memcmp(Image,TestImageBytes,sizeof(TestImageBytes)));
  /* Stock mnld's timer_start and timer_stop. */
  CHECK(Config && Config->Size==sizeof(*Config) && !(Config->Flags&~MNL_HOST_ENABLE_L5) &&
        Config->StartTimeoutMs==35000U && Config->StopTimeoutMs==30000U);
  CHECK(MeSame(Config->DataDirectory,TestDataUtf8) && MeSame(Config->ConfigDirectory,TestConfigUtf8));
  CHECK(Lower && Lower->Context && Lower->Query && Lower->Open && Lower->Close && Lower->Write && Lower->Read &&
        Lower->McuCommand && Lower->SetSuspend && Lower->SetLna && Lower->EmiInit);
  CHECK(Output && Output->Context && Output->Nmea && Output->Event && !Output->Log);
  CHECK(!Me.Created);
  if (Me.Creates<8) Me.CreateFlags[Me.Creates]=Config->Flags;
  Me.Creates++;
  *Host=NULL;
  if (Me.CreateResult) return Me.CreateResult;
  Me.Config=*Config; Me.Lower=*Lower; Me.Output=*Output; Me.Image=Image; Me.ImageSize=ImageSize;
  Me.Created=TRUE; *Host=&Me.Host;
  return MNL_OK;
}
static int MeStopChannels(void) {
  int R=MNL_OK,C;
  if (Me.L5Open) { C=Me.Lower.Close(Me.Lower.Context,MTK_RADIO_FUNCTION_GPS_L5); if (C) R=C; }
  Me.L5Open=FALSE;
  C=Me.Lower.Close(Me.Lower.Context,MTK_RADIO_FUNCTION_GPS); if (C) R=C;
  return R;
}
int MnlHostStart(MNL_HOST *Host,uint32_t StartType) {
  MTK_RADIO_INFO Info; UCHAR Buffer[64]; long N; int R;
  MeCall(GN_STAGE_ENGINE_START);
  CHECK(Host==&Me.Host && Me.Created && !Me.Running && !Me.Poisoned && StartType<=MNL_START_FULL);
  Me.Starts++; Me.StartType=StartType;
  if (Me.StartResult==MNL_E_POISONED) { Me.Poisoned=TRUE; return MNL_E_POISONED; }
  R=Me.Lower.Query(Me.Lower.Context,&Info,sizeof(Info));
  if (R) return Me.LastLower=R;
  CHECK(Info.State==MTK_RADIO_STATE_READY && (Info.Functions&(1U<<MTK_RADIO_FUNCTION_GPS)));
  R=Me.Lower.Open(Me.Lower.Context,MTK_RADIO_FUNCTION_GPS);
  if (R) return Me.LastLower=R;
  /* L5 when enabled, reported by libmnl (NoL5 models stock) and offered;
   * an OPEN(6) failure leaves the engine running L1. */
  if ((Me.Config.Flags&MNL_HOST_ENABLE_L5) && !Me.NoL5 && (Info.Functions&(1U<<MTK_RADIO_FUNCTION_GPS_L5)))
    Me.L5Open=Me.Lower.Open(Me.Lower.Context,MTK_RADIO_FUNCTION_GPS_L5)==MNL_OK;
  N=Me.Lower.Write(Me.Lower.Context,MTK_RADIO_FUNCTION_GPS,Me.Boot,ME_BOOT_BYTES,2000);
  if (N!=(long)ME_BOOT_BYTES) { Me.LastLower=(int)N; (void)MeStopChannels(); return N<0?(int)N:MNL_E_LOWER; }
  N=Me.Lower.Read(Me.Lower.Context,MTK_RADIO_FUNCTION_GPS,Buffer,sizeof(Buffer),100);
  if (N<0) { Me.LastLower=(int)N; (void)MeStopChannels(); return (int)N; }
  if (Me.StartResult) { (void)MeStopChannels(); return Me.StartResult; }
  Me.Running=TRUE;
  Me.Output.Event(Me.Output.Context,MNL_EVENT_RUNNING,0);
  return MNL_OK;
}
int MnlHostStop(MNL_HOST *Host) {
  int R;
  MeCall(GN_STAGE_ENGINE_STOP);
  CHECK(Host==&Me.Host && Me.Created && !Me.Poisoned);
  Me.Stops++;
  if (Me.StopResult==MNL_E_POISONED) { Me.Poisoned=TRUE; Me.Running=FALSE; return MNL_E_POISONED; }
  R=MeStopChannels();
  Me.Running=FALSE;
  return Me.StopResult?Me.StopResult:R;
}
int MnlHostInjectTime(MNL_HOST *Host,int64_t UtcMilliseconds,int64_t ReferenceMonotonicMs,uint32_t UncertaintyMs) {
  MeCall(GN_STAGE_INJECT);
  CHECK(Host==&Me.Host && Me.Created);
  Me.InjectTimes++; Me.TimeMs=UtcMilliseconds; Me.TimeReference=ReferenceMonotonicMs; Me.TimeUncertainty=UncertaintyMs;
  return Me.InjectResult;
}
int MnlHostInjectLocation(MNL_HOST *Host,double LatitudeDeg,double LongitudeDeg,double AccuracyM) {
  MeCall(GN_STAGE_INJECT);
  CHECK(Host==&Me.Host && Me.Created);
  Me.InjectLocations++; Me.Latitude=LatitudeDeg; Me.Longitude=LongitudeDeg; Me.Accuracy=AccuracyM;
  return Me.InjectResult;
}
int MnlHostDeleteAidingData(MNL_HOST *Host,uint32_t Flags) {
  MeCall(GN_STAGE_DELETE_AIDING);
  CHECK(Host==&Me.Host && Me.Created);
  Me.Deletes++; Me.DeleteFlags=Flags;
  return Me.DeleteResult;
}
void MnlHostGetDiag(const MNL_HOST *Host,MNL_HOST_DIAG *Diag) {
  MeCall(0);
  CHECK(Host==&Me.Host && Diag);
  Me.Diags++;
  memset(Diag,0,sizeof(*Diag));
  Diag->Size=sizeof(*Diag); Diag->Stage=Me.Running?MNL_EVENT_RUNNING:MNL_EVENT_LOADED; Diag->LastError=Me.LastLower;
  Diag->Threads=Me.Running?3U:0U; Diag->BootAttempts=Me.Starts; Diag->BytesWritten[0]=(uint64_t)Me.Starts*ME_BOOT_BYTES;
  Diag->NmeaSentences=17; memcpy(Diag->LastAbort,"mock",5);
}
int MnlHostDestroy(MNL_HOST *Host) {
  MeCall(GN_STAGE_ENGINE_DESTROY);
  CHECK(Host==&Me.Host && Me.Created);
  Me.Destroys++;
  if (Me.DestroyResult==MNL_E_POISONED || Me.Poisoned) { Me.Poisoned=TRUE; return MNL_E_POISONED; }
  if (Me.Running) (void)MeStopChannels();
  Me.Running=FALSE; Me.Created=FALSE;
  return MNL_OK;
}

/* Engine thread output. */
static VOID MeNmea(const char *Body) {
  const char *S=NtSentence(Body);
  CHECK(Me.Created && !LocksHeld());
  Me.Output.Nmea(Me.Output.Context,S,NtLength(S));
}
static VOID MeEvent(uint32_t Code,uint32_t Detail) {
  CHECK(Me.Created && !LocksHeld());
  Me.Output.Event(Me.Output.Context,Code,Detail);
}
