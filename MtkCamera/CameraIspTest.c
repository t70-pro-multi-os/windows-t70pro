/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CameraIsp.h"
#include "CameraSensor.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned Checks;
#define CHECK(x) do { ++Checks; if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)

static double Srgb(double X)
{
    return X <= 0.0031308 ? 12.92 * X : 1.055 * pow(X, 1.0 / 2.4) - 0.055;
}

/* Scene: linear 10-bit RGB above black for pixel (x, y). */
typedef void (*SCENE)(uint32_t X, uint32_t Y, uint32_t Rgb[3], const void *Context);

static void Flat(uint32_t X, uint32_t Y, uint32_t Rgb[3], const void *Context)
{
    const uint32_t *C = Context;
    (void)X; (void)Y;
    Rgb[0] = C[0]; Rgb[1] = C[1]; Rgb[2] = C[2];
}

static void Ramp(uint32_t X, uint32_t Y, uint32_t Rgb[3], const void *Context)
{
    (void)Context;
    Rgb[0] = (X * 7u + Y) % 900u;
    Rgb[1] = (X * 3u + Y * 5u) % 900u;
    Rgb[2] = (X + Y * 11u) % 900u;
}

static uint32_t BayerChannel(MTK_ISP_BAYER Order, uint32_t X, uint32_t Y)
{
    static const uint8_t Map[4][4] = {{0, 1, 1, 2}, {1, 0, 2, 1}, {1, 2, 0, 1}, {2, 1, 1, 0}};
    return Map[Order][(X & 1u) | ((Y & 1u) << 1)];
}

/* Mosaic and pack. Values are offset by Black; samples clip at 1023. */
static uint8_t *MakeRaw(MTK_ISP_RAW_LAYOUT Layout, MTK_ISP_BAYER Order, uint32_t W, uint32_t H,
    uint32_t Pad, uint32_t Black, SCENE Scene, const void *Context, MTK_ISP_RAW_FRAME *Raw)
{
    uint32_t Stride = MtkIspRawRowBytes(Layout, W) + Pad;
    uint8_t *Data = calloc((size_t)Stride * H + 1u, 1);
    CHECK(Data);
    for (uint32_t Y = 0; Y < H; ++Y) {
        uint8_t *Row = Data + (size_t)Stride * Y;
        for (uint32_t X = 0; X < W; ++X) {
            uint32_t Rgb[3];
            Scene(X, Y, Rgb, Context);
            uint32_t V = Rgb[BayerChannel(Order, X, Y)] + Black;
            if (V > 1023u) V = 1023u;
            if (Layout == MtkIspRawMipi10) {
                Row[(X / 4u) * 5u + (X & 3u)] = (uint8_t)(V >> 2);
                Row[(X / 4u) * 5u + 4u] |= (uint8_t)((V & 3u) << ((X & 3u) * 2u));
            } else if (Layout == MtkIspRawPacked10) {
                uint32_t Bit = X * 10u;
                uint32_t Word = (uint32_t)V << (Bit & 7u);
                Row[Bit >> 3] |= (uint8_t)Word;
                Row[(Bit >> 3) + 1u] |= (uint8_t)(Word >> 8);
                if ((Bit & 7u) > 6u) Row[(Bit >> 3) + 2u] |= (uint8_t)(Word >> 16);
            } else {
                Row[2u * X] = (uint8_t)V;
                Row[2u * X + 1u] = (uint8_t)(V >> 8);
            }
        }
    }
    Raw->Data = Data;
    Raw->Bytes = Stride * H;
    Raw->Width = W;
    Raw->Height = H;
    Raw->Stride = Stride;
    Raw->Layout = Layout;
    Raw->Order = Order;
    Raw->Bias = NULL;
    return Data;
}

static const MTK_ISP_COLOUR Identity = {256, 256, 256, {1024, 0, 0, 0, 1024, 0, 0, 0, 1024}, 256};

static MTK_ISP_GEOMETRY Geometry(uint32_t W, uint32_t H, uint32_t Ow, uint32_t Oh, MTK_ISP_PIXEL_FORMAT F)
{
    MTK_ISP_GEOMETRY G = {0, 0, W, H, Ow, Oh, MtkIspRotationNone, F, 0, 64, 1023};
    return G;
}

typedef struct {
    uint8_t *Buffer;
    MTK_ISP_OUTPUT Out;
    size_t Size;
} FRAME;

#define GUARD 64u

static void Allocate(FRAME *F, MTK_ISP_PIXEL_FORMAT Format, uint32_t W, uint32_t H, uint32_t Pad)
{
    uint32_t P0, P1;
    CHECK(MtkIspOutputBytes(Format, W, H, &P0, &P1) == MtkIspOk);
    uint32_t S0 = (Format == MtkIspNv12 ? W : 2u * W) + Pad;
    uint32_t S1 = W + Pad + (Format == MtkIspNv12 ? 4u : 0u);
    size_t B0 = (size_t)S0 * H, B1 = Format == MtkIspNv12 ? (size_t)S1 * H / 2u : 0;
    F->Size = B0 + B1 + 3u * GUARD;
    F->Buffer = malloc(F->Size);
    CHECK(F->Buffer);
    memset(F->Buffer, 0xA5, F->Size);
    F->Out.Plane0 = F->Buffer + GUARD;
    F->Out.Stride0 = S0;
    F->Out.Bytes0 = (uint32_t)B0;
    F->Out.Plane1 = Format == MtkIspNv12 ? F->Buffer + 2u * GUARD + B0 : NULL;
    F->Out.Stride1 = Format == MtkIspNv12 ? S1 : 0;
    F->Out.Bytes1 = (uint32_t)B1;
}

static void Guards(const FRAME *F)
{
    for (unsigned I = 0; I < GUARD; ++I) {
        CHECK(F->Buffer[I] == 0xA5);
        CHECK(F->Buffer[F->Size - 1u - I] == 0xA5);
    }
    if (F->Out.Plane1)
        for (unsigned I = 0; I < GUARD; ++I) CHECK(F->Out.Plane1[-1 - (int)I] == 0xA5);
}

static uint8_t ExpectLuma(int Bt709, const double Rgb[3])
{
    double R = round(255 * Srgb(Rgb[0])), G = round(255 * Srgb(Rgb[1])), B = round(255 * Srgb(Rgb[2]));
    return (uint8_t)(Bt709 ? 16 + 0.1826 * R + 0.6142 * G + 0.0620 * B + 0.5
                            : 16 + 0.2568 * R + 0.5041 * G + 0.0979 * B + 0.5);
}

static MTK_ISP_SCRATCH Scratch;
static MTK_ISP_PLAN Plan;

typedef struct {
    uint32_t Width, Height, Low, High, Direction;
    uint16_t GainR, GainB;
} FRONT_NEUTRAL_EDGE;

static void FrontNeutralEdge(uint32_t X, uint32_t Y, uint32_t Rgb[3], const void *Context)
{
    const FRONT_NEUTRAL_EDGE *E = Context;
    int High;
    if (E->Direction == 0u) {
        int Edge = (int)(E->Width / 2u) + (int)(Y % 7u) - 3;
        High = (int)X >= Edge;
    } else if (E->Direction == 1u) {
        int Edge = (int)(E->Height / 2u) + (int)(X % 7u) - 3;
        High = (int)Y >= Edge;
    } else {
        int Edge = (int)((E->Width + E->Height) / 2u) + (int)(X % 5u) - 2;
        High = (int)(X + Y) >= Edge;
    }
    uint32_t G = High ? E->High : E->Low;
    Rgb[0] = (G * 256u + E->GainR / 2u) / E->GainR;
    Rgb[1] = G;
    Rgb[2] = (G * 256u + E->GainB / 2u) / E->GainB;
}

