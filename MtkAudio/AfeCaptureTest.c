// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AfeCapture.h"
#include <assert.h>
#include <stdio.h>

typedef struct {
    uint32_t Registers[0x2000 / 4];
    uint32_t Writes[5];
    unsigned WriteCount, ReadCount;
    uint32_t Reject, Ignore;
    unsigned CursorHighReads;
    int CursorMoves;
} MODEL;

static int32_t Read32(void *Context, uint32_t Offset, uint32_t *Value)
{
    MODEL *M = Context;
    assert((Offset & 3U) == 0 && Offset < 0x2000);
    ++M->ReadCount;
    if (Offset == 0x380 && M->CursorMoves) {
        const unsigned Count = M->CursorHighReads++;
        *Value = M->CursorMoves == 1 ? (Count != 0) : (Count & 1U);
    } else {
        *Value = M->Registers[Offset / 4];
    }
    return 0;
}

static int32_t Write32(void *Context, uint32_t Offset, uint32_t Value)
{
    MODEL *M = Context;
    assert(M->WriteCount < 5 &&
           (Offset == 0x374 || Offset == 0x378 || Offset == 0x37c ||
            Offset == 0x388 || Offset == 0x38c));
    M->Writes[M->WriteCount++] = Offset;
    if (M->Reject == Offset) return -14;
    if (M->Ignore != Offset) M->Registers[Offset / 4] = Value;
    return 0;
}

int main(void)
{
    MODEL M = {0};
    const MTK_AFE_FORMAT_IO Io = {&M, Read32, Write32};
    MTK_AFE_CAPTURE_BUFFER Buffer = {UINT64_C(0xffffff00), 1024, 512};
    MTK_AFE_POSITION Position = {99, 99};
    M.Registers[0x374 / 4] = 0xa5808953;
    assert(MtkAfeVul12Configure(&Buffer, &Io).Code == MtkAfeCaptureOk);
    assert(M.WriteCount == 5 && M.Writes[0] == 0x37c && M.Writes[1] == 0x38c &&
           M.Writes[2] == 0x378 && M.Writes[3] == 0x388 && M.Writes[4] == 0x374);
    assert(M.Registers[0x37c / 4] == 0xffffff00 && M.Registers[0x378 / 4] == 0 &&
           M.Registers[0x38c / 4] == 0x2ff && M.Registers[0x388 / 4] == 1);
    assert(M.Registers[0x374 / 4] == 0xaa800040);
    assert(MtkAfeVul12Position(&Buffer, &Io, &Position).Code == MtkAfeCaptureWrongState);
    assert(Position.ByteOffset == 99 && Position.FrameOffset == 99);

    M.Registers[0x1b00 / 4] = UINT32_C(0x80000001);
    assert(MtkAfeVul12Configure(&Buffer, &Io).Code == MtkAfeCaptureWrongState && M.WriteCount == 5);
    M.Registers[0x380 / 4] = 1;
    M.Registers[0x384 / 4] = 0x123;
    assert(MtkAfeVul12Position(&Buffer, &Io, &Position).Code == MtkAfeCaptureOk);
    assert(Position.ByteOffset == 0x220 && Position.FrameOffset == 0x88);
    M.CursorMoves = 1;
    assert(MtkAfeVul12Position(&Buffer, &Io, &Position).Code == MtkAfeCaptureOk &&
           M.CursorHighReads == 4 && Position.ByteOffset == 0x220);
    M.CursorMoves = 2;
    assert(MtkAfeVul12Position(&Buffer, &Io, &Position).Code == MtkAfeCaptureCursorUnstable);
    M.CursorMoves = 0;
    M.Registers[0x384 / 4] = 0x300;
    assert(MtkAfeVul12Position(&Buffer, &Io, &Position).Code == MtkAfeCaptureReadbackFailed);
    assert(Position.ByteOffset == 0x220);

    M.Registers[0x1b00 / 4] = 1;
    M.WriteCount = 0;
    M.Reject = 0x378;
    MTK_AFE_CAPTURE_RESULT Result = MtkAfeVul12Configure(&Buffer, &Io);
    assert(Result.Code == MtkAfeCaptureTransportError && Result.Register == 0x378 &&
           Result.TransportStatus == -14 && M.WriteCount == 3);
    M.WriteCount = 0;
    M.Reject = 0;
    M.Ignore = 0x388;
    M.Registers[0x388 / 4] = 0;
    Result = MtkAfeVul12Configure(&Buffer, &Io);
    assert(Result.Code == MtkAfeCaptureReadbackFailed && Result.Register == 0x388 && M.WriteCount == 5);
    const unsigned Reads = M.ReadCount;
    Buffer.DmaBase = MTK_AFE_DMA_MAX & ~UINT64_C(15);
    assert(MtkAfeVul12Configure(&Buffer, &Io).Code == MtkAfeCaptureInvalid && M.ReadCount == Reads);
    puts("MT6789 VUL12 capture: stopped configuration, split cursor and failures passed");
    return 0;
}
