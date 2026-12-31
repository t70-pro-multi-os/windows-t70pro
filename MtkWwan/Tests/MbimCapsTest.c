/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../MbimCore.h"
#include "../MbimProtocol.h"
#include <string.h>

#define CHECK(Condition) do { if (!(Condition)) return __LINE__; } while (0)

static MBIM_CORE Core, Peer;
static MBIM_ROUTES Routes;

static uint32_t Load32(const uint8_t *P)
{
    uint32_t Value;
    memcpy(&Value, P, sizeof(Value));
    return Value;
}

/* The production ARM64 code handles both requests while the modem starts.
 * Poison the reuse buffer to check that alignment bytes really are cleared. */
static int CheckCaps(bool Extended, const char *Firmware, uint32_t Tid)
{
    const uint8_t Basic[] = MBIM_UUID_BASIC_CONNECT_BYTES;
    const uint8_t BasicExtensions[] = MBIM_UUID_BASIC_CONNECT_EXTENSIONS_BYTES;
    const uint32_t Cid = Extended ? MBIM_CID_MS_DEVICE_CAPS_V2 : MBIM_CID_DEVICE_CAPS;
    const uint32_t Header[] = {MBIM_COMMAND_MSG, MBIM_COMMAND_MSG_HEADER_SIZE, Tid, 1, 0};
    uint8_t Request[MBIM_COMMAND_MSG_HEADER_SIZE] = {0};
    memcpy(Request, Header, sizeof(Header));
    memcpy(Request + sizeof(Header), Extended ? BasicExtensions : Basic, sizeof(Basic));
    memcpy(Request + 36, &Cid, sizeof(Cid));
    memcpy(Core.Firmware, Firmware, strlen(Firmware) + 1U);
    memset(Core.Build, 0xa5, sizeof(Core.Build));
    CHECK(MbimCoreSubmitFragment(&Core, Request, sizeof(Request), Tid) == MbimCoreOk);

    uint8_t Reply[512];
    bool More;
    size_t Bytes;
    CHECK(MbimCoreFetchResponse(&Core, Reply, sizeof(Reply), &Bytes, &More) == MbimCoreOk);
    CHECK(!More && Load32(Reply) == MBIM_COMMAND_DONE && Load32(Reply + 8) == Tid &&
          Load32(Reply + 36) == Cid && Load32(Reply + 40) == MBIM_STATUS_SUCCESS);
    const uint8_t *Info = Reply + MBIM_COMMAND_DONE_HEADER_SIZE;
    size_t Next = Extended ? 68U : 64U;
    const char *const Strings[] = {Core.Imei, Firmware, Core.Config.HardwareInfo};
    for (unsigned I = 0; I < 3U; ++I) {
        const size_t Count = strlen(Strings[I]);
        CHECK(Load32(Info + 40U + I * 8U) == Next);
        CHECK(Load32(Info + 44U + I * 8U) == 2U * Count);
        CHECK(Next + 2U * Count <= Bytes - MBIM_COMMAND_DONE_HEADER_SIZE);
        for (size_t J = 0; J < Count; ++J) {
            CHECK(Info[Next++] == (uint8_t)Strings[I][J]);
            CHECK(Info[Next++] == 0);
        }
        for (; (Next & 3U) != 0; ++Next) {
            CHECK(Next < Bytes - MBIM_COMMAND_DONE_HEADER_SIZE && Info[Next] == 0);
        }
    }
    CHECK(Next == Load32(Reply + 44) && Next + MBIM_COMMAND_DONE_HEADER_SIZE == Bytes);
    return 0;
}

int TestMain(void)
{
    const MBIM_CORE_CONFIG Config = {.MaxControlTransfer = 512, .MaxSessions = 4,
                                     .HardwareInfo = "MediaTek MT6789"};
    MbimCoreInitialize(&Core, &Config, NULL);
    MbimCoreInitialize(&Peer, &Config, NULL);
    MbimLinesInitialize(&Routes, &Core, &Peer, 1);
    MbimLinesSetExecutors(&Routes, SIM_COUNT);
    MbimCoreSetModemState(&Core, MbimModemBooting, 1);
    memcpy(Core.Imei, "001010000000001", sizeof("001010000000001"));
    const uint32_t Open[] = {MBIM_OPEN_MSG, MBIM_OPEN_MSG_SIZE, 1, 512};
    CHECK(MbimCoreSubmitFragment(&Core, Open, sizeof(Open), 1) == MbimCoreOk);
    uint8_t Reply[64];
    size_t Bytes;
    bool More;
    CHECK(MbimCoreFetchResponse(&Core, Reply, sizeof(Reply), &Bytes, &More) == MbimCoreOk);
    CHECK(Load32(Reply) == MBIM_OPEN_DONE && !More);

    int Result = CheckCaps(false, "Firmware test", 2);
    if (Result) return Result;
    Result = CheckCaps(true, "Firmware test", 3);
    if (Result) return Result;
    return CheckCaps(true, "012345678901234567890123456789", 4);
}
