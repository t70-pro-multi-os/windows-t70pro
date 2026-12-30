// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * The second half of DriverTest.c: an SD card on MSDC1 and sdport around the
 * slot, in place of answers a test writes into the registers. A failed check
 * is reported as line 100000 + its line here.
 *
 * The card keeps to the SD Physical Layer specification as far as sdport and
 * the slot use it: which command it answers in which state (table 4-35), what
 * CMD0 and a lost supply do to its width, bus speed mode and signalling, and
 * from which sampling points a mode above 52 MHz can be read. sdport repeats the
 * calls of sdport.sys 26300 and dumpsdport.sys (offsets in the comments), its
 * request timer included. Data moves through the real descriptor chains.
 */
#undef CHECK
#define CHECK(Condition) do { \
    ++MtkSdAssertionCount; \
    if (!(Condition) && Failure == 0) { Failure = 100000U + __LINE__; } \
} while (0)

#define SIM_SOURCE_HZ 192000000U /* MSDCPLL_D2, what SCOP(1) selects */
#define SIM_LBA 0x1000U
#define SIM_BLOCKS 512U
#define SIM_MEMORY 0x81000000U
#define SIM_MEMORY_BYTES (SIM_BLOCKS * 512U)
#define SIM_NEVER MAXULONGLONG
#define SIM_BITS(First, Last) ((~0ULL >> (63U - (Last))) & (~0ULL << (First)))

enum { SimIdle, SimReady, SimIdent, SimStby, SimTran, SimData, SimRcv, SimPrg };

static struct {
    BOOLEAN Gone;           /* pulled */
    BOOLEAN V18;            /* signals at 1.8 V */
    BOOLEAN App;            /* CMD55 came last */
    BOOLEAN Wide;           /* ACMD6: four bits */
    UCHAR State;            /* CURRENT_STATE */
    UCHAR Mode;             /* function of CMD6 group 1 */
    UCHAR Modes;            /* bit n: function n, those from 2 on at 1.8 V only */
    BOOLEAN S18RSeen;
    BOOLEAN S18AAccepted;
    USHORT Rca, LastRca;
    ULONG Serial;
    ULONG Polls;            /* ACMD41 answered before it is ready */
    ULONGLONG BusyUntil;
    ULONGLONG Window[2][2]; /* SDR50, SDR104 and rising, falling edge: the delays that read it */
    BOOLEAN DataOnly;       /* its answers read at every delay */
} Sim;
static BOOLEAN HostV18;     /* VMC at 1.8 V; the firmware's choice */
static struct {
    ULONG Lose, Damage;     /* the n-th command from now gets lost, or its answer damaged */
    ULONG Times;            /* and so many after it */
    ULONG HitIndex;         /* which one was the first */
    ULONG GoodData;         /* after so many data phases */
    ULONG BadData;          /* so many end with a CRC error */
    ULONG ProgramUs;        /* what every write programs */
    ULONG DataUs;
} Fault;
static struct {
    BOOLEAN Open, Write, Multi, AutoStop;
    BOOLEAN Running;        /* the host takes part */
    BOOLEAN Loose;          /* it let go of a block that the card is sending */
    PUCHAR Card;
    ULONG Bytes;
    ULONGLONG Due;
    UCHAR Small[SD_BLOCK_BYTES];
} SimXfer;
static UCHAR SimStore[SIM_BLOCKS * 512U];
static DECLSPEC_ALIGN(16) UCHAR SimMemory[SIM_MEMORY_BYTES];
static UCHAR SimSeed;

static ULONG
SimHz(void)
{
    const ULONG Config = Registers[MSDC_CFG / 4];
    const ULONG Divider = (Config >> 8) & 0xfffU;

    return (Config & MSDC_CARD_CLOCK) == 0 ? 0 : ((Config >> 20) & 3U) == 1U ? SIM_SOURCE_HZ :
           Divider == 0 ? SIM_SOURCE_HZ / 2U : SIM_SOURCE_HZ / (4U * Divider);
}

/* Up to 25 MHz every delay reads the card, up to 52 MHz the reset defaults do
 * (mtk-mmc.c:1326-1350), above that a delay in the mode's window. */
static BOOLEAN
SimSampled(void)
{
    const BOOLEAN Falling = (Registers[0x004U / 4] & 2U) != 0;
    const ULONG Delay = (Top[0] & (1U << 12)) != 0 ? 32U + ((Top[0] >> 2) & 31U) : (Top[0] >> 7) & 31U;
    const ULONG CommandDelay = (Top[1] & (1U << 10)) != 0 ? 32U + (Top[1] & 31U) : (Top[1] >> 5) & 31U;

    CHECK(((Registers[TEST_PATCH0 / 4] & 8U) != 0) == Falling &&
          ((Registers[0x0b8U / 4] & (1U << 25)) != 0) == Falling && CommandDelay == Delay);
    if (SimHz() <= 52000000U) {
        return !Falling && (Delay == 0 || SimHz() <= 25000000U);
    }
    return ((Sim.Window[Sim.Mode == SdModeSdr104][Falling] >> Delay) & 1U) != 0;
}

/* The memory behind a bus address. */
static PUCHAR
SimAt(ULONGLONG Address, ULONG Bytes)
{
    if (Address >= 0x80000000ULL && Address + Bytes <= 0x80000000ULL + sizeof(Common)) {
        return Common + (Address - 0x80000000ULL);
    }
    if (Address >= SIM_MEMORY && Address + Bytes <= SIM_MEMORY + sizeof(SimMemory)) {
        return SimMemory + (Address - SIM_MEMORY);
    }
    if (Address >= TEST_DUMP_TABLE && Address + Bytes <= TEST_DUMP_TABLE + sizeof(DumpDescriptors)) {
        return DumpDescriptors + (Address - TEST_DUMP_TABLE);
    }
    CHECK(FALSE);
    return NULL;
}

static ULONG
SimWord(const UCHAR *Bytes)
{
    return Bytes[0] | ((ULONG)Bytes[1] << 8) | ((ULONG)Bytes[2] << 16) | ((ULONG)Bytes[3] << 24);
}

/* A descriptor as the engine checks and reads it (mtk-mmc.c msdc_dma_setup):
 * 16 bytes that add up to 0xff, address bits 35:32 in the flags word. */
static const UCHAR *
SimDescriptor(ULONGLONG Address)
{
    const UCHAR *Bytes = SimAt(Address, 16);
    UCHAR Sum = 0;

    for (ULONG I = 0; Bytes != NULL && I < 16U; ++I) {
        Sum = (UCHAR)(Sum + Bytes[I]);
    }
    CHECK(Bytes == NULL || Sum == 0xffU);
    return Sum == 0xffU ? Bytes : NULL;
}

static void
SimMove(void)
{
    const UCHAR *D = SimDescriptor(Registers[TEST_DMA_ADDRESS / 4] | (ULONGLONG)(Registers[0x08cU / 4] & 0xfU) << 32);
    ULONG Moved = 0;

    CHECK(D != NULL && (D[0] & 3U) == 3U); /* a general descriptor of hardware's with a buffer list */
    D = D == NULL ? NULL : SimDescriptor(SimWord(D + 8) | (ULONGLONG)(D[3] >> 4) << 32);
    while (D != NULL) {
        const ULONG Length = SimWord(D + 12) & 0xffffffU;
        const PUCHAR Memory = SimAt(SimWord(D + 8) | (ULONGLONG)(D[3] >> 4) << 32, Length);

        CHECK(Memory != NULL && Moved + Length <= SimXfer.Bytes);
        if (Memory == NULL || Moved + Length > SimXfer.Bytes) {
            return;
        }
        if (SimXfer.Write) {
            RtlCopyMemory(SimXfer.Card + Moved, Memory, Length);
        } else {
            RtlCopyMemory(Memory, SimXfer.Card + Moved, Length);
        }
        Moved += Length;
        D = (D[0] & 1U) != 0 ? NULL : SimDescriptor(SimWord(D + 4) | (ULONGLONG)(D[3] & 0xfU) << 32);
    }
    CHECK(Moved == SimXfer.Bytes);
}

/* The end of a transfer: with its last block or CMD12 the card is back in TRAN,
 * or programs. */
static void
SimEnd(void)
{
    Sim.State = SimXfer.Write ? SimPrg : SimTran;
    Sim.BusyUntil = Now + Fault.ProgramUs * 10ULL;
    SimXfer.Open = SimXfer.Loose = FALSE;
}

static void
SimFinish(void)
{
    const BOOLEAN Width = Sim.Wide == ((Registers[TEST_SDC_CFG / 4] & TEST_SDC_WIDTH_MASK) == (1U << 16));
    const BOOLEAN Good = Width && SimSampled() && (Fault.BadData == 0 || Fault.GoodData != 0);

    SimXfer.Running = FALSE;
    if (Fault.GoodData != 0) {
        --Fault.GoodData;
    } else if (Fault.BadData != 0) {
        --Fault.BadData;
    }
    if (!Good) {
        Registers[MSDC_INT / 4] |= MTK_SD_DMA_IRQ_CRC;
        if (!SimXfer.Multi) {
            SimXfer.Write = FALSE; /* the card drops the block */
            SimEnd();
        }
        return;
    }
    if ((Registers[MSDC_CFG / 4] & MSDC_CFG_PIO) != 0) {
        RtlCopyMemory(FifoRx, SimXfer.Card, SimXfer.Bytes);
        FifoRxBytes = SimXfer.Bytes;
        FifoRxRead = 0;
    } else {
        SimMove();
    }
    Registers[MSDC_INT / 4] |= MTK_SD_DMA_IRQ_COMPLETE;
    if (SimXfer.AutoStop) {
        Registers[SDC_ACMD_RESP / 4] = (ULONG)Sim.State << 9;
        Registers[MSDC_INT / 4] |= MSDC_AUTO_STOP_OK;
    }
    if (!SimXfer.Multi || SimXfer.AutoStop) {
        SimEnd();
    }
}

static void
SimAdvance(void)
{
    if (SimXfer.Running && Now >= SimXfer.Due) {
        SimFinish();
    } else if (SimXfer.Loose && Now >= SimXfer.Due) {
        SimEnd();
    }
    if (Sim.State == SimPrg && Now >= Sim.BusyUntil) {
        Sim.State = SimTran;
    }
    Registers[MSDC_PS / 4] = Sim.State == SimPrg ? 0 : MSDC_DAT0;
}

