// SPDX-License-Identifier: BSD-2-Clause-Patent
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include "../MtkUsb/UsbStats.h"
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
#include <string.h>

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

struct SdWriteTiming {
    DWORD completedMs, totalUs, blocks, command, firstSource, firstSeenUs;
    DWORD pendingChecks, lastPendingUs, maxCheckGapUs, firstToServiceUs, serviceToStopUs;
};

struct SdIoSnapshot {
    DWORD prefix[58];  // v4
    SdWriteTiming peak, lastSlow;
};

static_assert(sizeof(SdWriteTiming) == 44 && sizeof(SdIoSnapshot) == 320, "MtkSdIo v5 layout");

static void PrintSdWriteTiming(const wchar_t *label, const SdWriteTiming &t)
{
    if (t.firstSource != 1 && t.firstSource != 2) return;
    Line(L"  %s  CMD%lu · %lu블록 · 총 %luµs · 부팅 후 %lums에 완료\r\n",
         label, t.command, t.blocks, t.totalUs, t.completedMs);
    Line(L"    DMA 시작 후 최초 완료 관측  %s +%luµs · ",
         t.firstSource == 1 ? L"IRQ" : L"폴링", t.firstSeenUs);
    if (t.pendingChecks)
        Line(L"마지막 미완료 +%luµs (미완료 %lu회)\r\n", t.lastPendingUs, t.pendingChecks);
    else
        Line(L"미완료 관측 없음\r\n");
    Line(L"    최대 확인 간격 %luµs · 최초 관측→DPC 처리 %luµs · 처리→DMA 정지 %luµs\r\n",
         t.maxCheckGapUs, t.firstToServiceUs, t.serviceToStopUs);
}

static void Storage()
{
    SdIoSnapshot snapshot = {};
    DWORD bytes = sizeof(snapshot);
    const DWORD *io = snapshot.prefix;
    Line(L"\r\nSD 저장 스냅샷 (누적 전송 계수)\r\n");
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\MtkSd",
                    L"MtkSdIo", RRF_RT_REG_BINARY, nullptr, &snapshot, &bytes) == ERROR_SUCCESS &&
        ((io[0] == 1 && bytes >= 72) || (io[0] == 2 && bytes >= 80) ||
         (io[0] == 3 && bytes >= 200) || (io[0] == 4 && bytes >= 232) ||
         (io[0] == 5 && bytes >= sizeof(snapshot)))) {
        Line(L"저장 시점  부팅 후 %.1f초\r\n", io[2]/1000.0);
        Line(L"카드 전송 설정  %.1f MHz / %lu비트  ·  전송 실패 %lu회\r\n", io[12]/1000.0, io[13], io[7]);
        Line(L"가장 긴 블록 전송  %.1f ms (CMD%lu)\r\n", io[10]/1000.0, io[11]);
        const DWORD readTimeIndex = io[0] == 1 ? 14 : 16;
        const DWORD writeTimeIndex = io[0] == 1 ? 16 : 18;
        const ULONGLONG readUs = static_cast<ULONGLONG>(io[readTimeIndex]) |
                                 (static_cast<ULONGLONG>(io[readTimeIndex + 1]) << 32);
        const ULONGLONG writeUs = static_cast<ULONGLONG>(io[writeTimeIndex]) |
                                  (static_cast<ULONGLONG>(io[writeTimeIndex + 1]) << 32);
        if (io[3])
            Line(L"누적 평균 읽기  %.2f ms/회\r\n", static_cast<double>(readUs) / io[3] / 1000.0);
        if (io[4])
            Line(L"누적 평균 쓰기  %.2f ms/회\r\n", static_cast<double>(writeUs) / io[4] / 1000.0);
        if (io[0] >= 3 && io[20])
            Line(L"가장 긴 SD 요청  %lu ms (CMD%lu, 부팅 후 %.1f초에 완료)  ·  가장 긴 버스 작업 %lu ms\r\n",
                 io[20], io[21], io[22]/1000.0, io[26]);
        if (io[0] >= 4) {
            Line(L"1초 이상 걸린 쓰기  %lu회\r\n", io[50]);
            if (io[51]) {
                Line(L"재시도 없이 완료된 가장 긴 쓰기  %.2f ms (%lu블록)\r\n",
                     io[51]/1000.0, io[52]);
                Line(L"  준비 %.2f ms · DMA 전송 %.2f ms · 자동 정지 대기 %.2f ms · 카드 쓰기 완료 대기 %.2f ms\r\n",
                     io[53]/1000.0, io[54]/1000.0, io[55]/1000.0, io[56]/1000.0);
            }
            Line(L"DMA 후 자동 정지 응답 대기 횟수  %lu회\r\n", io[57]);
        }
        if (io[0] == 5) {
            if (memcmp(&snapshot.peak, &snapshot.lastSlow, sizeof(SdWriteTiming)) == 0) {
                PrintSdWriteTiming(L"최장 쓰기 겸 최근 1초 이상 쓰기", snapshot.peak);
            } else {
                PrintSdWriteTiming(L"최장 쓰기", snapshot.peak);
                PrintSdWriteTiming(L"최근 1초 이상 쓰기", snapshot.lastSlow);
            }
        }
    } else Line(L"MtkSd 저장 스냅샷 없음 또는 형식이 맞지 않음\r\n");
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

