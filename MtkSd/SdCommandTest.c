// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SdCommand.h"
#include <stdio.h>
#include <stdlib.h>

static unsigned Checks;
#define CHECK(Condition) do {                                              \
    ++Checks;                                                             \
    if (!(Condition)) {                                                    \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #Condition);      \
        exit(1);                                                           \
    }                                                                      \
} while (0)

enum {
    Pins = 0x08, Interrupt = 0x0c, Command = 0x34, Argument = 0x38,
    Status = 0x3c, Response0 = 0x40, BlockCount = 0x50
};

typedef struct {
    uint32_t Register[21];
    unsigned Writes;
    unsigned Commands;
    unsigned Responses;
    unsigned Fences;
    bool StickInterrupt;
} HOST;

static uint32_t
Read(void *Context, uint32_t Offset)
{
    HOST *Host = Context;
    CHECK((Offset & 3U) == 0 && Offset <= BlockCount);
    if (Offset >= Response0 && Offset < BlockCount) {
        ++Host->Responses;
    }
    return Host->Register[Offset / 4];
}

static void
Write(void *Context, uint32_t Offset, uint32_t Value)
{
    HOST *Host = Context;
    ++Host->Writes;
    if (Offset == Interrupt) {
        CHECK((Value & ~MTK_SD_COMMAND_IRQ_MASK) == 0);
        if (!Host->StickInterrupt) {
            Host->Register[Offset / 4] &= ~Value;
        }
    } else {
        CHECK(Offset == Command || Offset == Argument || Offset == BlockCount);
        if (Offset == Command) {
            CHECK((Host->Register[Interrupt / 4] & MTK_SD_COMMAND_IRQ_MASK) == 0);
            CHECK(Host->Fences >= 2 * (Host->Commands + 1));
            ++Host->Commands;
        }
        Host->Register[Offset / 4] = Value;
    }
}

static void
Fence(void *Context)
{
    HOST *Host = Context;
    ++Host->Fences;
}

static void
TestResponses(void)
{
    static const uint32_t RawResponse[] = {0, 0x80, 0x100, 0x180, 0x200, 0x380};
    HOST Host = {0};
    const MTK_SD_DMA_IO Io = {&Host, Read, Write, Fence};
    MTK_SD_COMMAND Slot = {0};
    MTK_SD_COMMAND_REQUEST Request = {0};
    unsigned Type;
    unsigned Index;
    unsigned Reads;
    const uint32_t Unrelated = MTK_SD_DMA_IRQ_COMPLETE | (1U << 3);

    Host.Register[Response0 / 4] = 0xfedcba98;
    Host.Register[Response0 / 4 + 1] = 0x76543210;
    Host.Register[Response0 / 4 + 2] = 0x01234567;
    Host.Register[Response0 / 4 + 3] = 0x89abcdef;
    Host.Register[Pins / 4] = 1U << 16;
    for (Type = 0; Type < sizeof(RawResponse) / sizeof(RawResponse[0]); ++Type) {
        for (Index = 0; Index <= 63; ++Index) {
            Request.Index = (uint8_t)Index;
            Request.Response = (MTK_SD_COMMAND_RESPONSE)Type;
            Request.Argument = 0x10000 * Type + Index;
            Host.Register[Interrupt / 4] = Unrelated | MTK_SD_COMMAND_IRQ_MASK;
            Reads = Host.Responses;
            CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandPending);
            CHECK(Host.Register[Argument / 4] == Request.Argument);
            CHECK(Host.Register[Command / 4] ==
                  (Index | RawResponse[Type] | (Index == 12U ? 0x4000U : 0)));
            CHECK(Host.Register[Interrupt / 4] == Unrelated);
            CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandUnavailable);
            CHECK(MtkSdUpdateCommand(&Slot, 0, MtkSdDmaKeepRunning) == MtkSdCommandPending);
            if ((Index & 1U) != 0) {
                Host.Register[Interrupt / 4] |= MTK_SD_COMMAND_IRQ_READY;
            }
            CHECK(MtkSdUpdateCommand(&Slot, MTK_SD_COMMAND_IRQ_READY, MtkSdDmaKeepRunning) ==
                  MtkSdCommandComplete);
            CHECK(MtkSdUpdateCommand(&Slot, MTK_SD_COMMAND_IRQ_READY, MtkSdDmaKeepRunning) ==
                  MtkSdCommandReady);
            CHECK(Host.Register[Interrupt / 4] == Unrelated);
            CHECK(!Slot.NeedsReset);
            if (Type == MtkSdResponseLong) {
                CHECK(Host.Responses == Reads + 4);
                CHECK(Slot.ResponseWords[0] == 0x10fedcba && Slot.ResponseWords[1] == 0x67765432);
                CHECK(Slot.ResponseWords[2] == 0xef012345 && Slot.ResponseWords[3] == 0x0089abcd);
            } else {
                CHECK(Host.Responses == Reads + (Type != MtkSdResponseNone));
                CHECK(Slot.ResponseWords[0] == (Type == MtkSdResponseNone ? 0 : 0xfedcba98));
                CHECK(Slot.ResponseWords[1] == 0 && Slot.ResponseWords[2] == 0 && Slot.ResponseWords[3] == 0);
            }
        }
    }
}