/* The host lets go of the data. A card sends a single block to its end. */
static void
SimAbort(void)
{
    if (SimXfer.Open && !SimXfer.Multi && !SimXfer.Write) {
        SimXfer.Loose = TRUE;
        SimXfer.Due = SimXfer.Running ? SimXfer.Due : Now + Fault.DataUs * 10ULL;
    }
    SimXfer.Running = FALSE;
    FifoRxBytes = FifoRxRead = 0;
}

static void
SimStartDma(void)
{
    CHECK(SimXfer.Open && !SimXfer.Running);
    SimXfer.Running = SimXfer.Open;
    SimXfer.Due = Now + Fault.DataUs * 10ULL;
}

/* The supply went away and came back: 3.3 V, idle, nothing kept. */
static void
SimPowerLost(void)
{
    Sim.State = SimIdle;
    Sim.V18 = HostV18 = Sim.Wide = Sim.App = FALSE;
    Sim.Mode = SdModeNormal;
    Sim.Rca = 0;
    SimXfer.Open = SimXfer.Running = SimXfer.Loose = FALSE;
}

static BOOLEAN
SimOpen(PUCHAR Card, ULONG Bytes, BOOLEAN Write, BOOLEAN Multi)
{
    const ULONG Raw = Registers[TEST_COMMAND / 4];

    CHECK(((Raw >> 16) & 0xfffU) * Registers[0x050U / 4] == Bytes && ((Raw & (1U << 13)) != 0) == Write &&
          ((Raw & (1U << 12)) != 0) == Multi);
    if (Sim.State != SimTran) {
        return FALSE;
    }
    SimXfer.Open = TRUE;
    SimXfer.Card = Card;
    SimXfer.Bytes = Bytes;
    SimXfer.Write = Write;
    SimXfer.Multi = Multi;
    SimXfer.AutoStop = (Raw & (1U << 28)) != 0;
    Sim.State = Write ? SimRcv : SimData;
    if ((Registers[MSDC_CFG / 4] & MSDC_CFG_PIO) != 0) {
        CHECK(!Write && Bytes <= sizeof(FifoRx));
        SimStartDma(); /* the FIFO takes the data as it comes */
    }
    return TRUE;
}

/* FALSE: the card says nothing. */
static BOOLEAN
SimAnswer(ULONG Index, ULONG Argument, ULONG *Answer)
{
    static const UCHAR Pattern[SD_BLOCK_BYTES] = { /* SD 3.01, 4.2.4.5 */
        0xff, 0x0f, 0xff, 0x00, 0xff, 0xcc, 0xc3, 0xcc, 0xc3, 0x3c, 0xcc, 0xff, 0xfe, 0xff, 0xfe, 0xef,
        0xff, 0xdf, 0xff, 0xdd, 0xff, 0xfb, 0xff, 0xfb, 0xbf, 0xff, 0x7f, 0xff, 0x77, 0xf7, 0xbd, 0xef,
        0xff, 0xf0, 0xff, 0xf0, 0x0f, 0xfc, 0xcc, 0x3c, 0xcc, 0x33, 0xcc, 0xcf, 0xff, 0xef, 0xff, 0xee,
        0xff, 0xfd, 0xff, 0xfd, 0xdf, 0xff, 0xbf, 0xff, 0xbb, 0xff, 0xf7, 0xff, 0xf7, 0x7f, 0x7b, 0xde,
    };
    const BOOLEAN App = Sim.App, Mine = Argument >> 16 == Sim.Rca, Tran = Sim.State == SimTran;
    const ULONG Blocks = Registers[0x050U / 4];
    ULONG Function, Modes;

    Sim.App = FALSE;
    Answer[0] = ((ULONG)Sim.State << 9) | (Tran ? SD_R1_READY_FOR_DATA : 0) | (App ? 0x20U : 0);
    if (App) {
        switch (Index) {
        case 6:
            Sim.Wide = Tran ? (Argument & 3U) == 2U : Sim.Wide;
            return Tran;
        case 41:
            Answer[0] = 0x00ff8000U;
            if (Sim.State != SimIdle || (Argument & 0xff8000U) == 0) {
                return Sim.State == SimIdle; /* argument 0 only asks */
            }
            if (Sim.Polls != 0) {
                --Sim.Polls;
                return TRUE;
            }
            Sim.State = SimReady;
            Answer[0] |= 0xc0000000U;
            if ((Argument & 0x01000000U) != 0) {
                Sim.S18RSeen = TRUE;
                if (!Sim.V18 && Sim.Modes > 3U) {
                    Answer[0] |= 0x01000000U;
                    Sim.S18AAccepted = TRUE;
                }
            }
            return TRUE;
        case 42:
            return Tran;
        case 51:
            return SimOpen(SimXfer.Small, 8, FALSE, FALSE);
        default:
            break;
        }
    }
    switch (Index) {
    case 0:
        Sim.State = SimIdle;
        Sim.Mode = SdModeNormal;
        Sim.Wide = FALSE;
        Sim.Rca = 0;
        SimXfer.Open = SimXfer.Loose = FALSE;
        return FALSE;
    case 2:
        Answer[0] = Sim.Serial;
        Answer[3] = 0xfe343253U;
        return Sim.State == SimReady ? (Sim.State = SimIdent, TRUE) : FALSE;
    case 3:
        if (Sim.State != SimIdent && Sim.State != SimStby) {
            return FALSE;
        }
        Answer[0] |= (ULONG)(Sim.LastRca = (USHORT)(Sim.LastRca + 0x1111U)) << 16;
        Sim.Rca = Sim.LastRca;
        Sim.State = SimStby;
        return TRUE;
    case 6:
        Function = Argument & 0xfU;
        Modes = Sim.V18 ? Sim.Modes : Sim.Modes & 3U;
        if (!SimOpen(SimXfer.Small, 64, FALSE, FALSE)) {
            return FALSE;
        }
        RtlZeroMemory(SimXfer.Small, sizeof(SimXfer.Small));
        Function = Function == 0xfU ? Sim.Mode : (Modes >> Function) & 1U ? Function : 0xfU;
        SimXfer.Small[1] = Function == 0xfU ? 0 : 100; /* mA; 0: refused */
        SimXfer.Small[13] = (UCHAR)Modes;
        SimXfer.Small[16] = (UCHAR)Function;
        if ((Argument & 0x80000000U) != 0 && Function != 0xfU) {
            Sim.Mode = (UCHAR)Function;
        }
        return TRUE;
    case 7:
        if (!Mine) {
            Sim.State = Sim.State > SimStby ? SimStby : Sim.State;
            return FALSE;
        }
        return Sim.State == SimStby ? (Sim.State = SimTran, TRUE) : FALSE;
    case 8:
        Answer[0] = Argument & 0xfffU;
        return Sim.State == SimIdle;
    case 9: case 10:
        return Sim.State == SimStby && Mine;
    case 12:
        if (Sim.State != SimData && Sim.State != SimRcv) {
            return FALSE;
        }
        SimEnd();
        return TRUE;
    case 13:
        return Sim.State >= SimStby && Mine;
    case 17: case 18: case 24: case 25:
        CHECK(Argument >= SIM_LBA && Argument - SIM_LBA + Blocks <= SIM_BLOCKS);
        return SimOpen(SimStore + (Argument - SIM_LBA) * 512U, Blocks * 512U, Index >= 24U, (Index & 1U) == Index / 24U);
    case 19:
        RtlCopyMemory(SimXfer.Small, Pattern, sizeof(Pattern));
        return Sim.V18 && Sim.Mode >= SdModeSdr50 && SimOpen(SimXfer.Small, 64, FALSE, FALSE);
    case 32: case 33:
        return Tran;
    case 38:
        Sim.State = Tran ? SimPrg : Sim.State;
        Sim.BusyUntil = Now + Fault.ProgramUs * 10ULL;
        return Tran;
    case 55:
        Sim.App = Mine && Sim.State != SimReady && Sim.State != SimIdent;
        Answer[0] |= 0x20U;
        return Sim.App;
    default:
        return FALSE;
    }
}

/* The count of Fault.Lose or Fault.Damage goes on with this command. */
static BOOLEAN
SimHit(ULONG *Count, ULONG Index)
{
    if (*Count == 0 || --*Count != 0) {
        return FALSE;
    }
    if (Fault.HitIndex == MAXULONG) {
        Fault.HitIndex = Index;
    }
    if (Fault.Times != 0) {
        --Fault.Times;
        *Count = 1;
    }
    return TRUE;
}

/* SDC_CMD was written. A card does not follow a clock its state or mode does
 * not allow, nor a host that signals at another voltage. */
static void
SimCommand(ULONG Raw)
{
    static const ULONG MaxHz[] = {25000000U, 50000000U, 100000000U, 208000000U};
    const ULONG Response = (Raw >> 7) & 7U;
    ULONG Answer[4] = {0};
    BOOLEAN Lost, Damaged;

    SimAdvance();
    CHECK(SimHz() != 0);
    Lost = SimHit(&Fault.Lose, Raw & 0x3fU);
    Damaged = SimHit(&Fault.Damage, Raw & 0x3fU);
    if (Lost || Sim.Gone || Sim.V18 != HostV18 ||
        SimHz() > (Sim.State < SimStby ? 400000U : MaxHz[Sim.Mode]) ||
        !SimAnswer(Raw & 0x3fU, Registers[TEST_ARGUMENT / 4], Answer)) {
        Registers[MSDC_INT / 4] |= Response == 0 ? MTK_SD_COMMAND_IRQ_READY : MTK_SD_COMMAND_IRQ_TIMEOUT;
        return;
    }
    for (ULONG I = 0; I < 4U; ++I) {
        Registers[TEST_RESPONSE / 4 + I] = Answer[I];
    }
    /* R3 has no CRC. */
    Registers[MSDC_INT / 4] |= Response != 0 && Response != 3U && (Damaged || !(SimSampled() || Sim.DataOnly)) ?
                               MTK_SD_COMMAND_IRQ_CRC : MTK_SD_COMMAND_IRQ_READY;
}

