/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CameraMainIsp.h"
#include <stdio.h>
#include <string.h>

static unsigned Checks, Failures;
#define CHECK(X) do { ++Checks; if (!(X)) { ++Failures; fprintf(stderr, "%u: %s\n", __LINE__, #X); } } while (0)

static uint32_t Shadow[MTK_CAM_MAIN_REGISTER_BYTES / 4u];
static MTK_CAM_MAIN_CQ_ENTRY Entries[MTK_CAM_MAIN_CQ_ENTRIES];

static MTK_CAM_MAIN_CQ TestQueue(void)
{
    return (MTK_CAM_MAIN_CQ){Entries, MTK_CAM_MAIN_CQ_ENTRIES, Shadow, sizeof(Shadow),
        UINT64_C(0x201010000), UINT64_C(0x201020000), UINT64_C(0x200000000), 0};
}

static void TestEncoding(void)
{
    static const MTK_CAM_MAIN_WRITE Writes[] = {{0x0048, 1}, {0x482C, 2639}, {0x4830, 1567}};
    for (unsigned Bank = 0; Bank < 2; ++Bank) {
        MTK_CAM_MAIN_CQ Queue = TestQueue();
        memset(Shadow, 0, sizeof(Shadow));
        CHECK(MtkCamMainBuildCq((MTK_CAM_MAIN_ENGINE)Bank, Writes, 3, &Queue) == MtkCamOk);
        CHECK(Queue.Used == 4);
        CHECK(Entries[0].Instruction == (Bank ? 0x10000048u : 0x08000048u));
        CHECK(Entries[1].Instruction == (Bank ? 0x1000482Cu : 0x0800482Cu));
        CHECK(Entries[2].Address == 0x01024830u && Entries[3].Address == 0x01020000u);
        CHECK(Entries[3].Instruction == 0x06000000u && Shadow[0x482C / 4] == 2639);
    }

    const MTK_CAM_MAIN_WRITE Unaligned[] = {{0x0048, 1}, {0x4831, 123456}};
    const MTK_CAM_MAIN_WRITE Duplicate[] = {{0x0048, 1}, {0x0048, 123456}};
    MTK_CAM_MAIN_CQ Queue = TestQueue();
    Queue.Used = 4;
    Shadow[0x0048 / 4] = 0x1776;
    CHECK(MtkCamMainBuildCq(MtkCamMainA, Unaligned, 2, &Queue) == MtkCamInvalid);
    CHECK(MtkCamMainBuildCq(MtkCamMainA, Duplicate, 2, &Queue) == MtkCamInvalid);
    CHECK(MtkCamMainBuildCq(MtkCamMainA, Writes, MTK_CAM_MAIN_CQ_ENTRIES, &Queue) == MtkCamInvalid);
    CHECK(Queue.Used == 4 && Shadow[0x0048 / 4] == 0x1776);

    Queue = TestQueue();
    Queue.ShadowDma = UINT64_C(0x2fffffff0);
    CHECK(MtkCamMainBuildCq(MtkCamMainA, Writes, 3, &Queue) == MtkCamInvalid);
    Queue = TestQueue();
    Queue.QueueDma = Queue.ShadowDma + 8;
    CHECK(MtkCamMainBuildCq(MtkCamMainA, Writes, 3, &Queue) == MtkCamInvalid);
    Queue = TestQueue();
    Queue.Capacity = 3;
    CHECK(MtkCamMainBuildCq(MtkCamMainA, Writes, 3, &Queue) == MtkCamInvalid);
}

