/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Transport.h"
#include "MtpCore.h"

static DWORD Errors, Status, StatusCalls, StallCalls, CancelSignals;
static USHORT OutBytes = 6;
static uint32_t OutTransaction = 42;
static bool Supersede;
static uint8_t In[4];
static const HANDLE CancelHandle = (HANDLE)2, EventCancelHandle = (HANDLE)3;
static WCHAR RegistryPath[128];
static DWORD RegistryPathType, RegistryPathBytes, RegistryPathCalls, RegistryPathTypeOnRead;
static WCHAR RegistrySerial[65];
static DWORD RegistrySerialType;
static DWORD ExpansionMode;
static uint8_t HeapFixture[65536];
static SIZE_T HeapFixtureUsed;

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
static bool sameWideText(const WCHAR *left, const WCHAR *right)
{
    while (*left && *left == *right) { ++left; ++right; }
    return *left == *right;
}

static LSTATUS WINAPI mockRegOpen(HKEY root, LPCWSTR subkey, DWORD options, REGSAM access, PHKEY key)
{
    (void)subkey; (void)options; (void)access;
    EXPECT(root == HKEY_LOCAL_MACHINE);
    *key = (HKEY)1;
    return ERROR_SUCCESS;
}
static LSTATUS WINAPI mockRegClose(HKEY key) { EXPECT(key == (HKEY)1); return ERROR_SUCCESS; }
static LSTATUS WINAPI mockRegGet(HKEY key, LPCWSTR subkey, LPCWSTR name, DWORD flags,
                                LPDWORD type, PVOID data, LPDWORD size)
{
    (void)subkey;
    EXPECT(key == (HKEY)1);
    if (sameWideText(name, L"ExportDirectory")) {
        ++RegistryPathCalls;
        DWORD actualType = RegistryPathCalls == 2 && RegistryPathTypeOnRead
            ? RegistryPathTypeOnRead : RegistryPathType;
        EXPECT((flags & (actualType == REG_SZ ? RRF_RT_REG_SZ : RRF_RT_REG_EXPAND_SZ)) != 0);
        if (type) *type = actualType;
        if (!data) { *size = RegistryPathBytes; return ERROR_SUCCESS; }
        if (*size < RegistryPathBytes) { *size = RegistryPathBytes; return ERROR_MORE_DATA; }
        memcpy(data, RegistryPath, RegistryPathBytes);
        *size = RegistryPathBytes;
        return ERROR_SUCCESS;
    }
    if (sameWideText(name, L"Serial")) {
        EXPECT((flags & RRF_RT_REG_SZ) && !(flags & RRF_RT_REG_EXPAND_SZ));
        if (RegistrySerialType != REG_SZ) return ERROR_UNSUPPORTED_TYPE;
        if (type) *type = RegistrySerialType;
        DWORD bytes = (DWORD)((wcslen(RegistrySerial) + 1) * sizeof(WCHAR));
        if (*size < bytes) return ERROR_MORE_DATA;
        memcpy(data, RegistrySerial, bytes);
        *size = bytes;
        return ERROR_SUCCESS;
    }
    if (sameWideText(name, L"ReadOnly")) return ERROR_FILE_NOT_FOUND;
    return ERROR_FILE_NOT_FOUND;
}
static DWORD WINAPI mockExpand(LPCWSTR source, LPWSTR destination, DWORD capacity)
{
    static const WCHAR expanded[] = L"C:\\ProgramData\\T70Transfer";
    static const WCHAR nonlocal[] = L"\\\\server\\share";
    if (ExpansionMode == 1) return 32765;
    const WCHAR *result = ExpansionMode == 2 ? nonlocal : expanded;
    DWORD needed = (DWORD)wcslen(result) + 1;
    if (!destination) return needed;
    if (capacity < needed) return needed;
    memcpy(destination, result, needed * sizeof(WCHAR));
    (void)source;
    return needed;
}
static HANDLE WINAPI mockHeap(void) { return (HANDLE)1; }
static PVOID WINAPI mockAlloc(HANDLE heap, DWORD flags, SIZE_T bytes)
{
    (void)heap; (void)flags;
    SIZE_T aligned = (HeapFixtureUsed + sizeof(void *) - 1) & ~(sizeof(void *) - 1);
    if (bytes > sizeof(HeapFixture) - aligned) return NULL;
    void *memory = HeapFixture + aligned;
    HeapFixtureUsed = aligned + bytes;
    memset(memory, 0, bytes);
    return memory;
}
static BOOL WINAPI mockFree(HANDLE heap, DWORD flags, PVOID memory)
{ (void)heap; (void)flags; (void)memory; return TRUE; }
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
#define RegOpenKeyExW mockRegOpen
#define RegCloseKey mockRegClose
#define RegGetValueW mockRegGet
#define ExpandEnvironmentStringsW mockExpand
#define GetProcessHeap mockHeap
#define HeapAlloc mockAlloc
#define HeapFree mockFree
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