/* sdport's side: what it keeps of the card, and its request timer. */
static struct {
    SDPORT_CAPABILITIES Caps;
    ULONG Rca, Ocr;
    ULONG Support;          /* CMD6 mode 0 group 1 support (slot+0xcc), cached by SDPORT */
    ULONG MaxKhz;           /* slot+0xe0 */
    ULONGLONG Due;
    BOOLEAN Expired;        /* its timer ended the last phase */
    BOOLEAN Hold;           /* the slot's DPC comes 10 ms before the timer */
    BOOLEAN RefreshModesOnD0;
} Port;
static union {
    SCATTER_GATHER_LIST List;
    UCHAR Bytes[sizeof(SCATTER_GATHER_LIST) + 40 * sizeof(SCATTER_GATHER_ELEMENT)];
} SimSg;

/* What happens next to the slot before Limit: its DPC, an MSDC1 interrupt or its
 * timer. While nothing is due the polls are left out, up to 2 ms before the
 * card or a limit of the slot is. FALSE: Limit came first. */
static BOOLEAN
SimStep(ULONGLONG Limit)
{
    ULONG Events, Errors;
    BOOLEAN Changed, Sdio, Tuning;

    SimAdvance();
    if (!Queued && (Registers[MSDC_INTEN / 4] & Registers[MSDC_INT / 4]) != 0) {
        Irql = (KIRQL)4;
        CHECK(Api.Interrupt(Slot, &Events, &Errors, &Changed, &Sdio, &Tuning) && Queued);
        Irql = PASSIVE_LEVEL;
    }
    if (!Queued) {
        const ULONGLONG Data = SimXfer.Running ? SimXfer.Due : SIM_NEVER;
        const ULONGLONG Busy = Sim.State == SimPrg ? Sim.BusyUntil : SIM_NEVER;
        const ULONGLONG Own = Slot->Deadline > Now ? min(Slot->Deadline, Slot->RequestEnd) : SIM_NEVER;
        const ULONGLONG Event = min(min(Data, Busy), min(Own, Limit));
        ULONGLONG Next = Timer ? HrDue : SIM_NEVER;

        if (Timer && Event > Next + 30000U) {
            Next = Event - 20000U;
        }
        Next = max(min(Next, Data), Now);
        if (Next >= Limit) {
            Now = Limit;
            return FALSE;
        }
        Now = Next;
        if (!Timer || Now < HrDue) {
            return TRUE; // the data is there, and its interrupt comes with the next step
        }
        Timer = FALSE;
        Irql = DISPATCH_LEVEL;
        HrCallback((PEX_TIMER)&HrToken, HrContext);
        CHECK(Queued);
    }
    if (Port.Hold && Request.Type == SdRequestTypeStartTransfer) {
        Port.Hold = FALSE;
        Now = Limit - 100000U;
    }
    Irql = DISPATCH_LEVEL;
    Queued = FALSE;
    TimerDpc(&Slot->Dpc, TimerContext, NULL, NULL);
    Irql = PASSIVE_LEVEL;
    return TRUE;
}

/* SdhostIssueRequest for one phase of the request (0x2bd8): its KTIMER of 10 s
 * with data and 1 s without counts from the last clock tick, and a completion
 * after it is up would end the next request's IRP. */
static NTSTATUS
PortPhase(void)
{
    const ULONG Before = Completions;

    Port.Due = QueryTime() + (Request.Command.TransferType > SdTransferTypeNone ? 100000000ULL : 10000000ULL);
    Port.Expired = FALSE;
    CHECK(Issue() == STATUS_PENDING);
    while (Completions == Before) {
        if (!SimStep(Port.Due)) {
            Port.Expired = TRUE;
            return STATUS_IO_TIMEOUT;
        }
    }
    CHECK(Completions == Before + 1 && Completed == &Request && Now < Port.Due);
    return CompletionStatus;
}

/* A request with everything sdport does for it. A failed one goes through
 * SdhostErrorRecoveryWorker (0x9fc0): it resets the command and, with data, the
 * data path, and completes the IRP itself. */
static NTSTATUS
PortRun(void)
{
    NTSTATUS Status;

    if (Slot->CrashdumpMode) {
        Status = DumpIssue();
        if (Status == STATUS_PENDING) {
            Status = DumpPoll(&Request, 5000000U);
        }
    } else {
        Status = PortPhase();
        if (Status == STATUS_SUCCESS && Request.Type == SdRequestTypeCommandWithTransfer) {
            Request.Type = SdRequestTypeStartTransfer; /* SdhostRequestCompleteDpc 0x3d24 */
            do {
                Status = PortPhase();
            } while (Status == STATUS_MORE_PROCESSING_REQUIRED);
        }
    }
    if (Status != STATUS_SUCCESS) {
        const ULONG Before = Completions;

        if (NT_SUCCESS(Bus(SdResetHost, SdResetTypeCmd)) && Request.Command.TransferType != SdTransferTypeNone) {
            (void)Bus(SdResetHost, SdResetTypeDat);
        }
        CHECK(Slot->ActiveRequest == NULL && Slot->DataBytes == 0 && Completions == Before);
    }
    return Status;
}

static BOOLEAN
PortSend(UCHAR Index, SDPORT_COMMAND_CLASS Class, ULONG Argument, SDPORT_RESPONSE_TYPE Response, USHORT Bytes,
         ULONG *Answer)
{
    Command(Index, Response);
    Request.Command.Class = Class;
    Request.Command.Argument = Argument;
    if (Bytes != 0) {
        Request.Type = SdRequestTypeCommandWithTransfer;
        Request.Command.TransferType = SdTransferTypeSingleBlock;
        Request.Command.TransferMethod = SdTransferMethodPio;
        Request.Command.TransferDirection = SdTransferDirectionRead;
        Request.Command.BlockSize = Bytes;
        Request.Command.BlockCount = 1;
        Request.Command.Length = Bytes;
        Request.Command.UseAutoCmd12 = TRUE;
        Request.Command.DataBuffer = ReadBuffer + 1;
    }
    if (PortRun() != STATUS_SUCCESS) {
        return FALSE;
    }
    if (Answer != NULL) {
        Api.GetResponse(Slot, &Request.Command, Answer);
    }
    return TRUE;
}

static BOOLEAN
PortApp(UCHAR Index, ULONG Argument, SDPORT_RESPONSE_TYPE Response, USHORT Bytes, ULONG *Answer)
{
    return PortSend(55, SdCommandClassStandard, Port.Rca, SdResponseTypeR1, 0, NULL) &&
           PortSend(Index, SdCommandClassApp, Argument, Response, Bytes, Answer);
}

static BOOLEAN
PortBus(SDPORT_BUS_OPERATION_TYPE Type, ULONG Value)
{
    return NT_SUCCESS(Bus(Type, Value));
}

/* SdhostSetSpeedModeSd 0xce58 (*Tune: it chose SDR104): the switch is taken for
 * refused only when bytes 0 and 1 of the answer, the current, are zero. */
static BOOLEAN
PortSpeed(BOOLEAN *Tune)
{
    SDPORT_BUS_SPEED Speed = SdBusSpeedNormal;
    ULONG Argument = 0x80ffffffU;

    if (Port.Caps.Supported.SDR104 && (Port.Support & 8U) != 0) {
        Speed = SdBusSpeedSDR104;
        Argument = 0x80fffff3U;
    } else if (Port.Caps.Supported.SDR50 && (Port.Support & 4U) != 0) {
        Speed = SdBusSpeedSDR50;
        Argument = 0x80fffff2U;
    } else if (Port.Caps.Supported.HighSpeed && (Port.Support & 2U) != 0) {
        Speed = SdBusSpeedHigh;
        Argument = 0x80fffff1U;
    }
    if (!PortSend(6, SdCommandClassStandard, Argument, SdResponseTypeR1, 64, NULL)) {
        return FALSE;
    }
    Speed = ReadBuffer[1] == 0 && ReadBuffer[2] == 0 ? SdBusSpeedNormal : Speed;
    *Tune = Speed == SdBusSpeedSDR104;
    return PortBus(SdSetBusSpeed, Speed);
}

/* CMD0 to CMD3 with the ACMD41 loop: 1.8 V is always asked for (0x51000000). */
static BOOLEAN
PortIdentify(void)
{
    ULONG Answer[4] = {0};

    Port.Rca = 0;
    if (!PortSend(0, SdCommandClassStandard, 0, SdResponseTypeNone, 0, NULL) ||
        !PortSend(8, SdCommandClassStandard, 0x1aaU, SdResponseTypeR1, 0, NULL)) {
        return FALSE;
    }
    if (Port.Ocr == 0) {
        CHECK(!PortSend(5, SdCommandClassStandard, 0, SdResponseTypeR4, 0, NULL)); /* no SDIO function */
        if (!PortApp(41, 0, SdResponseTypeR3, 0, Answer)) {
            return FALSE;
        }
        Port.Ocr = Answer[0] & 0xff8000U;
    }
    do {
        const ULONG OcrArgument = 0x50000000U | Port.Ocr |
                                  (Port.Caps.Supported.SignalingVoltage18V ? 0x01000000U : 0U);

        Now += 100000U;
        if (!PortApp(41, OcrArgument, SdResponseTypeR3, 0, Answer)) {
            return FALSE;
        }
    } while ((Answer[0] & SD_OCR_READY) == 0);
    if (!PortSend(2, SdCommandClassStandard, 0, SdResponseTypeR2, 0, NULL) ||
        !PortSend(3, SdCommandClassStandard, 0, SdResponseTypeR6, 0, Answer)) {
        return FALSE;
    }
    Port.Rca = Answer[0] & 0xffff0000U;
    return TRUE;
}

static BOOLEAN
PortSelect(void)
{
    return PortSend(7, SdCommandClassStandard, Port.Rca, SdResponseTypeR1B, 0, NULL);
}

/* SdhostInitializeSlot 0xb020: the first start, which ends with the power off. */
static BOOLEAN
PortReadModes(void)
{
    if (!PortSend(6, SdCommandClassStandard, 0x00ffffffU, SdResponseTypeR1, 64, NULL)) {
        return FALSE;
    }
    Port.Support = ReadBuffer[1 + 13] | ((ULONG)ReadBuffer[1 + 12] << 8);
    Port.MaxKhz = Port.Caps.Supported.SDR104 && (Port.Support & 8U) != 0 ? 208000U :
                  Port.Caps.Supported.SDR50 && (Port.Support & 4U) != 0 ? 100000U : 50000U;
    return TRUE;
}

