/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Fills every field of the hub record with a distinct value and prints the
 * record as hex, followed by the expected field values as JSON lines, so
 * build.py can check decode-camera-diag.py against HubDiag.h. */
#include <stdio.h>
#include <string.h>
#include "HubDiag.h"

#define FIELD(F) printf("%s %lld\n", #F, (long long)R.F)

int main(void)
{
    MTK_CAMERA_HUB_DIAG_RECORD R;
    const unsigned char *B = (const unsigned char *)&R;
    uint32_t I, *W = (uint32_t *)&R;
    for (I = 0; I < sizeof(R) / 4; I++)
        W[I] = 0x01000000u * (I & 0x7F) + I * 3u + 1u;
    R.Magic = MTK_CAMERA_HUB_DIAG_MAGIC;
    R.Version = MTK_CAMERA_HUB_DIAG_VERSION;
    R.Size = sizeof(R);
    R.Active = -1;
    R.EventCount = 21;  /* wrapped: oldest entry is 21 % 16 */
    for (I = 0; I < MTK_CAMERA_HUB_DIAG_EVENTS; I++) {
        R.Events[I].Ms = 1000u + I;
        R.Events[I].Kind = (uint8_t)(1 + I % 10);
        R.Events[I].Slot = (uint8_t)(I & 1);
        R.Events[I].Stage = (uint8_t)(I % 13);
        R.Events[I].Detail = (uint8_t)(I + 0x40);
        R.Events[I].Status = 0xC0000000u | I;
        R.Events[I].Value = 0x5000u + I;
    }
    for (I = 0; I < sizeof(R); I++) printf("%02x", B[I]);
    printf("\n");
    FIELD(Sequence); FIELD(Reason); FIELD(Flags); FIELD(MsSinceBoot); FIELD(StageNow);
    FIELD(StageMask); FIELD(FailStage); FIELD(FailStatus); FIELD(Prepares); FIELD(D0Entries);
    FIELD(D0Exits); FIELD(Releases); FIELD(DiagWriteStatus); FIELD(MemoryCount); FIELD(I2cCount);
    FIELD(GpioCount); FIELD(FunctionCount); FIELD(InterruptVector); FIELD(InterruptFlags);
    FIELD(LeaseStatus); FIELD(CacheLine); FIELD(Active); FIELD(HubStage); FIELD(SocStage);
    FIELD(SocFailedValue); FIELD(CamsvStatus); FIELD(Capture); FIELD(Tries); FIELD(Lines);
    FIELD(IsrCalls); FIELD(DpcCalls); FIELD(Sofs); FIELD(Dones); FIELD(Errors); FIELD(Overruns);
    FIELD(Published); FIELD(Discarded); FIELD(Resyncs); FIELD(NoBuffer); FIELD(ArmFailures);
    FIELD(Acquired); FIELD(Starts); FIELD(StartFailures); FIELD(Stops); FIELD(FlashOns);
    FIELD(BufferCount); FIELD(BufferBytes); FIELD(InterfaceRefs); FIELD(Opens); FIELD(Closes);
    FIELD(EventCount);
    for (I = 0; I < 3; I++) {
        const MTK_CAMERA_HUB_DIAG_SLOT *S = I < 2 ? &R.Slots[I] : &R.AuxSlot;
        printf("Slots.%u.Probe %u\nSlots.%u.SensorId %u\nSlots.%u.ProbedId0 %u\nSlots.%u.ProbedId1 %u\n"
               "Slots.%u.Failed %u\nSlots.%u.Size %u\nSlots.%u.Route %u\n",
               I, S->Probe, I, S->SensorId, I, S->ProbedId[0], I,
               S->ProbedId[1], I, S->Failed, I, S->Size, I, S->Route);
    }
    for (I = 0; I < 6; I++) printf("BufferPhysical.%u %u\n", I, R.BufferPhysical[I]);
    return 0;
}
