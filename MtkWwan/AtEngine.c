/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "AtEngine.h"

#include <string.h>

#define AT_CR 0x0DU
#define AT_LF 0x0AU
#define AT_CTRL_Z 0x1AU
#define AT_ESC 0x1BU

/* Lines that are unsolicited even when they arrive while a command runs. */
static const char *const mAtUrcPrefixes[] = {
    "+CREG",   "+CGREG", "+CEREG", "+C5GREG", "+CMT",   "+CMTI",  "+CDS",
    "+CDSI",   "+CBM",   "+CBMI",  "+CIEV",   "+ECSQ",  "+CESQ",  "+CSQ",
    "+CPIN",   "+ESIMS", "+EUSIM", "+ECGREG", "+EIPADDR", "+CGEV", "+ECELL",
    "+EIND",   "+EPDN",  "+CUSD",  "+CRING",  "+CLIP",  "+CCWA",  "+ECOPS",
    "+CTZV",   "+CTZE",  "+CTZEU", "+CIREPI", "+CIREPH", "+CIREGU",
    "+EREG",   "+EGREG", "+ERAT",  "+EOPSU",  "+EREGINFO", "+EPSB", "+EIF",
    "+EIAREG", "+ESIMINFO", "+EIMS", "+EIMSPDN", "+ECPI", "+ESPEECH",
    "+EIMSREGINFO", "+ECFGSET"};
static const char *const mAtBareUrcs[] = {
    "RING", "NO CARRIER", "BUSY", "NO ANSWER", "NO DIALTONE", "NO DIAL TONE"};
/* URCs whose next line is a PDU. */
static const char *const mAtTwoLineUrcs[] = {"+CMT", "+CDS", "+CBM"};

typedef struct {
  const char *Text;
  uint32_t Code;
} AT_ERROR_TEXT;

static const AT_ERROR_TEXT mAtCmeText[] = {
    {"operation not allowed", 3}, {"operation not supported", 4},
    {"SIM not inserted", 10},     {"SIM PIN required", 11},
    {"SIM PUK required", 12},     {"SIM failure", 13},
    {"SIM busy", 14},             {"SIM wrong", 15},
    {"incorrect password", 16},   {"SIM PIN2 required", 17},
    {"SIM PUK2 required", 18},    {"memory full", 20},
    {"invalid index", 21},        {"not found", 22},
    {"no network service", 30},   {"network timeout", 31},
    {"unknown", 100}};

static const AT_ERROR_TEXT mAtCmsText[] = {
    {"operation not allowed", 302}, {"operation not supported", 303},
    {"SIM not inserted", 310},      {"SIM PIN required", 311},
    {"SIM failure", 313},           {"SIM busy", 314},
    {"invalid memory index", 321},  {"memory full", 322},
    {"SMSC address unknown", 330},  {"no network service", 331},
    {"network timeout", 332},       {"unknown error", 500}};

static size_t AtBoundedLength(const char *Text, size_t Max) {
  size_t Length = 0;
  if (Text == NULL) {
    return 0;
  }
  while (Length < Max && Text[Length] != '\0') {
    Length++;
  }
  return Length;
}

static char AtLower(char C) {
  return (C >= 'A' && C <= 'Z') ? (char)(C - 'A' + 'a') : C;
}

static bool AtEqualsNoCase(const char *A, size_t ALength, const char *B) {
  size_t BLength = AtBoundedLength(B, AT_ENGINE_MAX_LINE);
  size_t Index;
  if (ALength != BLength) {
    return false;
  }
  for (Index = 0; Index < ALength; Index++) {
    if (AtLower(A[Index]) != AtLower(B[Index])) {
      return false;
    }
  }
  return true;
}

static bool AtEquals(const char *Line, size_t Length, const char *Text) {
  size_t TextLength = AtBoundedLength(Text, AT_ENGINE_MAX_LINE);
  return Length == TextLength && memcmp(Line, Text, Length) == 0;
}

