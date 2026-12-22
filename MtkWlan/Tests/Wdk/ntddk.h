/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The base types the WDI headers and Station.c need, for host tests. */
#pragma once
#include <sal.h>
#include <stdint.h>
#include <string.h>
typedef void VOID, *PVOID;
typedef char CHAR, *PSTR;
typedef const char *PCSTR;
typedef uint8_t BOOLEAN, UCHAR, UINT8, *PUINT8;
typedef int8_t INT8;
typedef uint16_t USHORT, UINT16, *PUINT16, WCHAR;
typedef int16_t INT16;
typedef uint32_t ULONG, *PULONG, UINT32, UINT;
typedef int32_t LONG, INT32, NTSTATUS;
typedef uint64_t UINT64, ULONG64, ULONGLONG;
typedef uintptr_t ULONG_PTR, UINT_PTR;
typedef struct { uint32_t Data1; uint16_t Data2, Data3; uint8_t Data4[8]; } GUID;
#define __stdcall
#define TRUE 1
#define FALSE 0
#define RtlSecureZeroMemory(Data, Bytes) memset(Data, 0, Bytes)
#include <ntstatus.h>