static void TestImgoLayout(void)
{
    const uint64_t Bank = UINT64_C(0x200000000);
    const uint64_t Image = Bank + 0x02000000u;
    MTK_CAM_MAIN_LAYOUT Layout;
    MTK_CAM_MAIN_WRITE Writes[MTK_CAM_MAIN_IMGO_LAYOUT_WRITES];
    CHECK(MtkCamMainRaw10Layout(1632, 1224, &Layout) == MtkCamOk);
    CHECK(Layout.RowBytes == 2040 && Layout.Pitch == 2048 && Layout.FrameBytes == 2048u * 1224u);
    CHECK(MtkCamMainImgoLayout(&Layout, Bank, Image, Layout.FrameBytes,
          Image + Layout.FrameBytes, 64, Writes) == MtkCamOk);
    CHECK(Writes[0].Offset == 0x1f08 && Writes[0].Value == (1632u << 16));
    CHECK(Writes[1].Offset == 0x1f0c && Writes[1].Value == (1224u << 16));
    CHECK(Writes[2].Offset == 0x4820 && Writes[2].Value == 0x02000000);
    CHECK(Writes[3].Offset == 0x4824 && Writes[3].Value == 0);
    CHECK(Writes[4].Offset == 0x482c && Writes[4].Value == 2039);
    CHECK(Writes[5].Offset == 0x4830 && Writes[5].Value == 1223);
    CHECK(Writes[6].Offset == 0x4834 && Writes[6].Value == 2048);
    CHECK(Writes[7].Offset == 0x484c && Writes[7].Value == 0x02000000u + Layout.FrameBytes);

    CHECK(MtkCamMainRaw10Layout(2112, 1568, &Layout) == MtkCamOk);
    CHECK(Layout.RowBytes == 2640 && Layout.Pitch == 2688 && Layout.FrameBytes == 2688u * 1568u);
    CHECK(MtkCamMainImgoLayout(&Layout, Bank, Image, Layout.FrameBytes,
          Image + Layout.FrameBytes, 64, Writes) == MtkCamOk);
    CHECK(Writes[4].Value == 2639 && Writes[5].Value == 1567 && Writes[6].Value == 2688);
    CHECK(MtkCamMainImgoLayout(&Layout, Bank, Image, Layout.FrameBytes,
          Image + Layout.FrameBytes - 64, 64, Writes) == MtkCamInvalid);
    CHECK(MtkCamMainImgoLayout(&Layout, Bank, Image, Layout.FrameBytes - 1u,
          Image + Layout.FrameBytes, 64, Writes) == MtkCamInvalid);
    CHECK(MtkCamMainImgoLayout(&Layout, Bank, Image, Layout.FrameBytes,
          Bank + UINT64_C(0x100000000), 64, Writes) == MtkCamInvalid);
    CHECK(MtkCamMainImgoLayout(&Layout, Bank, Bank + 0xffffffc0u, Layout.FrameBytes,
          Bank + 64, 64, Writes) == MtkCamInvalid);
    CHECK(MtkCamMainImgoLayout(&Layout, Bank, Image + 16, Layout.FrameBytes,
          Image + Layout.FrameBytes + 64, 64, Writes) == MtkCamInvalid);
    CHECK(MtkCamMainImgoLayout(&Layout, Bank, Image, Layout.FrameBytes,
          Image + Layout.FrameBytes, 63, Writes) == MtkCamInvalid);
    Layout.Pitch = Layout.RowBytes;
    CHECK(MtkCamMainImgoLayout(&Layout, Bank, Image, Layout.FrameBytes,
          Image + Layout.FrameBytes, 64, Writes) == MtkCamInvalid);
    CHECK(MtkCamMainRaw10Layout(UINT32_MAX, 1568, &Layout) == MtkCamInvalid);
    CHECK(MtkCamMainRaw10Layout(1634, 1224, &Layout) == MtkCamInvalid);
}

typedef struct {
    uint32_t Register[MTK_CAM_MAIN_REGISTER_BYTES / 4u];
    unsigned Syncs, Waited, Triggers, Submissions, IrqArmed;
    size_t ExpectedEntries;
    uint32_t BrokenWrite;
    int Complete, ResetIdle, SawTrigger, ApplyCq;
} MODEL;

static int Read(void *Context, uint32_t Offset, uint32_t *Value)
{
    MODEL *M = Context;
    CHECK(Offset < sizeof(M->Register));
    *Value = M->Register[Offset / 4];
    if (Offset == 0x7c && *Value == 1 && M->ResetIdle) *Value |= 2;
    if (Offset == 0x104 || Offset == 0x114 || Offset == 0x124 ||
        Offset == 0x134 || Offset == 0x144 || Offset == 0x154)
        M->Register[Offset / 4] = 0;
    return 0;
}

