// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build in an ARM64 Native Tools prompt:
// cl /MT /O2 /W4 T70GraphicsCheck.cpp user32.lib gdi32.lib dwmapi.lib ddraw.lib dxguid.lib d3d9.lib d3d11.lib d3d12.lib d3dcompiler.lib dxgi.lib d2d1.lib ole32.lib wtsapi32.lib
// Each API gets a fresh process so a DLL loaded by an earlier probe cannot
// count as evidence for a later one. Never load a vendor DLL explicitly.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define DIRECTDRAW_VERSION 0x0700
#include <windows.h>
#include <ddraw.h>
#include <d3d9.h>
#include <d3d11_1.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <objbase.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <wchar.h>
#include <wtsapi32.h>
// Direct3D 7 beside 9, which has the same names.
#undef DIRECT3D_VERSION
#define DIRECT3D_VERSION 0x0700
namespace dx7 {
#include <d3d.h>
}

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

static bool inside(UINT x, UINT y) { return x >= 8 && x < 24 && y >= 8 && y < 24; }
static DWORD pattern(UINT x, UINT y) { return inside(x, y) ? 0x000000ff : 0x00ff0000; }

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

// The same picture again, by the ways programs draw it. "edge" leaves out the
// pixels that close to the square's edge, where a filter may mix the colors.
static bool drawn(const char *how, const void *data, ptrdiff_t pitch, int edge = 0, int tolerance = 0) {
    UINT compared = 0, wrong = 0, wx = 0, wy = 0;
    DWORD first = 0;
    auto close = [edge](UINT v) { return abs((int)v - 8 + (v < 8)) < edge || abs((int)v - 24 + (v < 24)) < edge; };
    for (UINT y = 0; data && y < side; y++) {
        const DWORD *row = (const DWORD *)((const BYTE *)data + pitch * y);
        for (UINT x = 0; x < side; x++) {
            if (edge && (close(x) || close(y))) continue;
            bool same = true;
            for (int s = 0; s < 24; s += 8)
                same &= abs((int)(row[x] >> s & 255) - (int)(pattern(x, y) >> s & 255)) <= tolerance;
            compared++;
            if (!same && !wrong++) { first = row[x] & rgb; wx = x; wy = y; }
        }
    }
    if (compared && !wrong) fprintf(logFile, "draw %s: ok\n", how);
    else fprintf(logFile, "draw %s: WRONG in %u of %u pixels, %06lx not %06lx at %u,%u\n",
                 how, wrong, compared, first, pattern(wx, wy), wx, wy);
    return compared && !wrong;
}

// A call that succeeds leaves no line here: there are many.
static bool refused(const char *how, const char *call, HRESULT hr) {
    if (SUCCEEDED(hr)) return false;
    fprintf(logFile, "draw %s: FAILED 0x%08lx %s\n", how, (unsigned long)hr, call);
    return true;
}
#define TRY(call) do { if (refused(how, #call, (call))) return false; } while (0)
// Microsoft's renderer lacks a conversion. The Mali driver has them all.
static bool complete = true;
static bool absent(const char *how) {
    fprintf(logFile, "draw %s: not offered by this adapter\n", how);
    complete = false;
    return true;
}

static constexpr DWORD red = 0xffff0000, green = 0xff00ff00, blue = 0xff0000ff, white = 0xffffffff;
struct Vertex { float x, y, z, rhw; DWORD color, specular; float u, v; };       // D3DFVF_TLVERTEX
struct Quad { Vertex v[4]; };                                                   // a strip
static Quad quad(float left, float top, float right, float bottom, float z, DWORD color) {
    // Direct3D 3 to 9 have the center of a pixel at whole coordinates.
    auto at = [=](float x, float y) { return Vertex{ x - .5f, y - .5f, z, 1, color, 0, x / side, y / side }; };
    return {{ at(left, top), at(right, top), at(left, bottom), at(right, bottom) }};
}
static Quad all(DWORD color, float z = 0) { return quad(0, 0, side, side, z, color); }
static Quad middle(DWORD color, float z = 0) { return quad(8, 8, 24, 24, z, color); }

// The window on the desktop for a moment, and what DWM has of it.
struct Shown {
    HWND window;
    explicit Shown(HWND w) : window(w) {
        SetWindowPos(w, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        DwmFlush();
    }
    ~Shown() { ShowWindow(window, SW_HIDE); }
    bool compare(const char *how) {
        BITMAPINFO info = {};
        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = side;
        info.bmiHeader.biHeight = -(LONG)side;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        for (int i = 0; i < 4; i++) TRY(DwmFlush());
        void *bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ before = SelectObject(dc, bitmap);
        bool printed = PrintWindow(window, dc, PW_RENDERFULLCONTENT) != 0;
        GdiFlush();
        bool ok = drawn(how, printed ? bits : nullptr, side * 4);
        SelectObject(dc, before);
        DeleteObject(bitmap);
        DeleteDC(dc);
        return ok;
    }
};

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

// Compares the surface, or writes the picture there at 1/"scale", on "ground".
static bool lock7(const char *how, IDirectDrawSurface7 *surface, int edge = 0, UINT scale = 0, DWORD ground = 0) {
    DDSURFACEDESC2 d = {};
    d.dwSize = sizeof(d);
    TRY(surface->Lock(nullptr, &d, DDLOCK_WAIT, nullptr));
    bool ok = true;
    if (!scale) ok = drawn(how, d.lpSurface, d.lPitch, edge);
    else for (UINT y = 0; y < side / scale; y++)
        for (UINT x = 0; x < side / scale; x++)
            ((DWORD *)((BYTE *)d.lpSurface + y * (size_t)d.lPitch))[x] = inside(x * scale, y * scale) ? 0xff : ground;
    TRY(surface->Unlock(nullptr));
    return ok;
}

static bool blits7(IDirectDraw7 *dd, DDSURFACEDESC2 d, HWND window) {
    const char *how = "DirectDraw surfaces";
    Ref<IDirectDrawSurface7> to, keyed, half, primary;
    Ref<IDirectDrawClipper> clipper;
    TRY(dd->CreateSurface(&d, &to.p, nullptr));
    TRY(dd->CreateSurface(&d, &keyed.p, nullptr));
    d.dwWidth = d.dwHeight = side / 2;
    TRY(dd->CreateSurface(&d, &half.p, nullptr));
    RECT square = { 8, 8, 24, 24 };
    auto paint = [&](DWORD color, RECT *where) {
        DDBLTFX fx = {};
        fx.dwSize = sizeof(fx);
        fx.dwFillColor = color;
        return to->Blt(where, nullptr, nullptr, DDBLT_COLORFILL | DDBLT_WAIT, &fx);
    };

    how = "DirectDraw color fill";
    TRY(paint(0xff0000, nullptr));
    TRY(paint(0xff, &square));
    bool ok = lock7(how, to.p);

    how = "DirectDraw source color key";
    DDCOLORKEY key = { 0xff00, 0xff00 };
    if (!lock7(how, keyed.p, 0, 1, 0xff00)) return false;
    TRY(keyed->SetColorKey(DDCKEY_SRCBLT, &key));
    TRY(paint(0xff0000, nullptr));
    TRY(to->Blt(nullptr, keyed.p, nullptr, DDBLT_KEYSRC | DDBLT_WAIT, nullptr));
    ok &= lock7(how, to.p);

    how = "DirectDraw stretch";
    if (!lock7(how, half.p, 0, 2, 0xff0000)) return false;
    TRY(paint(0xff00, nullptr));
    TRY(to->Blt(nullptr, half.p, nullptr, DDBLT_WAIT, nullptr));
    ok &= lock7(how, to.p, 2);

    how = "DirectDraw copy to a window";
    if (!lock7(how, to.p, 0, 1, 0xff0000)) return false;
    d.dwFlags = DDSD_CAPS;
    d.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE;
    TRY(dd->CreateSurface(&d, &primary.p, nullptr));
    TRY(dd->CreateClipper(0, &clipper.p, nullptr));
    TRY(clipper->SetHWnd(0, window));
    TRY(primary->SetClipper(clipper.p));
    Shown shown(window);
    RECT place;
    GetWindowRect(window, &place);
    TRY(primary->Blt(&place, to.p, nullptr, DDBLT_WAIT, nullptr));
    return shown.compare(how) && ok;
}

#ifdef _M_IX86          // Windows has no Direct3D 7 for other programs.
static bool draw3d7(IDirectDraw7 *dd, DDSURFACEDESC2 d) {
    const char *how = "Direct3D 7 transformed vertices";
    Ref<dx7::IDirect3D7> d3d;
    Ref<dx7::IDirect3DDevice7> device;
    Ref<IDirectDrawSurface7> target, texture;
    TRY(dd->QueryInterface(dx7::IID_IDirect3D7, (void **)&d3d.p));
    d.ddsCaps.dwCaps |= DDSCAPS_3DDEVICE;
    TRY(dd->CreateSurface(&d, &target.p, nullptr));
    TRY(d3d->CreateDevice(dx7::IID_IDirect3DHALDevice, target.p, &device.p));
    dx7::D3DVIEWPORT7 view = { 0, 0, side, side, 0, 1 };
    TRY(device->SetViewport(&view));
    TRY(device->SetRenderState(dx7::D3DRENDERSTATE_ZENABLE, FALSE));
    TRY(device->SetRenderState(dx7::D3DRENDERSTATE_CULLMODE, dx7::D3DCULL_NONE));
    Quad q = middle(blue);
    TRY(device->Clear(0, nullptr, D3DCLEAR_TARGET, red, 1, 0));
    TRY(device->BeginScene());
    TRY(device->DrawPrimitive(dx7::D3DPT_TRIANGLESTRIP, D3DFVF_TLVERTEX, q.v, 4, 0));
    TRY(device->EndScene());
    bool ok = lock7(how, target.p);

    how = "Direct3D 7 texture with a color key";
    d.dwFlags |= DDSD_PIXELFORMAT | DDSD_CKSRCBLT;
    d.ddsCaps.dwCaps = DDSCAPS_TEXTURE;
    d.ddsCaps.dwCaps2 = DDSCAPS2_TEXTUREMANAGE;
    d.ddckCKSrcBlt = { 0xff00, 0xff00 };
    d.ddpfPixelFormat = {};
    d.ddpfPixelFormat.dwSize = sizeof(d.ddpfPixelFormat);
    d.ddpfPixelFormat.dwFlags = DDPF_RGB;
    d.ddpfPixelFormat.dwRGBBitCount = 32;
    d.ddpfPixelFormat.dwRBitMask = 0xff0000;
    d.ddpfPixelFormat.dwGBitMask = 0xff00;
    d.ddpfPixelFormat.dwBBitMask = 0xff;
    TRY(dd->CreateSurface(&d, &texture.p, nullptr));
    if (!lock7(how, texture.p, 0, 1, 0xff00)) return false;
    q = all(white);
    TRY(device->SetTexture(0, texture.p));
    TRY(device->SetTextureStageState(0, dx7::D3DTSS_COLOROP, dx7::D3DTOP_SELECTARG1));
    TRY(device->SetTextureStageState(0, dx7::D3DTSS_COLORARG1, D3DTA_TEXTURE));
    TRY(device->SetRenderState(dx7::D3DRENDERSTATE_COLORKEYENABLE, TRUE));
    TRY(device->Clear(0, nullptr, D3DCLEAR_TARGET, red, 1, 0));
    TRY(device->BeginScene());
    TRY(device->DrawPrimitive(dx7::D3DPT_TRIANGLESTRIP, D3DFVF_TLVERTEX, q.v, 4, 0));
    TRY(device->EndScene());
    ok &= lock7(how, target.p);
    device->SetTexture(0, nullptr);
    return ok;
}
#endif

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
    match &= blits7(dd.p, d, window);
#ifdef _M_IX86
    match &= draw3d7(dd.p, d);
#endif
    return mali("OpenAdapter") && match && advertises && video;
}

