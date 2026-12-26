// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build in an ARM64 Native Tools prompt:
// cl /MT /O2 /W4 T70GraphicsCheck.cpp user32.lib ddraw.lib dxguid.lib d3d9.lib d3d11.lib dxgi.lib d2d1.lib ole32.lib
// Each API gets a fresh process so a DLL loaded by an earlier probe cannot
// count as evidence for a later one. Never load a vendor DLL explicitly.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define DIRECTDRAW_VERSION 0x0700
#include <windows.h>
#include <ddraw.h>
#include <d3d9.h>
#include <d3d11.h>
#include <d2d1.h>
#include <stdio.h>
#include <stdint.h>
#include <wchar.h>

#if defined(_M_ARM64)
#define T70_ARCH "ARM64"
#define T70_UMD L"maliumd_arm64.dll"
#define T70_REPORT L"T70GraphicsCheck.txt"
#elif defined(_M_X64)
#define T70_ARCH "x64"
#define T70_UMD L"maliumd_x64.dll"
#define T70_REPORT L"T70GraphicsCheck-x64.txt"
#elif defined(_M_IX86)
#define T70_ARCH "x86"
#define T70_UMD L"maliumd_x86.dll"
#define T70_REPORT L"T70GraphicsCheck-x86.txt"
#else
#error Unsupported T70 application architecture
#endif

static FILE *logFile;
static constexpr UINT side = 32;
static constexpr DWORD rgb = 0x00ffffff;

template <typename T> struct Ref {
    T *p = nullptr;
    Ref() = default;
    Ref(const Ref &) = delete;
    Ref &operator=(const Ref &) = delete;
    ~Ref() { if (p) p->Release(); }
    T *operator->() const { return p; }
};

static bool succeeded(const char *operation, HRESULT hr) {
    fprintf(logFile, "%s=0x%08lx\n", operation, (unsigned long)hr);
    if (FAILED(hr)) fprintf(logFile, "%ls at failure=%d\n", T70_UMD, GetModuleHandleW(T70_UMD) != nullptr);
    return SUCCEEDED(hr);
}
#define STEP(name, expr) do { if (!succeeded(name, (expr))) return false; } while (0)

// Record evidence while the API still owns its device. A successful copy
// alone also occurs with software implementations.
static bool mali(const char *entry) {
    HMODULE native = GetModuleHandleW(T70_UMD);
    bool exported = native && GetProcAddress(native, entry);
    fprintf(logFile, "maliumd.dll=%d %ls=%d %s=%d d3d9on12.dll=%d\n",
            GetModuleHandleW(L"maliumd.dll") != nullptr, T70_UMD, native != nullptr, entry, exported,
            GetModuleHandleW(L"d3d9on12.dll") != nullptr);
    return exported;
}

static DWORD pattern(UINT x, UINT y) {
    return x >= 8 && x < 24 && y >= 8 && y < 24 ? 0x000000ff : 0x00ff0000;
}

static bool pixels(const void *data, ptrdiff_t pitch) {
    if (!data || pitch < (ptrdiff_t)(side * sizeof(DWORD))) return false;
    UINT wrong = 0;
    for (UINT y = 0; y < side; y++) {
        const DWORD *row = (const DWORD *)((const BYTE *)data + pitch * y);
        for (UINT x = 0; x < side; x++) wrong += (row[x] & rgb) != pattern(x, y);
    }
    fprintf(logFile, "pixels=%u mismatches=%u\n", side * side, wrong);
    return wrong == 0;
}