enum UsbReadStatus {
    UsbReadOk, UsbNoHost, UsbAccessDenied, UsbUnsupported, UsbInvalidResponse, UsbReadFailed
};

static GUID UsbHostControllerInterface =
    {0x3abf6f2d, 0x71c4, 0x462a, {0x8a,0x92,0x1e,0x68,0x61,0xe6,0xaf,0x27}};

static UsbReadStatus FindUsbHostPath(wchar_t **result)
{
    *result = nullptr;
    ULONG chars = 0;
    if (CM_Get_Device_ID_List_SizeW(&chars, nullptr, CM_GETIDLIST_FILTER_PRESENT) != CR_SUCCESS)
        return UsbReadFailed;
    if (chars < 2) return UsbNoHost;
    if (chars > 1048576) return UsbInvalidResponse;
    auto *ids = static_cast<wchar_t *>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                                  static_cast<SIZE_T>(chars) * sizeof(wchar_t)));
    if (!ids) return UsbReadFailed;
    if (CM_Get_Device_ID_ListW(nullptr, ids, chars, CM_GETIDLIST_FILTER_PRESENT) != CR_SUCCESS) {
        HeapFree(GetProcessHeap(), 0, ids);
        return UsbReadFailed;
    }
    const wchar_t prefix[] = L"ACPI\\HANA67AC\\";
    bool queryFailed = false;
    for (wchar_t *id = ids; *id; id += wcslen(id) + 1) {
        if (_wcsnicmp(id, prefix, ARRAYSIZE(prefix) - 1) != 0) continue;
        ULONG pathChars = 0;
        const CONFIGRET sizeResult = CM_Get_Device_Interface_List_SizeW(
            &pathChars, &UsbHostControllerInterface, id, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (sizeResult != CR_SUCCESS) {
            queryFailed = true;
            continue;
        }
        if (pathChars < 2) continue;
        if (pathChars > 65536) {
            queryFailed = true;
            continue;
        }
        auto *paths = static_cast<wchar_t *>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                                        static_cast<SIZE_T>(pathChars) * sizeof(wchar_t)));
        if (!paths) {
            queryFailed = true;
            continue;
        }
        const CONFIGRET listResult = CM_Get_Device_Interface_ListW(
            &UsbHostControllerInterface, id, paths, pathChars, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (listResult == CR_SUCCESS && paths[0]) {
            *result = paths;
            HeapFree(GetProcessHeap(), 0, ids);
            return UsbReadOk;
        }
        if (listResult != CR_SUCCESS) queryFailed = true;
        HeapFree(GetProcessHeap(), 0, paths);
    }
    HeapFree(GetProcessHeap(), 0, ids);
    return queryFailed ? UsbReadFailed : UsbNoHost;
}
static UsbReadStatus ReadUsbStats(MTK_USB_STATS *stats, DWORD *error)
{
    *error = ERROR_SUCCESS;
    wchar_t *path = nullptr;
    UsbReadStatus status = FindUsbHostPath(&path);
    if (status != UsbReadOk) return status;
    HANDLE device = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, 0, nullptr);
    const DWORD createError = device == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    HeapFree(GetProcessHeap(), 0, path);
    if (device == INVALID_HANDLE_VALUE) {
        *error = createError;
        return *error == ERROR_ACCESS_DENIED ? UsbAccessDenied : UsbReadFailed;
    }
    DWORD bytes = 0;
    const BOOL ok = DeviceIoControl(device, IOCTL_MTK_USB_READ_STATS, nullptr, 0,
                                    stats, sizeof(*stats), &bytes, nullptr);
    const DWORD callError = ok ? ERROR_SUCCESS : GetLastError();
    CloseHandle(device);
    if (!ok) {
        *error = callError;
        if (callError == ERROR_ACCESS_DENIED) return UsbAccessDenied;
        if (callError == ERROR_INVALID_FUNCTION || callError == ERROR_NOT_SUPPORTED)
            return UsbUnsupported;
        return UsbReadFailed;
    }
    if (bytes >= sizeof(stats->Version) && stats->Version != MTK_USB_STATS_VERSION)
        return UsbUnsupported;
    if (bytes != sizeof(*stats) || stats->Size != sizeof(*stats))
        return UsbInvalidResponse;
    return UsbReadOk;
}