// Bytecode as Direct3D's compiler makes it, for a tool that brings no compiler.
static const DWORD vs20[] = { 0xfffe0200,
    0x0200001f, 0x80000000, 0x900f0000,                             // dcl_position v0
    0x03000005, 0x800f0000, 0x90e40000, 0xa0e40000,                 // mul r0, v0, c0
    0x03000002, 0xc00f0000, 0x80e40000, 0xa0e40001,                 // add oPos, r0, c1
    0x0000ffff };
static const DWORD ps20[] = { 0xffff0200,
    0x02000001, 0x800f0000, 0xa0e40000,                             // mov r0, c0
    0x02000001, 0x800f0800, 0x80e40000,                             // mov oC0, r0
    0x0000ffff };
static const DWORD vs30[] = { 0xfffe0300,
    0x0200001f, 0x80000000, 0x900f0000,                             // dcl_position v0
    0x0200001f, 0x8000000a, 0x900f0001,                             // dcl_color v1
    0x0200001f, 0x80000005, 0x900f0002,                             // dcl_texcoord v2
    0x0200001f, 0x80000000, 0xe00f0000,                             // dcl_position o0
    0x0200001f, 0x8000000a, 0xe00f0001,                             // dcl_color o1
    0x0200001f, 0x80000005, 0xe0030002,                             // dcl_texcoord o2.xy
    0x03000005, 0x800f0000, 0x90e40000, 0xa0e40000,                 // mul r0, v0, c0
    0x03000002, 0xe00f0000, 0x80e40000, 0xa0e40001,                 // add o0, r0, c1
    0x02000001, 0xe00f0001, 0x90e40001,                             // mov o1, v1
    0x02000001, 0xe0030002, 0x90e40002,                             // mov o2.xy, v2
    0x0000ffff };
static const DWORD ps30[] = { 0xffff0300,
    0x0200001f, 0x8000000a, 0x900f0000,                             // dcl_color v0
    0x0200001f, 0x80000005, 0x90030001,                             // dcl_texcoord v1.xy
    0x0200001f, 0x90000000, 0xa00f0800,                             // dcl_2d s0
    0x03000042, 0x800f0000, 0x90e40001, 0xa0e40800,                 // texld r0, v1, s0
    0x03000005, 0x800f0800, 0x80e40000, 0x90e40000,                 // mul oC0, r0, v0
    0x0000ffff };

// Direct3D 9, one way of drawing at a time. Each starts from start() and
// leaves the picture in "target".
struct Nine {
    IDirect3D9 *api;
    IDirect3DDevice9 *device;
    IDirect3DSurface9 *target, *cpu;
    HWND window;

