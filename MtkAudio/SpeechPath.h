// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_SPEECH_PATH_H
#define MTK_SPEECH_PATH_H
#include <ntddk.h>
extern "C" {
#include "AfeFormatUpdate.h"
}
/* Each call runs under the board IRQ executor. Reserve the endpoints and
 * power them between Probe and Connect. On any later failure call Disconnect
 * before releasing them. A failed write may have landed, so keep the state
 * until every owned bit has been read back in its original state. */
struct MtkSpeechPath {
 bool Wired=false,Muted=false;
 uint32_t Pending=0,Original=0;
 NTSTATUS Probe(const MTK_AFE_FORMAT_IO &) const;
 NTSTATUS Connect(const MTK_AFE_FORMAT_IO &);
 NTSTATUS Verify(const MTK_AFE_FORMAT_IO &) const;
 NTSTATUS Mute(const MTK_AFE_FORMAT_IO &,bool Enable);
 NTSTATUS Disconnect(const MTK_AFE_FORMAT_IO &);
private:
 NTSTATUS Check(const MTK_AFE_FORMAT_IO &,bool Powered,bool Live) const;
};
#endif
