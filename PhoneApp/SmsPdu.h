// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Internal GSM codec. Uses only BMP code points on both the host and Windows.
#include <stddef.h>
#include <stdint.h>

enum {
    SMS_MAX_PDU = 183,  // WWAN_SMS_MSG_PDU_LEN in the 26100 WDK
    SMS_MAX_PARTS = 255,
    SMS_MAX_TEXT = 153 * SMS_MAX_PARTS,
    SMS_MAX_PEER = 22  // 20 semi-octets, optional plus and terminator
};

typedef struct {
    wchar_t hex[2 * SMS_MAX_PDU + 1];
    uint8_t tpduBytes;
} SMS_SUBMIT;

typedef struct {
    wchar_t peer[SMS_MAX_PEER];
    wchar_t text[161];
    uint16_t reference;
    uint32_t index;
    uint8_t refBytes, total, part, dcs, submit, draft, alpha, flash, incoming;
} SMS_PART;

// Validate and prepare the entire message before submitting any part.
// Output must hold SMS_MAX_PARTS entries. Zero means invalid input.
unsigned SmsPduEncode(const wchar_t *number, const wchar_t *text, uint8_t reference,
                      SMS_SUBMIT *out);
int SmsPduDecode(const wchar_t *hex, size_t chars, SMS_PART *out);
// The SIM IOCTL transports the complete binary PDU including the SMSC field.
int SmsPduDecodeBytes(const uint8_t *bytes, size_t count, SMS_PART *out);
unsigned SmsPduToBytes(const SMS_SUBMIT *part, uint8_t *bytes);

// A bounded, transient reassembly pool for interleaved deliveries.
typedef struct {
    SMS_PART parts[SMS_MAX_PARTS];
    uint64_t arrived[SMS_MAX_PARTS];
} SMS_INBOX;

// Output must hold SMS_MAX_TEXT + 1 characters. 1 complete, 0 waiting,
// -1 conflicting or excessive fragments. Pass the monotonic time in ms.
int SmsPduJoin(SMS_INBOX *inbox, const SMS_PART *part, uint64_t now, wchar_t *out);
// For the displayed record, return the index of part 1 and preserve a
// new-message indication on any part, even if a refresh found the rest.
int SmsPduJoinIndexed(SMS_INBOX *inbox, const SMS_PART *part, uint64_t now, wchar_t *out,
                      uint32_t *firstIndex, int *incoming);
