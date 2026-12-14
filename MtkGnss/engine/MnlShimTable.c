// SPDX-License-Identifier: BSD-2-Clause-Patent
/* Stub targets and import resolution generated from MnlShimList.h. */
#include "MnlEngine.h"
#include "MnlShimTable.h"

/* The shims have their real prototypes in their own files; here they are
 * only addresses. */
#define MNL_GATED(n) extern void MnlShim_##n(void);
#define MNL_DIRECT(n, s)
#define MNL_CALLBACK(n) extern void n(void);
#include "MnlShimList.h"
#undef MNL_GATED
#undef MNL_DIRECT
#undef MNL_CALLBACK

#define MNL_GATED(n) (const void *)&MnlShim_##n,
#define MNL_DIRECT(n, s)
#define MNL_CALLBACK(n) (const void *)&n,
const void *const MnlShimTargets[] = {
#include "MnlShimList.h"
};
#undef MNL_GATED
#undef MNL_DIRECT
#undef MNL_CALLBACK

static const char *const GatedNames[] = {
#define MNL_GATED(n) #n,
#define MNL_DIRECT(n, s)
#define MNL_CALLBACK(n)
#include "MnlShimList.h"
#undef MNL_GATED
#undef MNL_DIRECT
#undef MNL_CALLBACK
};

static const struct {
    const char *Name;
    const void *Target;
} Direct[] = {
#define MNL_GATED(n)
#define MNL_DIRECT(n, s) {#n, (const void *)&s},
#define MNL_CALLBACK(n)
#include "MnlShimList.h"
#undef MNL_GATED
#undef MNL_DIRECT
#undef MNL_CALLBACK
};

const void *MnlResolveImport(void *Context, const char *Name)
{
    (void)Context;
    for (uint32_t I = 0; I < sizeof(GatedNames) / sizeof(GatedNames[0]); I++) {
        if (!MnlStrCmp(GatedNames[I], Name)) return MnlStubAddress(I);
    }
    for (uint32_t I = 0; I < sizeof(Direct) / sizeof(Direct[0]); I++) {
        if (!MnlStrCmp(Direct[I].Name, Name)) return Direct[I].Target;
    }
    return NULL;
}

uint32_t MnlShimCount(void)
{
    return (uint32_t)(sizeof(GatedNames) / sizeof(GatedNames[0]) + sizeof(Direct) / sizeof(Direct[0]));
}

const char *MnlShimName(uint32_t Index)
{
    uint32_t Gated = (uint32_t)(sizeof(GatedNames) / sizeof(GatedNames[0]));
    if (Index < Gated) return GatedNames[Index];
    Index -= Gated;
    return Index < sizeof(Direct) / sizeof(Direct[0]) ? Direct[Index].Name : NULL;
}