static uint8_t FrameLuma(const FRAME *F, MTK_ISP_PIXEL_FORMAT Format, uint32_t X, uint32_t Y)
{
    if (Format == MtkIspNv12) return F->Out.Plane0[(size_t)Y * F->Out.Stride0 + X];
    return F->Out.Plane0[(size_t)Y * F->Out.Stride0 + (X / 2u) * 4u + (X & 1u) * 2u];
}

static uint32_t FrameMaxChromaError(const FRAME *F, MTK_ISP_PIXEL_FORMAT Format, uint32_t W, uint32_t H)
{
    uint32_t Maximum = 0;
    if (Format == MtkIspNv12) {
        for (uint32_t Y = 0; Y < H / 2u; ++Y) {
            const uint8_t *Uv = F->Out.Plane1 + (size_t)Y * F->Out.Stride1;
            for (uint32_t X = 0; X < W; X += 2u) {
                uint32_t Cb = Uv[X], Cr = Uv[X + 1u];
                uint32_t E = (Cb > 128u ? Cb - 128u : 128u - Cb) +
                             (Cr > 128u ? Cr - 128u : 128u - Cr);
                if (E > Maximum) Maximum = E;
            }
        }
    } else {
        for (uint32_t Y = 0; Y < H; ++Y) {
            const uint8_t *Line = F->Out.Plane0 + (size_t)Y * F->Out.Stride0;
            for (uint32_t X = 0; X < W; X += 2u) {
                uint32_t Cb = Line[2u * X + 1u], Cr = Line[2u * X + 3u];
                uint32_t E = (Cb > 128u ? Cb - 128u : 128u - Cb) +
                             (Cr > 128u ? Cr - 128u : 128u - Cr);
                if (E > Maximum) Maximum = E;
            }
        }
    }
    return Maximum;
}

static uint32_t FrameMaxLumaStep(const FRAME *F, MTK_ISP_PIXEL_FORMAT Format, uint32_t W, uint32_t H)
{
    uint32_t Maximum = 0;
    for (uint32_t Y = 0; Y < H; ++Y) {
        for (uint32_t X = 0; X < W; ++X) {
            uint32_t A = FrameLuma(F, Format, X, Y);
            if (X + 1u < W) {
                uint32_t B = FrameLuma(F, Format, X + 1u, Y);
                uint32_t D = A > B ? A - B : B - A;
                if (D > Maximum) Maximum = D;
            }
            if (Y + 1u < H) {
                uint32_t B = FrameLuma(F, Format, X, Y + 1u);
                uint32_t D = A > B ? A - B : B - A;
                if (D > Maximum) Maximum = D;
            }
        }
    }
    return Maximum;
}

static void TestFrontNeutralEdges(void)
{
    const MTK_SENSOR_DESC *Sensor = MtkSensorCandidate(MTK_SENSOR_SLOT_FRONT, 1u);
    CHECK(Sensor && Sensor->Name[0] == 'o' && Sensor->D65GainR && Sensor->D65GainB);
    MTK_ISP_COLOUR Colour = {Sensor->D65GainR, 256u, Sensor->D65GainB, {0}, 256u};
    memcpy(Colour.Ccm, Sensor->Ccm, sizeof(Colour.Ccm));
    static const uint32_t Levels[2][2] = {{12u, 96u}, {360u, 760u}};
    uint32_t Chroma[2][3] = {{0}}, Luma[2][3];
    for (uint32_t F = 0; F < 2u; ++F)
        for (uint32_t R = 0; R < 3u; ++R)
            Luma[F][R] = UINT32_MAX;
    for (uint32_t Format = 0; Format < 2u; ++Format) {
        for (uint32_t Rotation = 0; Rotation < 3u; ++Rotation) {
            for (uint32_t Level = 0; Level < 2u; ++Level) {
                for (uint32_t Direction = 0; Direction < 3u; ++Direction) {
                    FRONT_NEUTRAL_EDGE Edge = {160u, 128u, Levels[Level][0], Levels[Level][1],
                        Direction, Sensor->D65GainR, Sensor->D65GainB};
                    MTK_ISP_RAW_FRAME Raw;
                    uint8_t *Data = MakeRaw(MtkIspRawPacked10, (MTK_ISP_BAYER)Sensor->Bayer,
                        Edge.Width, Edge.Height, 16u, 64u, FrontNeutralEdge, &Edge, &Raw);
                    MTK_ISP_PIXEL_FORMAT PixelFormat = (MTK_ISP_PIXEL_FORMAT)Format;
                    MTK_ISP_ROTATION Turn = (MTK_ISP_ROTATION)Rotation;
                    uint32_t OutW = MtkIspRotationSwapsAxes((MTK_ISP_ROTATION)Turn) ? Edge.Height : Edge.Width;
                    uint32_t OutH = MtkIspRotationSwapsAxes((MTK_ISP_ROTATION)Turn) ? Edge.Width : Edge.Height;
                    MTK_ISP_GEOMETRY G = Geometry(Edge.Width, Edge.Height, OutW, OutH, PixelFormat);
                    G.Rotation = Turn;
                    G.Bt709 = 1u;
                    CHECK(MtkIspPlan(&Plan, &G, &Colour, Edge.Width, Edge.Height) == MtkIspOk);
                    FRAME F;
                    Allocate(&F, PixelFormat, OutW, OutH, 8u);
                    CHECK(MtkIspConvert(&Plan, &Raw, &F.Out, 0, OutH, &Scratch) == MtkIspOk);
                    uint32_t C = FrameMaxChromaError(&F, PixelFormat, OutW, OutH);
                    uint32_t Y = FrameMaxLumaStep(&F, PixelFormat, OutW, OutH);
                    CHECK(Y >= 48u);
                    if (Direction < 2u) CHECK(C <= 4u);
                    CHECK(C <= (Format == MtkIspNv12 ? 40u : 64u));
                    if (C > Chroma[Format][Rotation]) Chroma[Format][Rotation] = C;
                    if (Y < Luma[Format][Rotation]) Luma[Format][Rotation] = Y;
                    Guards(&F);
                    free(F.Buffer);
                    free(Data);
                }
            }
        }
    }
    for (uint32_t Format = 0; Format < 2u; ++Format)
        for (uint32_t Rotation = 0; Rotation < 3u; ++Rotation)
            printf("front neutral edge fmt=%u rot=%u chroma=%u luma-step=%u\n",
                Format, Rotation, Chroma[Format][Rotation], Luma[Format][Rotation]);
}

static void FlatFieldAllLayouts(void)
{
    const uint32_t Colour[3] = {300, 500, 200};
    for (int Binned = 0; Binned < 2; ++Binned) {
        for (unsigned Layout = 0; Layout < 3; ++Layout) {
            for (unsigned Order = 0; Order < 4; ++Order) {
                MTK_ISP_RAW_FRAME Raw;
                uint32_t W = 64, H = 48, Ow = Binned ? 32 : 48, Oh = Binned ? 24 : 36;
                uint8_t *Data = MakeRaw(Layout, Order, W, H, 3, 64, Flat, Colour, &Raw);
                MTK_ISP_GEOMETRY G = Geometry(W, H, Ow, Oh, MtkIspNv12);
                CHECK(MtkIspPlan(&Plan, &G, &Identity, W, H) == MtkIspOk);
                CHECK(Plan.Binned == (uint32_t)Binned);
                FRAME F;
                Allocate(&F, MtkIspNv12, Ow, Oh, 5);
                CHECK(MtkIspConvert(&Plan, &Raw, &F.Out, 0, Oh, &Scratch) == MtkIspOk);
                Guards(&F);
                double Lin[3] = {300.0 / 959, 500.0 / 959, 200.0 / 959};
                uint8_t Y = ExpectLuma(0, Lin);
                for (uint32_t Row = 0; Row < Oh; ++Row)
                    for (uint32_t X = 0; X < Ow; ++X) {
                        int D = (int)F.Out.Plane0[Row * F.Out.Stride0 + X] - Y;
                        CHECK(D >= -2 && D <= 2);
                    }
                uint8_t Cb = F.Out.Plane1[0], Cr = F.Out.Plane1[1];
                CHECK(Cb < 128 && Cr < 128); /* green-dominant patch */
                for (uint32_t Row = 0; Row < Oh / 2u; ++Row)
                    for (uint32_t X = 0; X < Ow; X += 2)
                        CHECK(F.Out.Plane1[Row * F.Out.Stride1 + X] == Cb &&
                              F.Out.Plane1[Row * F.Out.Stride1 + X + 1] == Cr);
                free(F.Buffer);
                free(Data);
            }
        }
    }
}

