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
    Config = 0, IoConfig = 4, Int = 0x0c, IntEnable = 0x10, Fifo = 0x14, CardConfig = 0x30,
    Status = 0x3c, AdvConfig = 0x64, DmaControl = 0x98, DmaConfig = 0x9c, Patch0 = 0xb0, Patch1 = 0xb4,
    Emmc50Config2 = 0x21c,
    Patch2 = 0xb8, EmmcConfig = 0x208, FifoConfig = 0x228, ClockStable = 0x80,
    CardClock = 2
};

typedef struct {
    uint32_t Registers[FifoConfig / 4 + 1];
    uint32_t Top[2];    /* EMMC_TOP_CONTROL and EMMC_TOP_CMD */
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
WriteTop(void *Context, uint32_t Offset, uint32_t Value)
{
    HOST *Host = Context;
    CHECK(Offset == 0 || Offset == 4);
    Host->Top[Offset / 4] = Value;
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

/* The rates of the four card modes from the source SCFR reports on this
 * tablet, MSDCPLL_D2 at 192 MHz, with the data timeouts of
 * msdc_timeout_cal for the clock that runs. */
static void
CheckCardModes(HOST *Host, const MTK_SD_HOST_IO *Io)
{
    static const struct {
        uint32_t Requested, Actual, Clock;
        uint8_t Read, Write;
    } Modes[] = {
        {400000, 400000, 120U << 8, 0, 1},      /* identification */
        {25000000, 24000000, 2U << 8, 2, 69},
        {50000000, 48000000, 1U << 8, 4, 143},
        {100000000, 96000000, 0, 9, 255},       /* SDR50: CKMOD 0, source / 2 */
        {200000000, 192000000, 1U << 20, 19, 255}, /* SDR104: CKMOD 1, no divider */
    };
    uint32_t Actual;

    for (unsigned Index = 0; Index < sizeof(Modes) / sizeof(Modes[0]); ++Index) {
        CHECK(MtkSdSetCardClockWithSource(Io, 192000000, Modes[Index].Requested, &Actual));
        CHECK(Actual == Modes[Index].Actual && Actual <= Modes[Index].Requested);
        CHECK((Host->Registers[Config / 4] & 0x7fff00) == Modes[Index].Clock);
        CHECK(MtkSdSetDataTimeout(Io, Actual, MTK_SD_READ_TIMEOUT_NS, 0));
        CHECK((Host->Registers[CardConfig / 4] >> 24) == Modes[Index].Read);
        CHECK(MtkSdSetDataTimeout(Io, Actual, MTK_SD_WRITE_TIMEOUT_NS, 0));
        CHECK((Host->Registers[CardConfig / 4] >> 24) == Modes[Index].Write);
    }
    CHECK(!MtkSdSetCardClockWithSource(Io, 0, 25000000, &Actual));
    CHECK(!MtkSdSetCardClockWithSource(Io, MTK_SD_MAX_SOURCE_HZ + 1U, 25000000, &Actual));
}

static void
SetField(uint32_t *Register, uint32_t Mask, uint32_t Value)
{
    *Register = (*Register & ~Mask) | (Value * (Mask & (0U - Mask)));
}

/* Every delay on both edges against msdc_set_cmd_delay and
 * msdc_set_data_delay (mtk-mmc.c:2890-2936) with the fields of
 * mtk-mmc.h:367-380, on top of what msdc_init_hw leaves in EMMC_TOP. */
static void
CheckSampling(HOST *Host, const MTK_SD_HOST_IO *Io)
{
    MTK_SD_HOST_IO NoTop = *Io;

    for (unsigned Case = 0; Case < 2U * MTK_SD_DELAYS; ++Case) {
        const bool Falling = Case >= MTK_SD_DELAYS;
        const uint32_t Delay = Case % MTK_SD_DELAYS;
        uint32_t Control = (1U << 15) | (1U << 13), Command = 1U << 11;
        uint32_t Before[FifoConfig / 4 + 1];

        SetField(&Control, 0x1fU << 7, Delay < 32 ? Delay : 31);
        SetField(&Control, 0x1fU << 2, Delay < 32 ? 0 : Delay - 32);
        SetField(&Control, 1U << 12, Delay >= 32);
        SetField(&Command, 0x1fU << 5, Delay < 32 ? Delay : 31);
        SetField(&Command, 0x1fU, Delay < 32 ? 0 : Delay - 32);
        SetField(&Command, 1U << 10, Delay >= 32);
        for (unsigned Index = 0; Index <= FifoConfig / 4; ++Index) {
            Before[Index] = Host->Registers[Index];
        }
        SetField(&Before[IoConfig / 4], 1U << 1, Falling);
        SetField(&Before[Patch0 / 4], 1U << 3, Falling);
        SetField(&Before[Patch2 / 4], 1U << 25, Falling);
        MtkSdSetSampling(Io, Falling, Delay);
        CHECK(Host->Top[0] == Control && Host->Top[1] == Command);
        for (unsigned Index = 0; Index <= FifoConfig / 4; ++Index) {
            CHECK(Host->Registers[Index] == Before[Index]);
        }
    }
    /* Rising edge and no delay is what the reset leaves (SDTC, msdc_init_hw). */
    MtkSdSetSampling(Io, false, 0);
    CHECK(Host->Top[0] == 0xa000 && Host->Top[1] == 0x800);
    CHECK(Host->Registers[IoConfig / 4] == 0 && Host->Registers[Patch0 / 4] == 0x403c0446 &&
          Host->Registers[Patch2 / 4] == 0x308000fe);
    NoTop.WriteTop = NULL;
    MtkSdSetSampling(&NoTop, true, 5);
    CHECK(Host->Top[0] == 0xa000 && Host->Registers[IoConfig / 4] == 2);
    MtkSdSetSampling(Io, false, 0);
}

/* get_best_delay with get_delay_len (mtk-mmc.c:2829-2888), full_scan 0. */
static MTK_SD_WINDOW
StockBestDelay(uint64_t Pass)
{
    MTK_SD_WINDOW Best = {0};
    uint32_t Start = 0, Length;

    while (Start < 64) {
        for (Length = 0; Length < 64 - Start && (Pass & (1ULL << (Start + Length))) != 0; ++Length) {
        }
        if (Best.Length < Length) {
            Best.Start = Start;
            Best.Length = Length;
        }
        Start += Length ? Length : 1;
        if (Length >= 12 && Best.Start < 4) {
            break;
        }
    }
    Best.Delay = (Best.Start == 0 ? Best.Length / 3 : Best.Start + Best.Length / 2) % 64;
    return Best;
}

static uint64_t
Run(uint32_t Start, uint32_t Length)
{
    return (Length >= 64 ? ~0ULL : (1ULL << Length) - 1ULL) << Start;
}

static void
CheckWindow(uint64_t Pass, uint32_t Start, uint32_t Length, uint32_t Delay, bool Wide)
{
    const MTK_SD_WINDOW Window = MtkSdBestWindow(Pass);

    CHECK(Window.Start == Start && Window.Length == Length && Window.Delay == Delay);
    CHECK(MtkSdWindowIsWide(&Window) == Wide);
}

static void
CheckBestWindow(void)
{
    uint64_t Seed = 0x9e3779b97f4a7c15ULL;

    CheckWindow(0, 0, 0, 0, false);
    CheckWindow(~0ULL, 0, 64, 21, true);
    CheckWindow(Run(0, 3), 0, 3, 1, false);
    CheckWindow(Run(0, 4), 0, 4, 1, true);
    CheckWindow(Run(1, 11), 1, 11, 6, false);
    CheckWindow(Run(1, 12), 1, 12, 7, true);
    CheckWindow(Run(63, 1), 63, 1, 63, false);
    /* The first of equal runs, and a wide run from the first four delays
     * even when a longer one follows. */
    CheckWindow(Run(5, 8) | Run(20, 8), 5, 8, 9, false);
    CheckWindow(Run(3, 12) | Run(20, 30), 3, 12, 9, true);
    CheckWindow(Run(4, 12) | Run(20, 30), 20, 30, 35, true);
    for (unsigned Start = 0; Start < 64; ++Start) {
        for (unsigned Length = 1; Length <= 64 - Start; ++Length) {
            const MTK_SD_WINDOW Stock = StockBestDelay(Run(Start, Length));
            CheckWindow(Run(Start, Length), Start, Length, Stock.Delay,
                        Length >= 12 || (Start == 0 && Length >= 4));
        }
    }
    for (unsigned Index = 0; Index < 20000; ++Index) {
        MTK_SD_WINDOW Stock;
        uint64_t Pass;

        Seed ^= Seed << 13;
        Seed ^= Seed >> 7;
        Seed ^= Seed << 17;
        Pass = Seed | (Index % 3 == 0 ? 0 : (Seed >> 9)) | (Index % 3 != 2 ? 0 : (Seed << 5) | (Seed >> 21));
        Stock = StockBestDelay(Pass);
        CheckWindow(Pass, Stock.Start, Stock.Length, Stock.Delay,
                    Stock.Length >= 12 || (Stock.Start == 0 && Stock.Length >= 4));
    }
}

int
main(void)
{
    HOST Host = {.StableAfter = 3};
    const MTK_SD_DMA_IO Registers = {&Host, Read, Write, Fence};
    const MTK_SD_HOST_IO Io = {&Registers, &Host, Gate, SetPads, Delay, WriteTop};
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
    Host.Registers[Patch2 / 4] = 0x224080f0;   /* a tuning before left the CRC status on the falling edge */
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
    MTK_SD_TIMEOUT_CACHE Cache = {0};
    Writes = Host.Writes;
    CHECK(MtkSdApplyTimeout(&Io, 26000000, MTK_SD_READ_TIMEOUT_NS, 0, &Cache));
    CHECK(Host.Writes == Writes && Cache.Units == 3);
    Host.Registers[CardConfig / 4] &= 0xffffff;
    CHECK(MtkSdApplyTimeout(&Io, 26000000, MTK_SD_READ_TIMEOUT_NS, 0, &Cache));
    CHECK(Host.Writes == Writes + 1 && Host.Registers[CardConfig / 4] == 0x02890190);
    Host.Registers[Config / 4] |= 2U << 20;
    CHECK(MtkSdApplyTimeout(&Io, 26000000, MTK_SD_READ_TIMEOUT_NS, 0, &Cache));
    CHECK(Host.Registers[CardConfig / 4] == 0x05890190);
    Host.Registers[Config / 4] &= ~(3U << 20);
    CHECK(MtkSdApplyTimeout(&Io, 13000000, MTK_SD_READ_TIMEOUT_NS, 0, &Cache));
    CHECK(Host.Registers[CardConfig / 4] == 0x01890190);
    CHECK(MtkSdApplyTimeout(&Io, 26000000, MTK_SD_READ_TIMEOUT_NS, 0, &Cache));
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
    CheckCardModes(&Host, &Io);
    CheckSampling(&Host, &Io);
    CheckBestWindow();
    printf("MSDC clock and reset checks passed: %u\n", Checks);
    return 0;
}
