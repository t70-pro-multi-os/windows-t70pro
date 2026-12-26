/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
/* Minimal host definitions for the .NET runtime test. The Windows compile
 * independently uses the unmodified SDK declarations. */
#include <stddef.h>
#include <stdint.h>

typedef int32_t BOOL, HRESULT;
typedef uint32_t DWORD, ULONG, UINT;
typedef intptr_t LPARAM;
typedef void *HWND;
typedef wchar_t WCHAR;
#define TRUE 1
#define FALSE 0
#define WINAPI
#define __declspec(x) __attribute__((visibility("default")))
#define C_ASSERT(e) _Static_assert((e), #e)
#define WM_APP 0x8000
#define S_OK 0
#define E_INVALIDARG ((HRESULT)0x80070057)
#define E_ABORT ((HRESULT)0x80004004)
#define CO_E_NOTINITIALIZED ((HRESULT)0x800401f0)
#define RPC_E_WRONG_THREAD ((HRESULT)0x8001010e)
#define ERROR_BUSY 170
#define ERROR_NOT_READY 21
#define ERROR_INVALID_STATE 5023
#define ERROR_DEVICE_NOT_CONNECTED 1167
#define HRESULT_FROM_WIN32(v) ((HRESULT)(0x80070000u | ((v) & 0xffff)))
#define SUCCEEDED(x) ((HRESULT)(x) >= 0)
#define FAILED(x) ((HRESULT)(x) < 0)

static inline void SecureZeroMemory(void *buf, size_t bytes)
{
    volatile unsigned char *p = buf;
    while (bytes--) *p++ = 0;
}
DWORD GetCurrentThreadId(void);
DWORD GetWindowThreadProcessId(HWND window, DWORD *process);
