/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_BACKLIGHT_PWM_H
#define MTK_BACKLIGHT_PWM_H

#include <stdint.h>

#define MTK_BACKLIGHT_PWM_BASE UINT64_C(0x1100e000)
#define MTK_BACKLIGHT_PWM_BYTES 0x1000U

typedef struct {
    void *Context;
    int (*Read32)(void *Context, uint32_t Offset, uint32_t *Value);
    int (*Write32)(void *Context, uint32_t Offset, uint32_t Value);
} MTK_BACKLIGHT_PWM_IO;

typedef enum {
    MtkBacklightOk,
    MtkBacklightInvalid,
    MtkBacklightNotReady,
    MtkBacklightIoError,
    MtkBacklightReadbackError
} MTK_BACKLIGHT_STATUS;

/* The active panel owner holds the clock and validates the assigned PWM
 * resource before calling. Callbacks are ordered and calls are serialized.
 * Level is linear PWM duty, from zero to one hundred. The owner retains
 * the resource on partial writes until it can confirm or recover state. */
MTK_BACKLIGHT_STATUS MtkBacklightGetLevel(
    const MTK_BACKLIGHT_PWM_IO *Io, uint32_t *Level);
MTK_BACKLIGHT_STATUS MtkBacklightSetLevel(
    const MTK_BACKLIGHT_PWM_IO *Io, uint32_t Level);

#endif