static void LayoutInvariance(void)
{
    /* The same mosaic in every packing gives identical output bytes. */
    for (int Binned = 0; Binned < 2; ++Binned) {
        uint8_t *First = NULL;
        size_t Bytes = 0;
        for (unsigned Layout = 0; Layout < 3; ++Layout) {
            MTK_ISP_RAW_FRAME Raw;
            uint32_t W = 132, H = 100, Ow = Binned ? 64 : 120, Oh = Binned ? 48 : 90;
            uint8_t *Data = MakeRaw(Layout, MtkIspBayerGrbg, W, H, Layout * 7u, 64, Ramp, NULL, &Raw);
            MTK_ISP_GEOMETRY G = Geometry(W, H, Ow, Oh, MtkIspYuy2);
            G.CropX = 2; G.CropY = 4; G.CropWidth = 128; G.CropHeight = 96;
            CHECK(MtkIspPlan(&Plan, &G, &Identity, W, H) == MtkIspOk);
            FRAME F;
            Allocate(&F, MtkIspYuy2, Ow, Oh, 0);
            CHECK(MtkIspConvert(&Plan, &Raw, &F.Out, 0, Oh, &Scratch) == MtkIspOk);
            Guards(&F);
            if (!First) {
                Bytes = F.Out.Bytes0;
                First = malloc(Bytes);
                memcpy(First, F.Out.Plane0, Bytes);
            } else {
                CHECK(memcmp(First, F.Out.Plane0, Bytes) == 0);
            }
            free(F.Buffer);
            free(Data);
        }
        free(First);
    }
}

static void BandsMatchWholeFrame(void)
{
    MTK_ISP_RAW_FRAME Raw;
    uint8_t *Data = MakeRaw(MtkIspRawPacked10, MtkIspBayerBggr, 200, 150, 9, 64, Ramp, NULL, &Raw);
    for (int Binned = 0; Binned < 2; ++Binned) {
        uint32_t Ow = Binned ? 96 : 160, Oh = Binned ? 72 : 120;
        MTK_ISP_GEOMETRY G = Geometry(200, 150, Ow, Oh, MtkIspNv12);
        G.Bt709 = 1;
        CHECK(MtkIspPlan(&Plan, &G, &Identity, 200, 150) == MtkIspOk);
        FRAME A, B;
        Allocate(&A, MtkIspNv12, Ow, Oh, 0);
        Allocate(&B, MtkIspNv12, Ow, Oh, 0);
        CHECK(MtkIspConvert(&Plan, &Raw, &A.Out, 0, Oh, &Scratch) == MtkIspOk);
        /* Bands out of order, including an empty band. */
        CHECK(MtkIspConvert(&Plan, &Raw, &B.Out, Oh / 2u, Oh - Oh / 2u, &Scratch) == MtkIspOk);
        CHECK(MtkIspConvert(&Plan, &Raw, &B.Out, 0, 0, &Scratch) == MtkIspOk);
        CHECK(MtkIspConvert(&Plan, &Raw, &B.Out, 0, Oh / 2u, &Scratch) == MtkIspOk);
        CHECK(memcmp(A.Buffer, B.Buffer, A.Size) == 0);
        Guards(&A);
        free(A.Buffer);
        free(B.Buffer);
    }
    free(Data);
}

static void CheckPadding(const FRAME *F, MTK_ISP_PIXEL_FORMAT Format, uint32_t W, uint32_t H)
{
    uint32_t RowBytes = Format == MtkIspNv12 ? W : 2u * W;
    for (uint32_t Y = 0; Y < H; ++Y)
        for (uint32_t X = RowBytes; X < F->Out.Stride0; ++X)
            CHECK(F->Out.Plane0[(size_t)Y * F->Out.Stride0 + X] == 0xA5);
    if (Format == MtkIspNv12)
        for (uint32_t Y = 0; Y < H / 2u; ++Y)
            for (uint32_t X = W; X < F->Out.Stride1; ++X)
                CHECK(F->Out.Plane1[(size_t)Y * F->Out.Stride1 + X] == 0xA5);
}

typedef struct {
    SCENE Scene;
    const void *Context;
    uint32_t Width, Height;
    MTK_ISP_ROTATION Rotation;
} TRANSFORMED_SCENE;

static void Transformed(uint32_t X, uint32_t Y, uint32_t Rgb[3], const void *Context)
{
    const TRANSFORMED_SCENE *T = Context;
    uint32_t SourceX, SourceY;
    if (T->Rotation == MtkIspRotationClockwise90) {
        SourceX = Y;
        SourceY = T->Height - 1u - X;
    } else if (T->Rotation == MtkIspRotationCounterClockwise90) {
        SourceX = T->Width - 1u - Y;
        SourceY = X;
    } else {
        SourceX = T->Width - 1u - X;
        SourceY = T->Height - 1u - Y;
    }
    T->Scene(SourceX, SourceY, Rgb, T->Context);
}

static uint32_t BayerColour(MTK_ISP_BAYER Order, uint32_t X, uint32_t Y)
{
    static const uint8_t Map[4][4] = {
        {0, 1, 1, 2}, {1, 0, 2, 1}, {1, 2, 0, 1}, {2, 1, 1, 0}
    };
    return Map[Order][(X & 1u) | ((Y & 1u) << 1)];
}

static MTK_ISP_BAYER TransformedBayer(MTK_ISP_BAYER Order, uint32_t W, uint32_t H,
    MTK_ISP_ROTATION Rotation)
{
    for (uint32_t Candidate = 0; Candidate < 4u; ++Candidate) {
        int Match = 1;
        for (uint32_t Y = 0; Y < 2u && Match; ++Y) {
            for (uint32_t X = 0; X < 2u; ++X) {
                uint32_t SourceX = Rotation == MtkIspRotationClockwise90 ? Y :
                    W - 1u - (Rotation == MtkIspRotation180 ? X : Y);
                uint32_t SourceY = Rotation == MtkIspRotationCounterClockwise90 ? X :
                    H - 1u - (Rotation == MtkIspRotation180 ? Y : X);
                if (BayerColour((MTK_ISP_BAYER)Candidate, X, Y) != BayerColour(Order, SourceX, SourceY)) {
                    Match = 0;
                    break;
                }
            }
        }
        if (Match) return (MTK_ISP_BAYER)Candidate;
    }
    CHECK(0);
    return MtkIspBayerRggb;
}