static constexpr bool UsbCountersMonotonic(const MTK_USB_STATS &before, const MTK_USB_STATS &after)
{
    return after.SampleUs > before.SampleUs &&
           after.Works >= before.Works && after.BusyUs >= before.BusyUs &&
           after.SpinUs >= before.SpinUs && after.Packets >= before.Packets &&
           after.Interrupts >= before.Interrupts && after.DpcRuns >= before.DpcRuns &&
           after.PipeFaults >= before.PipeFaults;
}
static_assert(UsbCountersMonotonic(
    MTK_USB_STATS{MTK_USB_STATS_VERSION, static_cast<ULONG>(sizeof(MTK_USB_STATS)), 100, 1, 2, 3, 4, 5, 6, 7, 0},
    MTK_USB_STATS{MTK_USB_STATS_VERSION, static_cast<ULONG>(sizeof(MTK_USB_STATS)), 200, 2, 3, 4, 5, 6, 7, 8, 0}),
    "monotonic USB counters are accepted");
static_assert(!UsbCountersMonotonic(
    MTK_USB_STATS{MTK_USB_STATS_VERSION, static_cast<ULONG>(sizeof(MTK_USB_STATS)), 100, 2, 2, 3, 4, 5, 6, 7, 0},
    MTK_USB_STATS{MTK_USB_STATS_VERSION, static_cast<ULONG>(sizeof(MTK_USB_STATS)), 200, 1, 3, 4, 5, 6, 7, 8, 0}),
    "reset USB counters are rejected");

static const wchar_t *UsbStatusText(UsbReadStatus status)
{
    switch (status) {
    case UsbNoHost: return L"해당 T70 USB 호스트 인터페이스 없음";
    case UsbAccessDenied: return L"읽기 접근 거부";
    case UsbUnsupported: return L"통계 IOCTL 또는 버전 미지원";
    case UsbInvalidResponse: return L"통계 응답 크기/버전 오류";
    default: return L"읽기 실패";
    }
}

