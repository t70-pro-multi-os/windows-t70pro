/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_BACKLIGHT_PWM_H
#define MTK_BACKLIGHT_PWM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MTK_BACKLIGHT_PWM_BASE UINT64_C(0x1100e000)
#define MTK_BACKLIGHT_PWM_BYTES 0x1000U

/* One zero-initialized journal per PWM, retained across accesses. */
typedef struct {
    uint32_t Original;
    int RecoveryPending;
    int CommitMayBeHigh;
} MTK_BACKLIGHT_PWM_STATE;

typedef struct {
    void *Context;
    int (*Read32)(void *Context, uint32_t Offset, uint32_t *Value);
    int (*Write32)(void *Context, uint32_t Offset, uint32_t Value);
    MTK_BACKLIGHT_PWM_STATE *State;
} MTK_BACKLIGHT_PWM_IO;

typedef enum {
    MtkBacklightOk,
    MtkBacklightInvalid,
    MtkBacklightNotReady,
    MtkBacklightIoError,
    MtkBacklightReadbackError,
    MtkBacklightRecoveryRequired
} MTK_BACKLIGHT_STATUS;

/* The active panel owner holds the clock and validates the assigned PWM
 * resource. Callbacks are ordered and calls are serialized. All accesses
 * to a writable PWM use the same State. A read-only owner can omit State.
 * Get outputs change only on success. Level is linear PWM duty, 0..100. */
MTK_BACKLIGHT_STATUS MtkBacklightGetLevel(
    const MTK_BACKLIGHT_PWM_IO *Io, uint32_t *Level);
/* Number of effective levels, including both zero and full duty. */
MTK_BACKLIGHT_STATUS MtkBacklightGetLevelCount(
    const MTK_BACKLIGHT_PWM_IO *Io, uint32_t *Count);
/* Restore only a pending rollback. Requires State. A clean journal needs
 * no MMIO. Failure leaves the journal pending for the owner's next retry. */
MTK_BACKLIGHT_STATUS MtkBacklightRecover(const MTK_BACKLIGHT_PWM_IO *Io);
/* Requires State. After an uncertain write the owner retains the resource.
 * A subsequent Set first recovers the original duty, then applies Level. */
MTK_BACKLIGHT_STATUS MtkBacklightSetLevel(
    const MTK_BACKLIGHT_PWM_IO *Io, uint32_t Level);

#ifdef __cplusplus
}
#endif

#endif
