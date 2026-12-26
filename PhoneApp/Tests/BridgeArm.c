/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Compile with the SDK headers and run only in the import-trapping emulator. */
#include "../PhoneDevice.h"
#include "../Sms.h"
#define GetCurrentThreadId BridgeThread
#define GetWindowThreadProcessId BridgeWindowThread
#include "BridgeFake.c"
#include "../Bridge.c"

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)

int TestMain(void)
{
    BridgeScenario(0);
    CHECK(CellularStart((HWND)1));
    CHECK(CellularRefresh() == S_OK && Subscriptions == 2);
    BRIDGE_STATE state;
    CHECK(!CellularRead(&state, sizeof(state) - 1));
    CHECK(CellularRead(&state, sizeof(state)) && state.Active == SIM_COUNT);
    CHECK(state.Lines[1].Generation == 0xf0000022u && equal(state.Lines[1].Number, L"+123"));
    BRIDGE_TARGET line = {state.Session, 1, state.Legacy,
                          state.Lines[1].Generation, state.Lines[1].Sequence};
    CHECK(CellularCall(&line, Dial, L"+1 (2)-3") && Calls == 1);
    BridgeScenario(1);
    CHECK(!CellularCall(&line, Dial, L"+123") && !CellularAudio(&line, LinkMute));
    CHECK(!CellularData(&line) && FAILED(CellularSend(&line, L"+123", L"가나다")));
    CHECK(Calls == 1 && !Audio && !Data && !Sends);
    BridgeScenario(4);
    CHECK(!CellularData(&line));
    CHECK(CellularRead(&state, sizeof(state)) && state.CommandDone && state.CommandSlot == 1);
    CHECK(CellularRead(&state, sizeof(state)) && !state.CommandDone);
    BridgeScenario(5);
    CHECK(CellularAudio(&line, LinkMute) && Audio == 1);
    BridgeScenario(0);
    CHECK(CellularData(&line) && Data == 1);
    CHECK(CellularSend(&line, L"+1 (2)-3", L"가나다") == S_OK && Sends == 1);
    CHECK(!CellularData(&line) && Data == 1);
    BRIDGE_TEXT message;
    LPARAM p = BridgeBorrow(1);
    CHECK(!CellularReceive(p + 1, &message, sizeof(message)));
    CHECK(!CellularReceive(p, &message, sizeof(message) - 1));
    CHECK(CellularReceive(p, &message, sizeof(message)));
    CHECK(message.Slot == 1 && message.Index == 0xf0000005u && equal(message.Body, L"가나다"));
    BridgeBorrow(0);
    CHECK(!CellularReceive(p, &message, sizeof(message)));
    CHECK(CellularReceive(BridgeBorrow(2), &message, sizeof(message)));
    CHECK(message.Completed && FAILED(message.Result) && CellularData(&line));
    CellularStop();
    CHECK(CellularStart((HWND)1) && !CellularData(&line));
    CellularStop();
    CHECK(Stops == 2 && Unsubscribes == 2);
    return 0;
}
