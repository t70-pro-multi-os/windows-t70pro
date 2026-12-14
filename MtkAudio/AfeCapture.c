// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AfeCapture.h"
#include "AfeGeometry.h"

/* MT6789_RECORD_MEMIF and memif_data[MT6789_MEMIF_VUL12] in the stock
 * AFE. VUL12 has separate address/rate fields and agent bit 31. */
#define VUL_CONTROL 0x0374U
#define VUL_BASE_HIGH 0x0378U
#define VUL_BASE_LOW 0x037cU
#define VUL_CURSOR_HIGH 0x0380U
#define VUL_CURSOR_LOW 0x0384U
#define VUL_END_HIGH 0x0388U
#define VUL_END_LOW 0x038cU
#define AFE_AGENT_ON 0x1b00U
#define VUL_ENABLE (UINT32_C(1) << 31)
#define VUL_RATE_MASK (UINT32_C(0xf) << 24)
#define VUL_QUAD (UINT32_C(1) << 11)
#define VUL_MONO (UINT32_C(1) << 8)
#define VUL_ALIGN (UINT32_C(1) << 4)
#define VUL_WIDTH_MASK UINT32_C(3)
#define VUL_CLEAR_FULL (UINT32_C(1) << 15)
#define VUL_FORMAT_MASK (VUL_RATE_MASK | VUL_QUAD | VUL_MONO | VUL_ALIGN | VUL_WIDTH_MASK)
#define VUL_STEREO_S16_48K (UINT32_C(10) << 24)
#define CAPTURE_FRAME_BYTES 4U

static int CaptureGeometry(const MTK_AFE_CAPTURE_BUFFER *Buffer, MTK_AFE_GEOMETRY *Geometry)
{
    return Buffer && Buffer->DmaBase != 0 && (Buffer->DmaBase & 15U) == 0 &&
        (Buffer->PeriodBytes & 15U) == 0 &&
        MtkAfeBufferGeometry(Buffer->DmaBase, Buffer->BufferBytes,
            Buffer->PeriodBytes, CAPTURE_FRAME_BYTES, Geometry);
}

static MTK_AFE_CAPTURE_RESULT Read(const MTK_AFE_FORMAT_IO *Io, uint32_t Offset, uint32_t *Value)
{
    const int32_t Status = Io->Read32(Io->Context, Offset, Value);
    return (MTK_AFE_CAPTURE_RESULT){
        Status == 0 ? MtkAfeCaptureOk : MtkAfeCaptureTransportError, Offset, Status
    };
}

static MTK_AFE_CAPTURE_RESULT CheckAgent(const MTK_AFE_FORMAT_IO *Io, int Active)
{
    uint32_t Agent = 0;
    MTK_AFE_CAPTURE_RESULT Result = Read(Io, AFE_AGENT_ON, &Agent);
    if (Result.Code == MtkAfeCaptureOk &&
        (Agent == UINT32_MAX || ((Agent & VUL_ENABLE) != 0) != Active))
        Result.Code = MtkAfeCaptureWrongState;
    return Result;
}

MTK_AFE_CAPTURE_RESULT MtkAfeVul12Configure(
    const MTK_AFE_CAPTURE_BUFFER *Buffer, const MTK_AFE_FORMAT_IO *Io)
{
    MTK_AFE_GEOMETRY Geometry;
    if (!Io || !Io->Read32 || !Io->Write32 || !CaptureGeometry(Buffer, &Geometry))
        return (MTK_AFE_CAPTURE_RESULT){MtkAfeCaptureInvalid, 0, 0};

    MTK_AFE_CAPTURE_RESULT Result = CheckAgent(Io, 0);
    if (Result.Code != MtkAfeCaptureOk) return Result;
    uint32_t Control = 0;
    Result = Read(Io, VUL_CONTROL, &Control);
    if (Result.Code != MtkAfeCaptureOk) return Result;
    if (Control == UINT32_MAX)
        return (MTK_AFE_CAPTURE_RESULT){MtkAfeCaptureWrongState, VUL_CONTROL, 0};

    /* The full-buffer clear bit is a command, so never echo it in a format write. */
    Control = (Control & ~(VUL_FORMAT_MASK | VUL_CLEAR_FULL)) | VUL_STEREO_S16_48K;
    const uint32_t Registers[] = {VUL_BASE_LOW, VUL_END_LOW, VUL_BASE_HIGH, VUL_END_HIGH, VUL_CONTROL};
    const uint32_t Values[] = {Geometry.BaseLow, Geometry.EndLow, Geometry.BaseHigh, Geometry.EndHigh, Control};
    for (unsigned Index = 0; Index < sizeof(Registers) / sizeof(Registers[0]); ++Index) {
        const int32_t Status = Io->Write32(Io->Context, Registers[Index], Values[Index]);
        if (Status != 0)
            return (MTK_AFE_CAPTURE_RESULT){MtkAfeCaptureTransportError, Registers[Index], Status};
    }
    for (unsigned Index = 0; Index < sizeof(Registers) / sizeof(Registers[0]); ++Index) {
        uint32_t Actual = 0;
        const uint32_t Mask = Registers[Index] == VUL_CONTROL ? VUL_FORMAT_MASK : UINT32_MAX;
        Result = Read(Io, Registers[Index], &Actual);
        if (Result.Code != MtkAfeCaptureOk) return Result;
        if ((Actual & Mask) != (Values[Index] & Mask))
            return (MTK_AFE_CAPTURE_RESULT){MtkAfeCaptureReadbackFailed, Registers[Index], 0};
    }
    return CheckAgent(Io, 0);
}

MTK_AFE_CAPTURE_RESULT MtkAfeVul12Position(
    const MTK_AFE_CAPTURE_BUFFER *Buffer, const MTK_AFE_FORMAT_IO *Io,
    MTK_AFE_POSITION *Position)
{
    MTK_AFE_GEOMETRY Geometry;
    if (!Position || !Io || !Io->Read32 || !CaptureGeometry(Buffer, &Geometry))
        return (MTK_AFE_CAPTURE_RESULT){MtkAfeCaptureInvalid, 0, 0};

    MTK_AFE_CAPTURE_RESULT Result = CheckAgent(Io, 1);
    if (Result.Code != MtkAfeCaptureOk) return Result;
    for (unsigned Attempt = 0; Attempt < 3; ++Attempt) {
        uint32_t Upper = 0, Lower = 0, Check = 0;
        Result = Read(Io, VUL_CURSOR_HIGH, &Upper);
        if (Result.Code != MtkAfeCaptureOk) return Result;
        Result = Read(Io, VUL_CURSOR_LOW, &Lower);
        if (Result.Code != MtkAfeCaptureOk) return Result;
        Result = Read(Io, VUL_CURSOR_HIGH, &Check);
        if (Result.Code != MtkAfeCaptureOk) return Result;
        if (Upper != Check) continue;
        const uint64_t Address = ((uint64_t)Upper << 32) | Lower;
        if (Address < Buffer->DmaBase || Address > Geometry.EndInclusive)
            return (MTK_AFE_CAPTURE_RESULT){MtkAfeCaptureReadbackFailed, VUL_CURSOR_LOW, 0};
        const uint32_t Offset = (uint32_t)(Address - Buffer->DmaBase) & ~15U;
        *Position = (MTK_AFE_POSITION){Offset, Offset / CAPTURE_FRAME_BYTES};
        return (MTK_AFE_CAPTURE_RESULT){MtkAfeCaptureOk, 0, 0};
    }
    return (MTK_AFE_CAPTURE_RESULT){MtkAfeCaptureCursorUnstable, VUL_CURSOR_HIGH, 0};
}
