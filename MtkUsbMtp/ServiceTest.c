/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Transport.h"
#include "MtpCore.h"

static DWORD Errors, Status, StatusCalls, StallCalls, CancelSignals;
static USHORT OutBytes = 6;
static uint32_t OutTransaction = 42;
static bool Supersede;
static uint8_t In[4];
static const HANDLE CancelHandle = (HANDLE)2, EventCancelHandle = (HANDLE)3;

#define EXPECT(v) do { if (!(v)) ++Errors; } while (0)
#define CHECK(v) do { if (Errors || !(v)) return __LINE__; } while (0)

static void WINAPI lockSRW(PSRWLOCK lock) { (void)lock; }
static void WINAPI unlockSRW(PSRWLOCK lock) { (void)lock; }
static BOOL WINAPI signalEvent(HANDLE event)
{
    if (event == CancelHandle || event == EventCancelHandle) {
        EXPECT(StatusCalls != 0 && Status == ERROR_SUCCESS);
        ++CancelSignals;
    }
    return TRUE;
}
static BOOL WINAPI enterCore(LPCRITICAL_SECTION lock) { (void)lock; return TRUE; }
static void WINAPI leaveCore(LPCRITICAL_SECTION lock) { (void)lock; }

static DWORD statusResponse(MTK_USBFN_PORT *port, const USB_DEFAULT_PIPE_SETUP_PACKET *setup);
static DWORD stallResponse(MTK_USBFN_PORT *port, const USB_DEFAULT_PIPE_SETUP_PACKET *setup);
static DWORD sendResponse(MTK_USBFN_PORT *port, const USB_DEFAULT_PIPE_SETUP_PACKET *setup,
                          const void *buffer, USHORT length);
static DWORD cancelPayload(MTK_USBFN_PORT *port, const USB_DEFAULT_PIPE_SETUP_PACKET *setup,
                           void *buffer, USHORT capacity, USHORT *actual);

#define AcquireSRWLockExclusive lockSRW
#define ReleaseSRWLockExclusive unlockSRW
#define AcquireSRWLockShared lockSRW
#define ReleaseSRWLockShared unlockSRW
#define SetEvent signalEvent
#define TryEnterCriticalSection enterCore
#define LeaveCriticalSection leaveCore
#define MtkMtpTransportControlIn sendResponse
#define MtkMtpTransportControlOut cancelPayload
#define MtkMtpTransportControlStatus statusResponse
#define MtkMtpTransportControlStall stallResponse
#include "Service.c"

static LINK Fixture;

static DWORD statusResponse(MTK_USBFN_PORT *port, const USB_DEFAULT_PIPE_SETUP_PACKET *setup)
{
    EXPECT(port == Fixture.port && CancelSignals == 0);
    if (setup->bRequest != 0x67) {
        EXPECT(Fixture.controlGate && !Fixture.reset && Fixture.cancelId == NO_TRANSACTION);
        if (Supersede) transactionChanged(&Fixture, 43, true);
    }
    ++StatusCalls;
    return Status;
}
static DWORD stallResponse(MTK_USBFN_PORT *port, const USB_DEFAULT_PIPE_SETUP_PACKET *setup)
{
    EXPECT(port == Fixture.port && setup->bRequest == 0x64 && CancelSignals == 0);
    ++StallCalls;
    return ERROR_SUCCESS;
}
static DWORD sendResponse(MTK_USBFN_PORT *port, const USB_DEFAULT_PIPE_SETUP_PACKET *setup,
                          const void *buffer, USHORT length)
{
    EXPECT(port == Fixture.port && setup->bRequest == 0x67 && length == sizeof(In));
    memcpy(In, buffer, sizeof(In));
    return ERROR_SUCCESS;
}
static DWORD cancelPayload(MTK_USBFN_PORT *port, const USB_DEFAULT_PIPE_SETUP_PACKET *setup,
                           void *buffer, USHORT capacity, USHORT *actual)
{
    EXPECT(port == Fixture.port && setup->bRequest == 0x64 && capacity == 6 && Fixture.controlGate);
    uint8_t data[6] = {1, 0x40, (uint8_t)OutTransaction, (uint8_t)(OutTransaction >> 8),
                       (uint8_t)(OutTransaction >> 16), (uint8_t)(OutTransaction >> 24)};
    memcpy(buffer, data, sizeof(data));
    *actual = OutBytes;
    return ERROR_SUCCESS;
}

static void resetFixture(void)
{
    ZeroMemory(&Fixture, sizeof(Fixture));
    Fixture.port = (MTK_USBFN_PORT *)1;
    Fixture.cancel = CancelHandle;
    Fixture.eventCancel = EventCancelHandle;
    Fixture.configured = true;
    Fixture.activeId = 42;
    Fixture.cancelId = NO_TRANSACTION;
    Fixture.core.Initialized = true;
    Fixture.core.Active = true;
    Fixture.core.Transaction = 42;
    Status = StatusCalls = StallCalls = CancelSignals = 0;
    Supersede = false;
    OutBytes = 6;
    OutTransaction = 42;
}

int TestMain(void)
{
    USB_DEFAULT_PIPE_SETUP_PACKET setup = {0};
    setup.bmRequestType.B = 0x21;
    setup.bRequest = 0x64;
    setup.wLength = 6;

    resetFixture();
    CHECK(controlRequest(&Fixture, &setup) == ERROR_SUCCESS);
    CHECK(StatusCalls == 1 && CancelSignals == 1 && Fixture.cancelId == 42 && !Fixture.controlGate);

    resetFixture();
    Supersede = true;
    CHECK(controlRequest(&Fixture, &setup) == ERROR_SUCCESS);
    CHECK(StatusCalls == 1 && !CancelSignals && Fixture.cancelId == NO_TRANSACTION && Fixture.activeId == 43);

    resetFixture();
    OutBytes = 5;
    CHECK(controlRequest(&Fixture, &setup) == ERROR_SUCCESS);
    CHECK(StallCalls == 1 && !StatusCalls && !CancelSignals && !Fixture.controlGate);

    resetFixture();
    setup.bRequest = 0x66;
    setup.wLength = 0;
    Status = ERROR_OPERATION_ABORTED;
    CHECK(controlRequest(&Fixture, &setup) == ERROR_OPERATION_ABORTED);
    CHECK(StatusCalls == 1 && !CancelSignals && !Fixture.reset && !Fixture.controlGate);
    Status = ERROR_SUCCESS;
    CHECK(controlRequest(&Fixture, &setup) == ERROR_SUCCESS);
    CHECK(StatusCalls == 2 && CancelSignals == 2 && Fixture.reset && !Fixture.controlGate);

    resetFixture();
    setup.bmRequestType.B = 0xa1;
    setup.bRequest = 0x67;
    setup.wLength = 4;
    CHECK(MtkMtpCoreCancel(&Fixture.core, 42));
    Status = ERROR_OPERATION_ABORTED;
    CHECK(controlRequest(&Fixture, &setup) == ERROR_OPERATION_ABORTED);
    CHECK(In[2] == 0x1f && In[3] == 0x20 && !Fixture.acknowledgedStatus);
    Status = ERROR_SUCCESS;
    CHECK(controlRequest(&Fixture, &setup) == ERROR_SUCCESS);
    CHECK(In[2] == 0x1f && In[3] == 0x20 && Fixture.acknowledgedStatus);
    CHECK(controlRequest(&Fixture, &setup) == ERROR_SUCCESS);
    CHECK(In[2] == 0x01 && In[3] == 0x20 && !Fixture.acknowledgedStatus);
    return 0;
}
