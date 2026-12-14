// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "VendorInit.h"

C_ASSERT(FIELD_OFFSET(MTK_BT_VENDOR_DIAG, Magic) == 0x00);
C_ASSERT(FIELD_OFFSET(MTK_BT_VENDOR_DIAG, Version) == 0x04);
C_ASSERT(FIELD_OFFSET(MTK_BT_VENDOR_DIAG, Size) == 0x06);
C_ASSERT(FIELD_OFFSET(MTK_BT_VENDOR_DIAG, Status) == 0x08);
C_ASSERT(FIELD_OFFSET(MTK_BT_VENDOR_DIAG, Stage) == 0x0c);
C_ASSERT(FIELD_OFFSET(MTK_BT_VENDOR_DIAG, Result) == 0x0d);
C_ASSERT(FIELD_OFFSET(MTK_BT_VENDOR_DIAG, Opcode) == 0x0e);
C_ASSERT(FIELD_OFFSET(MTK_BT_VENDOR_DIAG, HciStatus) == 0x10);
C_ASSERT(FIELD_OFFSET(MTK_BT_VENDOR_DIAG, AddressSource) == 0x11);
C_ASSERT(FIELD_OFFSET(MTK_BT_VENDOR_DIAG, Flags) == 0x12);
C_ASSERT(FIELD_OFFSET(MTK_BT_VENDOR_DIAG, Completed) == 0x13);
C_ASSERT(FIELD_OFFSET(MTK_BT_VENDOR_DIAG, Adie) == 0x14);
C_ASSERT(FIELD_OFFSET(MTK_BT_VENDOR_DIAG, Ignored) == 0x18);
C_ASSERT(FIELD_OFFSET(MTK_BT_VENDOR_DIAG, Attempts) == 0x1c);
C_ASSERT(sizeof(MTK_BT_VENDOR_DIAG) == 0x20);

#define HCI_EVENT_COMMAND_COMPLETE 0x0eU
#define HCI_EVENT_COMMAND_STATUS 0x0fU

/*
 * Fields of ap_nvram_btradio_struct (0x17f8 bytes) used by the script, at
 * their record offsets: Radio +0x0c, RadioExt +0x24, TxPwrChComp_MainAnt
 * +0x58 and TxPwrChComp_AuxAnt +0x88 (sent together), RadioTotal +0xb8 and
 * Sleep +0x12. The stock 0x6789 defaults are libcustom_nvram.so
 * 0x268f4 (MT6631) and 0x280ec (other A-die), equal to the HAL fallbacks at
 * .rodata 0xe0f0 and 0xf8e8. They differ only in Radio. In both, RadioTotal
 * starts with 0xff and the other bytes used here are zero.
 */
static const UCHAR RadioMt6631[8] = {0x07, 0x00, 0x00, 0x00, 0x05, 0x08, 0x00, 0x00};
static const UCHAR RadioMt6635[8] = {0x08, 0x00, 0x00, 0x00, 0x06, 0x09, 0x00, 0x00};
static const UCHAR SleepDefault[7] = {0x03, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00};
#define TX_POWER_OFFSET_BYTES 96U
#define RADIO_TOTAL_PARAMETERS 255U
#define RADIO_TOTAL_FIRST 0xffU

static const struct {
    USHORT Opcode;
    UCHAR Parameters;
} Commands[] = {
    [MtkBtVendorStageAddress] = {0xfc1a, MTK_BT_ADDRESS_BYTES},
    [MtkBtVendorStageRadio] = {0xfc79, sizeof(RadioMt6631)},
    [MtkBtVendorStageRadioTotal] = {0xfc2d, RADIO_TOTAL_PARAMETERS},
    [MtkBtVendorStageTxPowerOffset] = {0xfc93, TX_POWER_OFFSET_BYTES},
    [MtkBtVendorStageSleepTimeout] = {0xfc7a, sizeof(SleepDefault)},
    [MtkBtVendorStageReset] = {0x0c03, 0},
};

static BOOLEAN VendorStageValid(const MTK_BT_VENDOR_INIT *Init)
{
    return Init->Index < Init->Steps && Init->Steps <= MTK_BT_VENDOR_STEPS &&
           Init->Plan[Init->Index] >= MtkBtVendorStageAddress &&
           Init->Plan[Init->Index] <= MtkBtVendorStageReset;
}

static VOID VendorEnterStep(MTK_BT_VENDOR_INIT *Init, ULONGLONG NowMs)
{
    if (Init->Index >= Init->Steps) {
        Init->State = MtkBtVendorDone;
        return;
    }
    Init->StepMs = NowMs;
    Init->Opcode = Commands[Init->Plan[Init->Index]].Opcode;
    Init->State = MtkBtVendorSend;
}

