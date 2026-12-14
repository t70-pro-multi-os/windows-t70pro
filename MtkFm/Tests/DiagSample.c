// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Prints an MTK_FM_DIAG record as hex for DiagDecodeTest.py. Every field
 * is set by name to 0xA0000000 plus its word offset in the C structure, so
 * the decoder test proves its offsets equal the ones of Diagnostics.h.
 */
#include <stdio.h>
#include <string.h>
#include "Diagnostics.h"

#define SET(F) (D.F = 0xA0000000U + (uint32_t)(offsetof(MTK_FM_DIAG, F) / 4U))

int main(void)
{
    MTK_FM_DIAG D;
    const unsigned char *P = (const unsigned char *)&D;
    size_t I;
    memset(&D, 0, sizeof(D));
    D.Magic = MTK_FM_DIAG_MAGIC; D.Version = MTK_FM_DIAG_VERSION; D.Size = MTK_FM_DIAG_BYTES;
    SET(Writes); SET(TickMs); SET(Attempt); SET(Stage); SET(Status); SET(Detail);
    SET(FailedStage); SET(FailedStatus); SET(FailedDetail);
    SET(State); SET(Functions); SET(InfoFlags); SET(ChipId); SET(AdieId); SET(MaxWrite);
    D.RadioGeneration = ((uint64_t)(0xA0000000U + offsetof(MTK_FM_DIAG, RadioGeneration) / 4U + 1U) << 32) |
                        (0xA0000000U + offsetof(MTK_FM_DIAG, RadioGeneration) / 4U);
    SET(RomVersion); SET(PatchVersion); SET(PatchBytes); SET(CoeffBytes);
    SET(ReceiverId); SET(TopId); SET(ConnHwId); SET(FrequencyKHz);
    for (I = 0; I < 11; I++) D.Clock[I] = 0xA0000000U + (uint32_t)(offsetof(MTK_FM_DIAG, Clock) / 4U + I);
    SET(Flags);
    SET(PowerUps); SET(PowerFailures); SET(PowerDowns); SET(Resets); SET(Opens); SET(Closes);
    SET(LowerFailures); SET(LastLowerFunction); SET(LastLowerStatus); SET(WriteRetries); SET(ReadyWaitMs);
    SET(Tunes); SET(Seeks); SET(Scans); SET(Commands); SET(Timeouts); SET(Malformed); SET(Oversize);
    SET(JunkBytes); SET(LastOpcode); SET(LastCoreStatus); SET(RdsGroups); SET(RdsBadBlocks); SET(EventsDropped);
    for (I = 0; I < sizeof(D); I++) printf("%02x", P[I]);
    printf("\n");
    return 0;
}