/* SdhostInitializeSlot 0xb020: the first start, which ends with the power off. */
static BOOLEAN
PortFirstStart(void)
{
    BOOLEAN Tune;

    Port.Ocr = 0;
    (void)Bus(SdResetHw, 0);
    if (!PortBus(SdResetHost, SdResetTypeAll) || !PortBus(SdSetVoltage, SdBusVoltage33) ||
        !PortBus(SdSetClock, 400) || !PortIdentify() ||
        !PortSend(10, SdCommandClassStandard, Port.Rca, SdResponseTypeR2, 0, NULL) ||
        !PortSend(9, SdCommandClassStandard, Port.Rca, SdResponseTypeR2, 0, NULL) || !PortSelect() ||
        !PortApp(51, 0, SdResponseTypeR1, 8, NULL) || !PortReadModes() || !PortSpeed(&Tune)) {
        return FALSE;
    }
    return PortBus(SdSetSignalingVoltage, SdSignalingVoltage33) && PortBus(SdSetVoltage, SdBusVoltageOff);
}

/* SdhostPowerOnSd 0xb4e8 (dumpsdport 0x2f50): every D0. FALSE: the disk is lost
 * (0x8cc0-0x8ce0). */
static BOOLEAN
PortPowerOn(void)
{
    BOOLEAN Tune;

    (void)Bus(SdResetHw, 0);
    return PortBus(SdResetHost, SdResetTypeAll) && PortBus(SdSetVoltage, SdBusVoltage33) &&
           PortBus(SdSetClock, 400) && PortIdentify() && PortSelect() &&
           PortApp(6, 2, SdResponseTypeR1, 0, NULL) && PortApp(42, 0, SdResponseTypeR1, 0, NULL) &&
           PortBus(SdSetBusWidth, SdBusWidth4Bit) && PortApp(51, 0, SdResponseTypeR1, 8, NULL) &&
           (!Port.RefreshModesOnD0 || PortReadModes()) && PortSpeed(&Tune) &&
           PortBus(SdSetClock, Port.MaxKhz) &&
           (!Tune || PortBus(SdExecuteTuning, 0));
}

/* SdhostPdoPowerDown 0x8ea0: D3. */
static void
PortPowerDown(void)
{
    CHECK(PortSend(7, SdCommandClassStandard, 0, SdResponseTypeNone, 0, NULL) && PortSelect());
    CHECK(PortBus(SdSetSignalingVoltage, SdSignalingVoltage33) && PortBus(SdSetVoltage, SdBusVoltageOff));
    CHECK(SimHz() == 0);
}

/* Layout 0: one run of memory. 1: a page here and there, entered in the middle.
 * 2: pieces that end within a block. */
static void
SimLayout(ULONG Layout, ULONG Bytes)
{
    ULONG Done = 0, Count = 0;

    while (Done < Bytes && Count < 40U) {
        const ULONG Offset = Layout == 1U && Count == 0 ? 0x200U : 0;
        const ULONG Length = Layout == 0 ? Bytes : Layout == 1U ? 0x1000U - Offset : 0x9fcU;

        SimSg.List.Elements[Count].Address.QuadPart = SIM_MEMORY + Offset + Count * (Layout == 1U ? 0x2000U : 0xa04U);
        SimSg.List.Elements[Count].Length = min(Length, Bytes - Done);
        Done += SimSg.List.Elements[Count++].Length;
    }
    CHECK(Done == Bytes);
    SimSg.List.NumberOfElements = Count;
    RtlFillMemory(SimMemory, SimSg.List.Elements[Count - 1].Address.LowPart + SimSg.List.Elements[Count - 1].Length -
                             SIM_MEMORY, 0xCC);
}

/* One transfer of the disk; a good one has moved every byte to its block. */
static NTSTATUS
SimIo(BOOLEAN Write, ULONG Block, USHORT Blocks, ULONG Layout)
{
    const PUCHAR Store = SimStore + Block * 512U;
    ULONG Done = 0;
    NTSTATUS Status;

    SimLayout(Layout, Blocks * 512U);
    SimSeed = (UCHAR)(SimSeed + 29U);
    for (ULONG I = 0; Write && I < SimSg.List.NumberOfElements; ++I) {
        const PUCHAR Memory = SimMemory + (SimSg.List.Elements[I].Address.LowPart - SIM_MEMORY);

        for (ULONG Byte = 0; Byte < SimSg.List.Elements[I].Length; ++Byte, ++Done) {
            Memory[Byte] = (UCHAR)(SimSeed + Done * 7U + (Done >> 9));
        }
    }
    Command(Write ? (Blocks == 1 ? 24 : 25) : (Blocks == 1 ? 17 : 18), SdResponseTypeR1);
    Request.Type = SdRequestTypeCommandWithTransfer;
    Request.Command.Argument = SIM_LBA + Block;
    Request.Command.TransferType = Blocks == 1 ? SdTransferTypeSingleBlock : SdTransferTypeMultiBlock;
    Request.Command.TransferMethod = SdTransferMethodSgDma;
    Request.Command.TransferDirection = Write ? SdTransferDirectionWrite : SdTransferDirectionRead;
    Request.Command.BlockSize = 512;
    Request.Command.BlockCount = Blocks;
    Request.Command.Length = 512U * Blocks;
    Request.Command.UseAutoCmd12 = TRUE;
    Request.Command.ScatterGatherList = &SimSg.List;
    if (Slot->CrashdumpMode) {
        RtlFillMemory(DumpDescriptors, sizeof(DumpDescriptors), 0x5A);
        Request.Command.DmaVirtualAddress = DumpDescriptors;
        Request.Command.DmaPhysicalAddress.QuadPart = TEST_DUMP_TABLE;
    }
    Status = PortRun();
    if (Status == STATUS_SUCCESS) {
        Done = 0;
        for (ULONG I = 0; I < SimSg.List.NumberOfElements; ++I) {
            CHECK(SameBytes(Store + Done, SimMemory + (SimSg.List.Elements[I].Address.LowPart - SIM_MEMORY),
                            SimSg.List.Elements[I].Length));
            Done += SimSg.List.Elements[I].Length;
        }
        CHECK(Sim.State == SimTran && !SimXfer.Running);
    }
    return Status;
}

/* The disk works, at this clock and in this mode of the card, and needs no
 * recovery for it. */
static void
SimDiskAt(ULONG Line, ULONG Hz, UCHAR Mode)
{
    const ULONG Recoveries = Slot->IoRecord.Recoveries;

    CHECK_AT(100000U + Line, SimHz() == Hz && Sim.Mode == Mode && Slot->CardMode == Mode && Sim.Wide);
    CHECK_AT(100000U + Line, SimIo(TRUE, 3, 8, 2) == STATUS_SUCCESS && SimIo(FALSE, 3, 8, 1) == STATUS_SUCCESS);
    CHECK_AT(100000U + Line, SimIo(TRUE, 100, 1, 0) == STATUS_SUCCESS && SimIo(FALSE, 96, 9, 0) == STATUS_SUCCESS);
    CHECK_AT(100000U + Line, Slot->IoRecord.Recoveries == Recoveries);
}
#define SimDisk(Hz, Mode) SimDiskAt(__LINE__, (Hz), (Mode))

/* Firmware had MSDC1: another RCA, width, clock and mode, the clocks closed
 * behind it, and the card at the voltage it chose. */
static void
SimFirmware(BOOLEAN At18)
{
    Sim.State = SimTran;
    Sim.V18 = HostV18 = At18;
    Sim.Rca = 0xaaaaU;
    Sim.Mode = SdModeHigh;
    Sim.Wide = TRUE;
    Sim.App = FALSE;
    SimXfer.Open = SimXfer.Running = SimXfer.Loose = FALSE;
    Registers[MSDC_CFG / 4] = 1U | MSDC_CARD_CLOCK | (2U << 8);
    Registers[TEST_SDC_CFG / 4] = 1U << 16;
    Registers[TEST_PATCH0 / 4] = Registers[0x0b8U / 4] = Registers[0x004U / 4] = 0;
    Registers[MSDC_INTEN / 4] = Registers[MSDC_INT / 4] = 0;
    Registers[MSDC_DMA_CFG / 4] = 0;
    Top[0] = 0xA000U;
    Top[1] = 0x800U;
    Hclk = Source = FALSE;
}

/* The card is back in the slot; VMC stays as it was. */
static void
SimReturn(void)
{
    const BOOLEAN V18 = HostV18;

    SimPowerLost();
    Sim.Gone = FALSE;
    HostV18 = V18;
}

/* A UHS-I card: 17 delays read it in SDR104, 39 in SDR50. */
static void
SimInsert(UCHAR Modes)
{
    RtlZeroMemory(&Sim, sizeof(Sim));
    RtlZeroMemory(&Fault, sizeof(Fault));
    Fault.HitIndex = MAXULONG;
    Sim.Modes = Modes;
    Sim.Serial = 0x12345678U;
    Sim.Polls = 2;
    Sim.Window[0][0] = SIM_BITS(2, 40);
    Sim.Window[1][0] = SIM_BITS(8, 24);
}

static BOOLEAN
SimStart(BOOLEAN At18)
{
    if (Slot->AcpiDevice != NULL) {
        Api.Cleanup(&Miniport);
    }
    SimFirmware(At18);
    CHECK(Initialize(MSDC1_BASE, MSDC1_REGISTER_BYTES, FALSE) == STATUS_SUCCESS);
    return PortFirstStart() && PortPowerOn();
}

static ULONG
ClockCalls(void)
{
    return Writes[0] + Writes[1] + Writes[2] + Writes[3] + PadWrites;
}

/* The boot card starts whatever firmware left behind it, keeps working over D3,
 * and takes the fastest mode that works. */