static bool AtStartsWith(const char *Line, size_t Length, const char *Text) {
  size_t TextLength = AtBoundedLength(Text, AT_ENGINE_MAX_LINE);
  return Length >= TextLength && memcmp(Line, Text, TextLength) == 0;
}

/* "+CPIN" matches "+CPIN: READY" and "+CPIN" but not "+CPINR: ...". */
static bool AtHasPrefix(const char *Line, size_t Length, const char *Prefix,
                        size_t PrefixLength) {
  if (PrefixLength == 0 || Length < PrefixLength ||
      memcmp(Line, Prefix, PrefixLength) != 0) {
    return false;
  }
  return Length == PrefixLength || Line[PrefixLength] == ':';
}

static bool AtInList(const char *Line, size_t Length, const char *const *List,
                     size_t Count) {
  size_t Index;
  for (Index = 0; Index < Count; Index++) {
    if (AtHasPrefix(Line, Length, List[Index],
                    AtBoundedLength(List[Index], AT_ENGINE_MAX_PREFIX))) {
      return true;
    }
  }
  return false;
}

static bool AtIsKnownUrc(const char *Line, size_t Length) {
  size_t Index;
  if (AtInList(Line, Length, mAtUrcPrefixes,
               sizeof(mAtUrcPrefixes) / sizeof(mAtUrcPrefixes[0]))) {
    return true;
  }
  for (Index = 0; Index < sizeof(mAtBareUrcs) / sizeof(mAtBareUrcs[0]);
       Index++) {
    if (AtEquals(Line, Length, mAtBareUrcs[Index])) {
      return true;
    }
  }
  return false;
}

static uint32_t AtErrorCode(const char *Text, size_t Length,
                            const AT_ERROR_TEXT *Table, size_t Count) {
  uint32_t Value = 0;
  size_t Index = 0;
  bool Digits = false;
  while (Index < Length && Text[Index] == ' ') {
    Index++;
  }
  Text += Index;
  Length -= Index;
  while (Length > 0 && Text[Length - 1] == ' ') {
    Length--;
  }
  for (Index = 0; Index < Length; Index++) {
    if (Text[Index] < '0' || Text[Index] > '9' || Value > 100000U) {
      Digits = false;
      break;
    }
    Value = Value * 10U + (uint32_t)(Text[Index] - '0');
    Digits = true;
  }
  if (Digits) {
    return Value;
  }
  for (Index = 0; Index < Count; Index++) {
    if (AtEqualsNoCase(Text, Length, Table[Index].Text)) {
      return Table[Index].Code;
    }
  }
  return AT_ENGINE_NO_ERROR_CODE;
}

bool AtEngineParseFinal(const char *Line, size_t Length, AT_RESULT *Result,
                        uint32_t *ErrorCode) {
  *ErrorCode = AT_ENGINE_NO_ERROR_CODE;
  if (AtEquals(Line, Length, "OK")) {
    *Result = AtResultOk;
  } else if (AtEquals(Line, Length, "ERROR")) {
    *Result = AtResultError;
  } else if (AtStartsWith(Line, Length, "CONNECT") &&
             (Length == 7 || Line[7] == ' ')) {
    *Result = AtResultConnect;
  } else if (AtEquals(Line, Length, "NO CARRIER")) {
    *Result = AtResultNoCarrier;
  } else if (AtEquals(Line, Length, "BUSY")) {
    *Result = AtResultBusy;
  } else if (AtEquals(Line, Length, "NO ANSWER")) {
    *Result = AtResultNoAnswer;
  } else if (AtEquals(Line, Length, "NO DIALTONE") ||
             AtEquals(Line, Length, "NO DIAL TONE")) {
    *Result = AtResultNoDialtone;
  } else if (AtStartsWith(Line, Length, "+CME ERROR:")) {
    *Result = AtResultCmeError;
    *ErrorCode = AtErrorCode(Line + 11, Length - 11, mAtCmeText,
                             sizeof(mAtCmeText) / sizeof(mAtCmeText[0]));
  } else if (AtStartsWith(Line, Length, "+CMS ERROR:")) {
    *Result = AtResultCmsError;
    *ErrorCode = AtErrorCode(Line + 11, Length - 11, mAtCmsText,
                             sizeof(mAtCmsText) / sizeof(mAtCmsText[0]));
  } else {
    return false;
  }
  return true;
}