static void ReportUsbStats(UsbReadStatus beforeStatus, DWORD beforeError, const MTK_USB_STATS &before,
                          UsbReadStatus afterStatus, DWORD afterError, const MTK_USB_STATS &after)
{
    if (beforeStatus != UsbReadOk) {
        if (beforeStatus == UsbReadFailed && beforeError != ERROR_SUCCESS)
            Line(L"T70 USB 통계: 시작 조회 불가 (%s, 오류 %lu)\r\n",
                                                  UsbStatusText(beforeStatus), beforeError);
        else Line(L"T70 USB 통계: 시작 조회 불가 (%s)\r\n", UsbStatusText(beforeStatus));
        return;
    }
    if (afterStatus != UsbReadOk) {
        if (afterStatus == UsbReadFailed && afterError != ERROR_SUCCESS)
            Line(L"T70 USB 통계: 종료 조회 불가 (%s, 오류 %lu)\r\n",
                                                 UsbStatusText(afterStatus), afterError);
        else Line(L"T70 USB 통계: 종료 조회 불가 (%s)\r\n", UsbStatusText(afterStatus));
        return;
    }
    if (!UsbCountersMonotonic(before, after)) {
        Line(L"T70 USB 통계: 시간 역행 또는 카운터 재설정으로 구간 계산 불가\r\n");
        return;
    }
    const ULONGLONG elapsedUs = after.SampleUs - before.SampleUs;
    const double elapsed = static_cast<double>(elapsedUs);
    const double elapsedSeconds = elapsed / 1000000.0;
    const double workRate = static_cast<double>(after.Works - before.Works) * 1000000.0 / elapsed;
    const double packetRate = static_cast<double>(after.Packets - before.Packets) * 1000000.0 / elapsed;
    const double busyUs = static_cast<double>(after.BusyUs - before.BusyUs);
    const double busySeconds = busyUs / 1000000.0;
    const double spinSeconds = static_cast<double>(after.SpinUs - before.SpinUs) / 1000000.0;
    const double duty = busyUs * 100.0 / elapsed;
    const double interruptRate = static_cast<double>(after.Interrupts - before.Interrupts) * 1000000.0 / elapsed;
    const ULONG pipeFaults = after.PipeFaults - before.PipeFaults;
    Line(L"T70 USB 호스트: 작업 %.2f회/초 · 패킷 %.2f회/초 · 작업자 바쁨 %.3f초/%.2f초 (%.1f%% 경과시간, CPU 사용률 아님) · 스핀 대기 %.3f초 · 인터럽트 %.2f회/초 · 파이프 오류 +%lu회\r\n",
         workRate, packetRate, busySeconds, elapsedSeconds, duty, spinSeconds, interruptRate, pipeFaults);
}

static void WaitUntilQpc(LONGLONG deadline, LONGLONG frequency)
{
    for (;;) {
        LARGE_INTEGER now;
        if (!QueryPerformanceCounter(&now) || now.QuadPart >= deadline) return;
        const LONGLONG remaining = deadline - now.QuadPart;
        const LONGLONG milliseconds = remaining * 1000 / frequency;
        Sleep(milliseconds > 2 ? static_cast<DWORD>(milliseconds - 1) : 1);
    }
}

static void PrintCounter(bool collected, PDH_HCOUNTER counter, double scale, const wchar_t *format)
{
    double value;
    if (collected && ReadCounter(counter, value)) Line(format, value * scale);
    else Line(L"값 없음");
}

static void PrintDiskAverage(bool collected, PDH_HCOUNTER rateCounter, PDH_HCOUNTER latencyCounter)
{
    double rate, latency;
    if (!collected || !ReadCounter(rateCounter, rate)) Line(L"값 없음");
    else if (rate <= 0) Line(L"I/O 없음");
    else if (!ReadCounter(latencyCounter, latency)) Line(L"값 없음");
    else Line(L"%.1f", latency * 1000);
}

struct DiskPeak {
    unsigned valid;
    bool hasIo;
    double ms;
};

static void SampleDiskPeak(DiskPeak &peak, bool intervalValid,
                           PDH_HCOUNTER rateCounter, PDH_HCOUNTER latencyCounter)
{
    double rate, latency;
    if (!intervalValid || !ReadCounter(rateCounter, rate) || !ReadCounter(latencyCounter, latency)) return;
    ++peak.valid;
    if (rate <= 0) return;
    if (!peak.hasIo || latency * 1000 > peak.ms) peak.ms = latency * 1000;
    peak.hasIo = true;
}