static void
CardStarts(void)
{
    /* Firmware as it is today: 3.3 V, so High Speed at 48 MHz as before. */
    SimInsert(0x0f);
    CHECK(SimStart(FALSE) && Port.Support == 3U && !Sim.S18RSeen && !Sim.S18AAccepted);
    SimDisk(48000000U, SdModeHigh);
    PortPowerDown();
    CHECK(PortPowerOn());
    SimDisk(48000000U, SdModeHigh);
    CHECK(Slot->IoRecord.Tunings == 0);

    /* Firmware that switched it to 1.8 V: SDR104, tuned at every D0. The card
     * is still sending when MSDC1 reports the damaged answer to a CMD19. */
    SimInsert(0x0f);
    Fault.DataUs = 100;
    CHECK(SimStart(TRUE) && Port.Support == 0xfU && !Sim.S18RSeen && !Sim.S18AAccepted);
    CHECK(Slot->Tuned && !Slot->TunedFalling && Slot->TunedDelay == 16U && Slot->TunePass[0] == SIM_BITS(8, 24));
    Fault.DataUs = 0;
    SimDisk(192000000U, SdModeSdr104);
    for (ULONG Pass = 0; Pass < 2; ++Pass) {
        PortPowerDown();
        CHECK(PortPowerOn());
        SimDisk(192000000U, SdModeSdr104);
    }

    /* The same card under a driver that offers High Speed only. */
    SimInsert(0x0f);
    Port.Caps.Supported.SDR104 = Port.Caps.Supported.SDR50 = 0;
    CHECK(SimStart(TRUE));
    SimDisk(48000000U, SdModeHigh);
    PortPowerDown();
    CHECK(PortPowerOn());
    SimDisk(48000000U, SdModeHigh);
    Api.GetSlotCapabilities(Slot, &Port.Caps);

    /* S18A answers S18R; it does not measure current bus voltage. Exercise
     * the product's no-S18R path and an accepted test-only request while no
     * CMD11 has run, so CMD6 still reports High Speed at the 3.3 V bus. */
    SimInsert(0x0f);
    Port.Caps.Supported.SignalingVoltage18V = TRUE;
    CHECK(SimStart(FALSE) && Sim.S18RSeen && Sim.S18AAccepted && Port.Support == 3U &&
          Slot->CardMode == SdModeHigh && SimHz() == 48000000U);
    Api.GetSlotCapabilities(Slot, &Port.Caps);

    /* Without S18R, a 3.3 V power-cycle must refresh CMD6, reject a stale
     * SDR104 request, and restore High Speed rather than leave the card slow. */
    SimInsert(0x0f);
    CHECK(SimStart(FALSE) && Port.Support == 3U && !Sim.S18RSeen);
    {
        const ULONG Revivals = Slot->IoRecord.Revivals;

        SimPowerLost();
        CHECK(SimIo(FALSE, 0, 8, 1) != STATUS_SUCCESS && Slot->IoRecord.Revivals == Revivals + 1U);
        CHECK(Slot->CardMode == SdModeHigh && Sim.Mode == SdModeHigh && SimHz() == 48000000U);
    }

    /* When the selected function is stale and CMD6 now reports no supported
     * group 1 functions, a refused fallback must return at 25 MHz, not loop. */
    SimInsert(0x0f);
    CHECK(SimStart(TRUE) && Slot->CardMode == SdModeSdr104);
    Sim.Modes = 0;
    CHECK(PortReadModes() && Slot->CardMode == SdModeSdr104 && Slot->CardModeSupport == 0);
    CHECK(PortBus(SdExecuteTuning, 0));
    CHECK(Slot->CardMode == SdModeSdr104);
    CHECK(Sim.Mode == SdModeSdr104);
    CHECK(SimHz() == 24000000U);

    /* A card without UHS-I, and one that stops at SDR50, for which sdport calls
     * no SdExecuteTuning. */
    SimInsert(0x03);
    CHECK(SimStart(FALSE) && !Sim.S18RSeen && !Sim.S18AAccepted);
    SimDisk(48000000U, SdModeHigh);
    SimInsert(0x07);
    CHECK(SimStart(TRUE) && Slot->IoRecord.Tunings == 1U);
    SimDisk(96000000U, SdModeSdr50);

    /* Without the delays in EMMC_TOP nothing above High Speed is used, also
     * where the reset default reads the card. */
    SimInsert(0x0f);
    Sim.Window[1][0] = SIM_BITS(0, 8);
    NoTop = TRUE;
    CHECK(SimStart(TRUE) && Slot->IoRecord.Tunings == 0);
    NoTop = FALSE;
    SimDisk(48000000U, SdModeHigh);
}

/* Tuning takes the edge with the longer window and steps down while no delay
 * works; no path ends with a mode the card does not run in. */
static void
CardTuning(void)
{
    SimInsert(0x0f);
    Sim.Window[1][0] = SIM_BITS(60, 63);
    Sim.Window[1][1] = SIM_BITS(30, 47);
    CHECK(SimStart(TRUE) && Slot->TunedFalling && Slot->TunedDelay == 39U);
    SimDisk(192000000U, SdModeSdr104);

    SimInsert(0x0f);
    Sim.Window[1][0] = 0;
    CHECK(SimStart(TRUE) && Slot->ModeLimit == SdModeSdr50);
    SimDisk(96000000U, SdModeSdr50);
    PortPowerDown();
    CHECK(PortPowerOn());
    SimDisk(96000000U, SdModeSdr50);

    SimInsert(0x0f);
    Sim.Window[0][0] = Sim.Window[1][0] = 0;
    CHECK(SimStart(TRUE) && Slot->ModeLimit == SdModeHigh);
    SimDisk(48000000U, SdModeHigh);
    PortPowerDown();
    CHECK(PortPowerOn());
    SimDisk(48000000U, SdModeHigh);

    /* The window moved while the disk was in use: the request that meets it is
     * recovered with new delays, whichever way it was going. */
    SimInsert(0x0f);
    CHECK(SimStart(TRUE));
    for (ULONG Write = 0; Write < 2; ++Write) {
        const ULONG Tunings = Slot->IoRecord.Tunings;

        Sim.Window[1][0] = Write ? SIM_BITS(8, 24) : SIM_BITS(28, 44);
        CHECK(SimIo((BOOLEAN)Write, 20, 16, 1) == STATUS_SUCCESS);
        CHECK(Slot->IoRecord.Tunings == Tunings + 1U && Slot->TunedDelay == (Write ? 16U : 36U));
        SimDisk(192000000U, SdModeSdr104);
        /* A CRC error in the data alone. */
        Fault.BadData = 1;
        CHECK(SimIo((BOOLEAN)Write, 40, 16, 2) == STATUS_SUCCESS && Slot->IoRecord.Tunings == Tunings + 2U);
    }

    /* The window closed: that request fails, and SDPORT's reset takes the card
     * one mode down. */
    Sim.Window[1][0] = 0;
    CHECK(SimIo(FALSE, 0, 8, 1) == STATUS_CRC_ERROR && !Port.Expired);
    SimDisk(96000000U, SdModeSdr50);
    Sim.Window[0][0] = 0;
    CHECK(SimIo(TRUE, 0, 8, 1) == STATUS_CRC_ERROR && !Port.Expired);
    SimDisk(48000000U, SdModeHigh);
    PortPowerDown();
    CHECK(PortPowerOn());
    SimDisk(48000000U, SdModeHigh);

    /* The same with the data lines alone: CMD13 works all the time. */
    SimInsert(0x0f);
    Sim.DataOnly = TRUE;
    CHECK(SimStart(TRUE));
    Sim.Window[1][0] = 0;
    CHECK(SimIo(FALSE, 0, 8, 1) == STATUS_CRC_ERROR);
    SimDisk(96000000U, SdModeSdr50);
}

/* D0 with one command lost, one and the next two lost, or one answer damaged,
 * at each place in turn. sdport repeats none of them and drops the disk with
 * the first that fails. */
static void
CardSetupErrors(void)
{
    SimInsert(0x0f);
    CHECK(SimStart(FALSE));
    for (ULONG Case = 0; Case < 3; ++Case) {
        ULONG Place = 0;

        do {
            PortPowerDown();
            Sim.Polls = 1;
            Fault.HitIndex = MAXULONG;
            Fault.Lose = Case < 2 ? ++Place : 0;
            Fault.Damage = Case == 2 ? ++Place : 0;
            Fault.Times = Case == 1 ? 2 : 0;
            const BOOLEAN Up = PortPowerOn();
            Fault.Lose = Fault.Damage = Fault.Times = 0;
            /* A card that took CMD2 answers no second one. */
            CHECK(Up || (Case == 2 && Fault.HitIndex == 2U && PortPowerOn()));
            SimDisk(48000000U, SdModeHigh);
        } while (Fault.HitIndex != MAXULONG);
        CHECK(Place > 14U);
    }
    /* The two data reads of the setup, ACMD51 and CMD6. */
    for (ULONG Case = 0; Case < 4; ++Case) {
        PortPowerDown();
        Fault.GoodData = Case & 1U;
        Fault.BadData = 1U + Case / 2U;
        CHECK(PortPowerOn() && Fault.BadData == 0);
        SimDisk(48000000U, SdModeHigh);
    }

    /* The PMIC broker is busy: asked again, for a bounded time. */
    PortPowerDown();
    PowerBusy = 5;
    CHECK(PortPowerOn() && PowerBusy == 0);
    SimDisk(48000000U, SdModeHigh);
    PortPowerDown();
    PowerBusy = MAXULONG;
    CHECK(!PortPowerOn() && PowerBusy == MAXULONG - SD_POWER_TRIES);
    PowerBusy = 0;
    CHECK(PortPowerOn());
    SimDisk(48000000U, SdModeHigh);
}

/* The slot answers before sdport's timer or not at all, and nothing it does
 * after an error costs the card its clock, width or delays. */
