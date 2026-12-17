/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MDM_PRM_START_H
#define MTK_MDM_PRM_START_H
#include <stdbool.h>
#include <stdint.h>

/* Explicit NTSTATUS values keep this wait policy host testable. */
#define MDM_PRM_INTERFACE_INACCESSIBLE UINT32_C(0xC0EE020D)
#define MDM_PRM_CONCURRENT_OPERATION UINT32_C(0xC0EE0202)
#define MDM_PRM_MODULE_ALREADY_LOCKED UINT32_C(0xC0EE0204)
#define MDM_PRM_CANCELLED UINT32_C(0xC0000120)
#define MDM_PRM_POLL_MS 50U
#define MDM_PRM_MAX_WAITS 400U

static inline bool MdmPrmRetryable(uint32_t Status)
{
    return Status == MDM_PRM_INTERFACE_INACCESSIBLE ||
           Status == MDM_PRM_CONCURRENT_OPERATION ||
           Status == MDM_PRM_MODULE_ALREADY_LOCKED;
}

static inline uint32_t MdmWaitForPrm(void *Context, uint32_t (*Discover)(void *),
                                    bool (*Stopping)(void *), void (*Delay)(void *, uint32_t))
{
    for (unsigned Waits = 0;; ++Waits) {
        if (Stopping(Context))
            return MDM_PRM_CANCELLED;
        uint32_t Status = Discover(Context);
        if (Stopping(Context))
            return MDM_PRM_CANCELLED;

        if (!MdmPrmRetryable(Status) || Waits == MDM_PRM_MAX_WAITS)
            return Status;
        Delay(Context, MDM_PRM_POLL_MS);
    }
}
#endif
