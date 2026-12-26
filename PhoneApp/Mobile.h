/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include "CallLogic.h"
#include "SpeechClient.h"

enum Page { Keypad, Messages, Recent, Compose, Call };
enum Command {
    PhoneTab = 101, TextTab, Return, DialButton, AnswerButton, EndButton, Backspace,
    History, BackToKeypad, CheckStatus, NewText, Sync, ClearView, SendText, ToText, ToDial,
    ConfirmYes, ConfirmNo, UseWired, UseSpeaker, MuteMic, UnmuteMic, DisconnectAudio,
    Digit = 150, NumberEdit = 180, BodyEdit, Rows, ReadText
};
enum Style { Title, Label, Key, CommandBar, Glyph, Primary, Field, Pane, Line };
enum { Black = 0, Tile = 0x202020, Bar = 0x191919, White = 0xffffff, Blue = 0x0078d7,
       Tint = 0x52b5ff, Gray = 0xb4b4b4, Dim = 0x878787, Red = 0xc42b1c };
typedef struct {
    int id, x, y, w, h, size, fg, bg;
    enum Style style;
    const wchar_t *text, *symbol;
} Part;
typedef struct {
    enum Page page;
    unsigned state;
    LINK_PHASE audio;
    bool pending, unread, empty, viewing, confirm, outgoing;
    int bubbleWidth, bubbleHeight;
    const wchar_t *network, *caller, *info, *question, *accept;
} MobileView;
typedef struct {
    int w, h, count;
    Part items[64];
} Screen;
void Layout(Screen *s, const MobileView *v);
int Hit(const Screen *s, int x, int y);
const Part *FindPart(const Screen *s, int id);