    // Vertex colors, no texture, nothing blended or tested.
    bool start(const char *how, DWORD ground, IDirect3DSurface9 *to = nullptr, IDirect3DSurface9 *depth = nullptr) {
        static const DWORD states[][2] = {
            { D3DRS_ZENABLE, FALSE }, { D3DRS_STENCILENABLE, FALSE }, { D3DRS_LIGHTING, FALSE },
            { D3DRS_CULLMODE, D3DCULL_NONE }, { D3DRS_ALPHABLENDENABLE, FALSE }, { D3DRS_SCISSORTESTENABLE, FALSE } };
        static const DWORD stages[][2] = {
            { D3DTSS_COLOROP, D3DTOP_SELECTARG1 }, { D3DTSS_COLORARG1, D3DTA_DIFFUSE },
            { D3DTSS_ALPHAOP, D3DTOP_SELECTARG1 }, { D3DTSS_ALPHAARG1, D3DTA_DIFFUSE } };
        TRY(device->SetRenderTarget(0, to ? to : target));
        TRY(device->SetDepthStencilSurface(depth));
        for (auto &s : states) TRY(device->SetRenderState((D3DRENDERSTATETYPE)s[0], s[1]));
        for (auto &s : stages) TRY(device->SetTextureStageState(0, (D3DTEXTURESTAGESTATETYPE)s[0], s[1]));
        TRY(device->SetTexture(0, nullptr));
        TRY(device->SetVertexShader(nullptr));
        TRY(device->SetPixelShader(nullptr));
        TRY(device->SetFVF(D3DFVF_TLVERTEX));
        TRY(device->Clear(0, nullptr, D3DCLEAR_TARGET | (depth ? D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL : 0), ground, 1, 0));
        TRY(device->BeginScene());
        return true;
    }
    bool strip(const char *how, const Quad &q) {
        TRY(device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q.v, sizeof(Vertex)));
        return true;
    }
    bool compare(const char *how, int edge = 0, int tolerance = 0) {
        D3DLOCKED_RECT r = {};
        TRY(device->GetRenderTargetData(target, cpu));
        TRY(cpu->LockRect(&r, nullptr, D3DLOCK_READONLY));
        bool ok = drawn(how, r.pBits, r.Pitch, edge, tolerance);
        TRY(cpu->UnlockRect());
        return ok;
    }
    bool finish(const char *how) {
        TRY(device->EndScene());
        return compare(how);
    }
    // The picture as a texture's level, in a format of 2 or 4 bytes.
    bool fill(const char *how, IDirect3DTexture9 *t, UINT level, UINT bytes, DWORD square, DWORD ground) {
        D3DLOCKED_RECT r = {};
        TRY(t->LockRect(level, &r, nullptr, 0));
        for (UINT y = 0; y < side; y++)
            for (UINT x = 0; x < side; x++)
                memcpy((BYTE *)r.pBits + y * (size_t)r.Pitch + x * bytes, inside(x, y) ? &square : &ground, bytes);
        TRY(t->UnlockRect(level));
        return true;
    }
    bool make(const char *how, Ref<IDirect3DTexture9> &t, D3DFORMAT format, UINT bytes, DWORD square, DWORD ground) {
        TRY(device->CreateTexture(side, side, 1, 0, format, D3DPOOL_MANAGED, &t.p, nullptr));
        return fill(how, t.p, 0, bytes, square, ground);
    }
    bool use(const char *how, IDirect3DTexture9 *t) {
        TRY(device->SetTexture(0, t));
        TRY(device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE));
        TRY(device->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE));
        return true;
    }
    bool sampled(const char *how, D3DFORMAT format, UINT bytes, DWORD square, DWORD ground) {
        Ref<IDirect3DTexture9> t;
        return make(how, t, format, bytes, square, ground) && start(how, green) && use(how, t.p) &&
               strip(how, all(white)) && finish(how);
    }
    bool declare(const char *how, Ref<IDirect3DVertexDeclaration9> &d, D3DDECLTYPE position) {
        const D3DVERTEXELEMENT9 e[] = {
            { 0, 0, (BYTE)position, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
            { 0, 16, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0 },
            { 0, 24, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 }, D3DDECL_END() };
        TRY(device->CreateVertexDeclaration(e, &d.p));
        TRY(device->SetVertexDeclaration(d.p));
        return true;
    }
    // Pixels to clip space for vs20 and vs30.
    bool shaders(const char *how, Ref<IDirect3DVertexShader9> &vs, Ref<IDirect3DPixelShader9> &ps,
                 const DWORD *vertex, const DWORD *pixel) {
        const float c[2][4] = { { 2.f / side, -2.f / side, 1, 0 }, { -1, 1, 0, 1 } };
        TRY(device->CreateVertexShader(vertex, &vs.p));
        TRY(device->CreatePixelShader(pixel, &ps.p));
        TRY(device->SetVertexShader(vs.p));
        TRY(device->SetPixelShader(ps.p));
        TRY(device->SetVertexShaderConstantF(0, c[0], 2));
        return true;
    }

    // The matrices and the light of old programs: the runtime makes shaders of them.
    bool fixedFunction(const char *how) {
        Ref<IDirect3DVertexDeclaration9> d;
        D3DMATRIX one = {}, screen;
        for (int i = 0; i < 4; i++) one.m[i][i] = 1;
        screen = one;
        screen._11 = 2.f / side; screen._41 = -1;
        screen._22 = -2.f / side; screen._42 = 1;
        D3DMATERIAL9 glow = {};
        glow.Emissive.r = glow.Diffuse.a = 1;
        if (!start(how, green) || !declare(how, d, D3DDECLTYPE_FLOAT3)) return false;
        TRY(device->SetTransform(D3DTS_WORLD, &one));
        TRY(device->SetTransform(D3DTS_VIEW, &one));
        TRY(device->SetTransform(D3DTS_PROJECTION, &screen));
        TRY(device->SetMaterial(&glow));
        TRY(device->SetRenderState(D3DRS_LIGHTING, TRUE));
        if (!strip(how, all(green))) return false;
        TRY(device->SetRenderState(D3DRS_LIGHTING, FALSE));
        return strip(how, middle(blue)) && finish(how);
    }
    bool compressed(const char *how) {
        Ref<IDirect3DTexture9> t;
        D3DLOCKED_RECT r = {};
        TRY(device->CreateTexture(side, side, 1, 0, D3DFMT_DXT1, D3DPOOL_MANAGED, &t.p, nullptr));
        TRY(t->LockRect(0, &r, nullptr, 0));
        for (UINT y = 0; y < side; y += 4)
            for (UINT x = 0; x < side; x += 4) {
                const DWORD block[2] = { inside(x, y) ? 0x001fu : 0xf800u, 0 };
                memcpy((BYTE *)r.pBits + y / 4 * (size_t)r.Pitch + x * 2, block, sizeof(block));
            }
        TRY(t->UnlockRect(0));
        return start(how, green) && use(how, t.p) && strip(how, all(white)) && finish(how);
    }
    // The second level fits: the first, all green, is twice as large.
    bool mipmapped(const char *how) {
        Ref<IDirect3DTexture9> t;
        D3DLOCKED_RECT r = {};
        TRY(device->CreateTexture(2 * side, 2 * side, 2, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &t.p, nullptr));
        TRY(t->LockRect(0, &r, nullptr, 0));
        for (UINT y = 0; y < 2 * side; y++)
            for (UINT x = 0; x < 2 * side; x++) ((DWORD *)((BYTE *)r.pBits + y * (size_t)r.Pitch))[x] = green;
        TRY(t->UnlockRect(0));
        if (!fill(how, t.p, 1, 4, blue, red) || !start(how, green) || !use(how, t.p)) return false;
        TRY(device->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_POINT));
        bool ok = strip(how, all(white)) && finish(how);
        TRY(device->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE));
        return ok;
    }
    bool shader2(const char *how) {
        Ref<IDirect3DVertexShader9> vs;
        Ref<IDirect3DPixelShader9> ps;
        Ref<IDirect3DVertexDeclaration9> d;
        const float r[4] = { 1, 0, 0, 1 }, b[4] = { 0, 0, 1, 1 };
        if (!start(how, green) || !declare(how, d, D3DDECLTYPE_FLOAT4) || !shaders(how, vs, ps, vs20, ps20)) return false;
        TRY(device->SetPixelShaderConstantF(0, r, 1));
        if (!strip(how, all(white))) return false;
        TRY(device->SetPixelShaderConstantF(0, b, 1));
        return strip(how, middle(white)) && finish(how);
    }
    bool shader3(const char *how) {
        Ref<IDirect3DVertexShader9> vs;
        Ref<IDirect3DPixelShader9> ps;
        Ref<IDirect3DVertexDeclaration9> d;
        Ref<IDirect3DVertexBuffer9> vb;
        Ref<IDirect3DIndexBuffer9> ib;
        Ref<IDirect3DTexture9> t;
        const Quad q = all(white);
        const WORD index[] = { 0, 1, 2, 2, 1, 3 };
        void *p;
        TRY(device->CreateVertexBuffer(sizeof(q), D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &vb.p, nullptr));
        TRY(vb->Lock(0, 0, &p, 0));
        memcpy(p, &q, sizeof(q));
        TRY(vb->Unlock());
        TRY(device->CreateIndexBuffer(sizeof(index), D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib.p, nullptr));
        TRY(ib->Lock(0, 0, &p, 0));
        memcpy(p, index, sizeof(index));
        TRY(ib->Unlock());
        if (!make(how, t, D3DFMT_A8R8G8B8, 4, blue, red) || !start(how, green) ||
            !declare(how, d, D3DDECLTYPE_FLOAT4) || !shaders(how, vs, ps, vs30, ps30)) return false;
        TRY(device->SetTexture(0, t.p));
        TRY(device->SetStreamSource(0, vb.p, 0, sizeof(Vertex)));
        TRY(device->SetIndices(ib.p));
        TRY(device->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2));
        return finish(how);
    }
    // 64 tiles from one small buffer, which the GPU still reads when it is
    // written again: an old tile's vertices show at once.
    bool streamed(const char *how) {
        static constexpr UINT tile = 4, tiles = side / tile, batch = 8;
        Ref<IDirect3DVertexBuffer9> vb;
        TRY(device->CreateVertexBuffer(batch * sizeof(Quad), D3DUSAGE_WRITEONLY | D3DUSAGE_DYNAMIC, D3DFVF_TLVERTEX,
                                       D3DPOOL_DEFAULT, &vb.p, nullptr));
        if (!start(how, green)) return false;
        TRY(device->SetStreamSource(0, vb.p, 0, sizeof(Vertex)));
        for (UINT i = 0; i < tiles * tiles; i++) {
            const UINT x = i % tiles * tile, y = i / tiles * tile, at = i % batch;
            const Quad q = quad((float)x, (float)y, (float)(x + tile), (float)(y + tile), 0, inside(x, y) ? blue : red);
            void *p;
            TRY(vb->Lock(at * sizeof(q), sizeof(q), &p, at ? D3DLOCK_NOOVERWRITE : D3DLOCK_DISCARD));
            memcpy(p, &q, sizeof(q));
            TRY(vb->Unlock());
            TRY(device->DrawPrimitive(D3DPT_TRIANGLESTRIP, at * 4, 2));
        }
        return finish(how);
    }
    bool fanAndPoint(const char *how) {
        const Quad q = all(red);
        const Vertex fan[4] = { q.v[0], q.v[1], q.v[3], q.v[2] };
        Vertex point = middle(blue).v[0];
        point.x = point.y = side / 2 - .5f;
        const float size = side / 2;
        DWORD bits;
        memcpy(&bits, &size, sizeof(bits));
        if (!start(how, green)) return false;
        TRY(device->DrawPrimitiveUP(D3DPT_TRIANGLEFAN, 2, fan, sizeof(Vertex)));
        TRY(device->SetRenderState(D3DRS_POINTSIZE, bits));
        TRY(device->DrawPrimitiveUP(D3DPT_POINTLIST, 1, &point, sizeof(Vertex)));
        return finish(how);
    }
    bool scissored(const char *how) {
        const RECT square = { 8, 8, 24, 24 };
        if (!start(how, red)) return false;
        TRY(device->SetScissorRect(&square));
        TRY(device->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE));
        return strip(how, all(blue)) && finish(how);
    }
    bool blended(const char *how) {
        Ref<IDirect3DTexture9> t;
        if (!make(how, t, D3DFMT_A8R8G8B8, 4, blue, 0) || !start(how, red) || !use(how, t.p)) return false;
        TRY(device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE));
        TRY(device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE));
        TRY(device->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA));
        return strip(how, all(white)) && finish(how);
    }
    // The square is nearer than the ground, and marked in the stencil buffer.
    bool depthStencil(const char *how, bool stencil) {
        Ref<IDirect3DSurface9> z;
        TRY(device->CreateDepthStencilSurface(side, side, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, TRUE, &z.p, nullptr));
        if (!start(how, green, nullptr, z.p)) return false;
        TRY(device->SetRenderState(stencil ? D3DRS_STENCILENABLE : D3DRS_ZENABLE, TRUE));
        TRY(device->SetRenderState(D3DRS_ZWRITEENABLE, TRUE));
        TRY(device->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL));
        TRY(device->SetRenderState(D3DRS_STENCILREF, 1));
        TRY(device->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_ALWAYS));
        TRY(device->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_REPLACE));
        if (!strip(how, middle(blue, .25f))) return false;
        TRY(device->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_NOTEQUAL));
        bool ok = strip(how, all(red, .5f)) && finish(how);
        TRY(device->SetDepthStencilSurface(nullptr));
        return ok;
    }
    // Drawn into another surface, then copied: resolved or converted.
    bool copied(const char *how, D3DFORMAT format, D3DMULTISAMPLE_TYPE samples) {
        Ref<IDirect3DSurface9> other;
        if (FAILED(api->CheckDeviceMultiSampleType(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, format, TRUE, samples, nullptr)))
            return absent(how);
        TRY(device->CreateRenderTarget(side, side, format, samples, 0, FALSE, &other.p, nullptr));
        if (!start(how, red, other.p) || !strip(how, middle(blue))) return false;
        TRY(device->EndScene());
        TRY(device->StretchRect(other.p, nullptr, target, nullptr, D3DTEXF_NONE));
        TRY(device->SetRenderTarget(0, target));
        return compare(how);
    }
    bool stretched(const char *how) {
        Ref<IDirect3DSurface9> half;
        const RECT square = { 4, 4, 12, 12 };
        TRY(device->CreateRenderTarget(side / 2, side / 2, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &half.p, nullptr));
        TRY(device->ColorFill(half.p, nullptr, red));
        TRY(device->ColorFill(half.p, &square, blue));
        TRY(device->ColorFill(target, nullptr, green));
        TRY(device->StretchRect(half.p, nullptr, target, nullptr, D3DTEXF_POINT));
        return compare(how);
    }
    // Video as old players show it, BT.601 in studio range.
    bool video(const char *how) {
        Ref<IDirect3DSurface9> yuv;
        D3DLOCKED_RECT r = {};
        if (FAILED(api->CheckDeviceFormatConversion(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, D3DFMT_YUY2, D3DFMT_A8R8G8B8)))
            return absent(how);
        TRY(device->CreateOffscreenPlainSurface(side, side, D3DFMT_YUY2, D3DPOOL_DEFAULT, &yuv.p, nullptr));
        TRY(yuv->LockRect(&r, nullptr, 0));
        for (UINT y = 0; y < side; y++)
            for (UINT x = 0; x < side; x += 2) {
                static const BYTE square[4] = { 41, 240, 41, 110 }, ground[4] = { 81, 90, 81, 240 };
                memcpy((BYTE *)r.pBits + y * (size_t)r.Pitch + 2 * x, inside(x, y) ? square : ground, 4);
            }
        TRY(yuv->UnlockRect());
        TRY(device->ColorFill(target, nullptr, green));
        TRY(device->StretchRect(yuv.p, nullptr, target, nullptr, D3DTEXF_NONE));
        return compare(how, 2, 8);
    }
    bool counted(const char *how) {
        Ref<IDirect3DQuery9> query;
        DWORD visible = 0;
        HRESULT hr = S_FALSE;
        TRY(device->CreateQuery(D3DQUERYTYPE_OCCLUSION, &query.p));
        if (!start(how, red)) return false;
        TRY(query->Issue(D3DISSUE_BEGIN));
        if (!strip(how, middle(blue))) return false;
        TRY(query->Issue(D3DISSUE_END));
        for (int i = 0; i < 2000 && hr == S_FALSE; i++) {
            hr = query->GetData(&visible, sizeof(visible), D3DGETDATA_FLUSH);
            if (hr == S_FALSE) Sleep(1);
        }
        bool ok = finish(how);
        if (hr != S_OK || visible != side * side / 4) {
            fprintf(logFile, "draw %s: WRONG count %lu, 0x%08lx\n", how, visible, (unsigned long)hr);
            ok = false;
        }
        return ok;
    }
    bool presented(const char *how) {
        Ref<IDirect3DSurface9> back;
        TRY(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back.p));
        if (!start(how, red, back.p) || !strip(how, middle(blue))) return false;
        TRY(device->EndScene());
        Shown shown(window);
        TRY(device->Present(nullptr, nullptr, nullptr, nullptr));
        bool ok = shown.compare(how);
        TRY(device->SetRenderTarget(0, target));
        return ok;
    }

    bool everything() {
        static const struct { const char *how; bool (*draw)(Nine &n, const char *how); } steps[] = {
            { "transformed vertices", [](Nine &n, const char *how) {
                return n.start(how, red) && n.strip(how, middle(blue)) && n.finish(how); } },
            { "fixed function transform and light", [](Nine &n, const char *how) { return n.fixedFunction(how); } },
            { "A8R8G8B8 texture", [](Nine &n, const char *how) { return n.sampled(how, D3DFMT_A8R8G8B8, 4, blue, red); } },
            { "R5G6B5 texture", [](Nine &n, const char *how) { return n.sampled(how, D3DFMT_R5G6B5, 2, 0x001f, 0xf800); } },
            { "A1R5G5B5 texture", [](Nine &n, const char *how) { return n.sampled(how, D3DFMT_A1R5G5B5, 2, 0x801f, 0xfc00); } },
            { "A4R4G4B4 texture", [](Nine &n, const char *how) { return n.sampled(how, D3DFMT_A4R4G4B4, 2, 0xf00f, 0xff00); } },
            { "DXT1 texture", [](Nine &n, const char *how) { return n.compressed(how); } },
            { "mipmap level", [](Nine &n, const char *how) { return n.mipmapped(how); } },
            { "shaders 2.0", [](Nine &n, const char *how) { return n.shader2(how); } },
            { "shaders 3.0, indexed", [](Nine &n, const char *how) { return n.shader3(how); } },
            { "dynamic vertex buffer", [](Nine &n, const char *how) { return n.streamed(how); } },
            { "triangle fan and point", [](Nine &n, const char *how) { return n.fanAndPoint(how); } },
            { "scissor", [](Nine &n, const char *how) { return n.scissored(how); } },
            { "alpha blend", [](Nine &n, const char *how) { return n.blended(how); } },
            { "depth buffer", [](Nine &n, const char *how) { return n.depthStencil(how, false); } },
            { "stencil buffer", [](Nine &n, const char *how) { return n.depthStencil(how, true); } },
            { "4x multisample", [](Nine &n, const char *how) { return n.copied(how, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_4_SAMPLES); } },
            { "R5G6B5 target", [](Nine &n, const char *how) { return n.copied(how, D3DFMT_R5G6B5, D3DMULTISAMPLE_NONE); } },
            { "stretch", [](Nine &n, const char *how) { return n.stretched(how); } },
            { "YUY2 to RGB", [](Nine &n, const char *how) { return n.video(how); } },
            { "occlusion query", [](Nine &n, const char *how) { return n.counted(how); } },
            { "Present to a window", [](Nine &n, const char *how) { return n.presented(how); } },
        };
        bool ok = true;
        for (auto &s : steps) {
            bool passed = s.draw(*this, s.how);
            if (!passed) device->EndScene();        // for a step that ended early
            ok &= passed;
        }
        return ok;
    }
};

