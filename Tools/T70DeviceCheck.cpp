// SPDX-License-Identifier: BSD-2-Clause-Patent
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cfg.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>
#include <d3d11.h>
#include <d2d1_1.h>
#include <dwmapi.h>
#include <Pdh.h>
#include <shellapi.h>
#include <strsafe.h>
#include <stdarg.h>
#include <stdint.h>

struct Device {
    const wchar_t *prefix;
    const wchar_t *label;
    unsigned seen;
};

static wchar_t report[16384];
static HWND view, refresh, lag, copy;
static constexpr UINT Done = WM_APP + 1;
static constexpr int RefreshId = 100, CopyId = 101, LagId = 102;
static constexpr unsigned LagSeconds = 15;

static void Line(const wchar_t *format, ...)
{
    size_t offset = wcslen(report);
    va_list args;
    va_start(args, format);
    StringCchVPrintfW(report + offset, ARRAYSIZE(report) - offset, format, args);
    va_end(args);
}

static bool Property(DEVINST node, const DEVPROPKEY &key, DEVPROPTYPE expected,
                     void *value, ULONG bytes)
{
    DEVPROPTYPE type = 0;
    return CM_Get_DevNode_PropertyW(node, &key, &type, static_cast<PBYTE>(value), &bytes, 0)
        == CR_SUCCESS && type == expected;
}

static void Devices()
{
    Device devices[] = {
        {L"ACPI\\HANA6799\\", L"CPU", 0},
        {L"ACPI\\HANA678E\\", L"Mali 그래픽", 0},
        {L"ACPI\\HANA67C8\\", L"하드웨어 영상 디코더", 0},
        {L"ACPI\\HANA6792\\", L"내장 SD 리더기", 0},
        {L"ACPI\\HANA67AD\\", L"오디오", 0},
        {L"ACPI\\HANA67AF\\", L"카메라 허브", 0},
        {L"ACPI\\HANA67AA\\", L"전면 카메라", 0},
        {L"ACPI\\HANA67A9\\", L"후면 카메라", 0},
        {L"ACPI\\HANA67A0\\", L"센서 허브", 0},
        {L"ACPI\\HANA6794\\", L"온도 센서", 0},
        {L"ACPI\\HANA67D0\\", L"유휴 깨움 타이머", 0},
        {L"MTK\\MT6789_GNSS\\", L"GNSS", 0},
        {L"ACPI\\HANA67B0\\", L"Wi-Fi", 0},
        {L"ACPI\\HANA67B8\\", L"셀룰러 모뎀", 0},
        {L"ACPI\\MSFT0101\\", L"TPM", 0},
    };
    Line(L"\r\n장치와 적용된 드라이버\r\n");
    ULONG count;
    if (CM_Get_Device_ID_List_SizeW(&count, nullptr, CM_GETIDLIST_FILTER_PRESENT) != CR_SUCCESS ||
        count < 2 || count > 1048576) {
        Line(L"장치 목록 조회 실패\r\n");
        return;
    }
    auto *list = static_cast<wchar_t *>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, count * sizeof(wchar_t)));
    if (!list) return;
    const CONFIGRET rc = CM_Get_Device_ID_ListW(nullptr, list, count, CM_GETIDLIST_FILTER_PRESENT);
    if (rc != CR_SUCCESS) {
        HeapFree(GetProcessHeap(), 0, list);
        Line(L"장치 목록이 변경됐습니다. 새로 고침으로 다시 조회하세요.\r\n");
        return;
    }
    for (auto &entry : devices) {
        for (wchar_t *id = list; *id; id += wcslen(id) + 1) {
            if (_wcsnicmp(id, entry.prefix, wcslen(entry.prefix)) != 0) continue;
            DEVINST node;
            ULONG state = 0, problem = 0;
            if (CM_Locate_DevNodeW(&node, id, 0) != CR_SUCCESS ||
                CM_Get_DevNode_Status(&state, &problem, node, 0) != CR_SUCCESS) continue;
            ++entry.seen;
            wchar_t version[80] = {};
            Property(node, DEVPKEY_Device_DriverVersion, DEVPROP_TYPE_STRING, version, sizeof(version));
            const wchar_t *ver = version[0] ? version : L"버전 없음";
            if (problem) {
                ULONG status = 0;
                if (Property(node, DEVPKEY_Device_ProblemStatus, DEVPROP_TYPE_NTSTATUS, &status, sizeof(status)))
                    Line(L"%s  %s  ·  코드 %lu (0x%08lX)\r\n", entry.label, ver, problem, status);
                else Line(L"%s  %s  ·  코드 %lu\r\n", entry.label, ver, problem);
            } else {
                Line(L"%s  %s  ·  %s\r\n", entry.label, ver, state & DN_STARTED ? L"시작됨" : L"등록됨");
            }
            if (wcscmp(entry.prefix, L"ACPI\\HANA6792\\") == 0) {
                DEVPROP_BOOLEAN safe;
                if (Property(node, DEVPKEY_Device_SafeRemovalRequired, DEVPROP_TYPE_BOOLEAN, &safe, sizeof(safe)))
                    Line(L"  Windows 안전 제거 표시  %s\r\n", safe ? L"있음" : L"없음");
            }
        }
        if (!entry.seen) Line(L"%s  ·  장치 미발견\r\n", entry.label);
    }
    HeapFree(GetProcessHeap(), 0, list);
}