static bool AtWrite(AT_ENGINE *Engine, const char *Data, size_t Length) {
  if (Engine->Io.Write == NULL) {
    return false;
  }
  return Engine->Io.Write(Engine->Io.Context, (const uint8_t *)Data, Length);
}

static void AtStart(AT_ENGINE *Engine) {
  if (Engine->Active || Engine->Count == 0 || Engine->Draining ||
      Engine->Resetting || Engine->WriteRetryAt > Engine->Now) {
    return;
  }
  AT_ENGINE_COMMAND *Command = &Engine->Queue[Engine->Head];
  Command->Text[Command->TextLength] = (char)AT_CR;
  const bool Written = AtWrite(Engine, Command->Text, (size_t)Command->TextLength + 1U);
  Command->Text[Command->TextLength] = '\0';
  if (!Written) {
    Engine->Stats.WriteFailures++;
    if (Engine->Io.Write && Engine->WriteRetries < 3U) {
      /* A full AT ring has not accepted any bytes. Keep this command at
         the head and wait for room before starting its response timer. */
      ++Engine->WriteRetries;
      Engine->WriteRetryAt = Engine->Now + 10U;
      return;
    }
  }
  Engine->WriteRetryAt = 0;
  Engine->WriteRetries = 0;
  Engine->Active = true;
  Engine->SawInfo = false;
  Engine->EarlyOkUntil = 0;
  Engine->ActiveFlags = 0;
  Engine->AwaitingPrompt = Command->PayloadLength != 0;
  Engine->PromptSkipSpace = false;
  Engine->PendingFailure = !Written;
  Engine->Deadline = Engine->Now + Command->TimeoutMs;
  if (Written) Engine->Stats.CommandsSent++;
}

static void AtFinish(AT_ENGINE *Engine, AT_RESULT Result, uint32_t ErrorCode) {
  AT_ENGINE_COMMAND *Command = &Engine->Queue[Engine->Head];
  uint32_t Tag = Command->Tag;
  uint32_t Flags = Engine->ActiveFlags;
  /* Do not keep dial strings or message data in retired queue slots. */
  memset(Command, 0, sizeof(*Command));
  if (Engine->AwaitingPrompt) {
    Flags |= AT_COMPLETE_NO_PROMPT;
  }
  Engine->Head = (Engine->Head + 1U) % AT_ENGINE_QUEUE_DEPTH;
  Engine->Count--;
  Engine->Active = false;
  Engine->EarlyOkUntil = 0;
  Engine->SawInfo = false;
  Engine->AwaitingPrompt = false;
  Engine->PromptSkipSpace = false;
  Engine->PendingFailure = false;
  Engine->ActiveFlags = 0;
  if (Result == AtResultAborted) {
    Engine->Stats.Aborted++;
  } else {
    Engine->Stats.Completed++;
  }
  if (Engine->Io.Complete != NULL) {
    Engine->Io.Complete(Engine->Io.Context, Tag, Result, ErrorCode, Flags);
  }
  AtStart(Engine);
}

static void AtSendPayload(AT_ENGINE *Engine) {
  AT_ENGINE_COMMAND *Command = &Engine->Queue[Engine->Head];
  bool Written;
  Engine->AwaitingPrompt = false;
  Command->Payload[Command->PayloadLength] = (char)AT_CTRL_Z;
  Written = AtWrite(Engine, Command->Payload,
                    (size_t)Command->PayloadLength + 1U);
  Command->Payload[Command->PayloadLength] = '\0';
  Engine->Stats.PromptsServed++;
  if (!Written) {
    Engine->Stats.WriteFailures++;
    Engine->PendingFailure = true;
  }
}