static int Write(void *Context, uint32_t Offset, uint32_t Value)
{
    MODEL *M = Context;
    CHECK(Offset < sizeof(M->Register));
    if (M->BrokenWrite == Offset) return 1;
    M->Register[Offset / 4] = Value;
    if (Offset == 0xe00 && (Value & 0x100)) M->Register[0xe04 / 4] = 0;
    if (Offset == 0x64) {
        CHECK(Value == 1 && (M->Register[0xe00 / 4] & 0x8000) &&
              (M->Register[0x14 / 4] & 1) && M->Register[0x4820 / 4] &&
              M->Register[0x484c / 4] > M->Register[0x4820 / 4]);
        uint32_t Fbc = M->Register[0xe04 / 4];
        CHECK(!(Fbc & 0x01ff0000) && (uint8_t)Fbc == (uint8_t)(Fbc >> 8));
        M->Register[0xe04 / 4] = (Fbc & ~255u) | (uint8_t)(Fbc + 1u);
        ++M->Submissions;
    }
    if (Offset == 0x74) {
        CHECK(Value == 1 && M->Syncs == 2 && !(M->Register[0x1f04 / 4] & 1));
        CHECK(M->Register[0x210 / 4] == 0x11 && M->Register[0x214 / 4] == 0x01010000);
        ++M->Triggers;
        M->SawTrigger = 1;
        if (M->ApplyCq) {
            CHECK((M->Register[0x18 / 4] & 0x300) == 0x300);
            for (size_t I = 0; I + 1 < M->ExpectedEntries; ++I) {
                uint32_t Reg = Entries[I].Instruction & 0xffffu;
                CHECK(Reg < sizeof(M->Register));
                CHECK(Entries[I].Address == 0x01020000u + Reg);
                if (Reg != M->BrokenWrite) M->Register[Reg / 4] = Shadow[Reg / 4];
            }
        }
    }
    return 0;
}

static int Sync(void *Context, const void *Pointer, size_t Bytes)
{
    MODEL *M = Context;
    ++M->Syncs;
    CHECK(M->Syncs == 1 ? Pointer == Shadow && Bytes == sizeof(Shadow) :
        M->Syncs == 2 && Pointer == Entries && Bytes == M->ExpectedEntries * sizeof(*Entries));
    return 0;
}

static void Delay(void *Context, unsigned Us)
{
    MODEL *M = Context;
    M->Waited += Us;
    if (M->Complete && M->SawTrigger) { M->Register[0x154 / 4] = 1; M->SawTrigger = 0; }
}

static void TestApply(void)
{
    static const MTK_CAM_MAIN_WRITE Writes[] = {{0x0048, 1}};
    for (unsigned Case = 0; Case < 6; ++Case) {
        MODEL M = {.Complete = Case != 1, .ResetIdle = Case != 5, .BrokenWrite = UINT32_MAX,
                   .ExpectedEntries = 2};
        MTK_CAM_MAIN_IO Io = {&M, Read, Write, Sync, Delay, 0};
        MTK_CAM_MAIN_ISP Isp;
        MTK_CAM_MAIN_CQ Queue = TestQueue();
        CHECK(MtkCamMainBuildCq(MtkCamMainA, Writes, 1, &Queue) == MtkCamOk);
        CHECK(MtkCamMainInitialize(&Isp, MtkCamMainA, &Io) == MtkCamOk);
        CHECK(MtkCamMainApplyStoppedCq(&Isp, &Queue) == MtkCamInvalid && !M.Triggers);
        MTK_CAM_STATUS Reset = MtkCamMainReset(&Isp);
        if (Case == 5) {
            CHECK(Reset == MtkCamTimeout && Isp.State == MtkCamMainNeedsReset && !M.Triggers);
            CHECK(M.Register[0x7c / 4] == 1 && M.Waited == 3000);
            continue;
        }
        CHECK(Reset == MtkCamOk && Isp.State == MtkCamMainIdle);
        if (Case == 2) Entries[0].Instruction ^= 0x18000000u;
        if (Case == 3) M.Register[0x1f04 / 4] = 1;
        if (Case == 4) M.BrokenWrite = 0x74;
        MTK_CAM_STATUS Result = MtkCamMainApplyStoppedCq(&Isp, &Queue);
        if (Case == 0) {
            CHECK(Result == MtkCamOk && Isp.State == MtkCamMainConfigured && M.Triggers == 1);
            CHECK(M.Register[0x210 / 4] == 0 && M.Waited == 10);
        } else if (Case == 1 || Case == 4) {
            CHECK(Result == (Case == 1 ? MtkCamTimeout : MtkCamIoError) && Isp.State == MtkCamMainCqOwned);
        } else {
            CHECK(Result == MtkCamInvalid && Isp.State == MtkCamMainIdle && !M.Syncs && !M.Triggers);
        }
        CHECK(MtkCamMainReset(&Isp) == MtkCamOk && Isp.State == MtkCamMainIdle);
    }
}

