/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Mobile.h"

/* Geometry is in DIPs. One description drives painting, focus, native input,
 * pointer hit testing and the off-device layout tests. */
static void add(Screen *s, int id, int x, int y, int w, int h, int size, int fg, int bg,
                enum Style style, const wchar_t *text, const wchar_t *symbol)
{
    s->items[s->count++] = (Part){id, x, y, w, h, size, fg, bg, style, text, symbol};
}

const Part *FindPart(const Screen *s, int id)
{
    for (int i = 0; i < s->count; ++i)
        if (s->items[i].id == id) return &s->items[i];
    return NULL;
}

int Hit(const Screen *s, int x, int y)
{
    for (int i = s->count - 1; i >= 0; --i) {
        const Part *p = &s->items[i];
        if (p->id && x >= p->x && x < p->x + p->w && y >= p->y && y < p->y + p->h)
            return p->id;
    }
    return 0;
}

static void bar(Screen *s, int pos, int count, int id, const wchar_t *icon, const wchar_t *text)
{
    int left = s->w * pos / count;
    add(s, id, left, s->h - 66, s->w * (pos + 1) / count - left, 66,
        12, White, Bar, CommandBar, text, icon);
}

static void pair(Screen *s, int id1, int id2, int color1, int color2,
                 const wchar_t *first, const wchar_t *second, const wchar_t *icon1, const wchar_t *icon2)
{
    int w = (s->w - 36) / 2;
    add(s, id1, 16, s->h - 74, w, 56, 17, White, color1, Primary, first, icon1);
    add(s, id2, s->w - 16 - w, s->h - 74, w, 56, 17, White, color2, Primary, second, icon2);
}

