// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef T70_KS_GUID_H
#define T70_KS_GUID_H
/* Braced GUID initializer from a WDK STATIC_* GUID macro, e.g.
 *   static const GUID Audio=T70_KS_GUID(STATIC_KSDATAFORMAT_TYPE_AUDIO);
 * ks.h/ksmedia.h spell STATIC_* as a flat list of 11 values (Data1, Data2,
 * Data3, Data4[0..7]) meant for `{STATIC_X}`, which clang-cl /W4 reports as
 * -Wmissing-braces. The extra expansion step makes the list's commas separate
 * arguments under both standard and MSVC-compatible preprocessors. */
#define T70_KS_GUID_EXPAND(X) X
#define T70_KS_GUID(...) T70_KS_GUID_EXPAND(T70_KS_GUID_(__VA_ARGS__))
#define T70_KS_GUID_(L,W1,W2,B0,B1,B2,B3,B4,B5,B6,B7) {L,W1,W2,{B0,B1,B2,B3,B4,B5,B6,B7}}
#endif
