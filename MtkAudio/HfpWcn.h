// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_HFP_WCN_H
#define MTK_HFP_WCN_H
#include "../MtkConn/ScoInterface.h"

// WCN0 is not a PnP parent of the headset, and its interface reference does
// not keep its driver loaded. An open file does: Windows fails a query-remove
// and holds back the final remove until File is closed.
struct MTK_HFP_PCM : MTK_CONN_SCO_PCM_INTERFACE_V2 {
    PFILE_OBJECT File;
};

// Open owns one provider reference and File on success. The caller releases
// its active PCM lease first, then closes both at PASSIVE_LEVEL.
NTSTATUS MtkHfpWcnOpen(MTK_HFP_PCM *Pcm);
void MtkHfpWcnClose(MTK_HFP_PCM *Pcm);

#endif