static bool DWORDValue(const wchar_t *key, const wchar_t *name, DWORD *value)
{
    DWORD bytes = sizeof(*value);
    return RegGetValueW(HKEY_LOCAL_MACHINE, key, name, RRF_RT_REG_DWORD, nullptr, value, &bytes) == ERROR_SUCCESS;
}

static void Graphics()
{
    const auto *key = L"SYSTEM\\CurrentControlSet\\Enum\\ACPI\\HANA678E\\0\\Device Parameters\\maliwddm";
    DWORD n;
    Line(L"\r\n그래픽\r\n");
    if (DWORDValue(key, L"SegmentMb", &n)) Line(L"Mali 메모리 상한  %lu MiB\r\n", n);
    if (DWORDValue(key, L"TdrCount", &n)) Line(L"GPU 복구 횟수  %lu\r\n", n);
    if (DWORDValue(key, L"ScanOutAtStart", &n))
        Line(L"부팅 시 화면 경로  모드 %lu · 확인 코드 %lu\r\n", n & 255, n >> 8);
    DWORD copied, direct;
    if (DWORDValue(key, L"T_FlipCopies", &copied) && DWORDValue(key, L"T_FlipsScanned", &direct))
        Line(L"화면 경로 최근 기록  복사 %lu · 직접 출력 %lu\r\n", copied, direct);
    ID3D11Device *gpu = nullptr;
    D3D_FEATURE_LEVEL level = {};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &gpu, &level, nullptr);
    if (FAILED(hr)) {
        Line(L"D3D11 하드웨어 장치 생성 실패  0x%08lX\r\n", static_cast<ULONG>(hr));
        return;
    }
    IDXGIDevice *dxgi = nullptr;
    ID2D1Device *d2d = nullptr;
    hr = gpu->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void **>(&dxgi));
    if (SUCCEEDED(hr)) {
        hr = D2D1CreateDevice(dxgi, nullptr, &d2d);
        dxgi->Release();
    }
    Line(L"D3D11 하드웨어 장치 생성  성공 (기능 수준 0x%04X)\r\n", static_cast<unsigned>(level));
    if (SUCCEEDED(hr)) {
        Line(L"Direct2D 장치 생성  성공\r\n");
        d2d->Release();
    } else Line(L"Direct2D 장치 생성 실패  0x%08lX\r\n", static_cast<ULONG>(hr));
    gpu->Release();
}

static bool ReadCounter(PDH_HCOUNTER counter, double &number)
{
    PDH_FMT_COUNTERVALUE value = {};
    if (!counter || PdhGetFormattedCounterValue(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100,
                                                 nullptr, &value) != ERROR_SUCCESS || value.CStatus > 1)
        return false;
    number = value.doubleValue;
    return true;
}

