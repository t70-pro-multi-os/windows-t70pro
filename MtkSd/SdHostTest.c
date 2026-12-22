// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SdHost.h"
#include <stdio.h>
#include <stdlib.h>

static unsigned Checks;
#define CHECK(Condition) do {                                               \
    ++Checks;                                                              \
    if (!(Condition)) {                                                     \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #Condition);       \
        exit(1);                                                            \
    }                                                                       \
} while (0)

enum {
    Config = 0, Int = 0x0c, IntEnable = 0x10, Fifo = 0x14, CardConfig = 0x30,
    Status = 0x3c, AdvConfig = 0x64, DmaControl = 0x98, DmaConfig = 0x9c, Patch0 = 0xb0, Patch1 = 0xb4,
    Emmc50Config2 = 0x21c,
    Patch2 = 0xb8, EmmcConfig = 0x208, FifoConfig = 0x228, ClockStable = 0x80,
    CardClock = 2
};

typedef struct {
    uint32_t Registers[FifoConfig / 4 + 1];
    unsigned Writes;
    unsigned PadSetups;
    unsigned Delayed;
    unsigned ClockSwitches;
    unsigned ReadyAt;
    unsigned StableAfter;
    bool Source;
    bool ClockFault;
    bool GateFault;
    bool CoreFault;
    bool FifoFault;
    bool PadFault;
    bool DmaFault;
    bool DmaResets;     /* the core reset ends a DMA that STOP does not */
} HOST;

static uint32_t
Read(void *Context, uint32_t Offset)
{
    HOST *Host = Context;
    CHECK(Offset % 4 == 0 && Offset <= FifoConfig);
    return Host->Registers[Offset / 4];
}

static void
Write(void *Context, uint32_t Offset, uint32_t Value)
{
    HOST *Host = Context;
    uint32_t *Register;

    CHECK(Offset % 4 == 0 && Offset <= FifoConfig);
    ++Host->Writes;
    Register = &Host->Registers[Offset / 4];
    if (Offset == Int) {
        *Register &= ~Value;
        return;
    }
    if (Offset == DmaControl) {
        /* STOP is self-clearing once the DMA engine has stopped. */
        *Register = Host->DmaFault ? Value : (Value & ~2U);
        return;
    }
    if (Offset == Config) {
        CHECK(((Value ^ *Register) & 0x007fff00) == 0 || !Host->Source);
        if ((Value & CardClock) != 0) {
            CHECK(Host->Source && (*Register & ClockStable) != 0);
        }
        Value = (Value & ~ClockStable) | (*Register & ClockStable);
        if ((Value & 4U) != 0 && Host->DmaResets) {
            Host->DmaFault = false;
            Host->Registers[DmaControl / 4] &= ~2U;
        }
    }
    *Register = Value;
}

static void
Fence(void *Context)
{
    CHECK(Context != NULL);
}

static bool
Gate(void *Context, bool Enabled)
{
    HOST *Host = Context;
    ++Host->ClockSwitches;
    /* msdc_set_mclk: the card clock is off and no interrupt is enabled
     * while the source is switched. */
    CHECK((Host->Registers[Config / 4] & CardClock) == 0);
    CHECK(Host->Registers[IntEnable / 4] == 0);
    if (Host->GateFault) {
        return false;
    }
    Host->Source = Enabled;
    Host->ReadyAt = Host->Delayed + Host->StableAfter;
    Host->Registers[Config / 4] &= ~ClockStable;
    return true;
}

static bool
SetPads(void *Context)
{
    HOST *Host = Context;
    CHECK(Host->Source);
    ++Host->PadSetups;
    return !Host->PadFault;
}

static void
Delay(void *Context, uint32_t Microseconds)
{
    HOST *Host = Context;
    /* 1 us between clock-stable reads, 1 ms between reset reads. */
    CHECK(Microseconds == 1 || Microseconds == 1000);
    ++Host->Delayed;
    if (Host->Source && !Host->ClockFault && Host->Delayed >= Host->ReadyAt) {
        Host->Registers[Config / 4] |= ClockStable;
    }
    if (!Host->CoreFault) {
        Host->Registers[Config / 4] &= ~4U;
    }
    if (!Host->FifoFault) {
        Host->Registers[Fifo / 4] &= ~(1U << 31);
    }
}