static void RotatedOutputMatchesDirectRender(void)
{
    const MTK_ISP_BAYER Order = MtkIspBayerRggb;
    MTK_ISP_RAW_FRAME Raw, TurnedRaw;
    uint8_t *Data = MakeRaw(MtkIspRawMipi10, Order, 64, 48, 7, 64, Ramp, NULL, &Raw);
    for (uint32_t Rotation = MtkIspRotationClockwise90;
         Rotation <= MtkIspRotation180; ++Rotation) {
        TRANSFORMED_SCENE View = {Ramp, NULL, Raw.Width, Raw.Height, (MTK_ISP_ROTATION)Rotation};
        int Swap = MtkIspRotationSwapsAxes(View.Rotation);
        uint8_t *TurnedData = MakeRaw(MtkIspRawMipi10,
            TransformedBayer(Order, Raw.Width, Raw.Height, View.Rotation),
            Swap ? Raw.Height : Raw.Width, Swap ? Raw.Width : Raw.Height, 11, 64,
            Transformed, &View, &TurnedRaw);
        for (uint32_t Binned = 0; Binned < 2u; ++Binned) {
            uint32_t RenderWidth = Binned ? 8u : 64u;
            uint32_t RenderHeight = Binned ? 6u : 48u;
            uint32_t W = Swap ? RenderHeight : RenderWidth, H = Swap ? RenderWidth : RenderHeight;
            for (uint32_t Format = MtkIspNv12; Format <= MtkIspYuy2; ++Format) {
                MTK_ISP_GEOMETRY Rotated = Geometry(Raw.Width, Raw.Height, W, H,
                    (MTK_ISP_PIXEL_FORMAT)Format);
                Rotated.Rotation = (MTK_ISP_ROTATION)Rotation;
                MTK_ISP_GEOMETRY Direct = Geometry(TurnedRaw.Width, TurnedRaw.Height, W, H,
                    (MTK_ISP_PIXEL_FORMAT)Format);
                Rotated.Bt709 = Direct.Bt709 = 1;
                CHECK(MtkIspPlan(&Plan, &Rotated, &Identity, Raw.Width, Raw.Height) == MtkIspOk);
                MTK_ISP_PLAN DirectPlan;
                CHECK(MtkIspPlan(&DirectPlan, &Direct, &Identity, TurnedRaw.Width, TurnedRaw.Height) == MtkIspOk);
                CHECK(Plan.Binned == Binned && DirectPlan.Binned == Binned);
                FRAME A, B;
                Allocate(&A, (MTK_ISP_PIXEL_FORMAT)Format, W, H, 7);
                Allocate(&B, (MTK_ISP_PIXEL_FORMAT)Format, W, H, 7);
                CHECK(MtkIspConvert(&Plan, &Raw, &A.Out, 0, H, &Scratch) == MtkIspOk);
                CHECK(MtkIspConvert(&DirectPlan, &TurnedRaw, &B.Out, 0, H, &Scratch) == MtkIspOk);
                uint32_t Low = 255u, High = 0u;
                uint32_t BytesPerPixelRow = Format == MtkIspNv12 ? W : 2u * W;
                for (uint32_t Y = 0; Y < H; ++Y) {
                    if (Format == MtkIspNv12) {
                        for (uint32_t X = 0; X < W; ++X)
                            CHECK(A.Out.Plane0[(size_t)Y * A.Out.Stride0 + X] ==
                                  B.Out.Plane0[(size_t)Y * B.Out.Stride0 + X]);
                        if (Y < H / 2u)
                            for (uint32_t X = 0; X < W; ++X) {
                                uint8_t Actual = A.Out.Plane1[(size_t)Y * A.Out.Stride1 + X];
                                uint8_t Expected = B.Out.Plane1[(size_t)Y * B.Out.Stride1 + X];
                                CHECK(Actual == Expected);
                            }
                    } else {
                        for (uint32_t X = 0; X < W; ++X) {
                            size_t Offset = (size_t)Y * A.Out.Stride0 + 2u * X;
                            CHECK(A.Out.Plane0[Offset] == B.Out.Plane0[(size_t)Y * B.Out.Stride0 + 2u * X]);
                            CHECK(A.Out.Plane0[Offset + 1u] ==
                                  B.Out.Plane0[(size_t)Y * B.Out.Stride0 + 2u * X + 1u]);
                            uint32_t Luma = A.Out.Plane0[Offset];
                            if (Luma < Low) Low = Luma;
                            if (Luma > High) High = Luma;
                        }
                    }
                }
                if (Format == MtkIspNv12) {
                    for (uint32_t Y = 0; Y < H; ++Y)
                        for (uint32_t X = 0; X < W; ++X) {
                            uint32_t Luma = A.Out.Plane0[(size_t)Y * A.Out.Stride0 + X];
                            if (Luma < Low) Low = Luma;
                            if (Luma > High) High = Luma;
                        }
                }
                CHECK(High > Low + 8u);
                CheckPadding(&A, (MTK_ISP_PIXEL_FORMAT)Format, W, H);
                CheckPadding(&B, (MTK_ISP_PIXEL_FORMAT)Format, W, H);
                Guards(&A);
                Guards(&B);

                MTK_ISP_OUTPUT Bad = A.Out;
                size_t Needed0 = (size_t)Bad.Stride0 * (H - 1u) + BytesPerPixelRow;
                memset(A.Buffer, 0xA5, A.Size);
                Bad.Bytes0 = (uint32_t)(Needed0 - 1u);
                CHECK(MtkIspConvert(&Plan, &Raw, &Bad, 0, H, &Scratch) == MtkIspInvalid);
                for (size_t I = 0; I < A.Size; ++I) CHECK(A.Buffer[I] == 0xA5);
                if (Format == MtkIspNv12) {
                    Bad = A.Out;
                    Bad.Bytes1 = (uint32_t)((size_t)Bad.Stride1 * (H / 2u - 1u) + W - 1u);
                    CHECK(MtkIspConvert(&Plan, &Raw, &Bad, 0, H, &Scratch) == MtkIspInvalid);
                    for (size_t I = 0; I < A.Size; ++I) CHECK(A.Buffer[I] == 0xA5);
                }
                free(A.Buffer);
                free(B.Buffer);
            }
        }
        free(TurnedData);
    }
    free(Data);
}

