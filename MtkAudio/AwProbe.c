// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AwProbe.h"
#include "AwBoard.h"
#include "AwIdentity.h"
typedef struct {const MTK_AW_STATUS_IO *Io;int32_t Status;} ID_CONTEXT;
static int ReadId(void *Context,uint16_t Register,uint16_t *Value) {
  ID_CONTEXT *C=Context;
  C->Status=C->Io->Read(C->Io->Context,Register,Value);
  return C->Status==0;
}
MTK_AW_PROBE_RESULT Aw88261Probe(uint64_t Base,uint16_t Address,uint16_t Channel,
                                   const MTK_AW_STATUS_IO *Io,
                                   MTK_AW_PROBE_SNAPSHOT *Snapshot) {
  MTK_AW_PROBE_RESULT R={AwProbeInvalid,0};
  MTK_AW_PROBE_SNAPSHOT S={0};
  if(!Snapshot || !Io || !Io->Read || !AwBoardTupleValid(Base,Address,Channel))return R;
  ID_CONTEXT C={Io,0};MTK_AW_REGISTER_IO Identity={&C,ReadId,NULL};
  if(!Aw88261Identify(&Identity,&S.ChipId)) {
    R.TransportStatus=C.Status;
    R.Code=C.Status?AwProbeIdReadFailed:AwProbeWrongId;return R;
  }
  MTK_AW_STATUS_RESULT Status=Aw88261ReadClockStatus(Io,&S.Clock);
  if(Status.Code!=AwStatusReadOk) {
    R.Code=AwProbeStatusReadFailed;R.TransportStatus=Status.TransportStatus;return R;
  }
  *Snapshot=S;R.Code=AwProbeRead;return R;
}
