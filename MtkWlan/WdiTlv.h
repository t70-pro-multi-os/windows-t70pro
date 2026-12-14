/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WLAN_WDI_TLV_H
#define MTK_WLAN_WDI_TLV_H

/*
 * WDI TLV codec for the WiFiCx front end (no OS types).
 *
 * Wire format (WiFiCx message structure): after the WDI_MESSAGE_HEADER a
 * message is a stream of TLVs, each a little-endian UINT16 type, a
 * little-endian UINT16 value length and the value. A container TLV's value
 * is again a TLV stream. Fixed-size values are packed little-endian fields
 * without padding; a list of fixed-size elements is one TLV whose value is
 * the packed elements.
 *
 * Why a C codec instead of the WDK TLV generator/parser library: the front
 * end handles a fixed, small set of station messages; the library is C++
 * (it needs a kernel C++ runtime and placement new), allocates per parse,
 * and its generated structures cannot be built by the host tests that run
 * this layer under ASan/UBSan. The reader below is bounds-checked against
 * the buffer at every step, never allocates, and encodes the forward-
 * compatibility rules WiFiCx expects: unknown TLVs are skipped, a fixed
 * value longer than this driver knows is accepted (newer peers append
 * fields), a shorter one is rejected, a second instance of a TLV that may
 * occur once is rejected.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WDI_TLV_HEADER_BYTES 4U
#define WDI_TLV_MAX_DEPTH 6U

typedef struct {
    uint16_t Type;
    uint16_t Length;
    const uint8_t *Value;
} WDI_TLV;

/* Cursor over one TLV stream. */
typedef struct {
    const uint8_t *Data;
    uint32_t Bytes;
    uint32_t Offset;
} WDI_TLV_READER;

typedef enum {
    WdiTlvAtEnd = 0,        /* no more TLVs */
    WdiTlvOk = 1,           /* *Tlv holds the next TLV */
    WdiTlvMalformed = -1    /* truncated header, or a length past the end */
} WDI_TLV_RESULT;

void WdiTlvReaderInit(WDI_TLV_READER *Reader, const uint8_t *Data, uint32_t Bytes);
WDI_TLV_RESULT WdiTlvNext(WDI_TLV_READER *Reader, WDI_TLV *Tlv);
/* Whole stream well formed (every nested length checked only one level). */
bool WdiTlvStreamValid(const uint8_t *Data, uint32_t Bytes);

static inline uint16_t WdiGet16(const uint8_t *P) { return (uint16_t)(P[0] | (P[1] << 8)); }
static inline uint32_t WdiGet32(const uint8_t *P)
{
    return (uint32_t)P[0] | ((uint32_t)P[1] << 8) | ((uint32_t)P[2] << 16) | ((uint32_t)P[3] << 24);
}
static inline uint64_t WdiGet64(const uint8_t *P)
{
    return (uint64_t)WdiGet32(P) | ((uint64_t)WdiGet32(P + 4) << 32);
}
static inline void WdiPut16(uint8_t *P, uint16_t V) { P[0] = (uint8_t)V; P[1] = (uint8_t)(V >> 8); }
static inline void WdiPut32(uint8_t *P, uint32_t V)
{
    P[0] = (uint8_t)V; P[1] = (uint8_t)(V >> 8); P[2] = (uint8_t)(V >> 16); P[3] = (uint8_t)(V >> 24);
}

/*
 * Writer. Once a write does not fit, the writer keeps counting the bytes a
 * complete message needs (Needed) without storing them, so a GET can report
 * the size with a buffer overflow status.
 */
typedef struct {
    uint8_t *Data;
    uint32_t Capacity;
    uint32_t Used;          /* bytes counted, stored or not */
    bool Overflow;          /* a write did not fit in Capacity */
    bool Invalid;           /* a container grew past 0xffff or nesting too deep */
    uint32_t Depth;
    uint32_t Open[WDI_TLV_MAX_DEPTH];
} WDI_TLV_WRITER;

void WdiTlvWriterInit(WDI_TLV_WRITER *Writer, uint8_t *Data, uint32_t Capacity);
void WdiTlvPut(WDI_TLV_WRITER *Writer, uint16_t Type, const void *Value, uint32_t Length);
void WdiTlvPutU8(WDI_TLV_WRITER *Writer, uint16_t Type, uint8_t Value);
void WdiTlvPutU16(WDI_TLV_WRITER *Writer, uint16_t Type, uint16_t Value);
void WdiTlvPutU32(WDI_TLV_WRITER *Writer, uint16_t Type, uint32_t Value);
/* Raw bytes inside the current TLV value (for packed multi-field values). */
void WdiTlvRaw(WDI_TLV_WRITER *Writer, const void *Bytes, uint32_t Length);
void WdiTlvRaw8(WDI_TLV_WRITER *Writer, uint8_t Value);
void WdiTlvRaw16(WDI_TLV_WRITER *Writer, uint16_t Value);
void WdiTlvRaw32(WDI_TLV_WRITER *Writer, uint32_t Value);
void WdiTlvRaw64(WDI_TLV_WRITER *Writer, uint64_t Value);
/* Open a TLV whose value is written by later calls; End patches its length. */
void WdiTlvBegin(WDI_TLV_WRITER *Writer, uint16_t Type);
void WdiTlvEnd(WDI_TLV_WRITER *Writer);
/* True when every Begin was closed and nothing overflowed or was invalid. */
bool WdiTlvWriterDone(const WDI_TLV_WRITER *Writer);

#endif
