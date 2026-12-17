/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../MdmPrmStart.h"
#include "../MdmDiag.h"
#include "../MdBoot.h"
#include <assert.h>
#include <stdio.h>

typedef struct {
    unsigned Gets, Delays, Until, StopOnGet, StopOnDelay;
    uint32_t Temporary, Final;
    bool Stop;
} MODEL;

static uint32_t Probe(void *Context)
{
    MODEL *M = Context;
    ++M->Gets;
    if (M->Gets == M->StopOnGet)
        M->Stop = true;
    return M->Gets <= M->Until ? M->Temporary : M->Final;
}

static bool Stopping(void *Context) { return ((MODEL *)Context)->Stop; }

static void Delay(void *Context, uint32_t Ms)
{
    MODEL *M = Context;
    assert(Ms == MDM_PRM_POLL_MS && !M->Stop);
    if (++M->Delays == M->StopOnDelay)
        M->Stop = true;
}

static uint32_t Wait(MODEL *M) { return MdmWaitForPrm(M, Probe, Stopping, Delay); }

int main(void)
{
    MODEL M = {.Until = 7, .Temporary = MDM_PRM_INTERFACE_INACCESSIBLE};
    assert(!Wait(&M) && M.Gets == 8 && M.Delays == 7);
    M = (MODEL){.Until = 1, .Temporary = MDM_PRM_CONCURRENT_OPERATION};
    assert(!Wait(&M) && M.Gets == 2 && M.Delays == 1);
    M = (MODEL){.Until = 3, .Temporary = MDM_PRM_MODULE_ALREADY_LOCKED};
    assert(!Wait(&M) && M.Gets == 4 && M.Delays == 3);
    M = (MODEL){.Until = 2000, .Temporary = MDM_PRM_INTERFACE_INACCESSIBLE};
    assert(Wait(&M) == MDM_PRM_INTERFACE_INACCESSIBLE &&
           M.Gets == 401 && M.Delays * MDM_PRM_POLL_MS == 20000);
    M = (MODEL){.Until = 2000, .Temporary = MDM_PRM_CONCURRENT_OPERATION};
    assert(Wait(&M) == MDM_PRM_CONCURRENT_OPERATION && M.Gets == 401);
    M = (MODEL){.Until = 2000, .Temporary = MDM_PRM_MODULE_ALREADY_LOCKED};
    assert(Wait(&M) == MDM_PRM_MODULE_ALREADY_LOCKED && M.Gets == 401);
    M = (MODEL){.Final = 0xc0000225U}; /* Handler absent, not a boot delay. */
    assert(Wait(&M) == 0xc0000225U && M.Gets == 1 && !M.Delays);
    M = (MODEL){.Final = 0xc000000dU};
    assert(Wait(&M) == 0xc000000dU && M.Gets == 1 && !M.Delays);
    M = (MODEL){.Stop = true};
    assert(Wait(&M) == MDM_PRM_CANCELLED && !M.Gets && !M.Delays);
    M = (MODEL){.StopOnGet = 1};
    assert(Wait(&M) == MDM_PRM_CANCELLED && M.Gets == 1 && !M.Delays);
    M = (MODEL){.StopOnDelay = 2, .Until = 20, .Temporary = MDM_PRM_INTERFACE_INACCESSIBLE};
    assert(Wait(&M) == MDM_PRM_CANCELLED && M.Gets == 2 && M.Delays == 2);

    assert(MdmDiagStageFromBootState(MtkMdBootHifStart) == MdmDiagStageBootHif);
    assert(MdmDiagStageFromBootState(MtkMdBootPowerStart) == MdmDiagStageBootPower);
    assert(MdmDiagStageFromBootState(MtkMdBootWaitHs1) == MdmDiagStageBootWaitHs1);
    assert(MdmDiagStageFromBootState(MtkMdBootWaitHs2) == MdmDiagStageBootWaitHs2);
    assert(MdmDiagStageFromBootState(MtkMdBootReady) == MdmDiagStageReady);
    assert(MdmDiagStageFromBootState(MtkMdBootException) == MdmDiagStageNone);

    puts("LTE PRM: delayed readiness, lock contention, hard failures, bounds, stop races, and diag mapping passed");
    return 0;
}