static void AtDeliverUrc(AT_ENGINE *Engine, const char *Line, size_t Length) {
  Engine->Stats.UrcLines++;
  if (AtInList(Line, Length, mAtTwoLineUrcs,
               sizeof(mAtTwoLineUrcs) / sizeof(mAtTwoLineUrcs[0]))) {
    memcpy(Engine->UrcHold, Line, Length);
    Engine->UrcHold[Length] = '\0';
    Engine->UrcHoldLength = Length;
    Engine->UrcExpectPdu = true;
    return;
  }
  if (Engine->Io.Urc != NULL) {
    Engine->Io.Urc(Engine->Io.Context, Line, Length, NULL, 0);
  }
}

/* Carrier failures can be the result of D/A/O or a data-mode entry. During
 * a registration, SIM or SMS command it is an independent notification. */
static bool AtExpectsCarrierResult(const AT_ENGINE_COMMAND *Command) {
  static const char *const Extended[] = {"+CGDATA", "+CHUP", "+CHLD"};
  const char *Text = Command->Text;
  if (Command->TextLength < 3 ||
      (Text[0] != 'A' && Text[0] != 'a') || (Text[1] != 'T' && Text[1] != 't'))
    return false;
  char Verb = Text[2];
  if (Verb >= 'a' && Verb <= 'z') Verb = (char)(Verb - 'a' + 'A');
  if (Verb == 'D') return true;
  if (Verb == 'A' || Verb == 'H' || Verb == 'O') {
    return Command->TextLength == 3 || (Text[3] >= '0' && Text[3] <= '9') || Text[3] == ';';
  }
  for (size_t I = 0; I < sizeof(Extended) / sizeof(Extended[0]); ++I) {
    size_t N = 0;
    while (Extended[I][N] && N + 2U < Command->TextLength) {
      char Ch = Text[N + 2U];
      if (Ch >= 'a' && Ch <= 'z') Ch = (char)(Ch - 'a' + 'A');
      if (Ch != Extended[I][N]) break;
      ++N;
    }
    if (!Extended[I][N] && (N + 2U == Command->TextLength || Text[N + 2U] == '=')) return true;
  }
  return false;
}

/* These reads require information before their final. For a late
 * final from the preceding command, keep the current transaction open
 * long enough to accept its own response. Never delay ordinary SETs. */
static bool AtNeedsInfo(const AT_ENGINE_COMMAND *Command) {
  const char *Text = Command->Text;
  size_t N = Command->TextLength;
  return AtEquals(Text, N, "AT+CPIN?") || AtEquals(Text, N, "AT+CIMI") ||
         AtEquals(Text, N, "AT+EGREG?") || AtEquals(Text, N, "AT+EREG?") ||
         AtEquals(Text, N, "AT+CFUN?");
}

static void AtSawInfo(AT_ENGINE *Engine, const AT_ENGINE_COMMAND *Command) {
  if (!Engine->SawInfo && Engine->EarlyOkUntil) {
    Engine->Stats.Realigned++;
    /* CPIN can arrive through the notification channel after its OK.
     * For the other reads a fresh final must follow the information. */
    if (!AtEquals(Command->Text, Command->TextLength, "AT+CPIN?"))
      Engine->EarlyOkUntil = 0;
  }
  Engine->SawInfo = true;
}