MTK_BT_VENDOR_STATUS MtkBtVendorBegin(MTK_BT_VENDOR_INIT *Init,
                                      const MTK_BT_VENDOR_CONFIG *Config, ULONGLONG NowMs)
{
    if (!Init) return MtkBtVendorInvalid;
    RtlZeroMemory(Init, sizeof(*Init));
    Init->State = MtkBtVendorInvalid;
    if (!Config || !MtkBtAddressValid(Config->Address) ||
        (Config->Adie && Config->Adie != MTK_BT_ADIE_MT6631 && Config->Adie != MTK_BT_ADIE_MT6635))
        return MtkBtVendorInvalid;
    Init->Config = *Config;
    Init->Plan[Init->Steps++] = MtkBtVendorStageAddress;
    if (Config->Adie) {
        Init->Plan[Init->Steps++] = MtkBtVendorStageRadio;
    } else {
        Init->Flags |= MTK_BT_VENDOR_FLAG_RADIO_OMITTED;
    }
    Init->Plan[Init->Steps++] = MtkBtVendorStageRadioTotal;
    Init->Plan[Init->Steps++] = MtkBtVendorStageTxPowerOffset;
    Init->Plan[Init->Steps++] = MtkBtVendorStageSleepTimeout;
    Init->Plan[Init->Steps++] = MtkBtVendorStageReset;
    VendorEnterStep(Init, NowMs);
    return Init->State;
}

MTK_BT_VENDOR_STATUS MtkBtVendorPoll(MTK_BT_VENDOR_INIT *Init, ULONGLONG NowMs)
{
    if (!Init) return MtkBtVendorInvalid;
    if ((Init->State == MtkBtVendorSend || Init->State == MtkBtVendorWait) &&
        NowMs >= Init->StepMs && NowMs - Init->StepMs >= MTK_BT_VENDOR_TIMEOUT_MS)
        Init->State = MtkBtVendorTimeout;
    return Init->State;
}

NTSTATUS MtkBtVendorCommand(const MTK_BT_VENDOR_INIT *Init, UCHAR *Packet,
                            ULONG Capacity, PULONG Length)
{
    if (!Length) return STATUS_INVALID_PARAMETER;
    *Length = 0;
    if (!Init || !Packet || Init->State != MtkBtVendorSend || !VendorStageValid(Init))
        return STATUS_INVALID_DEVICE_STATE;
    MTK_BT_VENDOR_STAGE Stage = (MTK_BT_VENDOR_STAGE)Init->Plan[Init->Index];
    ULONG Parameters = Commands[Stage].Parameters;
    if (Capacity < 3U + Parameters) return STATUS_BUFFER_TOO_SMALL;
    RtlZeroMemory(Packet, 3U + Parameters);
    Packet[0] = (UCHAR)Commands[Stage].Opcode;
    Packet[1] = (UCHAR)(Commands[Stage].Opcode >> 8);
    Packet[2] = (UCHAR)Parameters;
    UCHAR *Parameter = Packet + 3;
    switch (Stage) {
    case MtkBtVendorStageAddress:
        // Set_Local_BD_Addr copies NVRAM addr[5] down to addr[0].
        for (ULONG Index = 0; Index < MTK_BT_ADDRESS_BYTES; ++Index)
            Parameter[Index] = Init->Config.Address[MTK_BT_ADDRESS_BYTES - 1U - Index];
        break;
    case MtkBtVendorStageRadio: {
        // Chip type 4: Radio[0..5] then RadioExt[0..1].
        const UCHAR *Radio = Init->Config.Adie == MTK_BT_ADIE_MT6631 ? RadioMt6631 : RadioMt6635;
        for (ULONG Index = 0; Index < sizeof(RadioMt6631); ++Index) Parameter[Index] = Radio[Index];
        break;
    }
    case MtkBtVendorStageRadioTotal:
        // The .rodata header supplies a leading zero before RadioTotal.
        Parameter[1] = RADIO_TOTAL_FIRST;
        break;
    case MtkBtVendorStageSleepTimeout:
        for (ULONG Index = 0; Index < sizeof(SleepDefault); ++Index)
            Parameter[Index] = SleepDefault[Index];
        break;
    default:
        // TX power channel compensation defaults are zero; HCI_Reset has none.
        break;
    }
    *Length = 3U + Parameters;
    return STATUS_SUCCESS;
}

MTK_BT_VENDOR_STATUS MtkBtVendorSent(MTK_BT_VENDOR_INIT *Init)
{
    if (!Init || Init->State != MtkBtVendorSend) return MtkBtVendorInvalid;
    Init->State = MtkBtVendorWait;
    return Init->State;
}

