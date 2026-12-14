// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AfeIrqCount.h"
int MtkAfeIrqCountField(uint64_t Frames,uint32_t *Count) {
  if(!Count || !Frames || Frames>MTK_AFE_IRQ_COUNT_MAX)return 0;
  *Count=(uint32_t)Frames;return 1;
}
int MtkAfeDl1IrqCount(const MTK_AFE_PREPARED *Prepared,uint32_t *Count) {
  if(!Count || !MtkAfeDl1PreparedValid(Prepared))return 0;
  return MtkAfeIrqCountField(Prepared->Geometry.PeriodFrames,Count);
}