static bool ddSurface(IDirectDrawSurface7 *surface, bool source, bool read) {
    DDSURFACEDESC2 d = {};
    d.dwSize = sizeof(d);
    STEP("Lock", surface->Lock(nullptr, &d, DDLOCK_WAIT | (read ? DDLOCK_READONLY : DDLOCK_WRITEONLY), nullptr));
    const DDPIXELFORMAT &pf = d.ddpfPixelFormat;
    bool ok = d.dwWidth == side && d.dwHeight == side && d.lpSurface &&
              d.lPitch >= (LONG)(side * 4) && pf.dwRGBBitCount == 32 &&
              pf.dwRBitMask == 0xff0000 && pf.dwGBitMask == 0xff00 && pf.dwBBitMask == 0xff;
    if (!ok) fprintf(logFile, "unsupported surface bits=%lu pitch=%ld\n", pf.dwRGBBitCount, d.lPitch);
    else if (read) ok = pixels(d.lpSurface, d.lPitch);
    else for (UINT y = 0; y < side; y++) {
        DWORD *row = (DWORD *)((BYTE *)d.lpSurface + y * (size_t)d.lPitch);
        for (UINT x = 0; x < side; x++) row[x] = source ? pattern(x, y) : 0x0000ff00;
    }
    STEP("Unlock", surface->Unlock(nullptr));
    return ok;
}

static bool draw7(HWND window) {
    Ref<IDirectDraw7> dd;
    STEP("DirectDrawCreateEx", DirectDrawCreateEx(nullptr, (void **)&dd.p, IID_IDirectDraw7, nullptr));
    STEP("SetCooperativeLevel", dd->SetCooperativeLevel(window, DDSCL_NORMAL));
    DDCAPS hw = {}, hel = {};
    hw.dwSize = sizeof(hw);
    hel.dwSize = sizeof(hel);
    STEP("GetCaps", dd->GetCaps(&hw, &hel));
    bool advertises = (hw.dwCaps & DDCAPS_BLT) && !(hw.dwCaps & DDCAPS_NOHARDWARE);
    fprintf(logFile, "hardwareCaps=0x%08lx emulationCaps=0x%08lx hardwareBlt=%d\n",
            hw.dwCaps, hel.dwCaps, advertises);
    DDSURFACEDESC2 d = {};
    d.dwSize = sizeof(d);
    d.dwFlags = DDSD_WIDTH | DDSD_HEIGHT | DDSD_CAPS;
    d.dwWidth = side;
    d.dwHeight = side;
    d.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN | DDSCAPS_VIDEOMEMORY;
    Ref<IDirectDrawSurface7> src, dst;
    STEP("CreateSource", dd->CreateSurface(&d, &src.p, nullptr));
    STEP("CreateTarget", dd->CreateSurface(&d, &dst.p, nullptr));
    DDSCAPS2 a = {}, b = {};
    STEP("SourceCaps", src->GetCaps(&a));
    STEP("TargetCaps", dst->GetCaps(&b));
    bool video = (a.dwCaps & b.dwCaps & DDSCAPS_VIDEOMEMORY) &&
                 !((a.dwCaps | b.dwCaps) & DDSCAPS_SYSTEMMEMORY);
    fprintf(logFile, "sourceCaps=0x%08lx targetCaps=0x%08lx videoMemory=%d\n", a.dwCaps, b.dwCaps, video);
    if (!ddSurface(src.p, true, false) || !ddSurface(dst.p, false, false)) return false;
    STEP("Blt", dst->Blt(nullptr, src.p, nullptr, DDBLT_WAIT, nullptr));
    bool match = ddSurface(dst.p, false, true);
    return mali("OpenAdapter") && match && advertises && video;
}

