/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "PhoneDevice.h"
#include "Mobile.h"
#include "Sms.h"
#include "resource.h"
#include <commctrl.h>
#include <dwmapi.h>
#include <stdlib.h>
#include <strsafe.h>
#include <windowsx.h>

#define SMS_LINE (WM_APP + 17)
#define CAP 128
#define ROW 78
#define countof(a) (sizeof(a) / sizeof((a)[0]))

/* Message bodies and the recent list live only for the lifetime of this
 * window. The modem remains the source of stored messages. */
typedef struct {
    WCHAR name[40], kind[24];
    PWSTR text;
    BOOL canReply, fresh, sent;
    ULONG index;
} Entry;
typedef struct { Entry items[CAP]; int count, top; } Journal;
static Journal Calls, Texts;
static PhoneView Radio;
static Screen S;
static struct {
    enum Page page;
    BOOL viewing, outgoing, subscribed, closing, sending, started, unread, inCall, answered;
    DWORD callStarted;
    unsigned confirm;
    MDM_PHONE_REQUEST request;
    WCHAR recipient[64], draft[2049], question[256], accept[18], network[100];
    WCHAR peer[40], callKind[24], callInfo[160], notice[192];
    UINT dpi;
    int offset, offY, pressed, focus, scrollStart;
    POINT down;
    HWND number, body, read;
    HFONT input, compose, bubble;
    HBRUSH black, tile, received, sent;
} UI;
static HRESULT ComResult;
enum { Send = 20, Leave, Erase, NoticeTimer = 71, LongPress, DurationTimer };
static void Relayout(HWND w);
static void Activate(HWND w, int id);
static void Back(HWND w);

static void FreeEntry(Entry *e)
{
    if (e->text) {
        SecureZeroMemory(e->text, lstrlenW(e->text) * sizeof(WCHAR));
        HeapFree(GetProcessHeap(), 0, e->text);
    }
    SecureZeroMemory(e, sizeof(*e));
}
static void Clear(Journal *j)
{
    for (int i = 0; i < j->count; ++i) FreeEntry(&j->items[i]);
    j->count = j->top = 0;
}
static void Push(Journal *j, PCWSTR name, PCWSTR kind, PCWSTR text, BOOL reply, BOOL fresh,
                 BOOL sent, ULONG index)
{
    /* A read of the same SIM record can follow a receive indication. Keep
     * two different records with the same text, e.g. one-time notifications. */
    if (index) {
        for (int i = 0; i < j->count; ++i) {
            Entry *entry = j->items + i;
            if (entry->index != index) continue;
            if (!wcscmp(entry->name, name) && !wcscmp(entry->text, text) && entry->sent == sent) {
                entry->fresh |= fresh;
                return;
            }
            FreeEntry(entry);
            --j->count;
            memmove(entry, entry + 1, (size_t)(j->count - i) * sizeof(*entry));
            ZeroMemory(j->items + j->count, sizeof(*entry));
            break;
        }
    }
    size_t bytes = ((size_t)lstrlenW(text) + 1) * sizeof(WCHAR);
    WCHAR *copy = HeapAlloc(GetProcessHeap(), 0, bytes);
    if (!copy) return;
    memcpy(copy, text, bytes);
    if (j->count == CAP) FreeEntry(&j->items[--j->count]);
    memmove(j->items + 1, j->items, (size_t)j->count * sizeof(Entry));
    ++j->count;
    Entry *e = j->items;
    e->text = copy;
    e->canReply = reply;
    e->fresh = fresh;
    e->sent = sent;
    e->index = index;
    StringCchCopyW(e->name, countof(e->name), name);
    StringCchCopyW(e->kind, countof(e->kind), kind);
    if (fresh) j->top = 0;
}
static void Notice(HWND w, PCWSTR text)
{
    StringCchCopyW(UI.notice, countof(UI.notice), text);
    SetTimer(w, NoticeTimer, 4800, NULL);
    InvalidateRect(w, NULL, FALSE);
}
static void Report(HWND w, PCWSTR what, HRESULT hr)
{
    WCHAR msg[144];
    StringCchPrintfW(msg, countof(msg), L"%ls  ·  0x%08lX", what, (ULONG)hr);
    Notice(w, msg);
}
static void Alert(HWND w)
{
    FLASHWINFO flash = {sizeof(flash), w, FLASHW_TRAY, 5, 0};
    FlashWindowEx(&flash);
    MessageBeep(MB_ICONASTERISK);
}