static void AtProcessLine(AT_ENGINE *Engine) {
  char *Line = Engine->Line;
  size_t Length = Engine->LineLength;
  bool Overflow = Engine->LineOverflow;
  AT_RESULT Result;
  uint32_t ErrorCode;
  bool Final;

  Engine->LineLength = 0;
  Engine->LineOverflow = false;
  if (Overflow) {
    Engine->Stats.OverlongLines++;
    if (Engine->Active) {
      Engine->ActiveFlags |= AT_COMPLETE_TRUNCATED;
    }
    Engine->UrcExpectPdu = false;
    memset(Engine->UrcHold, 0, Engine->UrcHoldLength);
    Engine->UrcHoldLength = 0;
    return;
  }
  while (Length > 0 && Line[Length - 1] == ' ') {
    Length--;
  }
  if (Length == 0) {
    return;
  }
  Line[Length] = '\0';

  Final = AtEngineParseFinal(Line, Length, &Result, &ErrorCode);
  if (Engine->UrcExpectPdu) {
    /* A missing PDU must not hide a call, a SIM removal or the final
       result of the command in flight. PDU mode only uses hex here. */
    bool Interrupted = Final || Line[0] == '+' || AtIsKnownUrc(Line, Length);
    Engine->UrcExpectPdu = false;
    if (!Interrupted && Engine->Io.Urc != NULL) {
      Engine->Io.Urc(Engine->Io.Context, Engine->UrcHold,
                     Engine->UrcHoldLength, Line, Length);
    }
    memset(Engine->UrcHold, 0, Engine->UrcHoldLength);
    Engine->UrcHoldLength = 0;
    if (!Interrupted) {
      return;
    }
  }
  if (Engine->Draining) {
    if (Final && (Result == AtResultOk || Result == AtResultError ||
                  Result == AtResultCmeError || Result == AtResultCmsError)) {
      /* The late final result of the timed-out command: the port is
         back in step. */
      Engine->Stats.DrainDropped++;
      Engine->Draining = false;
      /* Finish this input batch before sending another command. */
      return;
    }
    if (AtIsKnownUrc(Line, Length)) {
      AtDeliverUrc(Engine, Line, Length);
      return;
    }
    Engine->Stats.DrainDropped++;
    return;
  }

  if (Engine->Active && !Engine->PendingFailure) {
    AT_ENGINE_COMMAND *Command = &Engine->Queue[Engine->Head];
    if (Length == Command->TextLength &&
        memcmp(Line, Command->Text, Length) == 0) {
      Engine->Stats.EchoDropped++;
      return;
    }
    if (Command->PayloadLength != 0 && Length == Command->PayloadLength &&
        memcmp(Line, Command->Payload, Length) == 0) {
      Engine->Stats.EchoDropped++;
      return;
    }
    if (Final && (Result == AtResultNoCarrier || Result == AtResultBusy ||
                  Result == AtResultNoAnswer || Result == AtResultNoDialtone) &&
        !AtExpectsCarrierResult(Command)) {
      AtDeliverUrc(Engine, Line, Length);
      return;
    }
    if (Final) {
      if (Result == AtResultOk && !Engine->SawInfo && AtNeedsInfo(Command)) {
        if (!Engine->EarlyOkUntil) {
          Engine->Stats.EarlyOk++;
          Engine->EarlyOkUntil = Engine->Now + AT_ENGINE_DRAIN_MS;
        }
        return;
      }
      AtFinish(Engine, Result, ErrorCode);
      return;
    }
    if (AtHasPrefix(Line, Length, Command->Prefix, Command->PrefixLength) ||
        (Command->PrefixLength == 5U && memcmp(Command->Prefix, "+CGSN", 5) == 0 &&
         AtHasPrefix(Line, Length, "+GSN", 4))) {
      AtSawInfo(Engine, Command);
      if (Engine->Io.Line != NULL) {
        Engine->Io.Line(Engine->Io.Context, Command->Tag, Line, Length);
      }
      return;
    }
    if (Line[0] == '+' || AtIsKnownUrc(Line, Length)) {
      AtDeliverUrc(Engine, Line, Length);
      return;
    }
    if (AtNeedsInfo(Command)) {
      /* Only the subscriber read has a legitimate unprefixed answer.
         Stray text from the previous command cannot satisfy another
         query or be interpreted as a radio or registration value. */
      if (!AtEquals(Command->Text, Command->TextLength, "AT+CIMI") ||
          Length < 6U || Length > 15U) return;
      for (size_t I = 0; I < Length; ++I)
        if (Line[I] < '0' || Line[I] > '9') return;
      AtSawInfo(Engine, Command);
    }
    if (Engine->Io.Line != NULL) {
      Engine->Io.Line(Engine->Io.Context, Command->Tag, Line, Length);
    }
    return;
  }

  if (Final && (Result == AtResultOk || Result == AtResultError ||
                Result == AtResultCmeError || Result == AtResultCmsError ||
                Result == AtResultConnect)) {
    Engine->Stats.StrayFinals++;
    return;
  }
  AtDeliverUrc(Engine, Line, Length);
}

