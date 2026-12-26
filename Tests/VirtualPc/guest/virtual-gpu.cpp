// SPDX-License-Identifier: BSD-2-Clause-Patent
// The DirectDraw, Direct3D 9 and 12 steps of T70GraphicsCheck on the render-only
// WDDM adapter of a disposable guest, for verify-graphics-driver.py.
//
// Microsoft's d3d9.dll and ddraw.dll open the adapter of the desktop's DC.
// In this process that one kernel call answers with the test adapter, so the
// runtimes load the driver registered for it and use it as they would the
// tablet's. Calls about a display still go to the guest's own.
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
static HRESULT testDevice11(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT flags, const D3D_FEATURE_LEVEL *levels, UINT count,
                            UINT sdk, ID3D11Device **device, D3D_FEATURE_LEVEL *level, ID3D11DeviceContext **context);
static HRESULT testDevice12(IUnknown *, D3D_FEATURE_LEVEL level, REFIID iid, void **device);
#define D3D11CreateDevice testDevice11
#define D3D12CreateDevice testDevice12
#define wmain checkMain
#include "../../../Tools/T70GraphicsCheck.cpp"
#undef wmain
#undef D3D11CreateDevice
#undef D3D12CreateDevice
#include <winternl.h>
#include <d3dkmthk.h>
#include <utility>

typedef NTSTATUS (APIENTRY *KernelCall)(void *);
static constexpr int most = 400;
static struct { const char *name; KernelCall real; int count; } calls[most];
static int callCount, handleCount, failures;
static LUID testAdapter;
static D3DKMT_HANDLE display, handles[64];

// maliwddm_abi.h: MW_UMD_ADAPTER_INFO starts with a magic number that tells
// the driver it is on maliwddm, and its 13th field has the switches.
static constexpr DWORD testMagic = 0x5649574D, noDirect3D9 = 0x20;
static bool kernel;

static HRESULT findTestAdapter(Ref<IDXGIAdapter> &adapter) {
    Ref<IDXGIFactory4> factory;
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory.p));
    return FAILED(hr) ? hr : factory->EnumAdapterByLuid(testAdapter, IID_PPV_ARGS(&adapter.p));
}

static HRESULT testDevice12(IUnknown *, D3D_FEATURE_LEVEL level, REFIID iid, void **device) {
    Ref<IDXGIAdapter> adapter;
    HRESULT hr = findTestAdapter(adapter);
    return FAILED(hr) ? hr : D3D12CreateDevice(adapter.p, level, iid, device);
}

static HRESULT testDevice11(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT flags, const D3D_FEATURE_LEVEL *levels, UINT count,
                            UINT sdk, ID3D11Device **device, D3D_FEATURE_LEVEL *level, ID3D11DeviceContext **context) {
    Ref<IDXGIAdapter> adapter;
    HRESULT hr = findTestAdapter(adapter);
    if (FAILED(hr)) return hr;
    return D3D11CreateDevice(adapter.p, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, levels, count, sdk, device, level, context);
}

static NTSTATUS openAdapter(D3DKMT_OPENADAPTERFROMHDC *a, KernelCall real) {
    NTSTATUS status = real(a);
    if (status < 0) return status;
    display = a->hAdapter;
    D3DKMT_OPENADAPTERFROMLUID test = {};
    test.AdapterLuid = testAdapter;
    status = D3DKMTOpenAdapterFromLuid(&test);
    if (status >= 0 && handleCount < (int)ARRAYSIZE(handles)) handles[handleCount++] = test.hAdapter;
    a->hAdapter = test.hAdapter;
    a->AdapterLuid = testAdapter;
    return status;
}

// With `kernel` the driver works through maliwddm's own code, as on the
// tablet. The test adapter describes a Mali-G57 to a device that has had a
// context with this tag, and Windows schedules what no GPU executes.
// Without it the driver finds another vendor's adapter and draws by itself.
static void prepare(const char *name, void *p) {
    if (!strcmp(name, "QueryAdapterInfo")) {
        auto q = (D3DKMT_QUERYADAPTERINFO *)p;
        auto info = (DWORD *)q->pPrivateDriverData;
        if (q->Type != KMTQAITYPE_UMDRIVERPRIVATE || q->PrivateDriverDataSize < 13 * sizeof(DWORD)) return;
        if (kernel) info[12] &= ~noDirect3D9;
        else info[0] = 0;
    } else if (kernel && !strcmp(name, "CreateDevice")) {
        DWORD tag = testMagic;
        D3DKMT_CREATECONTEXT c = {};
        c.hDevice = ((D3DKMT_CREATEDEVICE *)p)->hDevice;
        c.EngineAffinity = 1;
        c.pPrivateDriverData = &tag;
        c.PrivateDriverDataSize = sizeof(tag);
        if (D3DKMTCreateContext(&c) < 0) return;
        D3DKMT_DESTROYCONTEXT d = { c.hContext };
        D3DKMTDestroyContext(&d);
    }
}