static enum Page PageNow(void) { return UI.inCall ? Call : UI.page; }
static Journal *List(void) { return UI.page == Recent ? &Calls : &Texts; }
static int px(int dip) { return MulDiv(dip, (int)UI.dpi, 96); }
static RECT Bounds(int x, int y, int width, int height)
{
    return (RECT){UI.offset + px(x), UI.offY + px(y), UI.offset + px(x + width), UI.offY + px(y + height)};
}
static COLORREF Color(int rgb)
{
    return RGB((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255);
}
static void Fill(HDC dc, RECT r, int rgb)
{
    SetDCBrushColor(dc, Color(rgb));
    FillRect(dc, &r, (HBRUSH)GetStockObject(DC_BRUSH));
}
static HFONT Face(int size, BOOL icon)
{
    return CreateFontW(-px(size), 0, 0, 0, size >= 28 && !icon ? FW_LIGHT : FW_NORMAL,
                       FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH, icon ? L"Segoe MDL2 Assets" : L"Segoe UI");
}
static void Print(HDC dc, RECT r, PCWSTR text, int size, int rgb, UINT format, BOOL icon)
{
    if (!text || !text[0]) return;
    HFONT font = Face(size, icon);
    HGDIOBJ old = SelectObject(dc, font);
    SetTextColor(dc, Color(rgb));
    DrawTextW(dc, text, -1, &r, DT_NOPREFIX | format);
    SelectObject(dc, old);
    DeleteObject(font);
}

static void PaintRows(HDC dc, const Part *area)
{
    Journal *j = List();
    int visible = area->h / ROW;
    for (int i = 0; i < visible && j->top + i < j->count; ++i) {
        Entry *e = &j->items[j->top + i];
        int y = area->y + i * ROW;
        RECT r = Bounds(0, y, S.w, ROW - 1);
        if (UI.pressed == 300 + i) Fill(dc, r, Tile);
        if (UI.focus == 300 + i) DrawFocusRect(dc, &r);
        Print(dc, Bounds(18, y + 6, S.w - 132, 31), e->name, 21, e->fresh ? Tint : White,
              DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, FALSE);
        Print(dc, Bounds(S.w - 114, y + 6, 96, 31), e->kind, 13, e->fresh ? Tint : Gray,
              DT_VCENTER | DT_SINGLELINE | DT_RIGHT, FALSE);
        Print(dc, Bounds(18, y + 38, S.w - 36, 28), e->text, 16, Gray,
              DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, FALSE);
        Fill(dc, Bounds(18, y + ROW - 1, S.w - 36, 1), 0x303030);
    }
    if (visible < j->count)
        Fill(dc, Bounds(S.w - 4, area->y + area->h * j->top / j->count,
                        3, area->h * visible / j->count), Dim);
}

static void PaintPart(HDC dc, const Part *p)
{
    RECT r = Bounds(p->x, p->y, p->w, p->h);
    int x = p->x, y = p->y, w = p->w, h = p->h;
    UINT mid = DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS;
    BOOL down = p->id && p->id == UI.pressed;
    if (p->id == Rows) { PaintRows(dc, p); return; }
    if (p->style == Field) return;
    Fill(dc, r, down ? (p->bg == Blue ? 0x005a9e : 0x444444) : p->bg);
    switch (p->style) {
    case Key:
        Print(dc, Bounds(x, y, w, h - 13), p->text, p->size, White, mid | DT_CENTER, FALSE);
        Print(dc, Bounds(x, y + h / 2 + 8, w, 17), p->symbol, 12, Gray, mid | DT_CENTER, FALSE);
        break;
    case Primary:
        if (p->symbol) {
            int half = (int)lstrlenW(p->text) * 8;
            Print(dc, Bounds(x + w / 2 - half - 24, y, 26, h), p->symbol,
                  20, White, mid | DT_CENTER, TRUE);
            r.left += px(29);
        }
        Print(dc, r, p->text, p->size, p->fg, mid | DT_CENTER, FALSE);
        break;
    case CommandBar:
        Print(dc, Bounds(x, y + 6, w, 30), p->symbol, 21, White, mid | DT_CENTER, TRUE);
        Print(dc, Bounds(x, y + 37, w, 20), p->text, p->size, White, mid | DT_CENTER, FALSE);
        break;
    case Glyph: Print(dc, r, p->symbol, p->size, p->fg, mid | DT_CENTER, TRUE); break;
    case Label: Print(dc, r, p->text, p->size, p->fg, DT_WORDBREAK | DT_END_ELLIPSIS, FALSE); break;
    case Title: Print(dc, r, p->text, p->size, p->fg, mid, FALSE); break;
    default: break;
    }
    if (p->id && UI.focus == p->id) {
        r = Bounds(x + 2, y + 2, w - 4, h - 4);
        DrawFocusRect(dc, &r);
    }
}

static void Paint(HWND w, HDC dc)
{
    RECT size;
    GetClientRect(w, &size);
    if (!size.right || !size.bottom) return;
    HDC back = CreateCompatibleDC(dc);
    HBITMAP pixels = CreateCompatibleBitmap(dc, size.right, size.bottom);
    HGDIOBJ old = SelectObject(back, pixels);
    SetBkMode(back, TRANSPARENT);
    Fill(back, size, Black);
    for (int i = 0; i < S.count; ++i) PaintPart(back, S.items + i);
    if (UI.notice[0] && !UI.confirm) {
        /* The toast occupies the command bar, never an edit or call button. */
        int y = PageNow() == Call ? S.h * 3 / 5 - 66 : S.h - 66;
        Fill(back, Bounds(0, y, S.w, 66), 0x003f6e);
        Print(back, Bounds(16, y + 9, S.w - 32, 51), UI.notice, 15, White,
              DT_WORDBREAK | DT_END_ELLIPSIS, FALSE);
    }
    BitBlt(dc, 0, 0, size.right, size.bottom, back, 0, 0, SRCCOPY);
    SelectObject(back, old);
    DeleteObject(pixels);
    DeleteDC(back);
}

static void Position(HWND control, int id, HFONT *font)
{
    const Part *p = FindPart(&S, id);
    if (!p) { ShowWindow(control, SW_HIDE); return; }
    RECT r = Bounds(p->x, p->y, p->w, p->h);
    int n = p->size;
    if (id == NumberEdit && UI.page == Keypad) {
        int length = GetWindowTextLengthW(control);
        n = length > 18 ? 19 : length > 12 ? 24 : 32;
    }
    HFONT f = Face(n, FALSE);
    SendMessageW(control, WM_SETFONT, (WPARAM)f, FALSE);
    if (*font) DeleteObject(*font);
    *font = f;
    int height = r.bottom - r.top;
    if (id == NumberEdit) {
        int line = px(n + 10);
        r.top += (height - line) / 2;
        height = line;
    }
    SetWindowPos(control, NULL, r.left, r.top, r.right - r.left, height,
                 SWP_NOACTIVATE | SWP_NOZORDER | SWP_SHOWWINDOW);
    if (id == NumberEdit)
        SendMessageW(control, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(px(6), px(6)));
    else {
        RECT inset;
        GetClientRect(control, &inset);
        InflateRect(&inset, -px(10), -px(8));
        SendMessageW(control, EM_SETRECT, 0, (LPARAM)&inset);
        if (id == ReadText) {
            int lines = (int)SendMessageW(control, EM_GETLINECOUNT, 0, 0);
            ShowScrollBar(control, SB_VERT, lines * px(n + 5) > height - px(16));
        }
    }
    InvalidateRect(control, NULL, TRUE);
}

static void Relayout(HWND w)
{
    if (!UI.started || UI.closing || IsIconic(w)) return;
    RECT r;
    GetClientRect(w, &r);
    if (r.right < 160 || r.bottom < 270) return;
    int dpi = (int)GetDpiForWindow(w);
    int maxDpi = min(r.right * 96 / 320, r.bottom * 96 / 540);
    UI.dpi = (UINT)max(1, min(dpi, maxDpi));
    S.w = min(488, MulDiv(r.right, 96, (int)UI.dpi));
    S.h = min(860, MulDiv(r.bottom, 96, (int)UI.dpi));
    UI.offset = (r.right - px(S.w)) / 2;
    UI.offY = (r.bottom - px(S.h)) / 2;
    MobileView view = {
        .page = PageNow(), .state = Radio.Status.State, .audio = Radio.Audio.Phase,
        .pending = Radio.Busy || Radio.Status.Pending,
        .unread = UI.unread, .empty = List()->count == 0, .viewing = UI.viewing,
        .confirm = UI.confirm != 0, .network = UI.network, .caller = UI.peer[0] ? UI.peer : L"발신자 정보 없음",
        .info = UI.callInfo, .question = UI.question, .accept = UI.accept
    };
    if (UI.viewing && view.page == Compose && !UI.confirm) {
        int count = GetWindowTextLengthW(UI.read);
        size_t bytes = (size_t)(count + 1) * sizeof(WCHAR);
        PWSTR body = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bytes);
        if (body) {
            GetWindowTextW(UI.read, body, count + 1);
            HDC dc = GetDC(w);
            HFONT f = Face(18, FALSE);
            HGDIOBJ old = SelectObject(dc, f);
            RECT measured = {0, 0, px(S.w - 106), 0};
            DrawTextW(dc, body, -1, &measured, DT_EDITCONTROL | DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
            SelectObject(dc, old);
            DeleteObject(f);
            ReleaseDC(w, dc);
            SecureZeroMemory(body, bytes);
            HeapFree(GetProcessHeap(), 0, body);
            view.bubbleWidth = MulDiv(measured.right, 96, (int)UI.dpi) + 44;
            view.bubbleHeight = MulDiv(measured.bottom, 96, (int)UI.dpi) + 22;
        }
        view.outgoing = UI.outgoing;
    }
    Layout(&S, &view);
    Position(UI.number, NumberEdit, &UI.input);
    Position(UI.body, BodyEdit, &UI.compose);
    Position(UI.read, ReadText, &UI.bubble);
    InvalidateRect(w, NULL, FALSE);
}

static void Navigate(HWND w, enum Page page)
{
    UI.page = page;
    if (page == Messages) UI.unread = FALSE;
    if (page != Compose) {
        UI.viewing = FALSE;
        SetWindowTextW(UI.read, L"");
    }
    UI.pressed = UI.focus = 0;
    UI.notice[0] = 0;
    SetFocus(w);
    Relayout(w);
}

static void CancelSheet(HWND w)
{
    if (UI.confirm == Send && !UI.sending) {
        SecureZeroMemory(UI.recipient, sizeof(UI.recipient));
        SecureZeroMemory(UI.draft, sizeof(UI.draft));
    }
    UI.confirm = 0;
    UI.focus = UI.pressed = 0;
    SecureZeroMemory(&UI.request, sizeof(UI.request));
    SecureZeroMemory(UI.question, sizeof(UI.question));
    Relayout(w);
}

static void Ask(HWND w, unsigned action, PCWSTR text, PCWSTR accept)
{
    UI.confirm = action;
    UI.focus = ConfirmNo;
    UI.notice[0] = 0;
    StringCchCopyW(UI.question, countof(UI.question), text);
    StringCchCopyW(UI.accept, countof(UI.accept), accept);
    SetFocus(w);
    Relayout(w);
}

static void CallInfo(void)
{
    if (Radio.Status.State != Talking) {
        StringCchCopyW(UI.callInfo, countof(UI.callInfo), Radio.Status.State == Ending ?
                       L"통화를 종료하고 있습니다." : L"연결 후 이어폰이나 스피커를 선택하세요.");
        return;
    }
    DWORD sec = (GetTickCount() - UI.callStarted) / 1000;
    const AUDIO_VIEW *a = &Radio.Audio;
    PCWSTR output = a->Route == VOICE_SPEAKER ? L"스피커" : L"유선 이어폰";
    PCWSTR text = L"출력을 선택하면 마이크가 켜집니다.";
    if (a->Phase == AudioLive || a->Phase == AudioMuted) {
        StringCchPrintfW(UI.callInfo, countof(UI.callInfo), L"%02lu:%02lu   %ls\n%ls", sec / 60, sec % 60,
                         output, a->Phase == AudioMuted ? L"마이크 음소거" : L"마이크 켜짐");
        return;
    }
    if (a->Phase == AudioWaiting) text = L"모뎀 음성 응답 대기 중 · 마이크 꺼짐";
    else switch (a->Error) {
    case LinkNoOutput: text = L"이어폰 연결과 오디오 장치를 확인하세요."; break;
    case LinkNoModem: text = L"모뎀이 음성을 시작할 수 없습니다."; break;
    case LinkTimeout: text = L"음성 연결 시간이 초과됐습니다."; break;
    case LinkLost: case LinkStale: text = L"통화가 바뀌어 음성을 해제했습니다."; break;
    case LinkNoAudio: text = L"오디오 연결을 확인한 후 다시 선택하세요."; break;
    case LinkUnsupported: text = L"모뎀 음성 설정을 확인할 수 없습니다."; break;
    case LinkRelease: text = L"음성 종료를 확인할 수 없습니다."; break;
    default: break;
    }
    StringCchPrintfW(UI.callInfo, countof(UI.callInfo), L"%02lu:%02lu   음성 %ls\n%ls",
                     sec / 60, sec % 60, a->Phase == AudioWaiting ? L"연결 중" :
                     a->Error == LinkRelease ? L"확인 필요" : L"꺼짐", text);
}

static void UpdateCall(HWND w)
{
    const MDM_PHONE_STATUS old = Radio.Status;
    LINK_PHASE previousAudio = Radio.Audio.Phase;
    Radio = PhoneRead();
    if (previousAudio != Radio.Audio.Phase) {
        PCWSTR title = Radio.Audio.Phase == AudioLive ? L"마이크 켜짐 · 전화와 메시지" :
                       Radio.Audio.Phase == AudioMuted ? L"마이크 음소거 · 전화와 메시지" :
                       L"전화와 메시지";
        SetWindowTextW(w, title);
    }
    const MDM_PHONE_STATUS *s = &Radio.Status;
    PCWSTR service = s->Ims == MDM_PHONE_IMS_REGISTERED ? L"IMS 등록됨" :
                     s->Ims == MDM_PHONE_IMS_NOT_REGISTERED ? L"IMS 미등록" : L"IMS 확인 전";
    if (Radio.Error) {
        StringCchCopyW(UI.network, countof(UI.network), Radio.Error == ERROR_ACCESS_DENIED ?
                        L"전화 기능에 관리자 권한 필요" : L"모뎀 연결 대기 중");
    } else {
        StringCchPrintfW(UI.network, countof(UI.network), L"%ls     /     %ls", service,
            s->SmsReady && s->SmsStorageKnown ? L"SMS 준비됨" : L"SMS 확인 전");
    }
    if (UI.confirm && UI.confirm <= Refresh && (Radio.Error || UI.request.Sequence != s->Sequence)) {
        CancelSheet(w);
        Notice(w, L"통화 상태가 바뀌어 요청을 취소했습니다.");
    }
    if (s->State != Idle && old.State == Idle) {
        if (GetCapture() == w) ReleaseCapture();
        if (UI.confirm) CancelSheet(w);
        SetFocus(w);
        UI.focus = UI.pressed = 0;
        UI.notice[0] = 0;
        UI.inCall = TRUE;
        UI.answered = FALSE;
        StringCchCopyW(UI.callKind, countof(UI.callKind), s->State == Ringing ? L"받은 전화" :
                       s->State == Dialing ? L"건 전화" : L"통화");
        if (s->State == Ringing) Alert(w);
    }
    if (s->State != Idle) {
        SecureZeroMemory(UI.peer, sizeof(UI.peer));
        for (unsigned i = 0; i < countof(s->Number) - 1 && s->Number[i]; ++i) {
            char c = s->Number[i];
            if ((c < '0' || c > '9') && (i || c != '+')) break;
            UI.peer[i] = (WCHAR)c;
        }
        if (s->State == Talking && old.State != Talking) {
            UI.answered = TRUE;
            UI.callStarted = GetTickCount();
            SetTimer(w, DurationTimer, 1000, NULL);
        }
        CallInfo();
    } else if (UI.inCall) {
        KillTimer(w, DurationTimer);
        Push(&Calls, UI.peer[0] ? UI.peer : L"발신자 정보 없음", UI.callKind,
             Radio.Error ? L"모뎀 연결 끊김" : UI.answered ? L"통화 종료" : L"연결되지 않음",
             UI.peer[0] != 0, !UI.answered, FALSE, 0);
        UI.inCall = FALSE;
        SecureZeroMemory(UI.peer, sizeof(UI.peer));
        UI.focus = 0;
    }
    if (Radio.CommandDone && Radio.CommandError)
        Report(w, L"통화 요청 실패", HRESULT_FROM_WIN32(Radio.CommandError));
    else if (s->Result && (Radio.CommandDone || old.Result != s->Result))
        Report(w, L"통화를 완료하지 못했습니다.", (HRESULT)s->Result);
    else if (old.Pending == Refresh && !s->Pending && !Radio.Error && !s->Result) {
        WCHAR stats[120];
        StringCchPrintfW(stats, countof(stats), L"%ls\n문자 수신 신호 %lu건", UI.network, (ULONG)s->SmsEvents);
        Notice(w, stats);
    }
    Relayout(w);
}

static void Subscribe(HWND w)
{
    if (UI.subscribed || UI.closing) return;
    HRESULT hr = FAILED(ComResult) ? ComResult : SmsStart(w, SMS_LINE);
    UI.subscribed = SUCCEEDED(hr);
    if (!UI.subscribed) Report(w, L"문자 연결 실패. ‘불러오기’로 다시 연결하세요.", hr);
}

static void OnText(HWND w, LPARAM value, BOOL incoming)
{
    const SMS_DISPLAY *msg = SmsDisplay(value);
    if (!msg) return;
    if (msg->body) {
        Push(&Texts, msg->peer, msg->draft ? L"임시 저장" : msg->sent ? L"보낸 문자" : L"받은 문자",
             msg->body, !msg->alpha, incoming, msg->sent, msg->index);
        if (incoming) {
            UI.unread = PageNow() != Messages;
            if (!UI.inCall) Alert(w);
        }
    } else {
        if (msg->completed && UI.sending) {
            UI.sending = FALSE;
            if (SUCCEEDED(msg->result)) {
                Push(&Texts, UI.recipient, L"보낸 문자", UI.draft, TRUE, FALSE, TRUE, 0);
                if (!UI.inCall && UI.page == Compose) Navigate(w, Messages);
            } else if (!GetWindowTextLengthW(UI.body)) {
                SetWindowTextW(UI.body, UI.draft);
                SetWindowTextW(UI.number, UI.recipient);
            }
            SecureZeroMemory(UI.recipient, sizeof(UI.recipient));
            SecureZeroMemory(UI.draft, sizeof(UI.draft));
        }
        Notice(w, msg->line);
    }
    Relayout(w);
}

static void Submit(HWND w)
{
    if (PhoneSubmit(&UI.request)) Radio.Busy = TRUE;
    else Notice(w, L"통화 상태가 바뀌었습니다. 다시 확인하세요.");
    CancelSheet(w);
}

static void CloseApp(HWND w)
{
    UI.closing = TRUE;
    SmsStop();
    PhoneStop();
    Clear(&Texts);
    Clear(&Calls);
    DestroyWindow(w);
    PostQuitMessage(0);
}

static void Accepted(HWND w)
{
    if (UI.confirm == Leave) CloseApp(w);
    else if (UI.confirm == Erase) {
        Clear(List());
        CancelSheet(w);
    } else if (UI.confirm == Send) {
        UI.sending = TRUE;
        CancelSheet(w);
        HRESULT hr = SmsSend(UI.recipient, UI.draft);
        if (FAILED(hr)) {
            UI.sending = FALSE;
            SecureZeroMemory(UI.recipient, sizeof(UI.recipient));
            SecureZeroMemory(UI.draft, sizeof(UI.draft));
            if (hr == E_INVALIDARG) Notice(w, L"전화번호와 내용을 확인하세요. 이모지는 지원하지 않습니다.");
            else Report(w, L"문자 전송을 시작하지 못했습니다.", hr);
        } else {
            SetWindowTextW(UI.body, L"");
            Notice(w, L"문자 전송 중");
        }
    } else if (UI.confirm && UI.confirm <= Refresh) Submit(w);
}

static void SendDraft(HWND w)
{
    if (UI.sending) { Notice(w, L"이전 문자 전송이 끝날 때까지 기다려 주세요."); return; }
    Subscribe(w);
    if (!UI.subscribed) return;
    WCHAR number[64], prompt[180];
    char normalized[32];
    GetWindowTextW(UI.number, number, (int)countof(number));
    GetWindowTextW(UI.body, UI.draft, (int)countof(UI.draft));
    if (!CallNumber(number, normalized) || !UI.draft[0]) {
        SecureZeroMemory(UI.draft, sizeof(UI.draft));
        Notice(w, L"전화번호와 문자 내용을 입력하세요.");
        return;
    }
    for (size_t i = 0; i < countof(normalized); ++i) UI.recipient[i] = (WCHAR)normalized[i];
    StringCchPrintfW(prompt, countof(prompt), L"%ls 번호로 문자를 보낼까요?\n\n긴 문자는 여러 건으로 나뉘며 건별 요금이 발생할 수 있습니다.", UI.recipient);
    Ask(w, Send, prompt, L"보내기");
}

static void CallAction(HWND w, unsigned action)
{
    WCHAR number[64], prompt[200];
    GetWindowTextW(UI.number, number, (int)countof(number));
    if (Radio.Busy) { Notice(w, L"이전 통화 요청을 처리하고 있습니다."); return; }
    if (!CallRequest(&Radio.Status, action, number, &UI.request)) {
        if (Radio.Error) Report(w, UI.network, HRESULT_FROM_WIN32(Radio.Error));
        else if (action == Dial && Radio.Status.Ims != MDM_PHONE_IMS_REGISTERED)
            Notice(w, L"IMS가 등록되어야 전화를 걸 수 있습니다. ‘상태 확인’을 눌러 보세요.");
        else if (action == Dial) Notice(w, L"전화번호를 확인하세요.");
        else Notice(w, L"현재 통화 상태에서 사용할 수 없습니다.");
        return;
    }
    if (action == Dial) {
        StringCchPrintfW(prompt, countof(prompt),
                        L"%ls 번호로 전화를 걸까요?\n\n통화료가 발생할 수 있습니다. 연결 후 이어폰이나 스피커를 선택하세요.", number);
        Ask(w, Dial, prompt, L"전화 걸기");
    } else if (action == Answer)
        Ask(w, Answer, L"전화를 받을까요?\n\n연결 후 이어폰이나 스피커를 선택하면 마이크가 켜집니다.", L"전화 받기");
    else Submit(w);
}

static void Modify(HWND w, WCHAR c)
{
    WCHAR number[64];
    int n = GetWindowTextW(UI.number, number, (int)countof(number));
    if (!c) {
        if (n) number[--n] = 0;
    } else if (c == '+' && n) return;
    else if (n < 63) {
        number[n] = c;
        number[n + 1] = 0;
    }
    SetWindowTextW(UI.number, number);
    Position(UI.number, NumberEdit, &UI.input);
    SendMessageW(UI.number, EM_SETSEL, (WPARAM)-1, -1);
    InvalidateRect(w, NULL, FALSE);
}

static void Activate(HWND w, int id)
{
    if (UI.closing || (UI.confirm && id != ConfirmYes && id != ConfirmNo)) return;
    UI.notice[0] = 0;
    InvalidateRect(w, NULL, FALSE);
    if (id >= Digit && id < Digit + 12) {
        Modify(w, L"123456789*0#"[id - Digit]);
        return;
    }
    if (id >= 300 && FindPart(&S, Rows)) {
        Journal *j = List();
        int i = j->top + id - 300;
        if (i >= j->count) return;
        Entry *e = &j->items[i];
        e->fresh = FALSE;
        if (UI.page == Recent && !e->canReply) { Notice(w, L"표시된 발신 번호가 없습니다."); return; }
        SetWindowTextW(UI.number, e->canReply ? e->name : L"");
        if (UI.page == Recent) Navigate(w, Keypad);
        else {
            UI.viewing = TRUE;
            UI.outgoing = e->sent;
            SetWindowTextW(UI.read, e->text);
            Navigate(w, Compose);
            if (!e->canReply) Notice(w, L"이 발신자에게 직접 답장할 수 없습니다.");
        }
        return;
    }
    switch (id) {
    case Return: Back(w); break;
    case BackToKeypad:
    case PhoneTab:
    case ToDial: Navigate(w, Keypad); break;
    case TextTab: Navigate(w, Messages); break;
    case History: Navigate(w, Recent); break;
    case NewText:
        if (!GetWindowTextLengthW(UI.body)) SetWindowTextW(UI.number, L"");
        /* fall through */
    case ToText:
        UI.viewing = FALSE;
        Navigate(w, Compose);
        SetFocus(GetWindowTextLengthW(UI.number) ? UI.body : UI.number);
        break;
    case ConfirmNo: CancelSheet(w); break;
    case ConfirmYes: Accepted(w); break;
    case DialButton: CallAction(w, Dial); break;
    case AnswerButton: CallAction(w, Answer); break;
    case EndButton: CallAction(w, Hangup); break;
    case CheckStatus: CallAction(w, Refresh); break;
    case UseWired: case UseSpeaker: case MuteMic: case UnmuteMic: case DisconnectAudio: {
        LINK_COMMAND command = id == UseWired ? LinkWired : id == UseSpeaker ? LinkSpeaker :
                               id == MuteMic ? LinkMute : id == UnmuteMic ? LinkUnmute : LinkStop;
        if (!PhoneVoice(command, Radio.Status.Sequence)) Notice(w, L"통화 상태를 다시 확인하세요.");
        break;
    }
    case Backspace: Modify(w, 0); break;
    case ClearView:
        if (List()->count) Ask(w, Erase, UI.page == Recent ? L"이 앱의 최근 통화 기록을 지울까요?" :
            L"화면의 문자 목록을 비울까요?\n\nSIM에 저장된 문자는 그대로 남습니다.", L"지우기");
        break;
    case Sync:
        Subscribe(w);
        if (UI.subscribed) {
            HRESULT hr = SmsRefresh();
            if (FAILED(hr)) Report(w, L"문자 조회 실패", hr);
            else Notice(w, L"모뎀에 저장된 문자를 요청했습니다.");
        }
        break;
    case SendText: SendDraft(w); break;
    }
}

static void Back(HWND w)
{
    if (UI.confirm) CancelSheet(w);
    else if (UI.inCall) ShowWindow(w, SW_MINIMIZE);
    else if (UI.page == Compose) Navigate(w, Messages);
    else if (UI.page != Keypad) Navigate(w, Keypad);
    else ShowWindow(w, SW_MINIMIZE);
}
static POINT Local(LPARAM p)
{
    return (POINT){ MulDiv(GET_X_LPARAM(p) - UI.offset, 96, (int)UI.dpi),
                    MulDiv(GET_Y_LPARAM(p) - UI.offY, 96, (int)UI.dpi) };
}
static int Target(POINT p)
{
    int id = Hit(&S, p.x, p.y);
    if (id == Rows) {
        const Part *r = FindPart(&S, Rows);
        int index = (p.y - r->y) / ROW;
        return index < r->h / ROW && List()->top + index < List()->count ? 300 + index : 0;
    }
    return id;
}
static void Scroll(HWND w, int top)
{
    const Part *r = FindPart(&S, Rows);
    if (!r) return;
    int last = List()->count - r->h / ROW;
    List()->top = max(0, min(top, last));
    InvalidateRect(w, NULL, FALSE);
}
static void NextFocus(HWND w, BOOL reverse)
{
    int ids[88], n = 0, current = -1;
    for (int i = 0; i < S.count; ++i) {
        Part *p = &S.items[i];
        if (p->id == Rows) {
            int left = List()->count - List()->top;
            for (int j = 0; j < min(left, p->h / ROW); ++j) ids[n++] = 300 + j;
        } else if (p->id) ids[n++] = p->id;
    }
    if (!n) return;
    HWND focus = GetFocus();
    int old = focus == w ? UI.focus : GetDlgCtrlID(focus);
    for (int i = 0; i < n; ++i) if (ids[i] == old) current = i;
    int id = ids[(current + (reverse ? (current < 0 ? 0 : -1) : 1) + n) % n];
    HWND edit = GetDlgItem(w, id);
    UI.focus = edit ? 0 : id;
    SetFocus(edit ? edit : w);
    InvalidateRect(w, NULL, FALSE);
}

static HWND Edit(HWND w, int id, DWORD flags)
{
    HWND edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_TABSTOP | flags, 0, 0, 0, 0, w,
                                (HMENU)(INT_PTR)id, GetModuleHandleW(NULL), NULL);
    return edit;
}
static void Cleanup(void)
{
    if (UI.input) DeleteObject(UI.input);
    if (UI.compose) DeleteObject(UI.compose);
    if (UI.bubble) DeleteObject(UI.bubble);
    DeleteObject(UI.black);
    DeleteObject(UI.tile);
    DeleteObject(UI.received);
    DeleteObject(UI.sent);
    SecureZeroMemory(&Radio, sizeof(Radio));
    SecureZeroMemory(&UI, sizeof(UI));
}

