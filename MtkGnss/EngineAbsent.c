// SPDX-License-Identifier: BSD-2-Clause-Patent
/* MnlHost.h when the engine host sources (engine/) are not in the tree.
 * Every call fails, so the driver builds and reports the missing engine
 * (GN_DETAIL_ENGINE_ABSENT) instead of pretending to position. */
#include "MnlHost.h"

int MnlHostCreate(const void *Image, size_t ImageSize, const MNL_HOST_CONFIG *Config,
                  const MNL_HOST_LOWER *Lower, const MNL_HOST_OUTPUT *Output, MNL_HOST **Host) {
  (void)Image; (void)ImageSize; (void)Config; (void)Lower; (void)Output;
  if (Host) *Host = NULL;
  return MNL_E_ENGINE;
}
int MnlHostStart(MNL_HOST *Host, uint32_t StartType) { (void)Host; (void)StartType; return MNL_E_INVALID; }
int MnlHostStop(MNL_HOST *Host) { (void)Host; return MNL_E_INVALID; }
int MnlHostInjectTime(MNL_HOST *Host, int64_t UtcMilliseconds, int64_t ReferenceMonotonicMs, uint32_t UncertaintyMs) {
  (void)Host; (void)UtcMilliseconds; (void)ReferenceMonotonicMs; (void)UncertaintyMs; return MNL_E_INVALID;
}
int MnlHostInjectLocation(MNL_HOST *Host, double LatitudeDeg, double LongitudeDeg, double AccuracyM) {
  (void)Host; (void)LatitudeDeg; (void)LongitudeDeg; (void)AccuracyM; return MNL_E_INVALID;
}
int MnlHostDeleteAidingData(MNL_HOST *Host, uint32_t Flags) { (void)Host; (void)Flags; return MNL_E_INVALID; }
void MnlHostGetDiag(const MNL_HOST *Host, MNL_HOST_DIAG *Diag) {
  uint32_t I;
  (void)Host;
  for (I = 0; I < sizeof(*Diag); I++) ((unsigned char *)Diag)[I] = 0;
  Diag->Size = sizeof(*Diag);
  Diag->LastError = MNL_E_ENGINE;
}
int MnlHostDestroy(MNL_HOST *Host) { (void)Host; return MNL_E_INVALID; }
