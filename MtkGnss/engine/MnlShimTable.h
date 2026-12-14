// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MNL_SHIM_TABLE_H
#define MNL_SHIM_TABLE_H
#include <stdint.h>

/* Stub index of every gated import and callback, in MnlShimList.h order. */
enum {
#define MNL_GATED(n) MNL_STUB_##n,
#define MNL_DIRECT(n, s)
#define MNL_CALLBACK(n) MNL_STUB_##n,
#include "MnlShimList.h"
#undef MNL_GATED
#undef MNL_DIRECT
#undef MNL_CALLBACK
    MNL_STUB_COUNT
};

/* MNL_ELF_RESOLVE for libmnl's imports. */
const void *MnlResolveImport(void *Context, const char *Name);
/* Number of import names with a shim, and the name of shim Index. */
uint32_t MnlShimCount(void);
const char *MnlShimName(uint32_t Index);

#endif