static NTSTATUS call(int i, void *p) {
    static const char *const ofDisplay[] = { "GetDisplayModeList", "GetMultisampleMethodList", "GetScanLine",
        "WaitForVerticalBlankEvent", "CheckMonitorPowerState", "CheckOcclusion", "GetSharedPrimaryHandle",
        "SetGammaRamp", "GetMultiPlaneOverlayCaps", "QueryVidPnExclusiveOwnership" };
    const char *name = calls[i].name + 6;                       // past "D3DKMT"
    calls[i].count++;
    if (!strcmp(name, "OpenAdapterFromHdc")) return openAdapter((D3DKMT_OPENADAPTERFROMHDC *)p, calls[i].real);
    D3DKMT_HANDLE test = 0;
    for (auto n : ofDisplay)
        for (int k = 0; k < handleCount && !test && !strcmp(name, n); k++)
            if (*(D3DKMT_HANDLE *)p == handles[k]) test = handles[k];
    if (test) *(D3DKMT_HANDLE *)p = display;
    NTSTATUS status = calls[i].real(p);
    if (test) *(D3DKMT_HANDLE *)p = test;
    if (status >= 0) prepare(name, p);
    else if (failures++ < 40) fprintf(logFile, "kernel: %s 0x%08lx\n", name, (unsigned long)status);
    return status;
}
template <int I> static NTSTATUS APIENTRY thunk(void *p) { return call(I, p); }
template <int... I> static KernelCall pick(int i, std::integer_sequence<int, I...>) {
    static const KernelCall all[] = { thunk<I>... };
    return all[i];
}

// Nearly every D3DKMT function takes one pointer. The others stay as they are.
static void watch(const wchar_t *dll) {
    BYTE *base = (BYTE *)GetModuleHandleW(dll);
    auto nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    auto &imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    int before = callCount;
    for (auto d = (IMAGE_IMPORT_DESCRIPTOR *)(base + imports.VirtualAddress); d->Name; d++) {
        auto from = (IMAGE_THUNK_DATA *)(base + d->OriginalFirstThunk), to = (IMAGE_THUNK_DATA *)(base + d->FirstThunk);
        for (; from->u1.AddressOfData; from++, to++) {
            if (IMAGE_SNAP_BY_ORDINAL(from->u1.Ordinal)) continue;
            auto name = (const char *)((IMAGE_IMPORT_BY_NAME *)(base + from->u1.AddressOfData))->Name;
            DWORD old;
            if (strncmp(name, "D3DKMT", 6) || strstr(name, "PriorityClass") || strstr(name, "ShareObjects") ||
                strstr(name, "CheckExclusiveOwnership") || callCount == most ||
                !VirtualProtect(&to->u1.Function, sizeof(void *), PAGE_READWRITE, &old)) continue;
            calls[callCount] = { name, (KernelCall)to->u1.Function, 0 };
            to->u1.Function = (ULONG_PTR)pick(callCount++, std::make_integer_sequence<int, most>());
            VirtualProtect(&to->u1.Function, sizeof(void *), old, &old);
        }
    }
    fprintf(logFile, "%ls: %d kernel calls\n", dll, callCount - before);
}

static bool findAdapter() {
    D3DKMT_ADAPTERINFO list[MAX_ENUM_ADAPTERS] = {};
    D3DKMT_ENUMADAPTERS2 all = { MAX_ENUM_ADAPTERS, list };
    if (D3DKMTEnumAdapters2(&all) < 0) return false;
    for (ULONG i = 0; i < all.NumAdapters; i++) {
        D3DKMT_ADAPTERREGISTRYINFO info = {};
        D3DKMT_UMDFILENAMEINFO umd = { KMTUMDVERSION_DX9, L"" };
        D3DKMT_QUERYADAPTERINFO text = { list[i].hAdapter, KMTQAITYPE_ADAPTERREGISTRYINFO, &info, sizeof(info) };
        D3DKMT_QUERYADAPTERINFO driver = { list[i].hAdapter, KMTQAITYPE_UMDRIVERNAME, &umd, sizeof(umd) };
        if (D3DKMTQueryAdapterInfo(&text) < 0 || !wcsstr(info.AdapterString, L"virtual test")) continue;
        testAdapter = list[i].AdapterLuid;
        if (D3DKMTQueryAdapterInfo(&driver) < 0) return false;
        fprintf(logFile, "test adapter: %ls, Direct3D 9 driver %ls\n", info.AdapterString, umd.UmdFileName);
        return true;
    }
    return false;
}

// virtual-gpu.exe DirectDraw7|Direct3D9|Direct3D12 REPORT [kernel]
int wmain(int argc, wchar_t **argv) {
    if (argc < 3 || _wfopen_s(&logFile, argv[2], L"w") || !logFile) return 2;
    kernel = argc > 3 && !wcscmp(argv[3], L"kernel");
    if (!findAdapter()) return 3;
    for (auto dll : { L"d3d9.dll", L"ddraw.dll", L"dxgi.dll", L"d3d11.dll" }) watch(dll);
    fclose(logFile);
    int result = probe(argv[1], argv[2]);
    if (_wfopen_s(&logFile, argv[2], L"a") || !logFile) return 2;
    for (auto name : { "CreateAllocation", "CreateAllocation2", "Lock", "Lock2", "OpenResource", "OpenResource2", "Render",
                       "SubmitCommand", "Present", "SignalSynchronizationObject", "SignalSynchronizationObject2" }) {
        int count = 0;
        for (int i = 0; i < callCount; i++) if (!strcmp(calls[i].name + 6, name)) count += calls[i].count;
        if (count) fprintf(logFile, "%s %d times\n", name, count);
    }
    fclose(logFile);
    return result;
}