static void PrintDiskPeak(const DiskPeak &peak)
{
    if (peak.hasIo) Line(L"%.1f%s", peak.ms, peak.valid == 4 ? L"" : L"*");
    else if (peak.valid) Line(peak.valid == 4 ? L"I/O 없음" : L"I/O 없음*");
    else Line(L"값 없음");
}

static void Performance(bool trackLag)
{
    enum { Cpu, Dpc, Mhz, C2, C3, ReadMs, WriteMs, Queue, ReadRate, WriteRate, PageReads, Interrupts, Available };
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
        {L"\\Processor(_Total)\\Interrupts/sec", nullptr, 1, nullptr},
        {L"\\Memory\\Available MBytes", nullptr, 1, nullptr},
    };
    Line(L"\r\n%u초 %s  ·  논리 프로세서 %lu개\r\n", trackLag ? LagSeconds : 2u,
         trackLag ? L"잔랙 측정" : L"성능 샘플", GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    CpuParking();
    MTK_USB_STATS usbBefore = {}, usbAfter = {};
    DWORD usbBeforeError = ERROR_SUCCESS, usbAfterError = ERROR_SUCCESS;
    UsbReadStatus usbBeforeStatus = UsbReadFailed, usbAfterStatus = UsbReadFailed;
    if (trackLag) usbBeforeStatus = ReadUsbStats(&usbBefore, &usbBeforeError);

    PDH_HQUERY query = nullptr;
    if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS)
        Line(L"성능 카운터가 응답하지 않습니다\r\n");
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

    struct FastCounter { const wchar_t *path; PDH_HCOUNTER handle; };
    FastCounter fast[] = {
        {reads, nullptr}, {writes, nullptr},
        {read, nullptr}, {write, nullptr},
    };
    PDH_HQUERY fastQuery = nullptr;
    if (PdhOpenQueryW(nullptr, 0, &fastQuery) == ERROR_SUCCESS) {
        for (auto &counter : fast) PdhAddEnglishCounterW(fastQuery, counter.path, 0, &counter.handle);
    } else Line(L"250ms 디스크 표본을 열지 못했습니다\r\n");
    const bool fastReady = fastQuery && PdhCollectQueryData(fastQuery) == ERROR_SUCCESS;
    LARGE_INTEGER fastPrevious = {};
    if (fastReady) QueryPerformanceCounter(&fastPrevious);

    DWM_TIMING_INFO previous = {};
    previous.cbSize = sizeof(previous);
    bool haveDwm = SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &previous));
    if (haveDwm && previous.rateRefresh.uiDenominator)
        Line(L"DWM 보고 주사율  %.2f Hz\r\n",
             static_cast<double>(previous.rateRefresh.uiNumerator) / previous.rateRefresh.uiDenominator);
    Line(L"경과 | CPU%% | CPU 인터럽트/초 | 사용 가능 RAM MiB | DPC%% | MHz | 읽기/쓰기 1초 평균 ms | 읽기/쓰기 250ms 구간 평균 최고 ms | 대기열 | 페이지 읽기/s | DWM 합성/지연/드롭/누락\r\n");
    Line(L"250ms 최고는 각 구간 평균 중 가장 큰 값이며 개별 I/O 최댓값이 아닙니다. * 표본 일부 누락.\r\n");

    LARGE_INTEGER frequency = {}, start = {};
    if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0 ||
        !QueryPerformanceCounter(&start)) {
        Line(L"QPC 경과 시간을 읽지 못했습니다\r\n");
        usbAfterStatus = ReadUsbStats(&usbAfter, &usbAfterError);
        ReportUsbStats(usbBeforeStatus, usbBeforeError, usbBefore,
                       usbAfterStatus, usbAfterError, usbAfter);
        if (fastQuery) PdhCloseQuery(fastQuery);
        if (query) PdhCloseQuery(query);
        return;
    }

    for (unsigned second = 0; second < LagSeconds; ++second) {
        DiskPeak readPeak = {}, writePeak = {};
        for (unsigned quarter = 0; quarter < 4; ++quarter) {
            const unsigned tick = second * 4 + quarter + 1;
            WaitUntilQpc(start.QuadPart + frequency.QuadPart * tick / 4, frequency.QuadPart);
            const bool fastCollected = fastQuery && PdhCollectQueryData(fastQuery) == ERROR_SUCCESS;
            LARGE_INTEGER sampleTime = {};
            bool intervalValid = false;
            if (fastCollected && QueryPerformanceCounter(&sampleTime)) {
                const LONGLONG interval = sampleTime.QuadPart - fastPrevious.QuadPart;
                intervalValid = fastPrevious.QuadPart && interval >= frequency.QuadPart / 8 &&
                                interval <= frequency.QuadPart * 3 / 8;
                fastPrevious = sampleTime;
            }
            SampleDiskPeak(readPeak, intervalValid, fast[0].handle, fast[2].handle);
            SampleDiskPeak(writePeak, intervalValid, fast[1].handle, fast[3].handle);
        }

        const bool collected = query && PdhCollectQueryData(query) == ERROR_SUCCESS;
        LARGE_INTEGER rowTime = {};
        const bool hasTime = QueryPerformanceCounter(&rowTime);
        if (hasTime) Line(L"%.2fs", static_cast<double>(rowTime.QuadPart - start.QuadPart) / frequency.QuadPart);
        else Line(L"값 없음");
        Line(L"  ");
        PrintCounter(collected, rows[Cpu].handle, 1, L"%.1f");
        Line(L" / ");
        PrintCounter(collected, rows[Interrupts].handle, 1, L"%.1f");
        Line(L" / ");
        PrintCounter(collected, rows[Available].handle, 1, L"%.0f");
        Line(L" / ");
        PrintCounter(collected, rows[Dpc].handle, 1, L"%.1f");
        Line(L" / ");
        PrintCounter(collected, rows[Mhz].handle, 1, L"%.0f");
        Line(L"  ·  ");
        PrintDiskAverage(collected, rows[ReadRate].handle, rows[ReadMs].handle);
        Line(L" / ");
        PrintDiskAverage(collected, rows[WriteRate].handle, rows[WriteMs].handle);
        Line(L"  ·  ");
        PrintDiskPeak(readPeak);
        Line(L" / ");
        PrintDiskPeak(writePeak);
        Line(L"  ·  ");
        PrintCounter(collected, rows[Queue].handle, 1, L"%.2f");
        Line(L" / ");
        PrintCounter(collected, rows[PageReads].handle, 1, L"%.1f");
        DWM_TIMING_INFO now = {};
        now.cbSize = sizeof(now);
        const bool dwmNow = SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &now));
        if (haveDwm && dwmNow && now.cFrame >= previous.cFrame &&
            now.cFramesLate >= previous.cFramesLate && now.cFramesDropped >= previous.cFramesDropped &&
            now.cFramesMissed >= previous.cFramesMissed) {
            Line(L"  ·  %llu/%llu/%llu/%llu\r\n", now.cFrame - previous.cFrame,
                 now.cFramesLate - previous.cFramesLate, now.cFramesDropped - previous.cFramesDropped,
                 now.cFramesMissed - previous.cFramesMissed);
        } else Line(L"  ·  DWM 값 없음\r\n");
        previous = now;
        haveDwm = dwmNow;
    }

    usbAfterStatus = ReadUsbStats(&usbAfter, &usbAfterError);
    ReportUsbStats(usbBeforeStatus, usbBeforeError, usbBefore,
                   usbAfterStatus, usbAfterError, usbAfter);
    if (fastQuery) PdhCloseQuery(fastQuery);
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
        SetWindowTextW(view, L"새로 고침은 장치와 2초 성능을 조회합니다. 잔랙 15초 측정은 CPU·RAM·디스크·T70 USB 호스트·DWM을 기록합니다.");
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