static void RejectsBadRequests(void)
{
    MTK_ISP_RAW_FRAME Raw;
    const uint32_t Grey[3] = {400, 400, 400};
    uint8_t *Data = MakeRaw(MtkIspRawMipi10, MtkIspBayerRggb, 64, 48, 0, 64, Flat, Grey, &Raw);
    MTK_ISP_GEOMETRY G = Geometry(64, 48, 32, 24, MtkIspNv12);
    MTK_ISP_GEOMETRY Bad = G;
    Bad.OutputWidth = 31; CHECK(MtkIspPlan(&Plan, &Bad, &Identity, 64, 48) == MtkIspInvalid);
    Bad = G; Bad.CropX = 1; CHECK(MtkIspPlan(&Plan, &Bad, &Identity, 64, 48) == MtkIspInvalid);
    Bad = G; Bad.CropWidth = 66; CHECK(MtkIspPlan(&Plan, &Bad, &Identity, 64, 48) == MtkIspInvalid);
    Bad = G; Bad.BlackLevel = 1000; CHECK(MtkIspPlan(&Plan, &Bad, &Identity, 64, 48) == MtkIspInvalid);
    Bad = G; Bad.Format = 7; CHECK(MtkIspPlan(&Plan, &Bad, &Identity, 64, 48) == MtkIspInvalid);
    Bad = G; Bad.OutputWidth = MTK_ISP_MAX_OUTPUT_WIDTH + 2u;
    CHECK(MtkIspPlan(&Plan, &Bad, &Identity, 64, 48) == MtkIspInvalid);
    CHECK(MtkIspPlan(&Plan, &G, &Identity, MTK_ISP_MAX_SOURCE_WIDTH + 2u, 48) == MtkIspInvalid);
    MTK_ISP_COLOUR C = Identity;
    C.GainR = 0; CHECK(MtkIspPlan(&Plan, &G, &C, 64, 48) == MtkIspInvalid);
    C = Identity; C.Ccm[4] = 5000; CHECK(MtkIspPlan(&Plan, &G, &C, 64, 48) == MtkIspInvalid);
    CHECK(MtkIspPlan(&Plan, &G, &Identity, 64, 48) == MtkIspOk);
    /* A failed colour change keeps the previous matrix. */
    int32_t Before[9];
    memcpy(Before, Plan.Matrix, sizeof Before);
    C = Identity; C.DigitalGain = 0;
    CHECK(MtkIspSetColour(&Plan, &C) == MtkIspInvalid);
    CHECK(memcmp(Before, Plan.Matrix, sizeof Before) == 0);
    C = Identity;
    C.GainR = 800;
    C.Ccm[8] = -5000;
    CHECK(MtkIspSetColour(&Plan, &C) == MtkIspInvalid);
    CHECK(Plan.Balance[0] == 256 && Plan.Balance[1] == 256 && Plan.Balance[2] == 256);
    CHECK(memcmp(Before, Plan.Matrix, sizeof Before) == 0);

    FRAME F;
    Allocate(&F, MtkIspNv12, 32, 24, 0);
    MTK_ISP_RAW_FRAME R = Raw;
    R.Bytes = Raw.Bytes - 1u; CHECK(MtkIspConvert(&Plan, &R, &F.Out, 0, 24, &Scratch) == MtkIspInvalid);
    R = Raw; R.Stride = 79; CHECK(MtkIspConvert(&Plan, &R, &F.Out, 0, 24, &Scratch) == MtkIspInvalid);
    R = Raw; R.Width = 62; CHECK(MtkIspConvert(&Plan, &R, &F.Out, 0, 24, &Scratch) == MtkIspInvalid);
    R = Raw; R.Data = NULL; CHECK(MtkIspConvert(&Plan, &R, &F.Out, 0, 24, &Scratch) == MtkIspInvalid);
    MTK_ISP_OUTPUT O = F.Out;
    O.Bytes1 = O.Stride1 * (24u / 2u - 1u) + 32u - 1u;
    CHECK(MtkIspConvert(&Plan, &Raw, &O, 0, 24, &Scratch) == MtkIspInvalid);
    O = F.Out; O.Stride0 = 31; CHECK(MtkIspConvert(&Plan, &Raw, &O, 0, 24, &Scratch) == MtkIspInvalid);
    O = F.Out; O.Plane1 = NULL; CHECK(MtkIspConvert(&Plan, &Raw, &O, 0, 24, &Scratch) == MtkIspInvalid);
    CHECK(MtkIspConvert(&Plan, &Raw, &F.Out, 1, 2, &Scratch) == MtkIspInvalid);
    CHECK(MtkIspConvert(&Plan, &Raw, &F.Out, 22, 4, &Scratch) == MtkIspInvalid);
    /* No byte written by any rejected call. */
    for (size_t I = 0; I < F.Size; ++I) CHECK(F.Buffer[I] == 0xA5);
    CHECK(MtkIspConvert(&Plan, &Raw, &F.Out, 0, 24, &Scratch) == MtkIspOk);
    Guards(&F);
    free(F.Buffer);
    free(Data);
    uint32_t A, B;
    CHECK(MtkIspOutputBytes(MtkIspNv12, 640, 480, &A, &B) == MtkIspOk && A == 307200 && B == 153600);
    CHECK(MtkIspOutputBytes(MtkIspYuy2, 640, 480, &A, &B) == MtkIspOk && A == 614400 && B == 0);
    CHECK(MtkIspOutputBytes(MtkIspNv12, 641, 480, &A, &B) == MtkIspInvalid);
    CHECK(MtkIspRawRowBytes(MtkIspRawMipi10, 4208) == 5260);
    CHECK(MtkIspRawRowBytes(MtkIspRawPacked10, 4208) == 5260);
    CHECK(MtkIspRawRowBytes(MtkIspRawMipi10, 6) == 10);
    CHECK(MtkIspRawRowBytes(MtkIspRawPacked10, 6) == 8);
    CHECK(MtkIspRawRowBytes(MtkIspRaw16, 6) == 12);
    CHECK(MtkIspRawRowBytes(MtkIspRaw16, 0) == 0);
}

static void GammaWithinOneLevel(void)
{
    MTK_ISP_GEOMETRY G = Geometry(64, 48, 32, 24, MtkIspNv12);
    CHECK(MtkIspPlan(&Plan, &G, &Identity, 64, 48) == MtkIspOk);
    for (unsigned X = 0; X <= MTK_ISP_LINEAR_MAX; ++X) {
        double Want = 255 * Srgb(X / 4095.0);
        CHECK(fabs(Plan.Gamma[X] - Want) <= 1.0);
        if (X) CHECK(Plan.Gamma[X] >= Plan.Gamma[X - 1u]);
    }
    CHECK(Plan.Gamma[0] == 0 && Plan.Gamma[MTK_ISP_LINEAR_MAX] == 255);
}

static void WhiteMapsToWhite(void)
{
    /* Sensor white with identity colour reaches 235 luma and neutral chroma. */
    const uint32_t White[3] = {959, 959, 959};
    MTK_ISP_RAW_FRAME Raw;
    uint8_t *Data = MakeRaw(MtkIspRawMipi10, MtkIspBayerRggb, 32, 32, 0, 64, Flat, White, &Raw);
    MTK_ISP_GEOMETRY G = Geometry(32, 32, 16, 16, MtkIspNv12);
    CHECK(MtkIspPlan(&Plan, &G, &Identity, 32, 32) == MtkIspOk);
    FRAME F;
    Allocate(&F, MtkIspNv12, 16, 16, 0);
    CHECK(MtkIspConvert(&Plan, &Raw, &F.Out, 0, 16, &Scratch) == MtkIspOk);
    CHECK(F.Out.Plane0[0] == 235 && F.Out.Plane1[0] == 128 && F.Out.Plane1[1] == 128);
    /* Black stays at 16. */
    const uint32_t Dark[3] = {0, 0, 0};
    free(Data);
    Data = MakeRaw(MtkIspRawMipi10, MtkIspBayerRggb, 32, 32, 0, 40, Flat, Dark, &Raw);
    CHECK(MtkIspConvert(&Plan, &Raw, &F.Out, 0, 16, &Scratch) == MtkIspOk);
    CHECK(F.Out.Plane0[5] == 16 && F.Out.Plane1[2] == 128 && F.Out.Plane1[3] == 128);
    free(F.Buffer);
    free(Data);
}

/* A neutral emitter saturates all channels at high exposure. Green
 * clips first on the fitted sensors. Above that point, extra red/blue
 * must not drive the green row of the CCM back down. */