static void ArmInterrupt(void *Context, int On)
{
    MODEL *M = Context;
    if (On) CHECK((M->Register[0x100 / 4] & MTK_CAM_MAIN_IRQ_SOF) &&
                  !(M->Register[0x1f04 / 4] & 1u) && M->Submissions == 1);
    M->IrqArmed = On != 0;
}

static void TestStartImgo(void)
{
    for (unsigned Case = 0; Case < 4; ++Case) {
        MODEL M = {.Complete = 1, .ResetIdle = 1, .BrokenWrite = UINT32_MAX, .ApplyCq = 1,
                   .ExpectedEntries = 25};
        MTK_CAM_MAIN_IO Io = {&M, Read, Write, Sync, Delay, ArmInterrupt};
        MTK_CAM_MAIN_ISP Isp;
        MTK_CAM_MAIN_FRAME Frame = {0};
        MTK_CAM_MAIN_CQ Queue = TestQueue();
        MTK_CAM_MAIN_LAYOUT Layout;
        const int TwoPixels = Case & 1u;
        const uint64_t Image = Case == 3 ? Queue.ShadowDma : UINT64_C(0x204000000);
        CHECK(MtkCamMainRaw10Layout(TwoPixels ? 2112 : 1632, TwoPixels ? 1568 : 1224,
                                    &Layout) == MtkCamOk);
        const uint64_t Header = Image + Layout.FrameBytes;
        CHECK(MtkCamMainInitialize(&Isp, TwoPixels ? MtkCamMainB : MtkCamMainA, &Io) == MtkCamOk);
        CHECK(MtkCamMainReset(&Isp) == MtkCamOk);
        if (Case == 2) M.BrokenWrite = 0x4834;
        MTK_CAM_STATUS Status = MtkCamMainPrepareImgo(&Isp, &Layout, TwoPixels, 3, &Queue,
                                                     Image, Layout.FrameBytes, Header, 64);
        if (Case >= 2) {
            CHECK(Status == (Case == 2 ? MtkCamIoError : MtkCamInvalid));
            CHECK(!M.IrqArmed && !M.Submissions && !Isp.ImgoConfigured);
            CHECK(MtkCamMainReset(&Isp) == MtkCamOk);
            continue;
        }
        CHECK(Status == MtkCamOk && Isp.ImgoConfigured && M.Triggers == 1 && !M.IrqArmed);
        CHECK(M.Register[0x48 / 4] == 0x1090 && M.Register[0x4834 / 4] == Layout.Pitch);
        CHECK(MtkCamMainEnableImgo(&Isp, &Frame) == MtkCamInvalid && !M.IrqArmed);
        CHECK(MtkCamMainQueueImgo(&Isp, &Frame, Image, Layout.FrameBytes, Header, 64) == MtkCamOk);
        CHECK(M.Submissions == 1 && Frame.State == MtkCamMainFramePending);
        CHECK(MtkCamMainQueueImgo(&Isp, &Frame, Image, Layout.FrameBytes, Header, 64) == MtkCamInvalid);
        CHECK(MtkCamMainEnableImgo(&Isp, &Frame) == MtkCamOk && M.IrqArmed);
        CHECK((M.Register[0x1f04 / 4] & 1) && Isp.State == MtkCamMainRunning);

        MTK_CAM_MAIN_PROGRESS Sample = {0};
        M.Register[0x104 / 4] = MTK_CAM_MAIN_IRQ_SOF;
        CHECK(MtkCamMainReadProgress(&Isp, &Sample) == MtkCamOk);
        CHECK(MtkCamMainAdvanceFrame(&Frame, &Sample) == MtkCamMainFramePending && Frame.Sof);
        M.Register[0x104 / 4] = 1u << 14;
        M.Register[0x114 / 4] = 1;
        M.Register[0xe04 / 4] = 0x101;
        CHECK(MtkCamMainReadProgress(&Isp, &Sample) == MtkCamOk);
        CHECK(MtkCamMainAdvanceFrame(&Frame, &Sample) == MtkCamMainFrameComplete);
        CHECK(MtkCamMainQueueImgo(&Isp, &Frame, Image, Layout.FrameBytes, Header, 64) == MtkCamOk);
        CHECK(M.Submissions == 2);
        CHECK(MtkCamMainReset(&Isp) == MtkCamOk && !M.IrqArmed && !Isp.ImgoConfigured);
    }
}