int
main(void)
{
    HOST Host = {.StableAfter = 3};
    const MTK_SD_DMA_IO Registers = {&Host, Read, Write, Fence};
    const MTK_SD_HOST_IO Io = {&Registers, &Host, Gate, SetPads, Delay};
    uint32_t Actual = UINT32_MAX;
    uint32_t Rate;
    unsigned Writes;
    unsigned Delayed;
    unsigned Switches;

    CHECK(Gate(&Host, true));
    Host.Registers[IntEnable / 4] = 0x1234;
    Host.Registers[Int / 4] = 0x9f00;
    Host.Registers[CardConfig / 4] = 0x97930030;
    Host.Registers[FifoConfig / 4] = 0x53a45678;
    Host.Registers[Patch2 / 4] = 0x204080f0;
    {
        uint32_t Step = UINT32_MAX;
        CHECK(MtkSdResetHostStep(&Io, &Step) && Step == 0);
    }
    CHECK(Host.PadSetups == 1 && Host.Delayed == 2);
    CHECK(Host.Registers[Config / 4] == 9);
    CHECK(Host.Registers[Int / 4] == 0 && Host.Registers[IntEnable / 4] == 0);
    /* mtk-mmc.c msdc_init_hw values for mt6789. */
    CHECK(Host.Registers[Patch0 / 4] == 0x403c0446);
    CHECK(Host.Registers[Patch1 / 4] == 0xffff4309);   /* 0xfffe4089, single burst, STOP_DLY 3, no busy check */
    CHECK(Host.Registers[Patch2 / 4] == 0x308000fe);   /* POP_EN_CNT 8, RESPWAIT 3, CFGCRCSTS, 64G */
    CHECK(Host.Registers[EmmcConfig / 4] == 0x10);
    CHECK(Host.Registers[CardConfig / 4] == 0x03880190); /* SDIO, DTOC 3, WRDTOC 100, one bit */
    CHECK(Host.Registers[FifoConfig / 4] == 0x50a45678);
    CHECK(Host.Registers[AdvConfig / 4] == (1U << 19));
    CHECK(Host.Registers[Status / 4] == (1U << 30));   /* no SPM-MSDC ack wait */
    /* A high-speed AXI setting clears single burst. */
    Host.Registers[Emmc50Config2 / 4] = 0x0f000000;
    CHECK(MtkSdResetHost(&Io) && Host.Registers[Patch1 / 4] == 0xfffe4309);
    Host.Registers[Emmc50Config2 / 4] = 0;
    CHECK(MtkSdResetHost(&Io) && Host.Registers[Patch1 / 4] == 0xffff4309);
    CHECK(Host.PadSetups == 3);
    CHECK(MtkSdSetBusWidth(&Io, 4));
    CHECK(Host.Registers[CardConfig / 4] == 0x03890190);
    CHECK(!MtkSdSetBusWidth(&Io, 8));

    /* msdc_set_buswidth does not wait for the bus and reads nothing back. */
    Host.Registers[Status / 4] |= 3U;
    Delayed = Host.Delayed;
    Writes = Host.Writes;
    CHECK(MtkSdSetBusWidth(&Io, 1) && Host.Delayed == Delayed && Host.Writes == Writes + 1);
    CHECK(Host.Registers[CardConfig / 4] == 0x03880190);
    CHECK(MtkSdSetBusWidth(&Io, 4));
    Host.Registers[Status / 4] = 0;

    CHECK(MtkSdSetCardClock(&Io, 400000, &Actual));
    CHECK(Actual == 382352 && (Host.Registers[Config / 4] & 0xfff00) == 0x1100);
    CHECK((Host.Registers[Config / 4] & (ClockStable | CardClock)) == (ClockStable | CardClock));
    CHECK(Host.Registers[CardConfig / 4] == 0x03890190);
    CHECK(MtkSdSetCardClock(&Io, 25000000, &Actual));
    CHECK(Actual == 13000000 && (Host.Registers[Config / 4] & 0xfff00) == 0);
    /* A clock change leaves the data timeout to the next data request. */
    CHECK(Host.Registers[CardConfig / 4] == 0x03890190);
    for (Rate = 1588; Rate < 25000000; Rate += 8191) {
        CHECK(MtkSdSetCardClock(&Io, Rate, &Actual));
        CHECK(Actual != 0 && Actual <= Rate);
        CHECK(Actual == 13000000 ||
              (uint64_t)(Actual + 1) * (4U * ((Host.Registers[Config / 4] >> 8) & 0xfffU)) > 26000000U);
    }
    /* msdc_set_mclk does not look at the bus or the DMA engine, masks the
     * interrupts for the change and puts them back, and switches off the
     * HS400 clock mode (bit 22). */
    Host.Registers[Status / 4] |= 3U;
    Host.Registers[DmaConfig / 4] = 1;
    Host.Registers[IntEnable / 4] = 0x1100;
    Host.Registers[Config / 4] |= 1U << 22;
    Delayed = Host.Delayed;
    Switches = Host.ClockSwitches;
    CHECK(MtkSdSetCardClock(&Io, 25000000, &Actual) && Actual == 13000000);
    CHECK(Host.Delayed == Delayed + 3 && Host.ClockSwitches == Switches + 2);
    CHECK(Host.Registers[IntEnable / 4] == 0x1100 && (Host.Registers[Config / 4] & (1U << 22)) == 0);
    Host.Registers[Status / 4] = 0;
    Host.Registers[DmaConfig / 4] = 0;
    Host.Registers[IntEnable / 4] = 0;
    /* The clock is stable when MSDC_CFG_CKSTB says so, within the 20 ms of
     * msdc_ungate_clock: 20000 reads a microsecond apart. */
    Host.StableAfter = 19999;
    Delayed = Host.Delayed;
    CHECK(MtkSdSetCardClock(&Io, 400000, &Actual) && Actual == 382352);
    CHECK(Host.Delayed == Delayed + 19999);
    Host.StableAfter = 20000;
    Host.Registers[IntEnable / 4] = 0x100;
    Delayed = Host.Delayed;
    CHECK(!MtkSdSetCardClock(&Io, 25000000, &Actual) && Actual == 382352);
    CHECK(Host.Delayed == Delayed + 20000 && Host.Source);
    CHECK((Host.Registers[Config / 4] & CardClock) == 0 && Host.Registers[IntEnable / 4] == 0x100);
    Host.Registers[IntEnable / 4] = 0;
    Host.StableAfter = 3;
    CHECK(MtkSdSetCardClock(&Io, 25000000, &Actual) && Actual == 13000000);

    /* msdc_timeout_cal: units of 2^20 card clocks, less one, for the mmc
     * core's 100 ms read and 3 s write limits. Nothing else in SDC_CFG moves. */
    Writes = Host.Writes;
    CHECK(MtkSdSetDataTimeout(&Io, 13000000, MTK_SD_READ_TIMEOUT_NS, 0));
    CHECK(Host.Registers[CardConfig / 4] == 0x01890190 && Host.Writes == Writes + 1);
    CHECK(MtkSdSetDataTimeout(&Io, 13000000, MTK_SD_WRITE_TIMEOUT_NS, 0));
    CHECK(Host.Registers[CardConfig / 4] == 0x25890190);
    CHECK(MtkSdSetDataTimeout(&Io, 382352, MTK_SD_READ_TIMEOUT_NS, 0));
    CHECK(Host.Registers[CardConfig / 4] == 0x00890190);
    CHECK(MtkSdSetDataTimeout(&Io, 382352, MTK_SD_WRITE_TIMEOUT_NS, 0));
    CHECK(Host.Registers[CardConfig / 4] == 0x01890190);
    CHECK(MtkSdSetDataTimeout(&Io, 26000000, MTK_SD_READ_TIMEOUT_NS, 0));
    CHECK(Host.Registers[CardConfig / 4] == 0x02890190);
    CHECK(MtkSdSetDataTimeout(&Io, 26000000, MTK_SD_WRITE_TIMEOUT_NS, 0));
    CHECK(Host.Registers[CardConfig / 4] == 0x4b890190);
    CHECK(MtkSdSetDataTimeout(&Io, 50000000, MTK_SD_READ_TIMEOUT_NS, 0));
    CHECK(Host.Registers[CardConfig / 4] == 0x04890190);
    CHECK(MtkSdSetDataTimeout(&Io, 50000000, MTK_SD_WRITE_TIMEOUT_NS, 0));
    CHECK(Host.Registers[CardConfig / 4] == 0x8f890190);
    /* The field holds at most 255 units. */
    CHECK(MtkSdSetDataTimeout(&Io, MTK_SD_MAX_SOURCE_HZ, MTK_SD_WRITE_TIMEOUT_NS, 0));
    CHECK(Host.Registers[CardConfig / 4] == 0xff890190);
    /* Clock counts add to the time: the probe default of msdc_drv_probe,
     * no time and 3 * 2^20 clocks (mtk-mmc.c:4763). */
    CHECK(MtkSdSetDataTimeout(&Io, 13000000, 0, 3U << 20));
    CHECK(Host.Registers[CardConfig / 4] == 0x02890190);
    CHECK(MtkSdSetDataTimeout(&Io, 13000000, MTK_SD_READ_TIMEOUT_NS, 1U << 20));
    CHECK(Host.Registers[CardConfig / 4] == 0x02890190);
    /* One unit or less is field value 0, and so is a stopped clock. */
    CHECK(MtkSdSetDataTimeout(&Io, 13000000, 1, 0));
    CHECK(Host.Registers[CardConfig / 4] == 0x00890190);
    CHECK(MtkSdSetDataTimeout(&Io, 13000000, MTK_SD_WRITE_TIMEOUT_NS, 0));
    CHECK(MtkSdSetDataTimeout(&Io, 0, MTK_SD_WRITE_TIMEOUT_NS, 0));
    CHECK(Host.Registers[CardConfig / 4] == 0x00890190);
    /* A DDR clock mode (CKMOD 2 or 3) doubles the units. */
    Host.Registers[Config / 4] |= 2U << 20;
    CHECK(MtkSdSetDataTimeout(&Io, 13000000, MTK_SD_READ_TIMEOUT_NS, 0));
    CHECK(Host.Registers[CardConfig / 4] == 0x03890190);
    Host.Registers[Config / 4] |= 3U << 20;
    CHECK(MtkSdSetDataTimeout(&Io, 13000000, MTK_SD_WRITE_TIMEOUT_NS, 0));
    CHECK(Host.Registers[CardConfig / 4] == 0x4b890190);
    Host.Registers[Config / 4] &= ~(3U << 20);
    Host.Registers[Config / 4] |= 1U << 20;
    CHECK(MtkSdSetDataTimeout(&Io, 26000000, MTK_SD_READ_TIMEOUT_NS, 0));
    CHECK(Host.Registers[CardConfig / 4] == 0x02890190);
    Host.Registers[Config / 4] &= ~(3U << 20);
    /* A clock above any source, or no register access, writes nothing. */
    Writes = Host.Writes;
    CHECK(!MtkSdSetDataTimeout(&Io, MTK_SD_MAX_SOURCE_HZ + 1U, MTK_SD_READ_TIMEOUT_NS, 0));
    CHECK(!MtkSdSetDataTimeout(NULL, 13000000, MTK_SD_READ_TIMEOUT_NS, 0));
    CHECK(Host.Writes == Writes && Host.Registers[CardConfig / 4] == 0x02890190);

    /* A card clock stop keeps the source running for the dump path. */
    Switches = Host.ClockSwitches;
    CHECK(MtkSdSetCardClock(&Io, 0, &Actual) && Actual == 0 && Host.Source);
    CHECK((Host.Registers[Config / 4] & CardClock) == 0 && Host.ClockSwitches == Switches);

    /* A rate no divider reaches, or one above the slot's limit, writes
     * nothing. */
    Writes = Host.Writes;
    CHECK(!MtkSdSetCardClock(&Io, 1587, &Actual));
    CHECK(!MtkSdSetCardClock(&Io, MTK_SD_MAX_HZ + 1U, &Actual));
    CHECK(Host.Writes == Writes && Actual == 0);

    /* msdc_reset_hw: DMA stop, core reset, DMA stop, FIFO clear, interrupt
     * acknowledge. Clock, bus width and the interrupt enables survive it. */
    CHECK(MtkSdSetCardClock(&Io, 25000000, &Actual) && Actual == 13000000);
    Host.Registers[DmaConfig / 4] = 1;
    Host.Registers[Int / 4] = 0x9f00;
    Host.Registers[IntEnable / 4] = 0x100;
    Rate = Host.Registers[CardConfig / 4];
    Delayed = Host.Delayed;
    Writes = Host.Writes;
    CHECK(MtkSdResetHw(&Io) && Host.Delayed == Delayed + 2 && Host.Writes == Writes + 5);
    CHECK(Host.Registers[Int / 4] == 0 && Host.Registers[IntEnable / 4] == 0x100 &&
          Host.Registers[CardConfig / 4] == Rate && Host.PadSetups == 3);
    CHECK((Host.Registers[Config / 4] & (ClockStable | CardClock | 4U)) == (ClockStable | CardClock));
    CHECK((Host.Registers[DmaControl / 4] & 2U) == 0 && (Host.Registers[Fifo / 4] >> 31) == 0);
    {
        MTK_SD_RESET Reset = {0};
        uint32_t Step;

        Host.DmaFault = true;
        Host.Registers[Int / 4] = 0x9f00;
        Writes = Host.Writes;
        Delayed = Host.Delayed;
        CHECK(MtkSdAdvanceReset(&Io, &Reset, 0, &Step) == MtkSdResetPending && Step == 0);
        CHECK(MtkSdAdvanceReset(&Io, &Reset, 98000, &Step) == MtkSdResetPending);
        CHECK(Host.Writes == Writes + 1 && Host.Delayed == Delayed);
        CHECK(Host.Registers[Int / 4] == 0x9f00);

        Host.DmaFault = false;
        Host.Registers[DmaControl / 4] = 0;
        CHECK(MtkSdAdvanceReset(&Io, &Reset, 99000, &Step) == MtkSdResetPending);
        Host.Registers[Config / 4] &= ~4U;
        CHECK(MtkSdAdvanceReset(&Io, &Reset, 100000, &Step) == MtkSdResetPending);
        Host.Registers[Fifo / 4] = 0;
        CHECK(MtkSdAdvanceReset(&Io, &Reset, 101000, &Step) == MtkSdResetComplete);
        CHECK(Reset.Step == 0 && Step == 0 && Host.Writes == Writes + 5);
        CHECK(Host.Registers[Int / 4] == 0 && Host.Delayed == Delayed);

        Host.Registers[DmaControl / 4] = UINT32_MAX;
        CHECK(MtkSdAdvanceReset(&Io, &Reset, 102000, &Step) == MtkSdResetFailed);
        CHECK(Reset.Step == 0 && Step == 3 && Host.Writes == Writes + 5);
        Host.Registers[DmaControl / 4] = 0;
    }
    Host.Registers[IntEnable / 4] = 0;
    CHECK(!MtkSdResetHw(NULL));
    CHECK(MtkSdSetCardClock(&Io, 0, &Actual) && Actual == 0);
    /* The host reset runs the same sequence with a DMA still active. */
    CHECK(MtkSdResetHost(&Io) && Host.PadSetups == 4);
    Host.Registers[DmaConfig / 4] = 0;

    /* A clock that never turns stable fails the change after 20 ms and
     * leaves the card clock off; the source stays as msdc_set_mclk left it. */
    Host.ClockFault = true;
    Delayed = Host.Delayed;
    CHECK(!MtkSdSetCardClock(&Io, 400000, &Actual));
    CHECK(Host.Delayed == Delayed + 20000 && Host.Source && Actual == 0);
    CHECK((Host.Registers[Config / 4] & CardClock) == 0);
    Host.ClockFault = false;
    Host.GateFault = true;
    Switches = Host.ClockSwitches;
    CHECK(!MtkSdSetCardClock(&Io, 400000, &Actual));
    CHECK(Host.Source && Actual == 0 && Host.ClockSwitches == Switches + 1);
    Host.GateFault = false;

    {
        uint32_t Step;
        Delayed = Host.Delayed;
        Host.DmaFault = true;
        /* A bit that does not clear is read 99 times, 1 ms apart. A STOP
         * that stays set does not hold back the core reset (1 ms here), but
         * fails the reset when it is still set after it. */
        CHECK(!MtkSdResetHostStep(&Io, &Step) && Step == 5);
        CHECK(Host.Delayed == Delayed + 199 && Host.PadSetups == 4);
        CHECK(!MtkSdResetHw(&Io) && Host.Delayed == Delayed + 398);
        Host.DmaResets = true;
        Delayed = Host.Delayed;
        CHECK(MtkSdResetHw(&Io) && !Host.DmaFault && Host.Delayed == Delayed + 101);
        CHECK((Host.Registers[DmaControl / 4] & 2U) == 0);
        Host.DmaResets = false;
        Delayed = Host.Delayed;
        Host.CoreFault = true;
        CHECK(!MtkSdResetHostStep(&Io, &Step) && Step == 4);
        CHECK(Host.Delayed == Delayed + 99 && Host.PadSetups == 4);
        Host.CoreFault = false;
        Host.FifoFault = true;
        Delayed = Host.Delayed;
        CHECK(!MtkSdResetHostStep(&Io, &Step) && Step == 6);
        CHECK(Host.Delayed == Delayed + 100 && Host.PadSetups == 4);
        Host.FifoFault = false;
        Host.PadFault = true;
        CHECK(!MtkSdResetHostStep(&Io, &Step) && Step == 10);
        CHECK(Host.PadSetups == 5);
        Host.PadFault = false;
    }
    CHECK(MtkSdResetHost(&Io));
    CHECK(MtkSdSetCardClock(&Io, 400000, &Actual) && Actual == 382352);
    CHECK(Host.PadSetups == 6);
    printf("MSDC clock and reset checks passed: %u\n", Checks);
    return 0;
}