static void SensorHighlights(void)
{
    for (unsigned Slot = 0; Slot < 2; ++Slot) {
        const MTK_SENSOR_DESC *Sensor = MtkSensorCandidate(Slot, 1);
        CHECK(Sensor && Sensor->Id == (Slot ? OV08D10_SENSOR_ID : OV13855_SENSOR_ID));
        MTK_ISP_COLOUR Colour = Identity;
        memcpy(Colour.Ccm, Sensor->Ccm, sizeof(Colour.Ccm));
        for (int Binned = 0; Binned < 2; ++Binned) {
            for (int Format = 0; Format < 2; ++Format) {
                for (int Hd = 0; Hd < 2; ++Hd) {
                    unsigned Side = Binned ? 16 : 32;
                    MTK_ISP_GEOMETRY G = Geometry(32, 32, Side, Side, (MTK_ISP_PIXEL_FORMAT)Format);
                    G.Bt709 = (uint8_t)Hd;
                    CHECK(MtkIspPlan(&Plan, &G, &Colour, 32, 32) == MtkIspOk);
                    FRAME F;
                    Allocate(&F, G.Format, Side, Side, 6);
                    const uint16_t Gains[][2] = {
                        {Sensor->D65GainR, Sensor->D65GainB}, {512, 400}, {512, 512},
                        {192, 640}, {1024, 1024}
                    };
                    for (unsigned I = 0; I < sizeof(Gains) / sizeof(Gains[0]); ++I) {
                        Colour.GainR = Gains[I][0];
                        Colour.GainB = Gains[I][1];
                        CHECK(MtkIspSetColour(&Plan, &Colour) == MtkIspOk);
                        const uint32_t White[3] = {959, 959, 959};
                        const uint32_t Magenta[3] = {959, 0, 959};
                        for (int Pink = 0; Pink <= 1; ++Pink) {
                            MTK_ISP_RAW_FRAME Raw;
                            uint8_t *Data = MakeRaw(MtkIspRawPacked10, MtkIspBayerBggr, 32, 32, 3,
                                                    64, Flat, Pink ? Magenta : White, &Raw);
                            CHECK(MtkIspConvert(&Plan, &Raw, &F.Out, 0, Side, &Scratch) == MtkIspOk);
                            int Y = F.Out.Plane0[0];
                            int U = Format == MtkIspNv12 ? F.Out.Plane1[0] : F.Out.Plane0[1];
                            int V = Format == MtkIspNv12 ? F.Out.Plane1[1] : F.Out.Plane0[3];
                            if (!Pink && (Y != 235 || U != 128 || V != 128))
                                fprintf(stderr, "%s WB %u/256/%u, clipped white gave YUV=%d/%d/%d\n",
                                        Sensor->Name, Colour.GainR, Colour.GainB, Y, U, V);
                            if (Pink) CHECK(U > 165 && V > 178 && Y < 146);
                            else CHECK(Y == 235 && U == 128 && V == 128);
                            Guards(&F);
                            free(Data);
                        }
                    }
                    free(F.Buffer);
                }
            }
        }
    }
}

/* A neutral lamp through increasing exposure. The red and blue raw
 * samples are lower than green before white balance. At high exposure
 * each channel hits the physical white point at a different time. */
static void ExposureSweep(void)
{
    const uint32_t Flux[] = {24, 128, 380, 600, 764, 880, 933, 950, 958, 959,
                             960, 1008, 1140, 1330, 1490, 1750, 1850, 2048, 2400, 3900};
    for (unsigned Slot = 0; Slot < 2; ++Slot) {
        const MTK_SENSOR_DESC *D = MtkSensorCandidate(Slot, 1);
        MTK_ISP_COLOUR C = Identity;
        C.GainR = D->D65GainR;
        C.GainB = D->D65GainB;
        memcpy(C.Ccm, D->Ccm, sizeof(C.Ccm));
        for (unsigned Binned = 0; Binned < 2; ++Binned) {
            unsigned N = Binned ? 16 : 32;
            MTK_ISP_GEOMETRY G = Geometry(32, 32, N, N, MtkIspNv12);
            G.Bt709 = 1;
            CHECK(MtkIspPlan(&Plan, &G, &C, 32, 32) == MtkIspOk);
            FRAME F;
            Allocate(&F, G.Format, N, N, 5);
            int LastY = 0;
            for (unsigned I = 0; I < sizeof(Flux)/sizeof(Flux[0]); ++I) {
                uint32_t V = Flux[I];
                const uint32_t Grey[3] = {(V*256u + C.GainR/2u)/C.GainR, V,
                                          (V*256u + C.GainB/2u)/C.GainB};
                MTK_ISP_RAW_FRAME Raw;
                uint8_t *Data = MakeRaw(MtkIspRawPacked10, MtkIspBayerBggr, 32, 32, 5, 64,
                                        Flat, Grey, &Raw);
                CHECK(MtkIspConvert(&Plan, &Raw, &F.Out, 0, N, &Scratch) == MtkIspOk);
                int Y = F.Out.Plane0[0];
                CHECK(Y + 1 >= LastY);
                CHECK(abs(Y - (int)round(16.0 + 219.0 * Srgb(V < 959 ? V/959.0 : 1))) <= 2);
                CHECK(abs(F.Out.Plane1[0] - 128) <= 3 && abs(F.Out.Plane1[1] - 128) <= 3);
                if (V >= 960) CHECK(Y == 235 && F.Out.Plane1[0] == 128 && F.Out.Plane1[1] == 128);
                LastY = Y;
                free(Data);
            }
            Guards(&F);
            free(F.Buffer);
        }
    }
}

static void StatisticsAndAwb(void)
{
    /* A grey scene under warm light: raw R 1.1x and B 0.4x of G. */
    const uint32_t Cast[3] = {330, 300, 120};
    MTK_ISP_RAW_FRAME Raw;
    uint8_t *Data = MakeRaw(MtkIspRawPacked10, MtkIspBayerGbrg, 256, 192, 4, 64, Flat, Cast, &Raw);
    MTK_ISP_GEOMETRY G = Geometry(256, 192, 128, 96, MtkIspNv12);
    CHECK(MtkIspPlan(&Plan, &G, &Identity, 256, 192) == MtkIspOk);
    MTK_ISP_STATS S;
    CHECK(MtkIspStatistics(&Plan, &Raw, 1024, &S) == MtkIspOk);
    CHECK(S.Sampled >= 900 && S.Sampled <= 1400 && S.Counted == S.Sampled && !S.Clipped);
    CHECK(S.SumR == 330ull * S.Counted && S.SumG == 600ull * S.Counted && S.SumB == 120ull * S.Counted);
    CHECK(S.Weight > S.Sampled && S.Weight < 2u * S.Sampled);
    CHECK(S.WeightedLuma / S.Weight == (330 + 600 + 120) / 4);
    MTK_ISP_AWB Awb;
    MtkIspAwbInitialize(&Awb, 256, 256);
    for (int I = 0; I < 40; ++I) MtkIspAwbUpdate(&Awb, &S);
    CHECK(Awb.Converged);
    CHECK(abs((int)Awb.GainR - 233) <= 4 && abs((int)Awb.GainB - 640) <= 4);
    /* The balanced frame is neutral. */
    MTK_ISP_COLOUR C = Identity;
    C.GainR = Awb.GainR; C.GainB = Awb.GainB;
    CHECK(MtkIspSetColour(&Plan, &C) == MtkIspOk);
    FRAME F;
    Allocate(&F, MtkIspNv12, 128, 96, 0);
    CHECK(MtkIspConvert(&Plan, &Raw, &F.Out, 0, 96, &Scratch) == MtkIspOk);
    CHECK(abs(F.Out.Plane1[0] - 128) <= 2 && abs(F.Out.Plane1[1] - 128) <= 2);
    free(F.Buffer);
    /* Mostly clipped or dark scenes leave the gains alone. */
    const uint32_t Hot[3] = {1000, 1000, 1000};
    free(Data);
    Data = MakeRaw(MtkIspRawPacked10, MtkIspBayerGbrg, 256, 192, 4, 64, Flat, Hot, &Raw);
    CHECK(MtkIspStatistics(&Plan, &Raw, 1024, &S) == MtkIspOk);
    CHECK(S.Clipped == S.Sampled && !S.Counted);
    MTK_ISP_AWB Before = Awb;
    MtkIspAwbUpdate(&Awb, &S);
    CHECK(Awb.GainR == Before.GainR && Awb.GainB == Before.GainB);
    CHECK(S.Histogram[MTK_ISP_HISTOGRAM_BINS - 1u] == S.Sampled);
    free(Data);
    /* Clamp at the gain limits. */
    MtkIspAwbInitialize(&Awb, 50, 5000);
    CHECK(Awb.GainR == 192 && Awb.GainB == 1024);
    CHECK(MtkIspStatistics(&Plan, &Raw, 0, &S) == MtkIspInvalid);
}