static void TestFrameProgress(void)
{
    for (unsigned Base = 0; Base < 256; ++Base) {
        MTK_CAM_MAIN_FRAME Frame = {0};
        const uint32_t Before = Base | (Base << 8) | (2u << 25);
        const uint32_t Next = (Base + 1u) & 255u;
        MTK_CAM_MAIN_PROGRESS Progress = {.Fbc = (Before & ~255u) | Next | (1u << 16)};
        CHECK(MtkCamMainBeginFrame(&Frame, Before) == MtkCamOk);
        CHECK(MtkCamMainBeginFrame(&Frame, Before) == MtkCamInvalid);
        CHECK(MtkCamMainAdvanceFrame(&Frame, &Progress) == MtkCamMainFramePending);
        Progress.Interrupt.Signal = 1u << 6;
        CHECK(MtkCamMainAdvanceFrame(&Frame, &Progress) == MtkCamMainFramePending);
        Progress.Interrupt = (MTK_CAM_MAIN_IRQ){.DmaDone = 1};
        CHECK(MtkCamMainAdvanceFrame(&Frame, &Progress) == MtkCamMainFramePending);
        Progress.Interrupt = (MTK_CAM_MAIN_IRQ){.Signal = 1u << 14};
        Progress.Fbc = Next | (Next << 8) | (2u << 25);
        CHECK(MtkCamMainAdvanceFrame(&Frame, &Progress) == MtkCamMainFrameComplete);
        CHECK(MtkCamMainBeginFrame(&Frame, Progress.Fbc) == MtkCamOk);
    }
    for (unsigned Case = 0; Case < 9; ++Case) {
        MTK_CAM_MAIN_FRAME Frame = {0};
        CHECK(MtkCamMainBeginFrame(&Frame, 1u << 16) == MtkCamInvalid);
        CHECK(MtkCamMainBeginFrame(&Frame, 0) == MtkCamOk);
        MTK_CAM_MAIN_PROGRESS Progress = {.Fbc = 1, .Interrupt.Signal = 1u << 6};
        if (Case == 0) Progress.Interrupt.DmaDone = 1;
        if (Case == 1) Progress.Fbc = 2;
        if (Case == 2) Progress.Fbc = 1u << 25;
        if (Case == 3) Progress.Interrupt.Signal |= 1u << 23;
        if (Case == 4) Progress.Interrupt.Signal |= 1u << 5;
        if (Case == 5) Progress.Interrupt.Drops = 1;
        if (Case == 6) Progress.Interrupt.Warnings = 1;
        if (Case == 7) CHECK(MtkCamMainAdvanceFrame(&Frame, &Progress) == MtkCamMainFramePending);
        CHECK(MtkCamMainAdvanceFrame(&Frame, Case == 8 ? NULL : &Progress) == MtkCamMainFrameFault);
        CHECK(MtkCamMainBeginFrame(&Frame, 0) == MtkCamInvalid);
    }
}

int main(void)
{
    TestEncoding();
    TestImgoLayout();
    TestApply();
    TestStartImgo();
    TestFrameProgress();
    if (Failures) return 1;
    printf("camera main ISP: %u checks passed\n", Checks);
    return 0;
}