static DWORD configureRegistry(DWORD type, const WCHAR *path, DWORD reportedBytes)
{
    APP app = {0};
    WCHAR *directory = NULL;
    RegistryPathType = type;
    RegistryPathBytes = reportedBytes ? reportedBytes : (DWORD)((wcslen(path) + 1) * sizeof(WCHAR));
    RegistryPathCalls = 0;
    HeapFixtureUsed = 0;
    RegistrySerialType = REG_SZ;
    memcpy(RegistrySerial, L"sample-serial", sizeof(L"sample-serial"));
    if (RegistryPathBytes <= sizeof(RegistryPath))
        memcpy(RegistryPath, path, (wcslen(path) + 1) * sizeof(WCHAR));
    DWORD result = readServiceParameters(&app, &directory);
    if (directory) HeapFree(GetProcessHeap(), 0, directory);
    return result;
}

static int testRegistrySettings(void)
{
    static const WCHAR local[] = L"D:\\T70Transfer";
    static const WCHAR variable[] = L"%ProgramData%\\T70Transfer";
    RegistryPathTypeOnRead = 0;
    ExpansionMode = 0;
    CHECK(configureRegistry(REG_SZ, local, 0) == ERROR_SUCCESS);
    CHECK(configureRegistry(REG_EXPAND_SZ, variable, 0) == ERROR_SUCCESS);
    RegistryPathType = REG_SZ;
    RegistryPathTypeOnRead = REG_EXPAND_SZ;
    RegistryPathBytes = sizeof(local);
    memcpy(RegistryPath, local, sizeof(local));
    RegistryPathCalls = 0;
    RegistrySerialType = REG_SZ;
    memcpy(RegistrySerial, L"sample-serial", sizeof(L"sample-serial"));
    APP app = {0};
    WCHAR *directory = NULL;
    CHECK(readServiceParameters(&app, &directory) == ERROR_SUCCESS);
    CHECK(sameWideText(directory, L"C:\\ProgramData\\T70Transfer"));
    HeapFree(GetProcessHeap(), 0, directory);
    RegistryPathTypeOnRead = 0;
    CHECK(configureRegistry(REG_SZ, L"C:", 2 * sizeof(WCHAR)) == ERROR_BAD_PATHNAME);
    CHECK(configureRegistry(REG_SZ, local, sizeof(WCHAR) + 1) == ERROR_BAD_PATHNAME);
    CHECK(configureRegistry(REG_SZ, L"\\\\server\\share", 0) == ERROR_BAD_PATHNAME);
    RegistryPathType = REG_SZ;
    RegistryPathBytes = sizeof(local);
    memcpy(RegistryPath, local, sizeof(local));
    RegistryPathCalls = 0;
    RegistrySerialType = REG_EXPAND_SZ;
    CHECK(readServiceParameters(&app, &directory) == ERROR_UNSUPPORTED_TYPE);
    RegistrySerialType = REG_SZ;
    ExpansionMode = 1;
    CHECK(configureRegistry(REG_EXPAND_SZ, variable, 0) == ERROR_BAD_PATHNAME);
    ExpansionMode = 2;
    CHECK(configureRegistry(REG_EXPAND_SZ, variable, 0) == ERROR_BAD_PATHNAME);
    return 0;
}

int TestMain(void)
{
    CHECK(testRegistrySettings() == 0);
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