MTK_BT_VENDOR_STATUS MtkBtVendorEvent(MTK_BT_VENDOR_INIT *Init, const UCHAR *Event, ULONG Length,
                                      ULONGLONG NowMs)
{
    if (!Init || (!Event && Length)) return MtkBtVendorInvalid;
    // Only a command on the wire can be answered.
    if (Init->State == MtkBtVendorWait && Length >= 2U && Event[1] == Length - 2U) {
        if (Event[0] == HCI_EVENT_COMMAND_COMPLETE && Length >= 5U &&
            (USHORT)(Event[3] | (Event[4] << 8)) == Init->Opcode) {
            if (Length < 6U) {
                Init->State = MtkBtVendorMalformed;
                return Init->State;
            }
            if (Event[5]) {
                Init->HciStatus = Event[5];
                Init->State = MtkBtVendorRejected;
                return Init->State;
            }
            ++Init->Index;
            VendorEnterStep(Init, NowMs);
            return Init->State;
        }
        if (Event[0] == HCI_EVENT_COMMAND_STATUS && Length >= 6U &&
            (USHORT)(Event[4] | (Event[5] << 8)) == Init->Opcode) {
            if (Event[2]) {
                Init->HciStatus = Event[2];
                Init->State = MtkBtVendorRejected;
                return Init->State;
            }
            ++Init->Index;
            VendorEnterStep(Init, NowMs);
            return Init->State;
        }
    }
    if (Init->Ignored != MAXULONG) ++Init->Ignored;
    return MtkBtVendorUnrelated;
}

BOOLEAN MtkBtAddressValid(const UCHAR Address[MTK_BT_ADDRESS_BYTES])
{
    static const UCHAR StockDefault[MTK_BT_ADDRESS_BYTES] = {0x00, 0x00, 0x46, 0x00, 0x00, 0x01};
    BOOLEAN Zero = TRUE, Broadcast = TRUE, Default = TRUE;
    if (!Address) return FALSE;
    for (ULONG Index = 0; Index < MTK_BT_ADDRESS_BYTES; ++Index) {
        Zero = Zero && !Address[Index];
        Broadcast = Broadcast && Address[Index] == 0xff;
        Default = Default && Address[Index] == StockDefault[Index];
    }
    // Group bit of the first transmitted octet, the most significant here.
    if (Zero || Broadcast || Default || (Address[0] & 1U)) return FALSE;
    // The lower address part 0x9e8b00-0x9e8b3f is reserved for inquiry access codes.
    return !(Address[3] == 0x9e && Address[4] == 0x8b && Address[5] <= 0x3f);
}

BOOLEAN MtkBtAddressFromRandom(const UCHAR Random[MTK_BT_ADDRESS_BYTES],
                               UCHAR Address[MTK_BT_ADDRESS_BYTES])
{
    if (!Random || !Address) return FALSE;
    for (ULONG Index = 0; Index < MTK_BT_ADDRESS_BYTES; ++Index) Address[Index] = Random[Index];
    // Unicast, locally administered: not an IEEE-assigned public address.
    Address[0] = (UCHAR)((Address[0] & ~1U) | 2U);
    return MtkBtAddressValid(Address);
}

VOID MtkBtVendorDiag(const MTK_BT_VENDOR_INIT *Init, NTSTATUS Status, UCHAR AddressSource,
                     ULONG Attempts, MTK_BT_VENDOR_DIAG *Diag)
{
    if (!Diag) return;
    RtlZeroMemory(Diag, sizeof(*Diag));
    Diag->Magic = MTK_BT_VENDOR_DIAG_MAGIC;
    Diag->Version = MTK_BT_VENDOR_DIAG_VERSION;
    Diag->Size = sizeof(*Diag);
    Diag->Status = Status;
    Diag->AddressSource = AddressSource;
    Diag->Attempts = Attempts;
    if (!Init) return;
    Diag->Result = (UCHAR)Init->State;
    Diag->Stage = Init->State == MtkBtVendorDone ? (UCHAR)MtkBtVendorStageDone :
                  Init->Index < Init->Steps && Init->Steps <= MTK_BT_VENDOR_STEPS ?
                  Init->Plan[Init->Index] : (UCHAR)MtkBtVendorStageNone;
    Diag->Opcode = Init->Opcode;
    Diag->HciStatus = Init->HciStatus;
    Diag->Flags = Init->Flags;
    Diag->Completed = (UCHAR)(Init->Index <= Init->Steps ? Init->Index : 0U);
    Diag->Adie = Init->Config.Adie;
    Diag->Ignored = Init->Ignored;
}