typedef struct { uint32_t Shift; int32_t Ramp; } PERIODIC_SCENE;

static const int8_t PeriodicPattern[MTK_ISP_ROW_PERIOD] = {
    10, 10, 8, 6, 3, 0, -3, -6, -8, -10,
    -10, -10, -8, -6, -3, 0, 3, 6, 8, 10
};

static void PeriodicRows(uint32_t X, uint32_t Y, uint32_t Rgb[3], const void *Context)
{
    const PERIODIC_SCENE *Scene = Context;
    uint32_t Phase = (Y + MTK_ISP_ROW_PERIOD - Scene->Shift) % MTK_ISP_ROW_PERIOD;
    (void)X;
    Rgb[0] = Rgb[1] = Rgb[2] = (uint32_t)(200 + PeriodicPattern[Phase] + Scene->Ramp * (int32_t)Y);
}

static void PeriodicDiagnostic(void)
{
    const uint32_t RawWidth = 64, RawHeight = 80, OutputWidth = 60, OutputHeight = 40;
    MTK_ISP_RAW_FRAME Raw;
    PERIODIC_SCENE Scene = {0, 1};
    uint8_t *RawData = MakeRaw(MtkIspRawPacked10, MtkIspBayerBggr, RawWidth, RawHeight, 4, 64,
                               PeriodicRows, &Scene, &Raw);
    MTK_ISP_GEOMETRY Geometry = {0};
    Geometry.CropWidth = RawWidth;
    Geometry.CropHeight = RawHeight;
    Geometry.OutputWidth = RawHeight;
    Geometry.OutputHeight = RawWidth;
    Geometry.Rotation = MtkIspRotationCounterClockwise90;
    Geometry.Format = MtkIspNv12;
    MTK_ISP_PERIODIC_COMPONENT RawComponent;
    CHECK(MtkIspMeasureRawRowPeriodic(&Raw, &Geometry, 64, &RawComponent));
    CHECK(RawComponent.Samples == RawHeight);
    CHECK(RawComponent.CosQ8 > 512 && abs(RawComponent.SinQ8) < RawComponent.CosQ8 / 5);

    Scene.Shift = 5;
    Scene.Ramp = 2;
    free(RawData);
    RawData = MakeRaw(MtkIspRawPacked10, MtkIspBayerBggr, RawWidth, RawHeight, 4, 64,
                      PeriodicRows, &Scene, &Raw);
    CHECK(MtkIspMeasureRawRowPeriodic(&Raw, &Geometry, 64, &RawComponent));
    CHECK(abs(RawComponent.SinQ8) > 512 && abs(RawComponent.CosQ8) < abs(RawComponent.SinQ8) / 5);

    /* Both layouts carry the same Y columns. Chroma carries a stronger
     * unrelated pattern to verify the measurement reads luma only. */
    const uint32_t NvStride = 64, NvPlane1 = NvStride * OutputHeight;
    uint8_t Nv12[NvPlane1 + NvStride * OutputHeight / 2u];
    memset(Nv12, 0xA5, sizeof(Nv12));
    for (uint32_t Y = 0; Y < OutputHeight; ++Y) {
        for (uint32_t X = 0; X < OutputWidth; ++X)
            Nv12[Y * NvStride + X] = (uint8_t)(96 + (int32_t)X / 2 + PeriodicPattern[X % MTK_ISP_ROW_PERIOD]);
        memset(Nv12 + NvPlane1 + (Y / 2u) * NvStride, (Y & 1u) ? 0x10 : 0xF0, NvStride);
    }
    MTK_ISP_OUTPUT Output = {Nv12, NvStride, Nv12 + NvPlane1, NvStride,
                             NvPlane1, (uint32_t)(sizeof(Nv12) - NvPlane1)};
    MTK_ISP_PERIODIC_COMPONENT NvComponent, YuyComponent;
    CHECK(MtkIspMeasureOutputLumaPeriodic(&Output, OutputWidth, OutputHeight, MtkIspRotationCounterClockwise90, MtkIspNv12, &NvComponent));
    CHECK(NvComponent.Samples == OutputWidth && NvComponent.CosQ8 > 512 &&
          abs(NvComponent.SinQ8) < NvComponent.CosQ8 / 5);

    const uint32_t YuyStride = 128;
    uint8_t Yuy2[YuyStride * OutputWidth];
    memset(Yuy2, 0xA5, sizeof(Yuy2));
    for (uint32_t Y = 0; Y < OutputHeight; ++Y) {
        for (uint32_t X = 0; X < OutputWidth; ++X) {
            Yuy2[Y * YuyStride + 2u * X] = (uint8_t)(96 + (int32_t)X / 2 + PeriodicPattern[X % MTK_ISP_ROW_PERIOD]);
            Yuy2[Y * YuyStride + 2u * X + 1u] = (X & 1u) ? 0x10 : 0xF0;
        }
    }
    Output = (MTK_ISP_OUTPUT){Yuy2, YuyStride, NULL, 0, sizeof(Yuy2), 0};
    CHECK(MtkIspMeasureOutputLumaPeriodic(&Output, OutputWidth, OutputHeight, MtkIspRotationCounterClockwise90, MtkIspYuy2, &YuyComponent));
    CHECK(YuyComponent.Samples == OutputWidth && YuyComponent.CosQ8 == NvComponent.CosQ8 &&
          YuyComponent.SinQ8 == NvComponent.SinQ8);
    /* Source rows must keep the same measured phase at every output rotation. */
    for (uint32_t I = MtkIspRotationNone; I <= MtkIspRotation180; ++I) {
        MTK_ISP_ROTATION Rotation = (MTK_ISP_ROTATION)I;
        const int Columns = MtkIspRotationSwapsAxes(Rotation);
        const int Reverse = Rotation == MtkIspRotationClockwise90 || Rotation == MtkIspRotation180;
        const uint32_t W = Columns ? OutputWidth : OutputHeight;
        const uint32_t H = Columns ? OutputHeight : OutputWidth;
        MTK_ISP_OUTPUT Rotated = {Yuy2, YuyStride, NULL, 0, sizeof(Yuy2), 0};
        for (uint32_t Y = 0; Y < H; ++Y) {
            for (uint32_t X = 0; X < W; ++X) {
                uint32_t Position = Columns ? X : Y;
                if (Reverse) Position = OutputWidth - 1u - Position;
                Yuy2[Y * YuyStride + 2u * X] =
                    (uint8_t)(96 + (int32_t)Position / 2 + PeriodicPattern[Position % MTK_ISP_ROW_PERIOD]);
            }
        }
        CHECK(MtkIspMeasureOutputLumaPeriodic(&Rotated, W, H, Rotation, MtkIspYuy2, &YuyComponent));
        CHECK(YuyComponent.Samples == NvComponent.Samples && YuyComponent.CosQ8 == NvComponent.CosQ8 &&
              YuyComponent.SinQ8 == NvComponent.SinQ8);
    }
    Output.Bytes0 = YuyStride * (OutputHeight - 1u);
    CHECK(!MtkIspMeasureOutputLumaPeriodic(&Output, OutputWidth, OutputHeight, MtkIspRotationCounterClockwise90, MtkIspYuy2, &YuyComponent));
    free(RawData);
}