// ---- Direct3D 9Ex: surfaces shared with Direct3D 11, and flips -----------------------

static bool read11(const char *how, ID3D11Device *device, ID3D11DeviceContext *context, ID3D11Texture2D *from) {
    Ref<ID3D11Texture2D> stage;
    D3D11_TEXTURE2D_DESC t;
    D3D11_MAPPED_SUBRESOURCE m = {};
    from->GetDesc(&t);
    t.Usage = D3D11_USAGE_STAGING;
    t.BindFlags = t.MiscFlags = 0;
    t.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    TRY(device->CreateTexture2D(&t, nullptr, &stage.p));
    context->CopyResource(stage.p, from);
    TRY(context->Map(stage.p, 0, D3D11_MAP_READ, 0, &m));
    bool ok = drawn(how, m.pData, m.RowPitch);
    context->Unmap(stage.p, 0);
    return ok;
}

static HWND makeWindow() {
    // Nothing paints it but the API, and its pixels are the desktop's.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW type = {};
    type.lpfnWndProc = DefWindowProcW;
    type.hInstance = GetModuleHandleW(nullptr);
    type.lpszClassName = L"T70GraphicsCheck";
    RegisterClassW(&type);
    return CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, type.lpszClassName, L"T70 graphics check",
                           WS_POPUP, 0, 0, side, side, nullptr, nullptr, type.hInstance, nullptr);
}