void AtEngineInitialize(AT_ENGINE *Engine, const AT_ENGINE_IO *Io) {
  memset(Engine, 0, sizeof(*Engine));
  if (Io != NULL) {
    Engine->Io = *Io;
  }
}

static bool AtTextAllowed(const char *Text, size_t Length, bool Payload) {
  size_t Index;
  for (Index = 0; Index < Length; Index++) {
    unsigned char C = (unsigned char)Text[Index];
    if (C == AT_CR || C == AT_LF || C == AT_CTRL_Z || C == AT_ESC || C == 0 ||
        C >= 0x7FU) {
      return false;
    }
    if (Payload && C < 0x20U) {
      return false;
    }
  }
  return true;
}

AT_SUBMIT_STATUS AtEngineSubmit(AT_ENGINE *Engine, const char *Text,
                                const char *Prefix, const char *Payload,
                                uint32_t TimeoutMs, uint32_t Tag,
                                uint64_t NowMs) {
  AT_ENGINE_COMMAND *Command;
  size_t TextLength = AtBoundedLength(Text, AT_ENGINE_MAX_COMMAND);
  size_t PrefixLength = AtBoundedLength(Prefix, AT_ENGINE_MAX_PREFIX);
  size_t PayloadLength = AtBoundedLength(Payload, AT_ENGINE_MAX_PAYLOAD);

  if (Engine == NULL || TextLength == 0 ||
      TextLength + 1U >= AT_ENGINE_MAX_COMMAND ||
      PrefixLength >= AT_ENGINE_MAX_PREFIX ||
      PayloadLength + 1U >= AT_ENGINE_MAX_PAYLOAD || TimeoutMs == 0 ||
      !AtTextAllowed(Text, TextLength, false) ||
      !AtTextAllowed(Payload, PayloadLength, true)) {
    return AtSubmitInvalid;
  }
  if (Engine->Count >= AT_ENGINE_QUEUE_DEPTH) {
    return AtSubmitFull;
  }
  Command =
      &Engine->Queue[(Engine->Head + Engine->Count) % AT_ENGINE_QUEUE_DEPTH];
  memset(Command, 0, sizeof(*Command));
  memcpy(Command->Text, Text, TextLength);
  if (PrefixLength != 0) {
    memcpy(Command->Prefix, Prefix, PrefixLength);
  }
  if (PayloadLength != 0) {
    memcpy(Command->Payload, Payload, PayloadLength);
  }
  Command->TextLength = (uint16_t)TextLength;
  Command->PrefixLength = (uint16_t)PrefixLength;
  Command->PayloadLength = (uint16_t)PayloadLength;
  Command->TimeoutMs = TimeoutMs;
  Command->Tag = Tag;
  Engine->Count++;
  Engine->Now = NowMs;
  AtStart(Engine);
  return AtSubmitOk;
}

void AtEngineFeed(AT_ENGINE *Engine, const uint8_t *Data, size_t Length,
                  uint64_t NowMs) {
  size_t Index;
  Engine->Now = NowMs;
  if (Data == NULL) {
    return;
  }
  for (Index = 0; Index < Length; Index++) {
    uint8_t C = Data[Index];
    if (C == AT_CR || C == AT_LF) {
      Engine->PromptSkipSpace = false;
      if (Engine->LineLength != 0 || Engine->LineOverflow) {
        size_t Used = Engine->LineLength;
        AtProcessLine(Engine);
        memset(Engine->Line, 0, Used);
      }
      continue;
    }
    if (C == 0 || C == AT_CTRL_Z || C == AT_ESC) {
      continue;
    }
    if (Engine->PromptSkipSpace) {
      Engine->PromptSkipSpace = false;
      if (C == ' ') {
        continue;
      }
    }
    if (C == '>' && Engine->LineLength == 0 && !Engine->LineOverflow &&
        Engine->Active && Engine->AwaitingPrompt && !Engine->PendingFailure &&
        !Engine->UrcExpectPdu) {
      AtSendPayload(Engine);
      Engine->PromptSkipSpace = true;
      continue;
    }
    if (Engine->LineLength + 1U < AT_ENGINE_MAX_LINE) {
      Engine->Line[Engine->LineLength++] = (char)C;
    } else {
      Engine->LineOverflow = true;
    }
  }
  AtStart(Engine);
}