void Layout(Screen *s, const MobileView *v)
{
    static const wchar_t *digits[] = {L"1",L"2",L"3",L"4",L"5",L"6",L"7",L"8",L"9",L"*",L"0",L"#"};
    static const wchar_t *letters[] = {L"",L"ABC",L"DEF",L"GHI",L"JKL",L"MNO",L"PQRS",L"TUV",L"WXYZ",L"",L"+",L""};
    const int w = s->w, h = s->h, pad = 16;
    s->count = 0;
    if (v->confirm) {
        add(s, 0, 0, h / 4, w, h - h / 4, 0, White, Tile, Pane, NULL, NULL);
        add(s, 0, 20, h / 4 + 22, w - 40, 53, 32, White, Tile, Title, v->accept, NULL);
        add(s, 0, 20, h / 4 + 92, w - 40, h / 2 - 94, 18, White, Tile, Label, v->question, NULL);
        pair(s, ConfirmYes, ConfirmNo, Blue, 0x444444, v->accept, L"취소", NULL, NULL);
        return;
    }
    if (v->page == Call) {
        const wchar_t *phase = v->state == Ringing ? L"수신 전화" : v->state == Dialing ? L"연결 중" :
                               v->state == Talking ? L"통화 연결됨" : L"종료 중";
        add(s, 0, 0, 0, w, h * 3 / 5, 0, White, Blue, Pane, NULL, NULL);
        add(s, 0, 20, 22, w - 40, 32, 18, White, Blue, Title, phase, NULL);
        add(s, 0, 20, 64, w - 40, 56, 35, White, Blue, Title, v->caller, NULL);
        add(s, 0, 0, 125, w, h * 3 / 5 - 125, 84, White, Blue, Glyph, NULL, L"\uE77B");
        const int panel = h * 3 / 5;
        add(s, 0, 18, panel + 8, w - 36, h - panel - 142, 15,
            v->audio == AudioLive ? Tint : White, Black, Label, v->info, NULL);
        if (v->state == Talking && !v->pending) {
            int width = (w - 36) / 2;
            if (v->audio == AudioOff) {
                add(s, UseWired, 16, h - 133, width, 50, 16, White, Tile, Primary, L"유선 이어폰", NULL);
                add(s, UseSpeaker, w - width - 16, h - 133, width, 50, 16, White, Tile, Primary, L"스피커", NULL);
            } else {
                bool muted = v->audio == AudioMuted;
                if (v->audio != AudioWaiting)
                    add(s, muted ? UnmuteMic : MuteMic, 16, h - 133, width, 50, 16, White,
                        muted ? Blue : Tile, Primary, muted ? L"음소거 해제" : L"음소거", NULL);
                add(s, DisconnectAudio, v->audio == AudioWaiting ? 16 : w - width - 16, h - 133,
                    v->audio == AudioWaiting ? w - 32 : width, 50, 16, White, Tile, Primary,
                    v->audio == AudioWaiting ? L"연결 취소" : L"음성 끄기", NULL);
            }
        }
        if (v->state == Ringing && !v->pending)
            pair(s, AnswerButton, EndButton, Blue, Red, L"받기", L"거절", L"\uE717", L"\uE778");
        else
            add(s, v->pending || v->state == Ending ? 0 : EndButton, 16, h - 74, w - 32, 56, 17,
                White, v->pending ? Tile : Red, Primary, v->pending ? L"응답 대기 중" : L"통화 종료", L"\uE778");
        return;
    }
    if (v->page == Keypad || v->page == Messages) {
        bool phone = v->page == Keypad;
        add(s, 0, 18, 6, w - 36, 24, 13, Gray, Black, Title, v->network, NULL);
        add(s, PhoneTab, 16, 31, 77, 54, 34, phone ? White : Dim, Black, Title, L"전화", NULL);
        add(s, TextTab, 111, 31, 116, 54, 34, phone ? Dim : White, Black, Title, L"메시지", NULL);
        add(s, 0, phone ? 18 : 113, 85, phone ? 65 : 99, 3, 0, 0, Tint, Line, NULL, NULL);
        if (v->unread && phone)
            add(s, 0, 224, 43, 8, 8, 0, 0, Tint, Line, NULL, NULL);
    } else {
        add(s, Return, 3, 13, 45, 51, 22, White, Black, Glyph, NULL, L"\uE72B");
        add(s, 0, 54, 10, w - 68, 55, 29, White, Black, Title,
            v->page == Recent ? L"최근 통화" : v->viewing ? L"메시지" : L"새 메시지", NULL);
    }

    if (v->page == Keypad) {
        int end = h - 132, top = 170 + (h - 540) / 8;
        add(s, NumberEdit, 17, 97 + (top - 164) / 2, w - 81, 50, 32, White, Black, Field, L"전화번호", NULL);
        add(s, Backspace, w - 63, 97 + (top - 164) / 2, 51, 50, 24, White, Black, Glyph, NULL, L"\uE750");
        for (int i = 0; i < 12; ++i) {
            int x = i % 3, y = i / 3;
            int x0 = pad + (w - 2 * pad + 3) * x / 3;
            int x1 = pad + (w - 2 * pad + 3) * (x + 1) / 3;
            int y0 = top + (end - top) * y / 4, y1 = top + (end - top) * (y + 1) / 4;
            add(s, Digit + i, x0, y0, x1 - x0 - 3, y1 - y0 - 3, y1 - y0 < 73 ? 30 : 37,
                White, Tile, Key, digits[i], letters[i]);
        }
        add(s, DialButton, 16, end + 1, w - 32, 52, 18, White, Blue, Primary,
            v->pending ? L"확인 중" : L"전화 걸기", L"\uE717");
        bar(s, 0, 3, History, L"\uE823", L"최근 통화");
        bar(s, 1, 3, ToText, L"\uE8BD", L"문자 쓰기");
        bar(s, 2, 3, CheckStatus, L"\uE72C", L"상태 확인");
    } else if (v->page == Compose) {
        add(s, 0, 17, 81, 68, 34, 15, Gray, Black, Title, L"받는 사람", NULL);
        add(s, NumberEdit, 90, 76, w - 106, 42, 20, White, Tile, Field, L"전화번호", NULL);
        if (v->viewing) {
            int width = v->bubbleWidth < 90 ? 90 : v->bubbleWidth;
            int height = v->bubbleHeight < 48 ? 48 : v->bubbleHeight;
            if (width > w - 62) width = w - 62;
            if (height > h - 388) height = h - 388;
            int left = v->outgoing ? w - width - 16 : 16;
            int bottom = h - 263;
            add(s, ReadText, left, bottom - height, width, height, 18, White,
                v->outgoing ? Blue : 0x174365, Field, L"메시지 내용", NULL);
            add(s, 0, left, bottom + 3, width, 21, 12, Gray, Black, Title,
                v->outgoing ? L"보낸 문자" : L"받은 문자", NULL);
        } else {
            add(s, 0, 17, 147, w - 34, 55, 15, Gray, Black, Label, L"일반 문자로 전송합니다.", NULL);
        }
        add(s, 0, 17, h - 228, w - 34, 24, 14, Gray, Black, Title, L"메시지 입력", NULL);
        add(s, BodyEdit, 16, h - 202, w - 32, 116, 17, White, Tile, Field, L"메시지 입력", NULL);
        bar(s, 0, 2, SendText, L"\uE724", L"보내기");
        bar(s, 1, 2, ToDial, L"\uE717", L"다이얼 패드");
    } else {
        bool sms = v->page == Messages;
        int top = sms ? 106 : 86;
        if (!v->empty) add(s, Rows, 0, top, w, h - top - 70, 17, White, Black, Field, L"목록", NULL);
        else {
            add(s, 0, 19, top + 22, w - 38, 42, 23, White, Black, Title,
                sms ? L"표시할 메시지가 없습니다" : L"최근 통화가 없습니다", NULL);
            add(s, 0, 20, top + 69, w - 40, 80, 16, Gray, Black, Label,
                sms ? L"새 문자가 여기에 표시됩니다.\n저장된 문자는 아래에서 불러오세요." :
                      L"앱을 연 뒤 걸거나 받은 전화가 여기에 표시됩니다.", NULL);
        }
        if (sms) {
            bar(s, 0, 3, NewText, L"\uE710", L"새 메시지");
            bar(s, 1, 3, Sync, L"\uE72C", L"불러오기");
            bar(s, 2, 3, ClearView, L"\uE894", L"화면 비우기");
        } else {
            bar(s, 0, 2, BackToKeypad, L"\uE75F", L"다이얼 패드");
            bar(s, 1, 2, ClearView, L"\uE894", L"기록 지우기");
        }
    }
}