struct Ex {
    Ref<IDirect3D9Ex> api;
    Ref<IDirect3DDevice9Ex> device;
    bool make(const char *how, HWND window, D3DSWAPEFFECT effect, UINT buffers) {
        D3DPRESENT_PARAMETERS p = {};
        p.BackBufferWidth = p.BackBufferHeight = side;
        p.BackBufferFormat = D3DFMT_X8R8G8B8;
        p.BackBufferCount = buffers;
        p.SwapEffect = effect;
        p.hDeviceWindow = window;
        p.Windowed = TRUE;
        TRY(Direct3DCreate9Ex(D3D_SDK_VERSION, &api.p));
        TRY(api->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &p,
                                nullptr, &device.p));
        return true;
    }
    bool picture(const char *how, IDirect3DSurface9 *to) {
        const RECT square = { 8, 8, 24, 24 };
        TRY(device->ColorFill(to, nullptr, red));
        TRY(device->ColorFill(to, &square, blue));
        return true;
    }
};

// DWM shows the buffers themselves in turn, without a copy. A window that has
// had flips takes no copies afterwards, so this one is its own.
static bool flipped(const char *how) {
    struct Window {
        HWND handle = makeWindow();
        ~Window() { DestroyWindow(handle); }
    } window;
    Ex ex;
    if (!ex.make(how, window.handle, D3DSWAPEFFECT_FLIPEX, 2)) return false;
    Shown shown(window.handle);
    for (int i = 0; i < 3; i++) {
        Ref<IDirect3DSurface9> back;
        TRY(ex.device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back.p));
        if (!ex.picture(how, back.p)) return false;
        TRY(ex.device->PresentEx(nullptr, nullptr, nullptr, nullptr, 0));
    }
    return shown.compare(how);
}

// WPF, browsers and video players hand surfaces to another API or process.
static bool shared(const char *how, HWND window, bool from11) {
    Ex ex;
    Ref<IDirect3DTexture9> texture, other;
    Ref<IDirect3DSurface9> surface, picture9;
    Ref<IDirect3DQuery9> query;
    Ref<ID3D11Device> device11;
    Ref<ID3D11DeviceContext> context;
    Ref<ID3D11Texture2D> texture11of9, source;
    HANDLE handle = nullptr;
    HRESULT hr = S_FALSE;
    if (!ex.make(how, window, D3DSWAPEFFECT_DISCARD, 1)) return false;
    IDirect3DDevice9Ex *device = ex.device.p;
    TRY(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                          D3D11_SDK_VERSION, &device11.p, nullptr, &context.p));
    TRY(device->CreateTexture(side, side, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &texture.p, &handle));
    TRY(texture->GetSurfaceLevel(0, &surface.p));
    TRY(device11->OpenSharedResource(handle, __uuidof(ID3D11Texture2D), (void **)&texture11of9.p));
    if (from11) {
        DWORD picture[side][side];
        for (UINT y = 0; y < side; y++) for (UINT x = 0; x < side; x++) picture[y][x] = inside(x, y) ? blue : red;
        const D3D11_SUBRESOURCE_DATA texels = { picture, sizeof(picture[0]), 0 };
        const D3D11_TEXTURE2D_DESC t = { side, side, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT,
            D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_SHARED };
        Ref<IDXGIResource> shareable;
        TRY(device11->CreateTexture2D(&t, &texels, &source.p));
        context->Flush();
        TRY(source->QueryInterface(IID_PPV_ARGS(&shareable.p)));
        TRY(shareable->GetSharedHandle(&handle));
        TRY(device->CreateTexture(side, side, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &other.p, &handle));
        TRY(other->GetSurfaceLevel(0, &picture9.p));
        TRY(device->StretchRect(picture9.p, nullptr, surface.p, nullptr, D3DTEXF_NONE));
    } else if (!ex.picture(how, surface.p)) return false;
    // Nothing else says when the other API may read.
    TRY(device->CreateQuery(D3DQUERYTYPE_EVENT, &query.p));
    TRY(query->Issue(D3DISSUE_END));
    for (int i = 0; i < 2000 && hr == S_FALSE; i++) {
        hr = query->GetData(nullptr, 0, D3DGETDATA_FLUSH);
        if (hr == S_FALSE) Sleep(1);
    }
    TRY(hr == S_FALSE ? HRESULT_FROM_WIN32(WAIT_TIMEOUT) : hr);
    return read11(how, device11.p, context.p, texture11of9.p);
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
    match &= Nine{ api.p, device.p, color.p, cpu.p, window }.everything();
    match &= shared("9Ex surface opened by Direct3D 11", window, false);
    match &= shared("Direct3D 11 surface opened by 9Ex", window, true);
    match &= flipped("9Ex flips to a window");
    HRESULT after = device->TestCooperativeLevel();
    fprintf(logFile, "device after drawing=0x%08lx\n", (unsigned long)after);
    return mali("OpenAdapter") && match && complete && after == D3D_OK && id.VendorId != 0x1414;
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

// ---- Direct3D 12 ---------------------------------------------------------------------

static const char shaders12[] = R"(
cbuffer Root : register(b0) { float4 area, tint; float depth; };
struct Point { float4 at : SV_Position; float4 color : COLOR; float2 uv : TEXCOORD; };
Point place(float2 p, float4 color) {
    Point o = { float4(p.x / 16 - 1, 1 - p.y / 16, depth, 1), color, p / 32 };
    return o;
}
Point corner(uint i : SV_VertexID) { return place(float2(i & 1 ? area.z : area.x, i & 2 ? area.w : area.y), tint); }
Point fetched(float2 p : POSITION, float4 color : COLOR) { return place(p, color); }
float4 solid(Point i) : SV_Target { return i.color; }
Texture2D<float4> source : register(t0);
SamplerState nearest : register(s0);
float4 textured(Point i) : SV_Target { return source.Sample(nearest, i.uv); }
RWStructuredBuffer<uint> words : register(u0);
[numthreads(8, 8, 1)] void computed(uint3 i : SV_DispatchThreadID) {
    words[i.y * 32 + i.x] = all(i.xy >= 8 && i.xy < 24) ? 0xff0000ff : 0xffff0000;
}
)";