static void
CardTiming(void)
{
    static const ULONG BusyMs[] = {900, 950, 1050, 9900, 9950, 10050};
    ULONG Calls, Config;

    SimInsert(0x0f);
    CHECK(SimStart(TRUE));
    for (ULONG Case = 0; Case < RTL_NUMBER_OF(BusyMs); ++Case) {
        const ULONG Ms = BusyMs[Case];
        NTSTATUS Status;

        Fault.ProgramUs = Ms * 1000U;
        Status = SimIo(TRUE, 0, 8, 1);
        CHECK(!Port.Expired && (Status == STATUS_SUCCESS || (Ms >= 9950U && Status == STATUS_IO_TIMEOUT)) &&
              (Ms < 10000U || Status != STATUS_SUCCESS));
        if (Ms == 1050U) {
            CHECK(LastNote()->Value == (SD_NOTE_SLOW | 25U) && LastNote()->Status >= Ms &&
                  LastNote()->Status < Ms + 10U && Slot->IoRecord.Request.What == 25U &&
                  Slot->IoRecord.Request.Ms == LastNote()->Status);
        }
        /* SDPORT gives a command without data 1 s. */
        CHECK(PortSend(32, SdCommandClassStandard, SIM_LBA, SdResponseTypeR1, 0, NULL) &&
              PortSend(33, SdCommandClassStandard, SIM_LBA, SdResponseTypeR1, 0, NULL));
        const BOOLEAN Erased = PortSend(38, SdCommandClassStandard, 0, SdResponseTypeR1B, 0, NULL);
        CHECK(!Port.Expired && (Erased ? Ms < 1000U : Ms >= 950U));
        Fault.ProgramUs = 0;
        SimDisk(192000000U, SdModeSdr104);
    }

    /* A DPC that comes when the timer may be up already leaves the request to
     * SDPORT, which resets the host and ends the IRP. */
    const ULONG Late = Slot->IoRecord.Late;
    Port.Hold = TRUE;
    CHECK(SimIo(FALSE, 0, 8, 1) == STATUS_IO_TIMEOUT && Port.Expired && !Port.Hold);
    CHECK(Slot->IoRecord.Late == Late + 1U);
    SimDisk(192000000U, SdModeSdr104);

    /* A read that fails for good: msdc_reset_hw and CMD13, nothing else. */
    Calls = ClockCalls();
    Config = Registers[MSDC_CFG / 4] & ~MSDC_CFG_PIO;
    Fault.DataUs = 6000000U; /* past DAT_TIMEOUT */
    CHECK(SimIo(FALSE, 0, 8, 1) == STATUS_IO_TIMEOUT && !Port.Expired);
    Fault.DataUs = 0;
    CHECK(ClockCalls() == Calls && (Registers[MSDC_CFG / 4] & ~MSDC_CFG_PIO) == Config && Slot->TunedDelay == 16U);
    SimDisk(192000000U, SdModeSdr104);
    /* Where that reset does not end, MSDC1 is set up from scratch, for the
     * card as it is. */
    ResetsStuck = 1;
    CHECK(PortBus(SdResetHost, SdResetTypeCmd) && ResetsStuck == 0 && ClockCalls() != Calls);
    SimDisk(192000000U, SdModeSdr104);
}

/* MtkSdIo: the longest of each kind says where a freeze was. */
static void
CardRecords(void)
{
    const SD_IO_RECORD *R = &Slot->IoRecord;

    SimInsert(0x0f);
    CHECK(SimStart(FALSE));
    SimDisk(48000000U, SdModeHigh);
    CHECK(R->Gap.Ms < 1000U && R->Request.Ms < 1000U && R->Bus.Ms < 1000U && R->Power.Ms == 0 && R->Acpi.Ms == 0);
    const ULONG Published = SdIoWrites;
    const ULONG Reads = R->ReadCommands;
    for (unsigned Second = 0; Second < 10; ++Second) {
        Now += 10000000ULL;
        CHECK(SimIo(FALSE, 0, 8, 1) == STATUS_SUCCESS);
    }
    CHECK(SdIoWrites == Published && R->ReadCommands == Reads + 10);
    Now += 400000000ULL;
    CHECK(SimIo(FALSE, 0, 8, 1) == STATUS_SUCCESS && R->Gap.Ms >= 40000U && R->Gap.Ms < 40010U && R->Gap.What == 18U);
    CHECK(SdIoWrites == Published);
    Now += 100000000ULL;
    CHECK(SimIo(FALSE, 0, 8, 1) == STATUS_SUCCESS && SdIoWrites == Published);
    // Real DMA completions, unchanged negotiation, over three hours of I/O.
    for (unsigned Interval = 0; Interval < 20; ++Interval) {
        Now += 6000000000ULL;
        CHECK(SimIo(FALSE, 0, 8, 1) == STATUS_SUCCESS);
    }
    QueueIoSnapshot(Slot, SdIoNegotiated);
    CHECK(SdIoWrites == Published && R->ReadCommands == Reads + 32);
    Fault.ProgramUs = 1050000U;
    CHECK(SimIo(TRUE, 0, 8, 1) == STATUS_SUCCESS && SdIoWrites == Published + 1 &&
          LastSdIo.ReadCommands == R->ReadCommands &&
          LastSdIo.MaxUs >= 1000000U && LastSdIo.MaxIndex == 25U);
    const SD_NOTE *Observed = &LastSlotRecord.Notes[(LastSlotRecord.Count - 2U) % SD_NOTE_SLOTS];
    CHECK(Observed->Value == SD_NOTE_WRITE_IRQ && LastNote()->Ms - Observed->Ms >= 1050U);
    CHECK(LastSdIo.SlowWrites == 1 && LastSdIo.MaxWriteBlocks == 8 &&
          LastSdIo.MaxWriteBusyUs >= 1050000U && LastSdIo.MaxWriteBusyUs < 1052000U);
    CHECK(LastSdIo.MaxWriteStopUs == 0 && LastSdIo.MaxWriteUs >= LastSdIo.MaxWriteBusyUs &&
          LastSdIo.MaxWriteUs >= LastSdIo.MaxWriteSetupUs + LastSdIo.MaxWriteDmaUs + LastSdIo.MaxWriteBusyUs);
    QueueIoSnapshot(Slot, SdIoAlert);
    CHECK(SdIoWrites == Published + 1);
    Now += 30000000ULL;
    InjectIoAlertDuringWrite = TRUE;
    QueueIoSnapshot(Slot, SdIoAlert);
    CHECK(!InjectIoAlertDuringWrite && SdIoWrites == Published + 3 &&
          LastSdIo.Errors == R->Errors && Slot->IoGeneration == Slot->IoWrittenGeneration);
    Fault.ProgramUs = 0;
    PortPowerDown();
    PowerBusy = 5;
    CHECK(PortPowerOn() && R->Power.What == 1U && R->Power.Ms >= 5U && R->Bus.What == SdSetVoltage &&
          R->Bus.Ms >= R->Power.Ms && R->PowerOffs == 2U && R->PowerOns == 3U);
    PortPowerDown();
    MethodMs = 2000;
    CHECK(PortBus(SdResetHw, 0));
    MethodMs = 0;
    CHECK(R->Acpi.Ms == 2000U && (R->Acpi.What == 'POCS' || R->Acpi.What == 'DCDS') &&
          R->Bus.What == SdResetHw && R->Bus.Ms >= 4000U);
    const ULONG BusWrites = SdIoWrites;
    CHECK(LastSdIo.Bus.Ms == R->Bus.Ms);
    QueueIoSnapshot(Slot, SdIoAlert);
    CHECK(SdIoWrites == BusWrites);
    CHECK(PortPowerOn());
    SimDisk(48000000U, SdModeHigh);
    CHECK(LastSdIo.Version == 5U && SameBytes((const UCHAR *)&LastSdIo.Gap, (const UCHAR *)&R->Gap,
                                              4U * sizeof(R->Gap)));
}

/* First observation on a large SG write, then a burst of slow writes.
 * These are simulated delays, not a measurement of card performance. */
static void
CardWriteTiming(void)
{
    SimInsert(0x0f);
    CHECK(SimStart(TRUE));
    SimDisk(192000000U, SdModeSdr104);
    Now += 30000000ULL;
    // Seed the ring at its last position so the first pair straddles the boundary.
    Slot->Record.Count = 2 * SD_NOTE_SLOTS - 1;
    Slot->Record.Writes = 32;
    const LONG Count = Slot->Record.Count;
    const ULONG Saved = RecordWrites, Published = SdIoWrites;
    for (ULONG I = 0; I < 12; ++I) {
        const USHORT Blocks = I == 0 ? 504 : 8;
        Fault.DataUs = I == 0 ? 1911616U : 1010000U;
        CHECK(SimIo(TRUE, 0, Blocks, I == 0 ? 0 : 1) == STATUS_SUCCESS && !Port.Expired);
        CHECK(Slot->WriteByIrq && Slot->WriteObserved == Slot->WriteStarted + Fault.DataUs * 10ULL &&
              Slot->WriteService == Slot->WriteObserved && Slot->WriteDmaEnd == Slot->WriteService);
        CHECK(SdIoWrites == Published + I + 1 && RecordWrites == Saved + I + 1 &&
              LastSlotRecord.Count == Count + 2 * (LONG)(I + 1) && LastSdIo.SlowWrites == I + 1);
        CHECK(LastSdIo.Version == 5 && LastSdIo.MaxWriteBlocks == 504 && LastSdIo.MaxWriteDmaUs == 1911616U);
        Now += 110000000ULL;
    }
    for (ULONG I = 0; I < 12; ++I) {
        const SD_NOTE *Timing = &LastSlotRecord.Notes[(Count + 2U * I) % SD_NOTE_SLOTS];
        const SD_NOTE *Slow = &LastSlotRecord.Notes[(Count + 2U * I + 1) % SD_NOTE_SLOTS];
        CHECK(Timing->Value == SD_NOTE_WRITE_IRQ && Timing->Status == (0x80004000U | (I == 0 ? 1911U : 1010U)) &&
              Timing->Ms == Slow->Ms && Slow->Value == (SD_NOTE_SLOW | 25U));
    }
    // Simulate an older session. Repeated successes must not consume
    // the rest of the 128 saves before the 115th to 127th slow write.
    Slot->Record.Writes = SD_RECORD_WRITES / 2U;
    for (ULONG I = 13; I <= 127; ++I) {
        Fault.DataUs = I == 127 ? 2010000U : 1010000U;
        CHECK(SimIo(TRUE, 0, 1, 0) == STATUS_SUCCESS && !Port.Expired);
        CHECK(SdIoWrites == Published + I && LastSdIo.SlowWrites == I);
        CHECK(RecordWrites == Saved + 12 + (I - 12) / 4 + (I == 127));
        Now += 110000000ULL;
    }
    CHECK(LastSlotRecord.Writes < SD_RECORD_WRITES && LastSlotRecord.Count == Count + 254 &&
          LastSdIo.MaxWriteDmaUs == 2010000U && !Slot->BufferedSlowWrites);
    // An unrelated note also makes the buffered pair visible immediately.
    Fault.DataUs = 1010000U;
    const ULONG BeforeNote = RecordWrites;
    CHECK(SimIo(TRUE, 0, 1, 0) == STATUS_SUCCESS && RecordWrites == BeforeNote && Slot->BufferedSlowWrites == 1);
    SdNote(Slot, STATUS_IO_TIMEOUT, SD_NOTE_LATE | 13U);
    CHECK(RecordWrites == BeforeNote + 1 && !Slot->BufferedSlowWrites &&
          LastSlotRecord.Count == Count + 257 && LastNote()->Value == (SD_NOTE_LATE | 13U));
    Now += 110000000ULL;
    const ULONG BeforeCap = RecordWrites, Queries = IrqTimeQueries;
    // The capped ring no longer saves, but the existing coalesced I/O
    // write carries the latest slow transfer and retains the earlier peak.
    Slot->Record.Writes = SD_RECORD_WRITES;
    CHECK(SimIo(TRUE, 0, 8, 1) == STATUS_SUCCESS && Slot->WriteByIrq && !Slot->WriteIrq);
    CHECK(RecordWrites == BeforeCap && SdIoWrites == Published + 129 && LastSdIo.SlowWrites == 129 &&
          IrqTimeQueries == Queries + 1);
    CHECK(LastSdIo.PeakWrite.FirstSource == SdWriteFirstIrq && LastSdIo.PeakWrite.Command == 24U &&
          LastSdIo.PeakWrite.Blocks == 1U && LastSdIo.PeakWrite.FirstSeenUs == 2010000U);
    CHECK(LastSdIo.LastSlowWrite.CompletedMs > LastSdIo.PeakWrite.CompletedMs &&
          LastSdIo.LastSlowWrite.FirstSource == SdWriteFirstIrq && LastSdIo.LastSlowWrite.Command == 25U &&
          LastSdIo.LastSlowWrite.Blocks == 8U && LastSdIo.LastSlowWrite.FirstSeenUs == 1010000U &&
          LastSdIo.LastSlowWrite.PendingChecks > 0 &&
          LastSdIo.LastSlowWrite.LastPendingUs < LastSdIo.LastSlowWrite.FirstSeenUs);
}