static bool AcpiTemperatures()
{
    PDH_HQUERY query = nullptr;
    if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS) return false;
    const wchar_t *paths[] = {
        L"\\Thermal Zone Information(\\_TZ.SKN0)\\Temperature",
        L"\\Thermal Zone Information(\\_TZ.SOC0)\\Temperature",
    };
    const wchar_t *labels[] = {L"기판 온도", L"칩 최고 온도"};
    PDH_HCOUNTER handles[ARRAYSIZE(paths)] = {};
    for (unsigned i = 0; i < ARRAYSIZE(paths); ++i)
        PdhAddEnglishCounterW(query, paths[i], 0, &handles[i]);
    bool any = false;
    if (PdhCollectQueryData(query) == ERROR_SUCCESS) {
        for (unsigned i = 0; i < ARRAYSIZE(paths); ++i) {
            double kelvin;
            if (ReadCounter(handles[i], kelvin) && kelvin >= 233 && kelvin < 399) {
                Line(L"%s  %.0f °C (Windows ACPI)\r\n", labels[i], kelvin - 273.15);
                any = true;
            }
        }
    }
    PdhCloseQuery(query);
    return any;
}

static void Thermal()
{
    static const GUID ntc = {0xc5e8b4ee, 0xea13, 0x456d, {0xb2,0xd7,0x7e,0x31,0x4f,0x0b,0x3e,0x56}};
    GUID id = ntc;
    wchar_t path[1024] = {};
    Line(L"\r\n온도와 전원\r\n");
    SYSTEM_POWER_STATUS status;
    if (GetSystemPowerStatus(&status)) {
        const wchar_t *source = status.ACLineStatus == 1 ? L"외부 전원" :
            status.ACLineStatus == 0 ? L"배터리" : L"전원 상태 미확인";
        if (status.BatteryLifePercent <= 100)
            Line(L"%s  ·  배터리 %u%%\r\n", source, static_cast<unsigned>(status.BatteryLifePercent));
        else Line(L"%s\r\n", source);
    }
    if (CM_Get_Device_Interface_ListW(&id, nullptr, path, ARRAYSIZE(path),
                                     CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || !path[0]) {
        if (!AcpiTemperatures()) Line(L"온도 센서 인터페이스 미발견\r\n");
        return;
    }
    HANDLE device = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, 0, nullptr);
    if (device == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        if (!AcpiTemperatures()) {
            if (error == ERROR_ACCESS_DENIED) Line(L"온도 조회에는 관리자 권한이 필요합니다.\r\n");
            else Line(L"온도 센서 열기 실패  오류 %lu\r\n", error);
        }
        return;
    }
    for (DWORD i = 0; i < 2; ++i) {
        struct Reading { DWORD raw; LONG milli; DWORD deciKelvin; } data = {};
        DWORD channel = 0, bytes = 0;
        const wchar_t *name = i ? L"칩 최고 온도" : L"기판 온도";
        if (DeviceIoControl(device, 0x226000u + 4*i, &channel, sizeof(channel),
                            &data, sizeof(data), &bytes, nullptr) &&
            bytes == sizeof(data) && data.milli >= -40000 && data.milli <= 125000 &&
            data.deciKelvin == static_cast<DWORD>((data.milli + 273200) / 100)) {
            Line(L"%s  %.1f °C\r\n", name, data.milli / 1000.0);
        } else Line(L"%s  값 없음\r\n", name);
    }
    CloseHandle(device);
}

static void Storage()
{
    DWORD io[50] = {}, bytes = sizeof(io);
    Line(L"\r\nSD 누적 기록\r\n");
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\MtkSd",
                    L"MtkSdIo", RRF_RT_REG_BINARY, nullptr, io, &bytes) == ERROR_SUCCESS &&
        bytes >= 56 && io[0] >= 1 && io[0] <= 3) {
        Line(L"협상  %.1f MHz / %lu비트  ·  블록 전송 실패 %lu회\r\n", io[12]/1000.0, io[13], io[7]);
        Line(L"최장 블록 전송  %.1f ms (CMD%lu)\r\n", io[10]/1000.0, io[11]);
        if (io[0] == 3 && bytes >= 140 && io[20])
            Line(L"최장 SD 요청  %lu ms (CMD%lu, 부팅 후 %.1f초)  ·  최장 버스 작업 %lu ms\r\n",
                 io[20], io[21], io[22]/1000.0, io[26]);
    } else Line(L"MtkSd 기록 없음\r\n");
}

