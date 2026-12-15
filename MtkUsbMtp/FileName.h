/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef T70_MTP_FILE_NAME_H
#define T70_MTP_FILE_NAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A PTP string's one-byte length includes its terminating UTF-16 NUL. */
#define T70_MTP_NAME_UNITS 254
#define T70_MTP_TEMP_PREFIX ".~t70mtp-"

bool T70MtpFileNameValid(const uint16_t *name, size_t length);

#endif