struct Twelve {
    static constexpr DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM;
    static constexpr UINT pitch = (side * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT64 value = 0;
    Ref<ID3D12Device> device;
    Ref<ID3D12CommandQueue> queue;
    Ref<ID3D12Fence> fence;
    Ref<ID3D12CommandAllocator> allocator;
    Ref<ID3D12GraphicsCommandList> list;
    Ref<ID3D12DescriptorHeap> targets, depths, views;
    Ref<ID3D12RootSignature> root;
    Ref<ID3D12Resource> color, read;
    ~Twelve() { CloseHandle(event); }

    HRESULT make(Ref<ID3D12Resource> &r, const D3D12_RESOURCE_DESC &d, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state,
                 D3D12_HEAP_FLAGS flags = D3D12_HEAP_FLAG_NONE) {
        const D3D12_HEAP_PROPERTIES heap = { type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
        return device->CreateCommittedResource(&heap, flags, &d, state, nullptr, IID_PPV_ARGS(&r.p));
    }
    static D3D12_RESOURCE_DESC image(DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags, UINT samples = 1) {
        return { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, 1, 1, f, { samples, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags };
    }
    static D3D12_RESOURCE_DESC bytes(UINT64 size, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
        return { D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags };
    }
    static D3D12_TEXTURE_COPY_LOCATION texels(ID3D12Resource *r) {
        D3D12_TEXTURE_COPY_LOCATION l = {};
        l.pResource = r;
        l.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        return l;
    }
    static D3D12_TEXTURE_COPY_LOCATION rows(ID3D12Resource *r) {
        D3D12_TEXTURE_COPY_LOCATION l = {};
        l.pResource = r;
        l.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        l.PlacedFootprint.Footprint = { format, side, side, 1, pitch };
        return l;
    }
    static void barrier(ID3D12GraphicsCommandList *to, ID3D12Resource *r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER b = {};
        b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after };
        to->ResourceBarrier(1, &b);
    }
    HRESULT heap(Ref<ID3D12DescriptorHeap> &h, D3D12_DESCRIPTOR_HEAP_TYPE type, D3D12_DESCRIPTOR_HEAP_FLAGS flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE) {
        const D3D12_DESCRIPTOR_HEAP_DESC d = { type, 1, flags, 0 };
        return device->CreateDescriptorHeap(&d, IID_PPV_ARGS(&h.p));
    }
    // A list that a failed step left open or broken is of no use to the next.
    HRESULT renew() {
        if (list.p) list->Release();
        if (allocator.p) allocator->Release();
        list.p = nullptr;
        allocator.p = nullptr;
        HRESULT hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator.p));
        return FAILED(hr) ? hr : device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.p, nullptr, IID_PPV_ARGS(&list.p));
    }
    HRESULT waitFor(UINT64 v) {
        HRESULT hr = fence->SetEventOnCompletion(v, event);
        if (SUCCEEDED(hr) && WaitForSingleObject(event, 10000) != WAIT_OBJECT_0) hr = HRESULT_FROM_WIN32(WAIT_TIMEOUT);
        return FAILED(hr) ? hr : device->GetDeviceRemovedReason();
    }
    HRESULT finish() {
        ID3D12CommandList *work[] = { list.p };
        HRESULT hr = list->Close();
        if (FAILED(hr)) return hr;
        queue->ExecuteCommandLists(1, work);
        hr = queue->Signal(fence.p, ++value);
        if (SUCCEEDED(hr)) hr = waitFor(value);
        if (SUCCEEDED(hr)) hr = allocator->Reset();
        return FAILED(hr) ? hr : list->Reset(allocator.p, nullptr);
    }

    bool make(const char *how) {
        const D3D12_COMMAND_QUEUE_DESC direct = {};
        TRY(device->CreateCommandQueue(&direct, IID_PPV_ARGS(&queue.p)));
        TRY(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence.p)));
        TRY(renew());
        TRY(heap(targets, D3D12_DESCRIPTOR_HEAP_TYPE_RTV));
        TRY(heap(depths, D3D12_DESCRIPTOR_HEAP_TYPE_DSV));
        TRY(heap(views, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE));
        TRY(make(color, image(format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET));
        TRY(make(read, bytes(pitch * side), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST));
        const D3D12_DESCRIPTOR_RANGE one = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
        D3D12_ROOT_PARAMETER p[3] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[0].Constants = { 0, 0, 9 };
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[1].DescriptorTable = { 1, &one };
        p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        D3D12_STATIC_SAMPLER_DESC nearest = {};
        nearest.AddressU = nearest.AddressV = nearest.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        nearest.MaxLOD = D3D12_FLOAT32_MAX;
        nearest.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        const D3D12_ROOT_SIGNATURE_DESC d = { 3, p, 1, &nearest, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
        Ref<ID3DBlob> code;
        TRY(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &code.p, nullptr));
        TRY(device->CreateRootSignature(0, code->GetBufferPointer(), code->GetBufferSize(), IID_PPV_ARGS(&root.p)));
        return true;
    }

    static HRESULT compile(Ref<ID3DBlob> &code, const char *entry, const char *target) {
        return D3DCompile(shaders12, sizeof(shaders12) - 1, nullptr, nullptr, nullptr, entry, target, 0, 0, &code.p, nullptr);
    }
    static D3D12_GRAPHICS_PIPELINE_STATE_DESC usual() {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
        d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.SampleMask = UINT_MAX;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = format;
        d.SampleDesc.Count = 1;
        return d;
    }
    HRESULT pipeline(Ref<ID3D12PipelineState> &state, D3D12_GRAPHICS_PIPELINE_STATE_DESC d, const char *vertex = "corner", const char *pixel = "solid") {
        Ref<ID3DBlob> vs, ps;
        HRESULT hr = compile(vs, vertex, "vs_5_0");
        if (SUCCEEDED(hr)) hr = compile(ps, pixel, "ps_5_0");
        if (FAILED(hr)) return hr;
        d.pRootSignature = root.p;
        d.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
        d.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
        return device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&state.p));
    }

    void draw(ID3D12PipelineState *state, ID3D12Resource *to, bool depth = false) {
        const D3D12_VIEWPORT view = { 0, 0, side, side, 0, 1 };
        const D3D12_RECT whole = { 0, 0, side, side };
        const auto rtv = targets->GetCPUDescriptorHandleForHeapStart(), dsv = depths->GetCPUDescriptorHandleForHeapStart();
        device->CreateRenderTargetView(to, nullptr, rtv);
        list->SetPipelineState(state);
        list->SetGraphicsRootSignature(root.p);
        list->OMSetRenderTargets(1, &rtv, FALSE, depth ? &dsv : nullptr);
        list->RSSetViewports(1, &view);
        list->RSSetScissorRects(1, &whole);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    }
    void clear(DWORD c, const D3D12_RECT *where = nullptr) {
        const float f[] = { (c >> 16 & 255) / 255.f, (c >> 8 & 255) / 255.f, (c & 255) / 255.f, (c >> 24) / 255.f };
        list->ClearRenderTargetView(targets->GetCPUDescriptorHandleForHeapStart(), f, where != nullptr, where);
    }
    void rectangle(bool whole, DWORD c, float z = 0) {
        const float low = whole ? 0.f : 8.f, high = whole ? (float)side : 24.f;
        const float f[] = { low, low, high, high, (c >> 16 & 255) / 255.f, (c >> 8 & 255) / 255.f, (c & 255) / 255.f, (c >> 24) / 255.f, z };
        list->SetGraphicsRoot32BitConstants(0, ARRAYSIZE(f), f, 0);
        list->DrawInstanced(4, 1, 0, 0);
    }
    bool compare(const char *how, ID3D12Resource *from, D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RENDER_TARGET) {
        const auto to = rows(read.p), at = texels(from);
        barrier(list.p, from, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyTextureRegion(&to, 0, 0, 0, &at, nullptr);
        barrier(list.p, from, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
        TRY(finish());
        return mapped(how, read.p, pitch);
    }
    bool mapped(const char *how, ID3D12Resource *from, UINT stride) {
        const D3D12_RANGE all = { 0, stride * side }, none = {};
        void *data;
        TRY(from->Map(0, &all, &data));
        bool ok = drawn(how, data, stride);
        from->Unmap(0, &none);
        return ok;
    }

    bool cleared(const char *how) {
        const D3D12_RECT square = { 8, 8, 24, 24 };
        device->CreateRenderTargetView(color.p, nullptr, targets->GetCPUDescriptorHandleForHeapStart());
        clear(red);
        clear(blue, &square);
        return compare(how, color.p);
    }
    bool triangles(const char *how) {
        Ref<ID3D12PipelineState> state;
        TRY(pipeline(state, usual()));
        draw(state.p, color.p);
        clear(green);
        rectangle(true, red);
        rectangle(false, blue);
        return compare(how, color.p);
    }
    bool buffers(const char *how) {
        struct Corner { float x, y; DWORD color; };
        struct { Corner v[8]; uint16_t i[12]; } data = { {
            { 0, 0, red }, { side, 0, red }, { 0, side, red }, { side, side, red },
            { 8, 8, blue }, { 24, 8, blue }, { 8, 24, blue }, { 24, 24, blue } }, { 0, 1, 2, 2, 1, 3, 4, 5, 6, 6, 5, 7 } };
        const D3D12_INPUT_ELEMENT_DESC layout[] = {
            { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
            { "COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 } };
        const D3D12_RANGE none = {};
        Ref<ID3D12PipelineState> state;
        Ref<ID3D12Resource> upload;
        void *to;
        auto d = usual();
        d.InputLayout = { layout, ARRAYSIZE(layout) };
        TRY(pipeline(state, d, "fetched"));
        TRY(make(upload, bytes(sizeof(data)), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
        TRY(upload->Map(0, &none, &to));
        memcpy(to, &data, sizeof(data));
        upload->Unmap(0, nullptr);
        const D3D12_VERTEX_BUFFER_VIEW v = { upload->GetGPUVirtualAddress(), sizeof(data.v), sizeof(Corner) };
        const D3D12_INDEX_BUFFER_VIEW i = { v.BufferLocation + sizeof(data.v), sizeof(data.i), DXGI_FORMAT_R16_UINT };
        draw(state.p, color.p);
        clear(green);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->IASetVertexBuffers(0, 1, &v);
        list->IASetIndexBuffer(&i);
        list->DrawIndexedInstanced(ARRAYSIZE(data.i), 1, 0, 0, 0);
        return compare(how, color.p);
    }
    // The texels arrive on a copy queue and the drawing queue waits for it, as in games and browsers.
    bool texture(const char *how) {
        D3D12_COMMAND_QUEUE_DESC copies = {};
        const D3D12_RANGE none = {};
        Ref<ID3D12CommandQueue> copyQueue;
        Ref<ID3D12CommandAllocator> pool;
        Ref<ID3D12GraphicsCommandList> copy;
        Ref<ID3D12PipelineState> state;
        Ref<ID3D12Resource> upload, picture;
        void *data;
        copies.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        TRY(pipeline(state, usual(), "corner", "textured"));
        TRY(device->CreateCommandQueue(&copies, IID_PPV_ARGS(&copyQueue.p)));
        TRY(device->CreateCommandAllocator(copies.Type, IID_PPV_ARGS(&pool.p)));
        TRY(device->CreateCommandList(0, copies.Type, pool.p, nullptr, IID_PPV_ARGS(&copy.p)));
        TRY(make(upload, bytes(pitch * side), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
        TRY(make(picture, image(format, D3D12_RESOURCE_FLAG_NONE), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON));
        TRY(upload->Map(0, &none, &data));
        for (UINT y = 0; y < side; y++)
            for (UINT x = 0; x < side; x++) ((DWORD *)((BYTE *)data + y * pitch))[x] = inside(x, y) ? blue : red;
        upload->Unmap(0, nullptr);
        const auto to = texels(picture.p), from = rows(upload.p);
        copy->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        TRY(copy->Close());
        ID3D12CommandList *work[] = { copy.p };
        copyQueue->ExecuteCommandLists(1, work);
        TRY(copyQueue->Signal(fence.p, ++value));
        TRY(queue->Wait(fence.p, value));
        bool ok = sampled(how, state.p, picture.p);
        TRY(waitFor(value));
        return ok;
    }
    bool sampled(const char *how, ID3D12PipelineState *state, ID3D12Resource *from) {
        device->CreateShaderResourceView(from, nullptr, views->GetCPUDescriptorHandleForHeapStart());
        draw(state, color.p);
        clear(green);
        list->SetDescriptorHeaps(1, &views.p);
        list->SetGraphicsRootDescriptorTable(1, views->GetGPUDescriptorHandleForHeapStart());
        rectangle(true, white);
        return compare(how, color.p);
    }
    // The square is nearer. The stencil then keeps a last layer to it.
    bool layered(const char *how, bool stencil) {
        const DXGI_FORMAT f = stencil ? DXGI_FORMAT_D24_UNORM_S8_UINT : DXGI_FORMAT_D32_FLOAT;
        Ref<ID3D12PipelineState> mark, cover;
        Ref<ID3D12Resource> depth;
        auto d = usual();
        d.DSVFormat = f;
        d.DepthStencilState.DepthEnable = !stencil;
        d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        d.DepthStencilState.StencilEnable = stencil;
        d.DepthStencilState.StencilReadMask = d.DepthStencilState.StencilWriteMask = 0xff;
        d.DepthStencilState.FrontFace = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_REPLACE, D3D12_COMPARISON_FUNC_ALWAYS };
        d.DepthStencilState.BackFace = d.DepthStencilState.FrontFace;
        TRY(pipeline(mark, d));
        d.DepthStencilState.FrontFace = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_NOT_EQUAL };
        d.DepthStencilState.BackFace = d.DepthStencilState.FrontFace;
        TRY(pipeline(cover, d));
        TRY(make(depth, image(f, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_DEPTH_WRITE));
        const auto dsv = depths->GetCPUDescriptorHandleForHeapStart();
        device->CreateDepthStencilView(depth.p, nullptr, dsv);
        draw(mark.p, color.p, true);
        clear(green);
        list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | (stencil ? D3D12_CLEAR_FLAG_STENCIL : (D3D12_CLEAR_FLAGS)0), 1, 0, 0, nullptr);
        list->OMSetStencilRef(5);
        rectangle(false, blue, .25f);
        list->SetPipelineState(cover.p);
        rectangle(true, red, .5f);
        return compare(how, color.p);
    }
    bool blended(const char *how) {
        Ref<ID3D12PipelineState> state;
        auto d = usual();
        auto &b = d.BlendState.RenderTarget[0];
        b = { TRUE, FALSE, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD,
              D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL };
        TRY(pipeline(state, d));
        draw(state.p, color.p);
        clear(red);
        rectangle(false, blue);
        rectangle(true, white & rgb);
        return compare(how, color.p);
    }
    bool multisampled(const char *how) {
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels = { format, 4, D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE, 0 };
        Ref<ID3D12PipelineState> state;
        Ref<ID3D12Resource> samples;
        TRY(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof(levels)));
        if (!levels.NumQualityLevels) return absent(how);
        auto d = usual();
        d.SampleDesc.Count = 4;
        d.RasterizerState.MultisampleEnable = TRUE;
        TRY(pipeline(state, d));
        TRY(make(samples, image(format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, 4), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET));
        draw(state.p, samples.p);
        clear(red);
        rectangle(false, blue);
        barrier(list.p, samples.p, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
        barrier(list.p, color.p, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_DEST);
        list->ResolveSubresource(color.p, 0, samples.p, 0, format);
        return compare(how, color.p, D3D12_RESOURCE_STATE_RESOLVE_DEST) && restored(how);
    }
    bool restored(const char *how) {
        barrier(list.p, color.p, D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
        TRY(finish());
        return true;
    }
    bool computed(const char *how) {
        const UINT stride = side * 4;
        D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
        Ref<ID3DBlob> code;
        Ref<ID3D12PipelineState> state;
        Ref<ID3D12Resource> words, result;
        TRY(compile(code, "computed", "cs_5_0"));
        d.pRootSignature = root.p;
        d.CS = { code->GetBufferPointer(), code->GetBufferSize() };
        TRY(device->CreateComputePipelineState(&d, IID_PPV_ARGS(&state.p)));
        TRY(make(words, bytes(stride * side, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        TRY(make(result, bytes(stride * side), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST));
        list->SetPipelineState(state.p);
        list->SetComputeRootSignature(root.p);
        list->SetComputeRootUnorderedAccessView(2, words->GetGPUVirtualAddress());
        list->Dispatch(side / 8, side / 8, 1);
        barrier(list.p, words.p, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyResource(result.p, words.p);
        TRY(finish());
        return mapped(how, result.p, stride);
    }
    // One draw from arguments in a buffer, counted by an occlusion query.
    bool counted(const char *how) {
        const D3D12_DRAW_ARGUMENTS arguments = { 4, 1, 0, 0 };
        const D3D12_QUERY_HEAP_DESC one = { D3D12_QUERY_HEAP_TYPE_OCCLUSION, 1, 0 };
        D3D12_INDIRECT_ARGUMENT_DESC type = {};
        type.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
        const D3D12_COMMAND_SIGNATURE_DESC d = { sizeof(arguments), 1, &type, 0 };
        const D3D12_RANGE none = {}, all = { 0, sizeof(UINT64) };
        Ref<ID3D12CommandSignature> signature;
        Ref<ID3D12QueryHeap> query;
        Ref<ID3D12PipelineState> state;
        Ref<ID3D12Resource> upload, count;
        void *data;
        TRY(pipeline(state, usual()));
        TRY(device->CreateCommandSignature(&d, nullptr, IID_PPV_ARGS(&signature.p)));
        TRY(device->CreateQueryHeap(&one, IID_PPV_ARGS(&query.p)));
        TRY(make(upload, bytes(sizeof(arguments)), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
        TRY(make(count, bytes(sizeof(UINT64)), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST));
        TRY(upload->Map(0, &none, &data));
        memcpy(data, &arguments, sizeof(arguments));
        upload->Unmap(0, nullptr);
        draw(state.p, color.p);
        clear(red);
        rectangle(true, red);
        list->BeginQuery(query.p, D3D12_QUERY_TYPE_OCCLUSION, 0);
        const float f[] = { 8, 8, 24, 24, 0, 0, 1, 1, 0 };
        list->SetGraphicsRoot32BitConstants(0, ARRAYSIZE(f), f, 0);
        list->ExecuteIndirect(signature.p, 1, upload.p, 0, nullptr, 0);
        list->EndQuery(query.p, D3D12_QUERY_TYPE_OCCLUSION, 0);
        list->ResolveQueryData(query.p, D3D12_QUERY_TYPE_OCCLUSION, 0, 1, count.p, 0);
        bool ok = compare(how, color.p);
        TRY(count->Map(0, &all, &data));
        const UINT64 seen = *(const UINT64 *)data;
        count->Unmap(0, &none);
        if (seen != 256) fprintf(logFile, "draw %s: WRONG count %llu, not 256\n", how, seen);
        return ok && seen == 256;
    }
    // Green first: a buffer that DWM kept too long shows.
    bool presented(const char *how, HWND window) {
        const DXGI_SWAP_CHAIN_DESC1 d = { side, side, format, FALSE, { 1, 0 }, DXGI_USAGE_RENDER_TARGET_OUTPUT, 3,
                                          DXGI_SCALING_NONE, DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_ALPHA_MODE_IGNORE, 0 };
        const D3D12_RECT square = { 8, 8, 24, 24 };
        Ref<IDXGIFactory4> factory;
        Ref<IDXGISwapChain1> made;
        Ref<IDXGISwapChain3> chain;
        TRY(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory.p)));
        TRY(factory->CreateSwapChainForHwnd(queue.p, window, &d, nullptr, nullptr, &made.p));
        TRY(made->QueryInterface(IID_PPV_ARGS(&chain.p)));
        Shown shown(window);
        for (int i = 0; i < 5; i++) {
            Ref<ID3D12Resource> back;
            TRY(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back.p)));
            device->CreateRenderTargetView(back.p, nullptr, targets->GetCPUDescriptorHandleForHeapStart());
            barrier(list.p, back.p, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
            clear(i < 4 ? green : red);
            if (i == 4) clear(blue, &square);
            barrier(list.p, back.p, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
            TRY(finish());
            TRY(chain->Present(1, 0));
        }
        return shown.compare(how);
    }
    // Video players and browsers pass textures between the two.
    bool shared(const char *how, bool from11) {
        Ref<IDXGIFactory4> factory;
        Ref<IDXGIAdapter> adapter;
        Ref<ID3D11Device> device11;
        Ref<ID3D11Device1> opener;
        Ref<ID3D11DeviceContext> context;
        Ref<ID3D11Texture2D> texture11;
        Ref<ID3D12Resource> texture12;
        HANDLE handle = nullptr;
        TRY(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory.p)));
        TRY(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter.p)));
        TRY(D3D11CreateDevice(adapter.p, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                              D3D11_SDK_VERSION, &device11.p, nullptr, &context.p));
        if (from11) {
            DWORD picture[side][side];
            for (UINT y = 0; y < side; y++) for (UINT x = 0; x < side; x++) picture[y][x] = inside(x, y) ? blue : red;
            const D3D11_SUBRESOURCE_DATA texels = { picture, sizeof(picture[0]), 0 };
            const D3D11_TEXTURE2D_DESC d = { side, side, 1, 1, format, { 1, 0 }, D3D11_USAGE_DEFAULT,
                D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE };
            Ref<IDXGIResource1> resource;
            Ref<ID3D12PipelineState> state;
            TRY(pipeline(state, usual(), "corner", "textured"));
            TRY(device11->CreateTexture2D(&d, &texels, &texture11.p));
            TRY(texture11->QueryInterface(IID_PPV_ARGS(&resource.p)));
            TRY(resource->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle));
            HRESULT hr = device->OpenSharedHandle(handle, IID_PPV_ARGS(&texture12.p));
            CloseHandle(handle);
            TRY(hr);
            TRY(ready(device11.p, context.p));
            return sampled(how, state.p, texture12.p);
        }
        TRY(device11->QueryInterface(IID_PPV_ARGS(&opener.p)));
        TRY(make(texture12, image(format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), D3D12_HEAP_TYPE_DEFAULT,
                 D3D12_RESOURCE_STATE_COMMON, D3D12_HEAP_FLAG_SHARED));
        TRY(device->CreateSharedHandle(texture12.p, nullptr, GENERIC_ALL, nullptr, &handle));
        HRESULT hr = opener->OpenSharedResource1(handle, IID_PPV_ARGS(&texture11.p));
        CloseHandle(handle);
        TRY(hr);
        const D3D12_RECT square = { 8, 8, 24, 24 };
        device->CreateRenderTargetView(texture12.p, nullptr, targets->GetCPUDescriptorHandleForHeapStart());
        barrier(list.p, texture12.p, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        clear(red);
        clear(blue, &square);
        barrier(list.p, texture12.p, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
        TRY(finish());
        return read11(how, device11.p, context.p, texture11.p);
    }
    static HRESULT ready(ID3D11Device *device11, ID3D11DeviceContext *context) {
        const D3D11_QUERY_DESC d = { D3D11_QUERY_EVENT, 0 };
        Ref<ID3D11Query> query;
        HRESULT hr = device11->CreateQuery(&d, &query.p);
        if (FAILED(hr)) return hr;
        context->End(query.p);
        for (int i = 0; i < 5000; i++) {
            hr = context->GetData(query.p, nullptr, 0, 0);
            if (hr != S_FALSE) return hr;
            Sleep(1);
        }
        return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
    }

    bool everything(HWND window) {
        struct { const char *how; bool (*draw)(Twelve &, const char *, HWND); } const steps[] = {
            { "12 clear", [](Twelve &t, const char *how, HWND) { return t.cleared(how); } },
            { "12 triangles", [](Twelve &t, const char *how, HWND) { return t.triangles(how); } },
            { "12 vertex and index buffer", [](Twelve &t, const char *how, HWND) { return t.buffers(how); } },
            { "12 texture from a copy queue", [](Twelve &t, const char *how, HWND) { return t.texture(how); } },
            { "12 depth test", [](Twelve &t, const char *how, HWND) { return t.layered(how, false); } },
            { "12 stencil test", [](Twelve &t, const char *how, HWND) { return t.layered(how, true); } },
            { "12 alpha blending", [](Twelve &t, const char *how, HWND) { return t.blended(how); } },
            { "12 4x multisample", [](Twelve &t, const char *how, HWND) { return t.multisampled(how); } },
            { "12 compute shader", [](Twelve &t, const char *how, HWND) { return t.computed(how); } },
            { "12 indirect draw with a query", [](Twelve &t, const char *how, HWND) { return t.counted(how); } },
            { "12 Present to a window", [](Twelve &t, const char *how, HWND w) { return t.presented(how, w); } },
            { "12 texture opened by Direct3D 11", [](Twelve &t, const char *how, HWND) { return t.shared(how, false); } },
            { "Direct3D 11 texture opened by 12", [](Twelve &t, const char *how, HWND) { return t.shared(how, true); } },
        };
        if (!make("12 set-up")) return false;
        bool ok = true;
        for (auto &s : steps) {
            bool passed = s.draw(*this, s.how, window);
            ok &= passed;
            if (!passed && FAILED(renew())) return false;
        }
        return ok;
    }
};

static bool d3d12(HWND window) {
    Twelve t;
    Ref<IDXGIFactory4> factory;
    Ref<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC a = {};
    STEP("D3D12CreateDevice", D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&t.device.p)));
    STEP("CreateDXGIFactory", CreateDXGIFactory2(0, IID_PPV_ARGS(&factory.p)));
    STEP("EnumAdapterByLuid", factory->EnumAdapterByLuid(t.device->GetAdapterLuid(), IID_PPV_ARGS(&adapter.p)));
    STEP("GetDesc", adapter->GetDesc(&a));
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D12_FEATURE_DATA_FEATURE_LEVELS level = { ARRAYSIZE(levels), levels, D3D_FEATURE_LEVEL_11_0 };
    D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
    STEP("FeatureLevels", t.device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &level, sizeof(level)));
    STEP("Options", t.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options)));
    fprintf(logFile, "vendor=0x%04x device=0x%04x featureLevel=0x%x bindingTier=%d heapTier=%d\n", a.VendorId, a.DeviceId,
            (UINT)level.MaxSupportedFeatureLevel, options.ResourceBindingTier, options.ResourceHeapTier);
    bool match = t.everything(window);
    HRESULT after = t.device->GetDeviceRemovedReason();
    fprintf(logFile, "device after drawing=0x%08lx\n", (unsigned long)after);
    return mali("OpenAdapter12") && match && complete && after == S_OK && a.VendorId != 0x1414;
}

// 1, 0 or, when Windows does not say, -1.
static int desktopLocked() {
    WTSINFOEXW *info = nullptr;
    DWORD bytes;
    LONG state = WTS_SESSIONSTATE_UNKNOWN;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSSessionInfoEx,
                                    (LPWSTR *)&info, &bytes)) {
        if (info->Level == 1) state = info->Data.WTSInfoExLevel1.SessionFlags;
        WTSFreeMemory(info);
    }
    return state == WTS_SESSIONSTATE_LOCK ? 1 : state == WTS_SESSIONSTATE_UNLOCK ? 0 : -1;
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
    const int locked = desktopLocked();
    fprintf(logFile, "desktopLocked=%d\n", locked);
    if (locked == 1)
        fputs("Windows refuses DirectDraw surfaces and Direct3D 9 devices now. Unlock the desktop and repeat.\n", logFile);
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
        fputs("CoInitializeEx failed\n", logFile);
        fclose(logFile);
        return 2;
    }
    HWND window = makeWindow();
    bool ok = false;
    if (!wcscmp(mode, L"Direct2D")) ok = d2d();
    else if (!window) fprintf(logFile, "CreateWindow failed, Win32=%lu\n", GetLastError());
    else if (!wcscmp(mode, L"DirectDraw7")) ok = draw7(window);
    else if (!wcscmp(mode, L"Direct3D9")) ok = d3d9(window);
    else if (!wcscmp(mode, L"Direct3D12")) ok = d3d12(window);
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
    const wchar_t *modes[] = { L"DirectDraw7", L"Direct3D9", L"Direct2D", L"Direct3D12" };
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
          "Each test runs in a new process, off-screen but for a window of 32 pixels shown for a moment.\n"
          "No driver or display settings are changed.\n"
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
    fprintf(logFile, "\nUnconfirmedMask=%d (1 DirectDraw, 2 Direct3D9, 4 Direct2D, 8 Direct3D12)\n", mask);
    fclose(logFile);
    return mask;
}
