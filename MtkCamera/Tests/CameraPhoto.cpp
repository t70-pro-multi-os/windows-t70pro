// SPDX-License-Identifier: BSD-2-Clause-Patent
// A synthetic OV08D10 frame through the shipping ISP and D3D11. This
// runs in an isolated ARM64 Windows guest. No camera or file input.
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <cstring>
extern "C" {
#include "CameraIsp.h"
}
#pragma comment(lib, "d3d11.lib")
using Microsoft::WRL::ComPtr;

namespace {
constexpr UINT W = 1216, H = 684, Rows = H + H / 2, Pitch = 1280;
constexpr UINT RawW = 1632, RawH = 1224, RawPitch = 2048;

bool MakeFrame(bool correct, BYTE *pixels)
{
    // Reuse these in the single guest test thread without using its stack.
    static BYTE raw[RawH * RawPitch];
    static MTK_ISP_PLAN plan;
    static MTK_ISP_SCRATCH scratch;
    constexpr int offsets[] = {6, 4, 0, -4, -6, -6, -4, 0, 4, 6};
    const MTK_ISP_COLOUR colour = {491, 256, 350, {2416, -658, -734, -582, 2300, -694, -264, -722, 2010}, 256};
    memset(raw, 0, sizeof(raw));
    for (UINT y = 0; y < RawH; ++y) {
        BYTE *row = raw + RawPitch * y;
        for (UINT x = 0; x < RawW; ++x) {
            // A neutral edge that crosses different CFA sites as it moves.
            const int level = int(x) >= int(RawW / 2) + int(y % 7) - 3 ? 87 : 32;
            const int gain = ((x ^ y) & 1) ? colour.GainG : (y & 1) ? colour.GainR : colour.GainB;
            const UINT sample = 64 + (level * 256 + gain / 2) / gain + offsets[(y / 2) % 10];
            const UINT bit = x * 10, word = sample << (bit & 7);
            row[bit / 8] |= BYTE(word);
            row[bit / 8 + 1] |= BYTE(word >> 8);
        }
        memset(row + 2040, 0xcc, 8);
    }

    MTK_ISP_RAW_FRAME input = {raw, sizeof(raw), RawW, RawH, RawPitch, MtkIspRawPacked10, MtkIspBayerBggr, nullptr};
    const MTK_ISP_GEOMETRY geometry = {474, 4, H, W, W, H, MtkIspRotationCounterClockwise90,
                                       MtkIspNv12, 0, 64, 1023};
    MTK_ISP_OUTPUT out = {pixels, Pitch, pixels + H * Pitch, Pitch, H * Pitch, H * Pitch / 2};
    MTK_ISP_ROW_BIAS bias{};
    if (!MtkIspMeasureRowBias(&input, geometry.BlackLevel, &bias))
        return false;
    if (correct) input.Bias = &bias;
    return MtkIspPlan(&plan, &geometry, &colour, RawW, RawH) == MtkIspOk &&
           MtkIspConvert(&plan, &input, &out, 0, H, &scratch) == MtkIspOk;
}
} // namespace

#define TRY(x) do { HRESULT hr = (x); if (FAILED(hr)) return hr; } while (0)

extern "C" __declspec(dllexport) HRESULT __stdcall
Transfer(int warp, int boxed, int correct, BYTE *output, UINT n, UINT *badY, UINT *badUV)
{
    if (!output || n != Rows * W || !badY || !badUV) return E_INVALIDARG;
    // Each guest process runs one driver. Keep the module loaded for its lifetime.
    static HMODULE dll = warp ? nullptr : LoadLibraryW(L".\\maliumd.dll");
    if (!warp && !dll) return E_FAIL;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_10_1;
    TRY(D3D11CreateDevice(nullptr, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_SOFTWARE,
                          dll, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr, &context));
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = W;
    desc.Height = H;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> texture, stage;
    TRY(device->CreateTexture2D(&desc, nullptr, &texture));
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.Usage = D3D11_USAGE_STAGING;
    TRY(device->CreateTexture2D(&desc, nullptr, &stage));

    static BYTE pixels[Pitch * Rows];
    memset(pixels, 0, sizeof(pixels));
    context->UpdateSubresource(texture.Get(), 0, nullptr, pixels, Pitch, 0);
    memset(pixels, 0xa5, sizeof(pixels));
    if (!MakeFrame(correct != 0, pixels)) return E_FAIL;
    const D3D11_BOX box = {0, 0, 0, W, H, 1};
    context->UpdateSubresource(texture.Get(), 0, boxed ? &box : nullptr, pixels, Pitch, 0);
    context->CopyResource(stage.Get(), texture.Get());
    D3D11_MAPPED_SUBRESOURCE map{};
    TRY(context->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &map));
    const bool valid = map.pData && map.RowPitch >= W;
    *badY = *badUV = 0;
    if (valid) {
        for (UINT y = 0; y < Rows; ++y) {
            const BYTE *src = static_cast<const BYTE *>(map.pData) + size_t(y) * map.RowPitch;
            memcpy(output + y * W, src, W);
            UINT &errors = y < H ? *badY : *badUV;
            for (UINT x = 0; x < W; ++x)
                errors += src[x] != pixels[y * Pitch + x];
        }
    }
    context->Unmap(stage.Get(), 0);
    return valid ? S_OK : E_UNEXPECTED;
}