void AtEngineTick(AT_ENGINE *Engine, uint64_t NowMs) {
  uint32_t Round;
  Engine->Now = NowMs;
  AtStart(Engine);
  for (Round = 0; Round <= AT_ENGINE_QUEUE_DEPTH; Round++) {
    if (!Engine->Active || !Engine->PendingFailure) {
      break;
    }
    AtFinish(Engine, AtResultIoError, AT_ENGINE_NO_ERROR_CODE);
  }
  if (Engine->Active && Engine->EarlyOkUntil && NowMs >= Engine->EarlyOkUntil &&
      Engine->EarlyOkUntil <= Engine->Deadline)
    AtFinish(Engine, AtResultOk, AT_ENGINE_NO_ERROR_CODE);
  if (Engine->Active && !Engine->PendingFailure && NowMs >= Engine->Deadline) {
    if (Engine->AwaitingPrompt) {
      char Escape = (char)AT_ESC;
      (void)AtWrite(Engine, &Escape, 1);
    }
    Engine->Stats.Timeouts++;
    Engine->Draining = true;
    Engine->DrainUntil = NowMs + AT_ENGINE_DRAIN_MS;
    memset(Engine->Line, 0, Engine->LineLength);
    Engine->LineLength = 0;
    Engine->LineOverflow = false;
    AtFinish(Engine, AtResultTimeout, AT_ENGINE_NO_ERROR_CODE);
  }
  if (Engine->Draining && NowMs >= Engine->DrainUntil) {
    Engine->Draining = false;
    AtStart(Engine);
  }
}

void AtEngineReset(AT_ENGINE *Engine) {
  uint32_t Pending = Engine->Count;
  uint32_t Index;
  Engine->Resetting = true;
  Engine->WriteRetryAt = 0;
  Engine->WriteRetries = 0;
  Engine->Active = false;
  Engine->EarlyOkUntil = 0;
  Engine->SawInfo = false;
  Engine->AwaitingPrompt = false;
  Engine->PromptSkipSpace = false;
  Engine->PendingFailure = false;
  Engine->Draining = false;
  memset(Engine->Line, 0, sizeof(Engine->Line));
  memset(Engine->UrcHold, 0, sizeof(Engine->UrcHold));
  Engine->LineLength = 0;
  Engine->LineOverflow = false;
  Engine->UrcExpectPdu = false;
  Engine->UrcHoldLength = 0;
  for (Index = 0; Index < Pending && Engine->Count != 0; Index++) {
    uint32_t Tag = Engine->Queue[Engine->Head].Tag;
    memset(&Engine->Queue[Engine->Head], 0, sizeof(Engine->Queue[0]));
    Engine->Head = (Engine->Head + 1U) % AT_ENGINE_QUEUE_DEPTH;
    Engine->Count--;
    Engine->Stats.Aborted++;
    if (Engine->Io.Complete != NULL) {
      Engine->Io.Complete(Engine->Io.Context, Tag, AtResultAborted,
                          AT_ENGINE_NO_ERROR_CODE, 0);
    }
  }
  Engine->Resetting = false;
  AtStart(Engine);
}

bool AtEngineIdle(const AT_ENGINE *Engine) {
  return !Engine->Active && Engine->Count == 0;
}

uint64_t AtEngineNextDeadline(const AT_ENGINE *Engine) {
  if (Engine->Active && Engine->PendingFailure) {
    return 0;
  }
  if (Engine->Active) {
    if (Engine->EarlyOkUntil && Engine->EarlyOkUntil < Engine->Deadline)
      return Engine->EarlyOkUntil;
    return Engine->Deadline;
  }
  if (Engine->Draining) {
    return Engine->DrainUntil;
  }
  return Engine->WriteRetryAt ? Engine->WriteRetryAt : UINT64_MAX;
}