static void
TestBusyAndStop(void)
{
    HOST Host = {0};
    const MTK_SD_DMA_IO Io = {&Host, Read, Write, Fence};
    MTK_SD_COMMAND Slot = {0};
    MTK_SD_COMMAND_REQUEST Request = {0, 0, 0, 7, MtkSdResponseBusy, false, false};
    const MTK_SD_DMA_STOP Stops[] = {MtkSdDmaCancel, MtkSdDmaDeadline};
    const MTK_SD_COMMAND_RESULT Results[] = {MtkSdCommandCanceled, MtkSdCommandTimeout};
    size_t Index;

    Host.Register[Status / 4] = 1;
    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandBusBusy);
    CHECK(Host.Writes == 0);
    Request.Index = 12;
    Host.Register[Status / 4] = 3;
    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandBusBusy);
    Host.Register[Status / 4] = 1;
    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandPending);
    Host.Register[Interrupt / 4] = MTK_SD_COMMAND_IRQ_READY;
    Host.Register[Response0 / 4] = 0x900;
    CHECK(MtkSdUpdateCommand(&Slot, 0, MtkSdDmaKeepRunning) == MtkSdCommandPending);
    CHECK(Slot.Phase == MtkSdCommandCardBusy && Host.Responses == 1);
    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandUnavailable);
    CHECK(MtkSdUpdateCommand(&Slot, 0, MtkSdDmaKeepRunning) == MtkSdCommandPending);
    Host.Register[Response0 / 4] = 0xbad;
    Host.Register[Pins / 4] = 1U << 16;
    CHECK(MtkSdUpdateCommand(&Slot, 0, MtkSdDmaKeepRunning) == MtkSdCommandComplete);
    CHECK(Slot.ResponseWords[0] == 0x900 && Host.Responses == 1);

    for (Index = 0; Index < sizeof(Stops) / sizeof(Stops[0]); ++Index) {
        unsigned Writes;
        Host.Register[Pins / 4] = 0;
        CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandPending);
        if ((Index & 1U) != 0) {
            CHECK(MtkSdUpdateCommand(&Slot, MTK_SD_COMMAND_IRQ_READY, MtkSdDmaKeepRunning) ==
                  MtkSdCommandPending);
        }
        Writes = Host.Writes;
        CHECK(MtkSdUpdateCommand(&Slot, MTK_SD_COMMAND_IRQ_READY, Stops[Index]) == Results[Index]);
        CHECK(Slot.NeedsReset && Host.Writes == Writes);
        CHECK(MtkSdUpdateCommand(&Slot, MTK_SD_COMMAND_IRQ_READY, Stops[Index]) == MtkSdCommandReady);
        CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandUnavailable);
        CHECK(Host.Writes == Writes);
        Slot = (MTK_SD_COMMAND){0};
    }
    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandPending);
    Host.Register[Pins / 4] = UINT32_MAX;
    CHECK(MtkSdUpdateCommand(&Slot, MTK_SD_COMMAND_IRQ_READY, MtkSdDmaKeepRunning) ==
          MtkSdCommandUnavailable);
    CHECK(Slot.NeedsReset);
}

