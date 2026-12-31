/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Serial AT command engine for the modem's AT port.
 *
 * The engine owns no transport: bytes for the modem leave through
 * AT_ENGINE_IO.Write (the caller wraps them in CCCI packets) and bytes from
 * the modem enter through AtEngineFeed. Commands run one at a time from a
 * small queue. Lines that belong to the running command go to Io.Line,
 * unsolicited result codes go to Io.Urc, and the final result goes to
 * Io.Complete. Time is an input (milliseconds), so tests are deterministic.
 *
 * Calls must be serialized by the caller. Callbacks run inside AtEngineFeed,
 * AtEngineTick and AtEngineReset; AtEngineSubmit never calls back. A write
 * failure is reported through Io.Complete on the next AtEngineTick.
 */
#ifndef MTK_WWAN_AT_ENGINE_H
#define MTK_WWAN_AT_ENGINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AT_ENGINE_QUEUE_DEPTH 4U
#define AT_ENGINE_MAX_COMMAND 512U /* text without CR, including NUL */
#define AT_ENGINE_MAX_PREFIX 16U   /* response prefix, including NUL */
#define AT_ENGINE_MAX_PAYLOAD 512U /* text sent after the "> " prompt */
#define AT_ENGINE_MAX_LINE 1024U   /* longer lines are dropped */
#define AT_ENGINE_DRAIN_MS 500U    /* quiet period after a timeout */
#define AT_ENGINE_NO_ERROR_CODE 0xFFFFFFFFU

typedef enum {
  AtResultOk = 0,
  AtResultConnect,
  AtResultError,
  AtResultCmeError,
  AtResultCmsError,
  AtResultNoCarrier,
  AtResultBusy,
  AtResultNoAnswer,
  AtResultNoDialtone,
  AtResultTimeout,
  AtResultAborted,
  AtResultIoError
} AT_RESULT;

typedef enum {
  AtSubmitOk = 0,
  AtSubmitInvalid,
  AtSubmitFull
} AT_SUBMIT_STATUS;

/* Io.Complete flags. */
#define AT_COMPLETE_TRUNCATED 0x1U /* an overlong line was dropped */
#define AT_COMPLETE_NO_PROMPT 0x2U /* payload command ended before "> " */

typedef struct {
  void *Context;
  /* Atomically queue bytes for the modem. False means no bytes were
     accepted. Must not block or call back. */
  bool (*Write)(void *Context, const uint8_t *Data, size_t Length);
  /* Intermediate line of the running command (NUL-terminated). */
  void (*Line)(void *Context, uint32_t Tag, const char *Line, size_t Length);
  /* Final result of a command. ErrorCode is the +CME/+CMS number or
     AT_ENGINE_NO_ERROR_CODE. */
  void (*Complete)(void *Context, uint32_t Tag, AT_RESULT Result,
                   uint32_t ErrorCode, uint32_t Flags);
  /* Unsolicited result code. Pdu is the second line of +CMT/+CDS/+CBM,
     otherwise NULL. Carrier failures during unrelated commands are URCs.
     Line and Pdu are only valid for the duration of this callback. */
  void (*Urc)(void *Context, const char *Line, size_t Length, const char *Pdu,
              size_t PduLength);
} AT_ENGINE_IO;

typedef struct {
  char Text[AT_ENGINE_MAX_COMMAND];
  char Prefix[AT_ENGINE_MAX_PREFIX];
  char Payload[AT_ENGINE_MAX_PAYLOAD];
  uint16_t TextLength;
  uint16_t PrefixLength;
  uint16_t PayloadLength;
  uint32_t TimeoutMs;
  uint32_t Tag;
} AT_ENGINE_COMMAND;

typedef struct {
  uint32_t CommandsSent;
  uint32_t Completed;
  uint32_t Timeouts;
  uint32_t Aborted;
  uint32_t WriteFailures;
  uint32_t UrcLines;
  uint32_t EchoDropped;
  uint32_t OverlongLines;
  uint32_t StrayFinals;
  uint32_t DrainDropped;
  uint32_t PromptsServed;
  uint32_t EarlyOk;
  uint32_t Realigned;
} AT_ENGINE_STATS;

typedef struct {
  AT_ENGINE_IO Io;
  AT_ENGINE_COMMAND Queue[AT_ENGINE_QUEUE_DEPTH];
  uint32_t Head;
  uint32_t Count;
  bool Active; /* Queue[Head] was written to the modem */
  bool AwaitingPrompt;
  bool PromptSkipSpace;
  bool PendingFailure;
  bool Draining;
  bool Resetting;
  uint32_t ActiveFlags;
  uint64_t Now;
  uint64_t Deadline;
  uint64_t WriteRetryAt; /* before the head command reaches the wire */
  uint32_t WriteRetries;
  uint64_t DrainUntil;
  uint64_t EarlyOkUntil;
  bool SawInfo;
  char Line[AT_ENGINE_MAX_LINE];
  size_t LineLength;
  bool LineOverflow;
  char UrcHold[AT_ENGINE_MAX_LINE];
  size_t UrcHoldLength;
  bool UrcExpectPdu;
  AT_ENGINE_STATS Stats;
} AT_ENGINE;

void AtEngineInitialize(AT_ENGINE *Engine, const AT_ENGINE_IO *Io);

/*
 * Queue a command. Text is sent followed by CR. Prefix (may be NULL) is the
 * response prefix such as "+CPIN"; lines starting with it, and lines without
 * a leading '+', belong to the command. Payload (may be NULL) is written
 * followed by Ctrl-Z after the modem's "> " prompt.
 */
AT_SUBMIT_STATUS AtEngineSubmit(AT_ENGINE *Engine, const char *Text,
                                const char *Prefix, const char *Payload,
                                uint32_t TimeoutMs, uint32_t Tag,
                                uint64_t NowMs);

void AtEngineFeed(AT_ENGINE *Engine, const uint8_t *Data, size_t Length,
                  uint64_t NowMs);

/* Delivers deferred write failures, timeouts and the end of a drain. */
void AtEngineTick(AT_ENGINE *Engine, uint64_t NowMs);

/* Modem restart: completes every queued command with AtResultAborted and
   forgets partial input. */
void AtEngineReset(AT_ENGINE *Engine);

bool AtEngineIdle(const AT_ENGINE *Engine);

/* Absolute time at which AtEngineTick has work, or UINT64_MAX. */
uint64_t AtEngineNextDeadline(const AT_ENGINE *Engine);

/* Final result classification, exposed for tests and parsers. */
bool AtEngineParseFinal(const char *Line, size_t Length, AT_RESULT *Result,
                        uint32_t *ErrorCode);

#endif
