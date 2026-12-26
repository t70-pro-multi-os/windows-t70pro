// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

// Call on the window's COM STA. Stop before destroying the window.
// WPARAM is 1 only for newly received messages, 0 for history and status.
// The LPARAM string is borrowed only for the duration of SendMessageW.
HRESULT SmsStart(HWND window, UINT message);
// Available only to the receiving window during its synchronous callback.
typedef struct {
    const WCHAR *line, *peer, *body;
    BOOL sent, draft, alpha, completed;
    ULONG index;
    unsigned slot; // 0 = SIM1, 1 = SIM2
    HRESULT result;
} SMS_DISPLAY;
const SMS_DISPLAY *SmsDisplay(LPARAM borrowed);
void SmsStop(void);
HRESULT SmsRefresh(void);
// Queue one explicit send. The compatibility entry point always uses SIM1.
HRESULT SmsSend(const WCHAR *number, const WCHAR *text);
HRESULT SmsSendOn(unsigned slot, const WCHAR *number, const WCHAR *text);
// Use the protocol and generation captured when the user chose the line.
HRESULT SmsSendChecked(unsigned slot, BOOL legacy, ULONG generation,
                       const WCHAR *number, const WCHAR *text);

#ifdef __cplusplus
}
#endif