/* SDCD can read low while the card works (cd-debounce-delay-ms 0): it is only
 * gone when it does not answer either. */
static void
CardPulled(void)
{
    SimInsert(0x0f);
    CHECK(SimStart(FALSE));
    Card = FALSE;
    CHECK(!Api.GetCardDetectState(Slot));
    SimDisk(48000000U, SdModeHigh);
    Fault.BadData = 1U + SD_DATA_RETRIES;
    CHECK(SimIo(FALSE, 0, 8, 1) == STATUS_CRC_ERROR && !Slot->CardRemoved && Slot->IoRecord.Absent != 0);
    SimDisk(48000000U, SdModeHigh);

    /* Out, in D0 or in D3, and back in: it starts at 3.3 V. Where firmware left
     * VMC at 1.8 V that takes a broker that can cut the rails. */
    for (ULONG Case = 0; Case < 6U; ++Case) {
        const BOOLEAN Asleep = (Case & 1U) != 0;

        SimInsert(0x0f);
        CHECK(SimStart(Case >= 4U));
        CanCut = Case >= 2U;
        const ULONG Before = Cuts;
        if (Asleep) {
            PortPowerDown();
        }
        Card = FALSE;
        Sim.Gone = TRUE;
        if (Asleep) {
            CHECK(!Api.GetCardDetectState(Slot) && Cuts == Before);
        } else {
            CHECK(SimIo(TRUE, 0, 8, 1) == STATUS_IO_TIMEOUT && !Port.Expired && Slot->CardRemoved);
            /* mmc_sd_detect: an empty slot has neither supply nor clock. */
            CHECK(!CanCut || (Cuts == Before + 1U && !Slot->Power.Settled && SimHz() == 0));
            CHECK(SimIo(TRUE, 0, 8, 1) == STATUS_NO_MEDIA_IN_DEVICE);
        }
        Card = TRUE;
        SimReturn();
        CHECK(Api.GetCardDetectState(Slot) && !Slot->CardRemoved);
        PowerBusy = Case == 4U ? SD_POWER_TRIES : 0; /* no second cut: the supply still comes back */
        CHECK(Asleep ? PortPowerOn() : SimIo(FALSE, 0, 8, 1) != STATUS_SUCCESS && !Port.Expired);
        CHECK(PowerBusy == 0 && Cuts == Before + (Case < 2U ? 0 : Case == 2U ? 2U : 1U));
        SimDisk(48000000U, SdModeHigh);
    }

    /* A bounce of the contact in D3 costs the card nothing. */
    SimInsert(0x0f);
    CHECK(SimStart(TRUE));
    const ULONG Before = Cuts;
    PortPowerDown();
    Card = FALSE;
    CHECK(!Api.GetCardDetectState(Slot));
    Card = TRUE;
    CHECK(PortPowerOn() && Cuts == Before);
    SimDisk(192000000U, SdModeSdr104);
    CanCut = FALSE;
}

/* A card that lost its setup under the disk is set up again, with a real power
 * cycle where the broker has one; another card is not taken for it. */
static void
CardRevival(void)
{
    const ULONG Before = Cuts;
    ULONG Revivals;

    SimInsert(0x0f);
    CHECK(SimStart(FALSE));
    Revivals = Slot->IoRecord.Revivals;
    const ULONG Rca = Port.Rca;
    SimPowerLost();
    CHECK(SimIo(FALSE, 0, 8, 1) != STATUS_SUCCESS && !Port.Expired);
    CHECK(Slot->IoRecord.Revivals == Revivals + 1U && Cuts == Before && Port.Rca == Rca && Sim.Rca != Rca >> 16);
    SimDisk(48000000U, SdModeHigh);
    PortPowerDown(); /* SDPORT still uses the old address */
    CHECK(PortPowerOn());
    SimDisk(48000000U, SdModeHigh);

    /* Another card in the slot. */
    SimPowerLost();
    Sim.Serial ^= 0x10000U;
    CHECK(SimIo(TRUE, 0, 8, 1) != STATUS_SUCCESS && Slot->IoRecord.Revivals == Revivals + 1U);
    CHECK(SimIo(FALSE, 0, 8, 1) != STATUS_SUCCESS && Slot->IoRecord.Revivals == Revivals + 1U);
    Sim.Serial ^= 0x10000U;
    CHECK(SimIo(FALSE, 0, 8, 1) != STATUS_SUCCESS && Slot->IoRecord.Revivals == Revivals + 2U);
    SimDisk(48000000U, SdModeHigh);

    /* A card that fell back to 3.3 V while the host signals at 1.8 V hears
     * nothing: only the rails can bring it back, at High Speed. */
    SimInsert(0x0f);
    CHECK(SimStart(TRUE));
    Revivals = Slot->IoRecord.Revivals;
    SimReturn();
    CHECK(SimIo(FALSE, 0, 8, 1) != STATUS_SUCCESS && Slot->IoRecord.Revivals == Revivals);
    CanCut = TRUE;
    CHECK(SimIo(FALSE, 0, 8, 1) != STATUS_SUCCESS && Slot->IoRecord.Revivals == Revivals + 1U &&
          Cuts == Before + 1U);
    CanCut = FALSE;
    SimDisk(48000000U, SdModeHigh);
    /* SDPORT goes on asking for the mode of its first start. */
    PortPowerDown();
    CHECK(PortPowerOn() && Port.Support == 0xfU && Port.MaxKhz == 208000U);
    SimDisk(48000000U, SdModeHigh);

    /* SDPORT's write timeout does not mean the card finished programming.
     * After it answers PRG, neither CMD0 nor a rail cut may end the write. */
    const ULONG PriorCuts = Cuts;
    Revivals = Slot->IoRecord.Revivals;
    CanCut = TRUE;
    Fault.ProgramUs = 30000000U;
    CHECK(SimIo(TRUE, 0, 8, 1) == STATUS_IO_TIMEOUT && !Port.Expired);
    CHECK(Sim.State == SimPrg && Now < Sim.BusyUntil && Cuts == PriorCuts &&
          Slot->IoRecord.Revivals == Revivals && Slot->CardDoubt);
    CHECK(Slot->ProgramReported && Slot->ProgramPending);
    CHECK(Bus(SdSetClock, 0) == STATUS_DEVICE_BUSY && SimHz() != 0);
    CHECK(Bus(SdSetVoltage, SdBusVoltageOff) == STATUS_DEVICE_BUSY && Slot->Power.Settled);
    CHECK(Bus(SdSetPower, FALSE) == STATUS_DEVICE_BUSY && Slot->Power.Settled);
    CHECK(Bus(SdResetHost, SdResetTypeAll) == STATUS_DEVICE_BUSY && Slot->RcaValid);
    Command(0, SdResponseTypeNone);
    CHECK(PortPhase() == STATUS_IO_TIMEOUT && !Port.Expired);
    CHECK(Sim.State == SimPrg && Slot->RcaValid && Cuts == PriorCuts);
    /* A CMD8 retry normally prefixes CMD0. Do not get around the guard by
     * way of that retry or a CMD7 deselect. */
    Command(8, SdResponseTypeR1);
    Request.Command.Argument = 0x1aaU;
    CHECK(PortPhase() == STATUS_IO_TIMEOUT && !Port.Expired);
    CHECK(Sim.State == SimPrg && Slot->RcaValid && Cuts == PriorCuts);
    Command(7, SdResponseTypeNone);
    CHECK(PortPhase() == STATUS_IO_TIMEOUT && !Port.Expired);
    CHECK(Sim.State == SimPrg && Slot->RcaValid && Cuts == PriorCuts);
    Fault.ProgramUs = 0;
    CanCut = FALSE;
    Now = max(Now, Sim.BusyUntil);
    SimAdvance();
    CHECK(PortBus(SdResetHost, SdResetTypeCmd));
    CHECK(!Slot->ProgramReported && !Slot->ProgramPending);
    CHECK(SimIo(FALSE, 0, 8, 1) == STATUS_SUCCESS);
    SimDisk(48000000U, SdModeHigh);

    /* Lost CMD13 after an erase. Do not infer completion from the absence
     * of a response. CMD0 alone can lose data on a board without rail cuts. */
    CHECK(PortSend(32, SdCommandClassStandard, SIM_LBA, SdResponseTypeR1, 0, NULL));
    CHECK(PortSend(33, SdCommandClassStandard, SIM_LBA + 7U, SdResponseTypeR1, 0, NULL));
    Fault.ProgramUs = 8000000U;
    Command(38, SdResponseTypeR1B);
    CHECK(PortPhase() == STATUS_IO_TIMEOUT && !Port.Expired && Slot->ProgramPending);
    Fault.Lose = 1;
    Fault.Times = SD_COMMAND_RETRIES;
    CHECK(!PortBus(SdResetHost, SdResetTypeCmd));
    CHECK(Sim.State == SimPrg && Slot->RcaValid && Now < Sim.BusyUntil &&
          Slot->IoRecord.Revivals == Revivals && Cuts == PriorCuts);
    CHECK(Bus(SdSetVoltage, SdBusVoltageOff) == STATUS_DEVICE_BUSY);
    Fault.Lose = Fault.Times = Fault.ProgramUs = 0;
    Now = max(Now, Sim.BusyUntil);
    SimAdvance();
    CHECK(PortBus(SdResetHost, SdResetTypeCmd));
    CHECK(!Slot->ProgramReported && !Slot->ProgramPending);
    SimDisk(48000000U, SdModeHigh);

    /* A fresh CMD13 can also come from the transition, without another
     * failed request. DAT0 high alone does not override reported PRG. */
    Sim.State = SimPrg;
    Sim.BusyUntil = Now + 5000000ULL;
    CHECK(PortSend(13, SdCommandClassStandard, Port.Rca, SdResponseTypeR1, 0, NULL));
    CHECK(Slot->ProgramReported && Bus(SdSetPower, FALSE) == STATUS_DEVICE_BUSY);
    Now = Sim.BusyUntil;
    SimAdvance();
    CHECK(PortBus(SdSetPower, FALSE) && !Slot->ProgramReported && !Slot->ProgramPending);
    CHECK(PortPowerOn());
    SimDisk(48000000U, SdModeHigh);

    /* A card-detect bounce while writing is not proof of removal. A
     * genuinely empty socket releases DAT0 and no longer replies. */
    Sim.State = SimPrg;
    Sim.BusyUntil = Now + 5000000ULL;
    CHECK(PortSend(13, SdCommandClassStandard, Port.Rca, SdResponseTypeR1, 0, NULL));
    Card = FALSE;
    CHECK(!Api.GetCardDetectState(Slot) && Slot->ProgramReported);
    CHECK(Bus(SdSetPower, FALSE) == STATUS_DEVICE_BUSY && Slot->Power.Settled);
    Sim.Gone = TRUE;
    SimPowerLost();
    CHECK(SimIo(FALSE, 0, 8, 1) == STATUS_IO_TIMEOUT && Slot->CardRemoved);
    CHECK(!Slot->ProgramReported && !Slot->ProgramPending);
    Card = TRUE;
    SimReturn();
    CHECK(Api.GetCardDetectState(Slot) && !Slot->CardRemoved);
    CHECK(SimIo(FALSE, 0, 8, 1) != STATUS_SUCCESS && !Port.Expired);
    SimDisk(48000000U, SdModeHigh);
}

