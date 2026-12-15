// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_HFP_WCN_H
#define MTK_HFP_WCN_H
#include "../MtkConn/ScoInterface.h"

// Query owns one provider reference on success. The caller releases its
// active PCM lease first, then closes the interface at PASSIVE_LEVEL.
NTSTATUS MtkHfpWcnOpen(MTK_CONN_SCO_PCM_INTERFACE_V2 *Pcm);
void MtkHfpWcnClose(MTK_CONN_SCO_PCM_INTERFACE_V2 *Pcm);

#endif