static void CpuParking()
{
    ULONG bytes = 0;
    GetSystemCpuSetInformation(nullptr, 0, &bytes, nullptr, 0);
    if (!bytes || bytes > 65536) return;
    auto *buffer = static_cast<BYTE *>(HeapAlloc(GetProcessHeap(), 0, bytes));
    if (!buffer) return;
    ULONG used = 0;
    if (GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer),
                                   bytes, &used, nullptr, 0) && used <= bytes) {
        unsigned parked = 0, total = 0;
        for (ULONG offset = 0; used - offset >= 2 * sizeof(ULONG);) {
            auto *rec = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION *>(buffer + offset);
            if (rec->Size < sizeof(SYSTEM_CPU_SET_INFORMATION) || rec->Size > used - offset) break;
            if (rec->Type == CpuSetInformation) {
                ++total;
                if (rec->CpuSet.Parked) ++parked;
            }
            offset += rec->Size;
        }
        if (total) Line(L"파킹된 논리 프로세서  %u / %u\r\n", parked, total);
    }
    HeapFree(GetProcessHeap(), 0, buffer);
}

static void Performance(bool trackLag)
{
    enum { Cpu, Dpc, Mhz, C2, C3, ReadMs, WriteMs, Queue, ReadRate, WriteRate, PageReads };
    wchar_t system[MAX_PATH] = {}, read[100], write[100], queue[100], reads[100], writes[100];
    if (!GetWindowsDirectoryW(system, ARRAYSIZE(system)) || system[1] != L':') wcscpy_s(system, L"C:");
    const wchar_t drive = system[0];
    StringCchPrintfW(read, ARRAYSIZE(read), L"\\LogicalDisk(%c:)\\Avg. Disk sec/Read", drive);
    StringCchPrintfW(write, ARRAYSIZE(write), L"\\LogicalDisk(%c:)\\Avg. Disk sec/Write", drive);
    StringCchPrintfW(queue, ARRAYSIZE(queue), L"\\LogicalDisk(%c:)\\Avg. Disk Queue Length", drive);
    StringCchPrintfW(reads, ARRAYSIZE(reads), L"\\LogicalDisk(%c:)\\Disk Reads/sec", drive);
    StringCchPrintfW(writes, ARRAYSIZE(writes), L"\\LogicalDisk(%c:)\\Disk Writes/sec", drive);
    struct Counter { const wchar_t *path; const wchar_t *name; double scale; PDH_HCOUNTER handle; };
    Counter rows[] = {
        {L"\\Processor(_Total)\\% Processor Time", L"CPU 사용률 (%)", 1, nullptr},
        {L"\\Processor(_Total)\\% DPC Time", L"DPC 사용률 (%)", 1, nullptr},
        {L"\\Processor Information(_Total)\\Processor Frequency", L"Windows 보고 CPU 클럭 (MHz)", 1, nullptr},
        {L"\\Processor(_Total)\\% C2 Time", L"CPU C2 유휴 (%)", 1, nullptr},
        {L"\\Processor(_Total)\\% C3 Time", L"CPU C3 유휴 (%)", 1, nullptr},
        {read, L"Windows 볼륨 읽기 대기 (ms)", 1000, nullptr},
        {write, L"Windows 볼륨 쓰기 대기 (ms)", 1000, nullptr},
        {queue, L"Windows 볼륨 대기열 (건)", 1, nullptr},
        {reads, nullptr, 1, nullptr},
        {writes, nullptr, 1, nullptr},
        {L"\\Memory\\Page Reads/sec", nullptr, 1, nullptr},
    };
    Line(L"\r\n%u초 %s  ·  논리 프로세서 %lu개\r\n", trackLag ? LagSeconds : 2u,
         trackLag ? L"잔랙 측정" : L"성능 샘플", GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    CpuParking();
    PDH_HQUERY query = nullptr;
    if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS)
        Line(L"성능 카운터가 응답하지 않습니다.\r\n");
    if (query) {
        for (auto &row : rows) PdhAddEnglishCounterW(query, row.path, 0, &row.handle);
        PdhCollectQueryData(query);
    }
    if (!trackLag) {
        if (!query) return;
        Sleep(2000);
        const bool collected = PdhCollectQueryData(query) == ERROR_SUCCESS;
        for (unsigned i = Cpu; i <= Queue; ++i) {
            double value;
            if (collected && ReadCounter(rows[i].handle, value)) Line(L"%s  %.2f\r\n", rows[i].name, value * rows[i].scale);
            else Line(L"%s  값 없음\r\n", rows[i].name);
        }
        PdhCloseQuery(query);
        return;
    }

    DWM_TIMING_INFO previous = {};
    previous.cbSize = sizeof(previous);
    bool haveDwm = SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &previous));
    if (haveDwm && previous.rateRefresh.uiDenominator)
        Line(L"DWM 보고 주사율  %.2f Hz\r\n",
             static_cast<double>(previous.rateRefresh.uiNumerator) / previous.rateRefresh.uiDenominator);
    Line(L"경과  CPU%% / DPC%% / MHz  ·  읽기 ms / 쓰기 ms / 대기열 / 페이지 읽기·초  ·  DWM 합성 / 지연 / 드롭 / 누락\r\n");
    const unsigned columns[] = {Cpu, Dpc, Mhz, ReadMs, WriteMs, Queue, PageReads};
    const ULONGLONG start = GetTickCount64();
    for (unsigned sample = 0; sample < LagSeconds; ++sample) {
        Sleep(1000);
        const bool collected = query && PdhCollectQueryData(query) == ERROR_SUCCESS;
        Line(L"%5.1fs", (GetTickCount64() - start) / 1000.0);
        for (unsigned column : columns) {
            double value;
            double rate;
            bool hasIo = true;
            if (column == ReadMs || column == WriteMs)
                hasIo = ReadCounter(rows[column == ReadMs ? ReadRate : WriteRate].handle, rate) && rate > 0;
            Line(column == Cpu || column == ReadMs ? L"  ·  " : L" / ");
            if (collected && hasIo && ReadCounter(rows[column].handle, value))
                Line(L"%.1f", value * rows[column].scale);
            else Line(L"—");
        }
        DWM_TIMING_INFO now = {};
        now.cbSize = sizeof(now);
        const bool dwmNow = SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &now));
        if (haveDwm && dwmNow && now.cFrame >= previous.cFrame &&
            now.cFramesLate >= previous.cFramesLate && now.cFramesDropped >= previous.cFramesDropped &&
            now.cFramesMissed >= previous.cFramesMissed) {
            Line(L"  ·  %llu / %llu / %llu / %llu\r\n", now.cFrame - previous.cFrame,
                 now.cFramesLate - previous.cFramesLate, now.cFramesDropped - previous.cFramesDropped,
                 now.cFramesMissed - previous.cFramesMissed);
        } else Line(L"  ·  DWM 값 없음\r\n");
        previous = now;
        haveDwm = dwmNow;
    }
    if (query) PdhCloseQuery(query);
}

