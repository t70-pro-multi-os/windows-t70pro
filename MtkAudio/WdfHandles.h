// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_WDF_HANDLES_H
#define MTK_WDF_HANDLES_H
#include <ntddk.h>
/* Framework types for headers shared by C and C++ translation units.
 *
 * C units get the whole <wdf.h>. C++ units of the KMDF build only store and
 * compare these handles, and must not include <wdf.h>: in WDK 10.0.26100
 * (KMDF 1.33 and 1.35) wdfdevice.h forward-declares `enum _WDF_REQUEST_TYPE :
 * int` for C++, while wdfrequest.h then defines the enum without the fixed
 * type. MSVC accepts the mismatch; clang rejects it ([dcl.enum]: every
 * redeclaration must agree on the fixed underlying type), with or without
 * -fms-compatibility. WDK 10.0.28000 adds the fixed type to wdfrequest.h.
 * DECLARE_HANDLE is the declaration wdftypes.h itself uses, so C and C++
 * units agree on the types. Host tests (no KMDF_VERSION_MAJOR) keep using
 * their substitute <wdf.h> in both languages. */
#if defined(__cplusplus) && defined(KMDF_VERSION_MAJOR)
DECLARE_HANDLE(WDFDRIVER);
DECLARE_HANDLE(WDFDEVICE);
DECLARE_HANDLE(WDFIOTARGET);
#else
#include <wdf.h>
#endif
#endif