static bool d3d9(HWND window) {
    Ref<IDirect3D9> api;
    api.p = Direct3DCreate9(D3D_SDK_VERSION);
    if (!api.p) { fputs("Direct3DCreate9 failed\n", logFile); return false; }
    fprintf(logFile, "adapterCount=%u\n", api->GetAdapterCount());
    D3DADAPTER_IDENTIFIER9 id = {};
    STEP("GetAdapterIdentifier", api->GetAdapterIdentifier(D3DADAPTER_DEFAULT, 0, &id));
    fprintf(logFile, "vendor=0x%04lx device=0x%04lx\n", id.VendorId, id.DeviceId);
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.hDeviceWindow = window;
    pp.BackBufferWidth = pp.BackBufferHeight = side;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    Ref<IDirect3DDevice9> device;
    STEP("CreateDeviceHAL", api->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
         D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &pp, &device.p));
    Ref<IDirect3DSurface9> color, cpu;
    STEP("CreateRenderTarget", device->CreateRenderTarget(side, side, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE,
         0, FALSE, &color.p, nullptr));
    STEP("CreateReadback", device->CreateOffscreenPlainSurface(side, side, D3DFMT_A8R8G8B8,
         D3DPOOL_SYSTEMMEM, &cpu.p, nullptr));
    RECT square = { 8, 8, 24, 24 };
    STEP("ColorFill", device->ColorFill(color.p, nullptr, 0xffff0000));
    STEP("ColorFillRect", device->ColorFill(color.p, &square, 0xff0000ff));
    STEP("GetRenderTargetData", device->GetRenderTargetData(color.p, cpu.p));
    D3DLOCKED_RECT rect = {};
    STEP("LockRect", cpu->LockRect(&rect, nullptr, D3DLOCK_READONLY));
    bool match = pixels(rect.pBits, rect.Pitch);
    STEP("UnlockRect", cpu->UnlockRect());
    return mali("OpenAdapter") && match && id.VendorId != 0x1414;
}

static bool d2d() {
    Ref<ID3D11Device> device;
    Ref<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL level;
    STEP("D3D11Hardware", D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
         D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &device.p, &level, &context.p));
    Ref<IDXGIDevice> dx;
    Ref<IDXGIAdapter> adapter;
    STEP("DXGIDevice", device->QueryInterface(IID_PPV_ARGS(&dx.p)));
    STEP("GetAdapter", dx->GetAdapter(&adapter.p));
    DXGI_ADAPTER_DESC a = {};
    STEP("GetDesc", adapter->GetDesc(&a));
    fprintf(logFile, "vendor=0x%04x device=0x%04x featureLevel=0x%x dedicatedVideoMiB=%zu "
            "dedicatedSystemMiB=%zu sharedSystemMiB=%zu\n", a.VendorId, a.DeviceId, (UINT)level,
            (size_t)(a.DedicatedVideoMemory >> 20), (size_t)(a.DedicatedSystemMemory >> 20),
            (size_t)(a.SharedSystemMemory >> 20));
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = desc.Height = side;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    Ref<ID3D11Texture2D> texture, stage;
    STEP("CreateTexture", device->CreateTexture2D(&desc, nullptr, &texture.p));
    desc.BindFlags = 0;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    STEP("CreateReadback", device->CreateTexture2D(&desc, nullptr, &stage.p));
    Ref<IDXGISurface> surface;
    STEP("GetSurface", texture->QueryInterface(IID_PPV_ARGS(&surface.p)));
    Ref<ID2D1Factory> factory;
    STEP("D2DFactory", D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &factory.p));
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_HARDWARE,
                 D2D1::PixelFormat(desc.Format, D2D1_ALPHA_MODE_IGNORE), 96, 96);
    Ref<ID2D1RenderTarget> rt;
    STEP("D2DHardwareTarget", factory->CreateDxgiSurfaceRenderTarget(surface.p, props, &rt.p));
    Ref<ID2D1SolidColorBrush> blue;
    STEP("Brush", rt->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::Blue), &blue.p));
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(D2D1::ColorF::Red));
    rt->FillRectangle(D2D1::RectF(8, 8, 24, 24), blue.p);
    STEP("EndDraw", rt->EndDraw());
    context->CopyResource(stage.p, texture.p);
    D3D11_MAPPED_SUBRESOURCE read = {};
    STEP("Map", context->Map(stage.p, 0, D3D11_MAP_READ, 0, &read));
    bool match = pixels(read.pData, read.RowPitch);
    context->Unmap(stage.p, 0);
    return mali("OpenAdapter10_2") && match && a.VendorId != 0x1414;
}