static INT_PTR CALLBACK Dialog(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    if (UI.closing) return FALSE;
    switch (msg) {
    case WM_INITDIALOG: {
        BOOL dark = TRUE;
        HINSTANCE app = GetModuleHandleW(NULL);
        SendMessageW(w, WM_SETICON, ICON_BIG, (LPARAM)LoadIconW(app, MAKEINTRESOURCEW(ICON_PHONE)));
        SendMessageW(w, WM_SETICON, ICON_SMALL,
                     (LPARAM)LoadImageW(app, MAKEINTRESOURCEW(ICON_PHONE), IMAGE_ICON,
                                        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
        DwmSetWindowAttribute(w, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
        SetWindowLongPtrW(w, GWL_STYLE, GetWindowLongPtrW(w, GWL_STYLE) | WS_CLIPCHILDREN);
        UI.black = CreateSolidBrush(Color(Black));
        UI.tile = CreateSolidBrush(Color(Tile));
        UI.received = CreateSolidBrush(Color(0x174365));
        UI.sent = CreateSolidBrush(Color(Blue));
        UI.number = Edit(w, NumberEdit, ES_AUTOHSCROLL | ES_CENTER);
        UI.body = Edit(w, BodyEdit, ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN);
        UI.read = Edit(w, ReadText, ES_MULTILINE | ES_READONLY | WS_VSCROLL);
        if (!UI.number || !UI.body || !UI.read) { DestroyWindow(w); return TRUE; }
        SendMessageW(UI.number, EM_SETLIMITTEXT, 63, 0);
        SendMessageW(UI.body, EM_SETLIMITTEXT, 2048, 0);
        SendMessageW(UI.number, EM_SETCUEBANNER, TRUE, (LPARAM)L"전화번호");
        RECT desk;
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &desk, 0)) {
            int dpi = (int)GetDpiForWindow(w);
            int width = min(desk.right - desk.left, MulDiv(414, dpi, 96));
            int height = min(desk.bottom - desk.top, MulDiv(756, dpi, 96));
            SetWindowPos(w, NULL, (desk.left + desk.right - width) / 2, (desk.top + desk.bottom - height) / 2,
                         width, height, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        StringCchCopyW(UI.network, countof(UI.network), L"모뎀 연결 대기 중");
        UI.started = TRUE;
        Relayout(w);
        if (!PhoneStart(w)) Notice(w, L"전화 상태를 확인할 수 없습니다.");
        Subscribe(w);
        SetFocus(w);
        return FALSE;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT: {
        HDC dc = (HDC)wp;
        HWND child = (HWND)lp;
        BOOL dark = child == UI.number && UI.page == Keypad;
        SetBkColor(dc, Color(child == UI.read ? (UI.outgoing ? Blue : 0x174365) : dark ? Black : Tile));
        SetTextColor(dc, Color(White));
        return (INT_PTR)(child == UI.read ? (UI.outgoing ? UI.sent : UI.received) : dark ? UI.black : UI.tile);
    }
    case WM_ERASEBKGND: return TRUE;
    case WM_SIZE: Relayout(w); return TRUE;
    case WM_GETMINMAXINFO: {
        MINMAXINFO *size = (MINMAXINFO *)lp;
        size->ptMinTrackSize = (POINT){335, 580};
        return TRUE;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(w, &ps);
        if (UI.started) Paint(w, dc);
        EndPaint(w, &ps);
        return TRUE;
    }
    case PHONE_UPDATE: UpdateCall(w); return TRUE;
    case SMS_LINE: OnText(w, lp, wp == 1); return TRUE;
    case WM_TIMER:
        if (wp == NoticeTimer) { UI.notice[0] = 0; KillTimer(w, wp); }
        if (wp == LongPress && GetCapture() == w && !UI.confirm && !UI.inCall) {
            KillTimer(w, wp);
            if (UI.pressed == Digit + 10) Modify(w, L'+');
            else if (UI.pressed == Backspace) SetWindowTextW(UI.number, L"");
            UI.pressed = 0;
        }
        if (wp == DurationTimer && Radio.Status.State == Talking) CallInfo();
        InvalidateRect(w, NULL, FALSE);
        return TRUE;
    case WM_LBUTTONDOWN:
        UI.down = Local(lp);
        UI.scrollStart = List()->top;
        UI.focus = 0;
        SetFocus(w);
        if (UI.notice[0] && UI.down.y >= S.h - 66 && !UI.inCall) {
            UI.notice[0] = 0;
            InvalidateRect(w, NULL, FALSE);
            return TRUE;
        }
        UI.notice[0] = 0;
        UI.pressed = Target(UI.down);
        SetCapture(w);
        if (UI.pressed == Backspace || UI.pressed == Digit + 10) SetTimer(w, LongPress, 640, NULL);
        InvalidateRect(w, NULL, FALSE);
        return TRUE;
    case WM_MOUSEMOVE:
        if (GetCapture() == w) {
            POINT p = Local(lp);
            if (labs(p.x - UI.down.x) > 14 || labs(p.y - UI.down.y) > 14) {
                UI.pressed = 0;
                KillTimer(w, LongPress);
                if (Hit(&S, UI.down.x, UI.down.y) == Rows)
                    Scroll(w, UI.scrollStart + (UI.down.y - p.y) / (ROW / 2));
                InvalidateRect(w, NULL, FALSE);
            }
        }
        return TRUE;
    case WM_LBUTTONUP:
        if (GetCapture() == w) {
            POINT p = Local(lp);
            int id = UI.pressed;
            ReleaseCapture();
            if (!UI.confirm && !UI.inCall && labs(p.x - UI.down.x) > 70 &&
                labs(p.x - UI.down.x) > 2 * labs(p.y - UI.down.y)) {
                if (p.x < UI.down.x && UI.page == Keypad) Navigate(w, Messages);
                if (p.x > UI.down.x && UI.page != Keypad) Back(w);
            } else if (id && id == Target(p)) Activate(w, id);
        }
        return TRUE;
    case WM_CAPTURECHANGED:
        KillTimer(w, LongPress);
        UI.pressed = 0;
        InvalidateRect(w, NULL, FALSE);
        return TRUE;
    case WM_MOUSEWHEEL:
        Scroll(w, List()->top - GET_WHEEL_DELTA_WPARAM(wp) / WHEEL_DELTA);
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(wp) == IDCANCEL) { Back(w); return TRUE; }
        break;
    case WM_CLOSE:
        if (UI.confirm) CancelSheet(w);
        else if (UI.inCall || UI.sending || Radio.Busy || Radio.Status.Pending)
            Ask(w, Leave, L"앱을 닫아도 통화는 끊어지지 않습니다. 진행 중인 문자 전송은 일부만 완료될 수 있습니다.", L"앱 닫기");
        else CloseApp(w);
        return TRUE;
    }
    return FALSE;
}

static BOOL KeyInput(HWND w, MSG *msg)
{
    if (msg->message != WM_KEYDOWN || UI.closing) return FALSE;
    WPARAM key = msg->wParam;
    if (key == VK_TAB) { NextFocus(w, GetKeyState(VK_SHIFT) < 0); return TRUE; }
    if (key == VK_ESCAPE) { Back(w); return TRUE; }
    if (GetFocus() != w) return FALSE;
    if (key == VK_RETURN || key == VK_SPACE) { if (UI.focus) Activate(w, UI.focus); return TRUE; }
    if (UI.confirm || UI.inCall) return FALSE;
    if (key == VK_LEFT && UI.page != Keypad) Back(w);
    else if (key == VK_RIGHT && UI.page == Keypad) Navigate(w, Messages);
    else if (key == VK_UP || key == VK_DOWN) Scroll(w, List()->top + (key == VK_UP ? -1 : 1));
    else if (UI.page == Keypad && key == VK_BACK) Modify(w, 0);
    else if (UI.page == Keypad && key >= '0' && key <= '9')
        Modify(w, (WCHAR)(GetKeyState(VK_SHIFT) < 0 && key == '3' ? '#' :
                          GetKeyState(VK_SHIFT) < 0 && key == '8' ? '*' : key));
    else if (UI.page == Keypad && key >= VK_NUMPAD0 && key <= VK_NUMPAD9)
        Modify(w, (WCHAR)(key - VK_NUMPAD0 + '0'));
    else if (UI.page == Keypad && (key == VK_ADD || key == VK_OEM_PLUS)) Modify(w, L'+');
    else return FALSE;
    return TRUE;
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE previous, PWSTR cmd, int show)
{
    (void)previous;
    if (*cmd) return ERROR_INVALID_PARAMETER;
    ComResult = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    HWND w = CreateDialogParamW(instance, MAKEINTRESOURCEW(DLG_PHONE), NULL, Dialog, 0);
    if (w) {
        ShowWindow(w, show);
        MSG msg;
        while (GetMessageW(&msg, NULL, 0, 0) > 0) {
            if (KeyInput(w, &msg)) continue;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    Cleanup();
    if (SUCCEEDED(ComResult)) CoUninitialize();
    return w ? 0 : 1;
}