/* Hibernation: sdport makes no call on the way down (0x8c08), firmware runs the
 * card in between, and the next call is SdResetHw. D2 keeps the card. */
static void
CardSleep(void)
{
    for (ULONG Case = 0; Case < 8; ++Case) {
        const ULONG Matrix = Case & 3U;
        const BOOLEAN Before18 = (Matrix & 1U) != 0, After18 = (Matrix & 2U) != 0;
        const BOOLEAN FreshStatus = (Case & 4U) != 0;
        const BOOLEAN Uhs = After18 && (Before18 || FreshStatus);

        SimInsert(0x0f);
        CHECK(SimStart(Before18));
        SimFirmware(After18);
        Port.RefreshModesOnD0 = FreshStatus;
        Timer = Queued = FALSE;
        CHECK(PortPowerOn());
        SimDisk(Uhs ? 192000000U : 48000000U, Uhs ? SdModeSdr104 : SdModeHigh);

        /* SdhostPdoPowerDownD2 0x9000 and SdhostPdoPowerUpD2 0x9240. */
        const UCHAR Mode = Slot->CardMode;
        const ULONG Hz = SimHz();
        Irql = DISPATCH_LEVEL;
        Api.SaveContext(Slot);
        Irql = PASSIVE_LEVEL;
        CHECK(PortBus(SdSetVoltage, SdBusVoltageOff) && SimHz() == 0 && Sim.State == SimTran);
        Registers[MSDC_CFG / 4] = Registers[TEST_SDC_CFG / 4] = 0;
        CHECK(PortBus(SdResetHw, 0) && PortBus(SdResetHost, SdResetTypeAll) &&
              PortBus(SdSetVoltage, SdBusVoltage33) && PortBus(SdSetClock, Port.MaxKhz));
        Irql = DISPATCH_LEVEL;
        Api.RestoreContext(Slot);
        Irql = PASSIVE_LEVEL;
        SimDisk(Hz, Mode);
    }
    Port.RefreshModesOnD0 = FALSE;
}

/* The dump copy writes hiberfil.sys and the crash dump: every block has to be on
 * the card, whatever mode the live slot had it in, and be there to read. */
static void
CardDump(void)
{
    MTK_SD_SLOT *Live;
    const SDPORT_CAPABILITIES Caps = Port.Caps;

    SimInsert(0x0f);
    CHECK(SimStart(TRUE));
    SimDisk(192000000U, SdModeSdr104);
    Live = Slot;
    Registers[MSDC_INTEN / 4] = 0;
    Timer = Queued = FALSE;
    Slot = (MTK_SD_SLOT *)DumpStorage;
    RtlFillMemory(DumpStorage, sizeof(DumpStorage), 0);
    Slot->CrashdumpMode = TRUE;
    Irql = HIGH_LEVEL;
    DumpPort = TRUE;
    DumpHook = NULL;
    CHECK(Initialize(MSDC1_BASE, MSDC1_REGISTER_BYTES, TRUE) == STATUS_SUCCESS);
    /* SdhostDumpOpen 0x4d80 takes the UHS-I modes out and asks for the clock of
     * the live slot. */
    Port.Caps.Supported.SDR104 = Port.Caps.Supported.SDR50 = 0;
    CHECK(PortPowerOn() && Port.MaxKhz == 208000U && SimHz() == 24000000U && Sim.Mode == SdModeHigh);
    Fault.ProgramUs = 300;
    CHECK(SimIo(TRUE, 0, 128, 0) == STATUS_SUCCESS && SimIo(TRUE, 128, 16, 2) == STATUS_SUCCESS);
    CHECK(SimIo(TRUE, 144, 1, 0) == STATUS_SUCCESS && SimIo(TRUE, 7, 128, 1) == STATUS_SUCCESS);
    CHECK(SimIo(FALSE, 7, 128, 0) == STATUS_SUCCESS && SimIo(FALSE, 0, 9, 2) == STATUS_SUCCESS &&
          SimIo(FALSE, 144, 1, 1) == STATUS_SUCCESS);
    /* After an error dumpsdport resets the host, sets the card up again and
     * repeats the I/O. */
    for (ULONG Write = 0; Write < 2; ++Write) {
        Fault.BadData = 1;
        CHECK(SimIo((BOOLEAN)Write, 30, 32, 1) == STATUS_CRC_ERROR);
        CHECK(PortPowerOn() && SimIo((BOOLEAN)Write, 30, 32, 1) == STATUS_SUCCESS);
    }
    CHECK(SimIo(FALSE, 0, 128, 1) == STATUS_SUCCESS);
    CHECK(Irql == HIGH_LEVEL && !Timer && !Queued && Registers[MSDC_INTEN / 4] == 0);
    Irql = PASSIVE_LEVEL;
    DumpPort = FALSE;
    Slot = Live;
    Port.Caps = Caps;
    Fault.ProgramUs = 0;
    /* And back in the live slot after the resume. */
    SimFirmware(TRUE);
    CHECK(PortPowerOn());
    SimDisk(192000000U, SdModeSdr104);

    /* Modern Standby, 30 s idle and Fast Startup leave the live slot in D3
     * before dumpsdport starts at HIGH_LEVEL without ACPI. HCLK and the MSDC1
     * source must stay open through D3 (both SdSetVoltage(Off) and
     * SdSetPower(FALSE)) so the dump copy can still write hiberfil.sys or a
     * crash dump. */
    for (ULONG Case = 0; Case < 2; ++Case) {
        if (Case == 0) {
            PortPowerDown();
        } else {
            CHECK(PortBus(SdSetPower, FALSE));
        }
        CHECK(Hclk && Source && !Slot->HostReady && Slot->HostClockOpen && SimHz() == 0);
        Registers[MSDC_INTEN / 4] = 0;
        Timer = Queued = FALSE;
        Slot = (MTK_SD_SLOT *)DumpStorage;
        RtlFillMemory(DumpStorage, sizeof(DumpStorage), 0);
        Slot->CrashdumpMode = TRUE;
        Irql = HIGH_LEVEL;
        DumpPort = TRUE;
        DumpHook = NULL;
        CHECK(Initialize(MSDC1_BASE, MSDC1_REGISTER_BYTES, TRUE) == STATUS_SUCCESS);
        Port.Caps.Supported.SDR104 = Port.Caps.Supported.SDR50 = 0;
        CHECK(PortPowerOn() && Port.MaxKhz == 208000U && SimHz() == 24000000U && Sim.Mode == SdModeHigh);
        CHECK(SimIo(TRUE, 0, 16, 0) == STATUS_SUCCESS && SimIo(FALSE, 0, 16, 0) == STATUS_SUCCESS);
        CHECK(Irql == HIGH_LEVEL && !Timer && !Queued && Registers[MSDC_INTEN / 4] == 0);
        Irql = PASSIVE_LEVEL;
        DumpPort = FALSE;
        Slot = Live;
        Port.Caps = Caps;
        SimFirmware(TRUE);
        CHECK(PortPowerOn());
        SimDisk(192000000U, SdModeSdr104);
    }
}

static void
CardTests(void)
{
    SimOn = TRUE;
    SourceRate = SIM_SOURCE_HZ;
    PendingIo = FALSE;
    OfferCardNotify = FALSE;
    Card = TRUE;
    ReleaseStop();
    Api.GetSlotCapabilities(Slot, &Port.Caps);
    CardStarts();
    CardTuning();
    CardSetupErrors();
    CardTiming();
    CardRecords();
    CardWriteTiming();
    CardPulled();
    CardRevival();
    CardSleep();
    CardDump();
    Api.Cleanup(&Miniport);
    CHECK(!Hclk && !Source && TopUnmaps == TopMaps && Frees == Allocations);
    SimOn = FALSE;
}