static int probe(const wchar_t *mode, const wchar_t *report) {
    if (_wfopen_s(&logFile, report, L"a") || !logFile) return 2;
    setvbuf(logFile, nullptr, _IONBF, 0);
    fprintf(logFile, "\n[%ls]\n", mode);
    DWORD session;
    bool local = false;
    if (ProcessIdToSessionId(GetCurrentProcessId(), &session)) {
        bool service = session == 0;
        bool remote = GetSystemMetrics(SM_REMOTESESSION) != 0;
        fprintf(logFile, "serviceSession=%d remoteSession=%d\n", service, remote);
        local = !service && !remote;
        if (!local)
            fputs("Repeat at the tablet's local Windows desktop to check the display adapter.\n", logFile);
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
        fputs("CoInitializeEx failed\n", logFile);
        fclose(logFile);
        return 2;
    }
    HWND window = CreateWindowExW(0, L"STATIC", L"T70 graphics check", WS_POPUP,
                                  0, 0, side, side, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    bool ok = false;
    if (!wcscmp(mode, L"Direct2D")) ok = d2d();
    else if (!window) fprintf(logFile, "CreateWindow failed, Win32=%lu\n", GetLastError());
    else if (!wcscmp(mode, L"DirectDraw7")) ok = draw7(window);
    else if (!wcscmp(mode, L"Direct3D9")) ok = d3d9(window);
    ok = ok && local;
    fprintf(logFile, "MaliPathAndPixels=%s\n", ok ? "verified" : "unconfirmed");
    if (window) DestroyWindow(window);
    CoUninitialize();
    fclose(logFile);
    return ok ? 0 : 1;
}

int wmain(int argc, wchar_t **argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    wchar_t exe[1024], report[1024];
    DWORD n = GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
    if (!n || n >= ARRAYSIZE(exe) || wcscpy_s(report, ARRAYSIZE(report), exe)) return 2;
    wchar_t *file = wcsrchr(report, L'\\');
    if (!file || wcscpy_s(file + 1, ARRAYSIZE(report) - (file + 1 - report), T70_REPORT)) return 2;
    const wchar_t *modes[] = { L"DirectDraw7", L"Direct3D9", L"Direct2D" };
    if (argc == 2) {
        for (auto mode : modes) if (!wcscmp(mode, argv[1])) return probe(mode, report);
        return 2;
    }
    if (argc != 1) return 2;
    if (_wfopen_s(&logFile, report, L"w") || !logFile) {
        fprintf(stderr, "Cannot create %ls beside this executable.\n", T70_REPORT);
        return 2;
    }
    fputs("T70 Windows " T70_ARCH " graphics runtime checks\n"
          "Each test runs off-screen in a new process. No driver or display settings are changed.\n"
          "The Mali DLL, requested API and returned pixels must all be present.\n"
          "These checks do not measure GPU load, scan-out or presentation speed.\n", logFile);
    fclose(logFile);
    int mask = 0;
    for (UINT i = 0; i < ARRAYSIZE(modes); ++i) {
        STARTUPINFOW start = {};
        start.cb = sizeof(start);
        PROCESS_INFORMATION proc = {};
        wchar_t command[96];
        swprintf_s(command, ARRAYSIZE(command), L"T70GraphicsCheck.exe %ls", modes[i]);
        DWORD code = 2;
        if (CreateProcessW(exe, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &start, &proc)) {
            CloseHandle(proc.hThread);
            DWORD wait = WaitForSingleObject(proc.hProcess, 45000);
            if (wait == WAIT_OBJECT_0) GetExitCodeProcess(proc.hProcess, &code);
            else if (wait == WAIT_TIMEOUT) {
                // This handle can only refer to this single off-screen probe.
                TerminateProcess(proc.hProcess, WAIT_TIMEOUT);
                WaitForSingleObject(proc.hProcess, 2000);
                code = WAIT_TIMEOUT;
            }
            CloseHandle(proc.hProcess);
        }
        if (code) mask |= 1 << i;
        if (_wfopen_s(&logFile, report, L"a") || !logFile) return 2;
        fprintf(logFile, "%ls exit=0x%08lx\n", modes[i], code);
        fclose(logFile);
    }
    if (_wfopen_s(&logFile, report, L"a") || !logFile) return 2;
    fprintf(logFile, "\nUnconfirmedMask=%d (1 DirectDraw, 2 Direct3D9, 4 Direct2D)\n", mask);
    fclose(logFile);
    return mask;
}
