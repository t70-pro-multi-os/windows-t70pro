// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AFE_PREFETCH_H
#define MTK_AFE_PREFETCH_H
#include "AfePrepare.h"
#include "AfeFormatUpdate.h"
/* Normal stock DL1 prepare subset: pbuf then minlen. No CUR write/rewind,
 * power, start, DMA-idle test or allocation release. Caller owns disabled
 * exclusive hardware. First callback error stops; partial writes remain. */
int32_t MtkAfeDl1PreparePrefetch(const MTK_AFE_PREPARED *,const MTK_AFE_FORMAT_IO *);
#endif