static void Collect(bool trackLag)
{
    report[0] = 0;
    SYSTEMTIME time;
    GetLocalTime(&time);
    Line(L"T70 Pro 장치 점검  ·  %04u-%02u-%02u %02u:%02u:%02u\r\n",
         time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond);
    Line(L"드라이버 · 온도 · 그래픽 장치 생성 · 현재 저장장치 응답\r\n");
    Devices();
    Thermal();
    Graphics();
    Storage();
    Performance(trackLag);
}

template<bool TrackLag>
static DWORD WINAPI Worker(void *argument)
{
    Collect(TrackLag);
    PostMessageW(static_cast<HWND>(argument), Done, 0, 0);
    return 0;
}

static void Begin(HWND parent, bool trackLag)
{
    EnableWindow(refresh, FALSE);
    EnableWindow(lag, FALSE);
    EnableWindow(copy, FALSE);
    SetWindowTextW(view, trackLag ? L"15초 동안 측정합니다. 끊기는 동작을 평소처럼 해 주세요." :
                                    L"장치와 성능 카운터를 읽는 중입니다…");
    HANDLE thread = CreateThread(nullptr, 0, trackLag ? Worker<true> : Worker<false>, parent, 0, nullptr);
    if (thread) CloseHandle(thread);
    else {
        SetWindowTextW(view, L"점검 작업을 시작하지 못했습니다.");
        EnableWindow(refresh, TRUE);
        EnableWindow(lag, TRUE);
    }
}