/* Simple sensor model: mean luma proportional to lines x gain, clipped. */
static void SimulatedStats(double Scene, uint32_t Lines, uint32_t Gain, MTK_ISP_STATS *S)
{
    double Mean = Scene * Lines * (Gain / 1024.0);
    memset(S, 0, sizeof *S);
    S->Sampled = 1000;
    S->Weight = 1500;
    if (Mean > 959) {
        S->Clipped = (uint32_t)(1000 * (Mean - 959) / Mean);
        Mean = 959;
    }
    S->WeightedLuma = (uint64_t)(Mean * 1500);
    S->Counted = S->Sampled - S->Clipped;
}

static void AutoExposure(void)
{
    MTK_ISP_AE_LIMITS L = {4, 3000, 6000, 1024, 16 * 1024, 2};
    MTK_ISP_AE Ae;
    MTK_ISP_AE_RESULT R;
    CHECK(MtkIspAeInitialize(&Ae, &L, 959, 1000, 1024) == MtkIspOk);
    const double Scenes[] = {0.05, 0.004, 2.0, 0.00002, 0.012};
    for (unsigned K = 0; K < 5; ++K) {
        unsigned Frames = 0;
        for (; Frames < 120 && !Ae.Converged; ++Frames) {
            MTK_ISP_STATS S;
            SimulatedStats(Scenes[K], Ae.Lines, Ae.Gain, &S);
            MtkIspAeUpdate(&Ae, &S, &R);
            CHECK(R.Lines >= L.MinLines && R.Lines <= L.MaxLinesSlow);
            CHECK(R.Gain >= L.MinGain && R.Gain <= L.MaxGain);
            /* Frame stretch only with maximum gain. */
            if (R.Lines > L.MaxLines) CHECK(R.Gain == L.MaxGain);
            if (R.Changed) CHECK(Ae.Wait == L.SettleFrames);
        }
        double Mean = Scenes[K] * Ae.Lines * Ae.Gain / 1024.0;
        if (K == 3) {
            /* Too dark: longest frame and full gain. */
            CHECK(Ae.Lines == L.MaxLinesSlow && Ae.Gain == L.MaxGain);
        } else if (K == 2) {
            CHECK(Ae.Converged && Ae.Gain <= L.MinGain + 32u && Ae.Lines < 100u && fabs(Mean - 172) < 172 * 0.09);
        } else {
            CHECK(Ae.Converged && fabs(Mean - 172) < 172 * 0.09);
        }
        Ae.Converged = 0;
    }
    /* Settling frames hold the request. */
    CHECK(MtkIspAeInitialize(&Ae, &L, 959, 100, 1024) == MtkIspOk);
    MTK_ISP_STATS S;
    SimulatedStats(0.5, 100, 1024, &S);
    MtkIspAeUpdate(&Ae, &S, &R); CHECK(!R.Changed && Ae.Wait == 1);
    MtkIspAeUpdate(&Ae, &S, &R); CHECK(!R.Changed && Ae.Wait == 0);
    MtkIspAeUpdate(&Ae, &S, &R); CHECK(R.Changed);
    MtkIspAeUpdate(&Ae, &S, &R); CHECK(!R.Changed);
    /* Invalid limits. */
    MTK_ISP_AE_LIMITS Bad = L;
    Bad.MinGain = 512; CHECK(MtkIspAeInitialize(&Ae, &Bad, 959, 100, 1024) == MtkIspInvalid);
    Bad = L; Bad.MaxLinesSlow = 10; CHECK(MtkIspAeInitialize(&Ae, &Bad, 959, 100, 1024) == MtkIspInvalid);
    Bad = L; Bad.MinLines = 0; CHECK(MtkIspAeInitialize(&Ae, &Bad, 959, 100, 1024) == MtkIspInvalid);
    MtkIspAeUpdate(NULL, &S, &R);
    CHECK(!R.Changed);
}

/* Reproduce a RAW10 row advance of 2040 bytes under a 2048-byte reader
 * pitch. Eight bytes per row cycle through the five-byte pack and the
 * two Bayer row phases. Rotation puts that ten-position beat in columns. */
static void FrontPitchRegression(void)
{
    static const uint32_t Colour[3] = {8u, 64u, 40u};
    static const uint32_t RawWidth[] = {1632u, 1536u};
    enum {RawHeight = 124, OutWidth = 120, OutHeight = 96};
    uint32_t Spread[2] = {0};
    for (unsigned Mode = 0; Mode < 2u; ++Mode) {
        MTK_ISP_RAW_FRAME Raw;
        uint8_t *Tight = MakeRaw(MtkIspRawPacked10, MtkIspBayerBggr, RawWidth[Mode], RawHeight,
            0, 64, Flat, Colour, &Raw);
        uint8_t *Padded = NULL;
        if (Mode == 0) {
            CHECK(Raw.Stride == 2040u);
            Padded = calloc(2048u, RawHeight);
            CHECK(Padded);
            memcpy(Padded, Tight, Raw.Bytes);
            Raw.Data = Padded;
            Raw.Stride = 2048u;
            Raw.Bytes = Raw.Stride * Raw.Height;
        } else {
            CHECK(Raw.Stride == 1920u);
        }
        MTK_ISP_GEOMETRY G = Geometry(Raw.Width, Raw.Height, OutWidth, OutHeight, MtkIspNv12);
        G.CropX = (Raw.Width - OutHeight) / 2u;
        G.CropY = 2u;
        G.CropWidth = OutHeight;
        G.CropHeight = OutWidth;
        G.Rotation = MtkIspRotationCounterClockwise90;
        CHECK(MtkIspPlan(&Plan, &G, &Identity, Raw.Width, Raw.Height) == MtkIspOk);
        FRAME F;
        Allocate(&F, MtkIspNv12, OutWidth, OutHeight, 0);
        CHECK(MtkIspConvert(&Plan, &Raw, &F.Out, 0, OutHeight, &Scratch) == MtkIspOk);
        uint32_t Sum[10] = {0}, Count[10] = {0}, Min = 255u, Max = 0;
        for (uint32_t Y = 8; Y < OutHeight - 8u; ++Y)
            for (uint32_t X = 10; X < OutWidth - 10u; ++X) {
                Sum[X % 10u] += F.Out.Plane0[(size_t)Y * F.Out.Stride0 + X];
                Count[X % 10u]++;
            }
        for (unsigned I = 0; I < 10u; ++I) {
            uint32_t Average = Sum[I] / Count[I];
            if (Average < Min) Min = Average;
            if (Average > Max) Max = Average;
        }
        Spread[Mode] = Max - Min;
        MTK_ISP_PERIODIC_COMPONENT Pattern;
        CHECK(MtkIspMeasureOutputLumaPeriodic(&F.Out, OutWidth, OutHeight, MtkIspRotationCounterClockwise90, MtkIspNv12, &Pattern));
        const double Amplitude10 = hypot(Pattern.Period10CosQ8, Pattern.Period10SinQ8) / 256.0;
        CHECK(Mode == 0 ? Amplitude10 > 8.0 : Amplitude10 <= 0.5);
        free(F.Buffer);
        free(Padded);
        free(Tight);
    }
    printf("RAW10 pitch fixture 10-column luma spread: %u mismatched, %u equal-pitch\n", Spread[0], Spread[1]);
    CHECK(Spread[0] > 24u && Spread[1] <= 1u);
}

int main(void)
{
    FrontPitchRegression();
    TestFrontNeutralEdges();
    FlatFieldAllLayouts();
    LayoutInvariance();
    BandsMatchWholeFrame();
    RotatedOutputMatchesDirectRender();
    RejectsBadRequests();
    GammaWithinOneLevel();
    WhiteMapsToWhite();
    SensorHighlights();
    ExposureSweep();
    StatisticsAndAwb();
    PeriodicDiagnostic();
    AutoExposure();
    printf("camera ISP: %u checks passed\n", Checks);
    return 0;
}