static void
TestDataAndErrors(void)
{
    HOST Host = {0};
    const MTK_SD_DMA_IO Io = {&Host, Read, Write, Fence};
    MTK_SD_COMMAND Slot = {0};
    MTK_SD_COMMAND_REQUEST Request = {0x345, 512, 1, 17, MtkSdResponseShort, false, false};
    unsigned Events;

    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandPending);
    CHECK(Host.Register[BlockCount / 4] == 1 && Host.Register[Command / 4] == 0x02000891);
    CHECK(MtkSdUpdateCommand(&Slot, MTK_SD_COMMAND_IRQ_READY, MtkSdDmaKeepRunning) ==
          MtkSdCommandComplete);
    /* The tuning block, as msdc_cmd_prepare_raw_cmd builds it. */
    Request = (MTK_SD_COMMAND_REQUEST){0, 64, 1, 19, MtkSdResponseShort, false, false};
    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandPending);
    CHECK(Host.Register[BlockCount / 4] == 1 && Host.Register[Argument / 4] == 0 &&
          Host.Register[Command / 4] == 0x00400893);
    CHECK(MtkSdUpdateCommand(&Slot, MTK_SD_COMMAND_IRQ_READY, MtkSdDmaKeepRunning) ==
          MtkSdCommandComplete);
    Request = (MTK_SD_COMMAND_REQUEST){0x345, 512, 65535, 18, MtkSdResponseShort, true, false};
    for (Events = 2; Events < 8; ++Events) {
        unsigned Reads = Host.Responses;
        CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandPending);
        CHECK(Host.Register[BlockCount / 4] == 65535 && Host.Register[Command / 4] == 0x12001092);
        Host.Register[Interrupt / 4] = (Events << 8) | MTK_SD_DMA_IRQ_CRC;
        CHECK(MtkSdUpdateCommand(&Slot, 0, MtkSdDmaKeepRunning) ==
              ((Events & 2U) != 0 ? MtkSdCommandTimeout : MtkSdCommandCrcError));
        CHECK(Host.Responses == Reads && !Slot.NeedsReset);
        CHECK(Host.Register[Interrupt / 4] == MTK_SD_DMA_IRQ_CRC);
        CHECK(MtkSdUpdateCommand(&Slot, 0, MtkSdDmaKeepRunning) == MtkSdCommandReady);
    }

    Request.BlockBytes = 4096;
    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandInvalid);
    Request.BlockBytes = 512;
    Request.Blocks = 0;
    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandInvalid);
    Request.Blocks = 1;
    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandInvalid);
    Request.AutoStop = false;
    Request.Index = 64;
    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandInvalid);
    Request.Index = 17;
    Request.Response = (MTK_SD_COMMAND_RESPONSE)99;
    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandInvalid);
    Request.Response = MtkSdResponseNone;
    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandInvalid);
    Request.Response = MtkSdResponseShort;
    Host.Register[Status / 4] = UINT32_MAX;
    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandUnavailable && Slot.NeedsReset);
    Host.Register[Status / 4] = 0;
    Slot = (MTK_SD_COMMAND){0};
    Host.StickInterrupt = true;
    Host.Register[Interrupt / 4] |= MTK_SD_COMMAND_IRQ_READY;
    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandUnavailable && Slot.NeedsReset);
    CHECK(Host.Commands == 8);
    Host.StickInterrupt = false;
    Slot = (MTK_SD_COMMAND){0};
    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandPending);
    Host.Register[Interrupt / 4] = UINT32_MAX;
    CHECK(MtkSdUpdateCommand(&Slot, 0, MtkSdDmaKeepRunning) == MtkSdCommandUnavailable);
    CHECK(Slot.NeedsReset);
}

static void
TestWriteCommands(void)
{
    HOST Host = {0};
    const MTK_SD_DMA_IO Io = {&Host, Read, Write, Fence};
    MTK_SD_COMMAND Slot = {0};
    MTK_SD_COMMAND_REQUEST Request = {0x999, 512, 1, 24, MtkSdResponseShort, false, true};

    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandPending);
    CHECK(Host.Register[BlockCount / 4] == 1 && Host.Register[Command / 4] == 0x02002898);
    CHECK(MtkSdUpdateCommand(&Slot, MTK_SD_COMMAND_IRQ_READY, MtkSdDmaKeepRunning) ==
          MtkSdCommandComplete);
    Request.Index = 25;
    Request.Blocks = 2;
    Request.AutoStop = true;
    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandPending);
    CHECK(Host.Register[BlockCount / 4] == 2 && Host.Register[Command / 4] == 0x12003099);
    CHECK(MtkSdUpdateCommand(&Slot, MTK_SD_COMMAND_IRQ_READY, MtkSdDmaKeepRunning) ==
          MtkSdCommandComplete);
    Request.Blocks = Request.BlockBytes = 0;
    Request.AutoStop = false;
    CHECK(MtkSdIssueCommand(&Slot, &Io, &Request) == MtkSdCommandInvalid);
    CHECK(Host.Commands == 2);
}

int
main(void)
{
    TestResponses();
    TestBusyAndStop();
    TestDataAndErrors();
    TestWriteCommands();
    printf("MSDC command checks passed: %u\n", Checks);
    return 0;
}