static void CopyReport(HWND parent)
{
    const size_t bytes = (wcslen(report) + 1)*sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!memory) return;
    void *data = GlobalLock(memory);
    if (data) { CopyMemory(data, report, bytes); GlobalUnlock(memory); }
    if (data && OpenClipboard(parent)) {
        if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory)) memory = nullptr;
        CloseClipboard();
    }
    if (memory) GlobalFree(memory);
}

static LRESULT CALLBACK Window(HWND parent, UINT message, WPARAM w, LPARAM l)
{
    switch (message) {
    case WM_CREATE: {
        view = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
            0, 0, 0, 0, parent, nullptr, nullptr, nullptr);
        refresh = CreateWindowW(L"BUTTON", L"새로 고침", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
            0, 0, 0, 0, parent, reinterpret_cast<HMENU>(RefreshId), nullptr, nullptr);
        lag = CreateWindowW(L"BUTTON", L"잔랙 15초 측정", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
            0, 0, 0, 0, parent, reinterpret_cast<HMENU>(LagId), nullptr, nullptr);
        copy = CreateWindowW(L"BUTTON", L"결과 복사", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
            0, 0, 0, 0, parent, reinterpret_cast<HMENU>(CopyId), nullptr, nullptr);
        if (!view || !refresh || !lag || !copy) return -1;
        const auto font = reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT));
        const HWND controls[] = {view, refresh, lag, copy};
        for (HWND control : controls) SendMessageW(control, WM_SETFONT, font, TRUE);
        SetWindowTextW(view, L"새로 고침은 장치와 2초 성능을 조회합니다. 잔랙 15초 측정은 화면과 시스템 응답을 같이 기록합니다.");
        EnableWindow(copy, FALSE);
        return 0;
    }
    case WM_SIZE: {
        int width = LOWORD(l), height = HIWORD(l);
        UINT dpi = GetDpiForWindow(parent);
        int inset = MulDiv(12, dpi, 96), button = MulDiv(112, dpi, 96), row = MulDiv(32, dpi, 96);
        MoveWindow(refresh, inset, inset, button, row, TRUE);
        MoveWindow(lag, inset*2 + button, inset, button, row, TRUE);
        MoveWindow(copy, inset*3 + button*2, inset, button, row, TRUE);
        MoveWindow(view, inset, row+2*inset, width-2*inset, height-row-3*inset, TRUE);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(w) == RefreshId && IsWindowEnabled(refresh)) Begin(parent, false);
        if (LOWORD(w) == LagId && IsWindowEnabled(lag)) Begin(parent, true);
        if (LOWORD(w) == CopyId && IsWindowEnabled(copy)) CopyReport(parent);
        return 0;
    case Done:
        SetWindowTextW(view, report);
        EnableWindow(refresh, TRUE);
        EnableWindow(lag, TRUE);
        EnableWindow(copy, TRUE);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(parent, message, w, l);
    }
}

static int SaveReport(const wchar_t *path, bool trackLag)
{
    Collect(trackLag);
    char text[49152];
    int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, report, -1,
                                    text, sizeof(text), nullptr, nullptr);
    if (bytes < 1) return 1;
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return 2;
    DWORD written = 0;
    const bool ok = WriteFile(file, text, static_cast<DWORD>(bytes - 1), &written, nullptr) &&
                    written == static_cast<DWORD>(bytes - 1);
    CloseHandle(file);
    return ok ? 0 : 1;
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show)
{
    int count = 0;
    wchar_t **args = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!args) return 1;
    if (count != 1) {
        const bool trackLag = wcscmp(args[1], L"--stutter-report") == 0;
        const int code = count == 3 && (trackLag || wcscmp(args[1], L"--report") == 0)
            ? SaveReport(args[2], trackLag) : 2;
        LocalFree(args);
        return code;
    }
    LocalFree(args);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW cls = {};
    cls.lpfnWndProc = Window;
    cls.hInstance = instance;
    cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cls.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    cls.lpszClassName = L"T70DeviceCheck";
    if (!RegisterClassW(&cls)) return 1;
    HWND window = CreateWindowW(cls.lpszClassName, L"T70 Pro 장치 점검", WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 850, 680, nullptr, nullptr, instance, nullptr);
    if (!window) return 1;
    ShowWindow(window, show);
    MSG msg;
    BOOL received;
    while ((received = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
        if (!IsDialogMessageW(window, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return received < 0 ? 1 : static_cast<int>(msg.wParam);
}
