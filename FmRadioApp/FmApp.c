// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * FM radio app window. Standard controls sized for touch, owner-drawn
 * frequency display, indicators and station list; per-monitor DPI aware.
 */
#include "FmApp.h"

void __cdecl __security_init_cookie(void);

#define FM_TIMER_TICK 1
#define FM_TIMER_ENDPOINTS 2
#define FM_TIMER_AUDIO_RETRY 3
#define FM_TIMER_SAVE 4
#define FM_TIMER_OPEN_RETRY 5
#define FM_TIMER_AUDIO_HOLD 6
#define FM_TIMER_RESULT_WATCH 7
#define FM_TICK_MS 1000u
#define FM_ENDPOINTS_DEBOUNCE_MS 300u
#define FM_SAVE_DELAY_MS 1000u
#define FM_OPEN_RETRY_MS 5000u
#define FM_SAVE_RETRY_MS 10000u
/* Reopens after the device failed while its interface stayed. */
#define FM_GONE_REOPENS 3u
/* How long a POWER request waits for a stream thread FmAudioStop gave up on. */
#define FM_AUDIO_HOLD_MS 5000u
/* A result later than its deadline plus FmDevice's cancel grace and this
 * margin was lost: the device session is restarted. */
#define FM_RESULT_MARGIN_MS 8000u
#define FM_AUDIO_BACKOFF_MIN_MS 500u
#define FM_AUDIO_BACKOFF_MAX_MS 8000u
#define FM_AUDIO_STABLE_MS 10000u
#define FM_TEXT_MAX 512

HINSTANCE FmInstance;

static struct {
    HWND Window;
    HWND Status, Frequency, Indicators, Ps, Rt;
    HWND SeekDown, StepDown, Power, StepUp, SeekUp;
    HWND Favorite, Entry, Scan, More;
    HWND Mute, Mono, VolumeLabel, Volume;
    HWND OutputLabel, Output;
    HWND ListLabel, FavoritesOnly, List, ListEmpty;
    HACCEL Accelerators;

    FmCore Core;
    FmSettings Settings;
    FmStationList Stations;
    WCHAR SettingsPath[MAX_PATH];
    BOOL SettingsDirty;

    FmDevice *Device;
    UINT Session;
    HDEVNOTIFY InterfaceNotify;
    HDEVNOTIFY HandleNotify;
    HDEVNOTIFY RemovingNotify; /* kept from a query-remove until the removal ends */
    BOOL OpenBusy;
    UINT GoneReopens;
    FmCommand HeldCommand; /* a POWER request waiting for a stream thread to end */
    BOOL HeldCommandValid;
    UINT Note; /* a short confirmation, until the next command */

    FmEndpointInfo Endpoints[FM_ENDPOINTS_MAX];
    UINT EndpointCount;
    int FmEndpoint;
    int FmEndpointStatus;
    WCHAR DefaultRenderId[FM_ENDPOINT_ID_CHARS];
    BOOL OutputMissing;

    FmAudio *Audio;
    UINT AudioSession;
    WCHAR AudioCaptureId[FM_ENDPOINT_ID_CHARS];
    WCHAR AudioRenderId[FM_ENDPOINT_ID_CHARS];
    DWORD AudioStartedAt;
    DWORD AudioBackoffMs;
    BOOL AudioWaitRetry;
    UINT AudioHolds; /* stream threads still running after FmAudioStop */
    UINT ShellAudioMessage;

    UINT Dpi;
    HFONT Font, BigFont, BoldFont, SmallFont;
    int ItemHeight;
    BOOL Exiting;
} G;

/* ---------------- small helpers ---------------- */

int FmLoadString(UINT id, WCHAR *buffer, int capacity)
{
    int n = LoadStringW(FmInstance, id, buffer, capacity);
    if (n <= 0)
        buffer[0] = 0;
    return n > 0 ? n : 0;
}

BOOL FmMakeDirectory(const WCHAR *path)
{
    return CreateDirectoryW(path, NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
}

static int Dip(int value)
{
    return MulDiv(value, (int)G.Dpi, 96);
}

static void SetTextIfChanged(HWND w, const WCHAR *text)
{
    WCHAR old[FM_TEXT_MAX];
    GetWindowTextW(w, old, FM_TEXT_MAX);
    if (!FmStrEq(old, text))
        SetWindowTextW(w, text);
}

static void SetTextId(HWND w, UINT id)
{
    WCHAR text[FM_TEXT_MAX];
    FmLoadString(id, text, FM_TEXT_MAX);
    SetTextIfChanged(w, text);
}

static void MarkDirty(void)
{
    G.SettingsDirty = TRUE;
    SetTimer(G.Window, FM_TIMER_SAVE, FM_SAVE_DELAY_MS, NULL);
}

/* ---------------- settings file ---------------- */

static void LoadSettings(void)
{
    PWSTR folder = NULL;
    HANDLE f;
    LARGE_INTEGER size;
    char *data;
    DWORD read = 0;

    FmSettingsDefault(&G.Settings);
    FmZero(&G.Stations, sizeof G.Stations);
    G.SettingsPath[0] = 0;
    if (FAILED(SHGetKnownFolderPath(&FmFOLDERID_RoamingAppData, KF_FLAG_CREATE, NULL, &folder)))
        return;
    if (FmStrLen(folder) + 32 < MAX_PATH) {
        FmStrCopy(G.SettingsPath, MAX_PATH, folder);
        lstrcatW(G.SettingsPath, L"\\" FM_APP_DIR);
        FmMakeDirectory(G.SettingsPath);
        lstrcatW(G.SettingsPath, L"\\settings.txt");
    }
    CoTaskMemFree(folder);
    if (!G.SettingsPath[0])
        return;
    f = CreateFileW(G.SettingsPath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return;
    if (GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart <= FM_SETTINGS_MAX_BYTES) {
        data = (char *)HeapAlloc(GetProcessHeap(), 0, (SIZE_T)size.QuadPart);
        if (data) {
            if (ReadFile(f, data, (DWORD)size.QuadPart, &read, NULL) && read == (DWORD)size.QuadPart)
                FmSettingsLoad(data, read, &G.Settings, &G.Stations);
            HeapFree(GetProcessHeap(), 0, data);
        }
    }
    CloseHandle(f);
}

static void SaveSettings(void)
{
    WCHAR temp[MAX_PATH + 8];
    char *data;
    size_t n;
    HANDLE f;
    DWORD written = 0;
    BOOL ok = FALSE;

    KillTimer(G.Window, FM_TIMER_SAVE);
    if (!G.SettingsDirty || !G.SettingsPath[0])
        return;
    G.SettingsDirty = FALSE;
    data = (char *)HeapAlloc(GetProcessHeap(), 0, FM_SETTINGS_MAX_BYTES);
    if (!data) {
        G.SettingsDirty = TRUE;
        SetTimer(G.Window, FM_TIMER_SAVE, FM_SAVE_RETRY_MS, NULL);
        return;
    }
    n = FmSettingsSave(data, FM_SETTINGS_MAX_BYTES, &G.Settings, &G.Stations);
    if (n) {
        /* Written next to the file and moved over it, so a crash or power
         * loss leaves the old or the new file, never half of one. */
        FmStrCopy(temp, MAX_PATH + 8, G.SettingsPath);
        lstrcatW(temp, L".new");
        f = CreateFileW(temp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f != INVALID_HANDLE_VALUE) {
            ok = WriteFile(f, data, (DWORD)n, &written, NULL) && written == (DWORD)n && FlushFileBuffers(f);
            CloseHandle(f);
            if (ok)
                ok = MoveFileExW(temp, G.SettingsPath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
            if (!ok)
                DeleteFileW(temp);
        }
        if (!ok) {
            /* Kept for a later attempt (full disk, file in use). */
            G.SettingsDirty = TRUE;
            SetTimer(G.Window, FM_TIMER_SAVE, FM_SAVE_RETRY_MS, NULL);
        }
    }
    HeapFree(GetProcessHeap(), 0, data);
}

/* ---------------- fonts and layout ---------------- */

static void DeleteFonts(void)
{
    HFONT *fonts[] = {&G.Font, &G.BigFont, &G.BoldFont, &G.SmallFont};
    UINT i;
    for (i = 0; i < 4; i++) {
        if (*fonts[i])
            DeleteObject(*fonts[i]);
        *fonts[i] = NULL;
    }
}

static BOOL CALLBACK SetChildFont(HWND child, LPARAM font)
{
    SendMessageW(child, WM_SETFONT, (WPARAM)font, FALSE);
    return TRUE;
}

static void CreateFonts(void)
{
    NONCLIENTMETRICSW m;
    LOGFONTW lf;
    DeleteFonts();
    FmZero(&m, sizeof m);
    m.cbSize = sizeof m;
    if (!SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof m, &m, 0, G.Dpi)) {
        FmZero(&m.lfMessageFont, sizeof m.lfMessageFont);
        m.lfMessageFont.lfHeight = -Dip(12);
        m.lfMessageFont.lfWeight = FW_NORMAL;
        m.lfMessageFont.lfCharSet = DEFAULT_CHARSET;
        lstrcpynW(m.lfMessageFont.lfFaceName, L"Segoe UI", LF_FACESIZE);
    }
    lf = m.lfMessageFont;
    /* A size up from the system message font, for fingers. */
    lf.lfHeight = lf.lfHeight * 5 / 4;
    G.Font = CreateFontIndirectW(&lf);
    lf.lfWeight = FW_SEMIBOLD;
    G.BoldFont = CreateFontIndirectW(&lf);
    lf = m.lfMessageFont;
    G.SmallFont = CreateFontIndirectW(&lf);
    lf.lfHeight = -Dip(64);
    lf.lfWeight = FW_LIGHT;
    G.BigFont = CreateFontIndirectW(&lf);
    EnumChildWindows(G.Window, SetChildFont, (LPARAM)G.Font);
    SendMessageW(G.Ps, WM_SETFONT, (WPARAM)G.BoldFont, FALSE);
    G.ItemHeight = Dip(48);
    SendMessageW(G.List, LB_SETITEMHEIGHT, 0, G.ItemHeight);
    SendMessageW(G.Output, CB_SETITEMHEIGHT, (WPARAM)-1, Dip(36));
    SendMessageW(G.Output, CB_SETITEMHEIGHT, 0, Dip(36));
}

static void Place(HWND w, int x, int y, int cx, int cy)
{
    SetWindowPos(w, NULL, x, y, cx > 0 ? cx : 0, cy > 0 ? cy : 0, SWP_NOZORDER | SWP_NOACTIVATE);
}

static void PlaceRow(HWND *row, UINT n, int x, int y, int width, int height)
{
    int gap = Dip(8), cell = (width - gap * (int)(n - 1)) / (int)n;
    UINT i;
    for (i = 0; i < n; i++)
        Place(row[i], x + (int)i * (cell + gap), y, cell, height);
}

/* Controls column: returns the y below the last row. */
static int LayoutControls(int x, int y, int width)
{
    HWND row1[] = {G.SeekDown, G.StepDown, G.Power, G.StepUp, G.SeekUp};
    HWND row2[] = {G.Favorite, G.Entry, G.Scan, G.More};
    int gap = Dip(8), button = Dip(56), half;
    Place(G.Status, x, y, width, Dip(48));
    y += Dip(48) + gap;
    Place(G.Frequency, x, y, width, Dip(96));
    y += Dip(96);
    Place(G.Indicators, x, y, width, Dip(32));
    y += Dip(32) + gap;
    Place(G.Ps, x, y, width, Dip(28));
    y += Dip(28);
    Place(G.Rt, x, y, width, Dip(48));
    y += Dip(48) + gap;
    PlaceRow(row1, 5, x, y, width, button);
    y += button + gap;
    PlaceRow(row2, 4, x, y, width, button);
    y += button + gap;
    half = (width - gap) / 2;
    Place(G.Mute, x, y, (half - gap) / 2, button);
    Place(G.Mono, x + (half - gap) / 2 + gap, y, (half - gap) / 2, button);
    Place(G.VolumeLabel, x + half + gap, y, Dip(56), button);
    Place(G.Volume, x + half + gap + Dip(56), y, width - half - gap - Dip(56), button);
    y += button + gap;
    Place(G.OutputLabel, x, y + Dip(8), Dip(56), Dip(32));
    Place(G.Output, x + Dip(56), y + Dip(4), width - Dip(56), Dip(300));
    y += button + gap;
    return y;
}

static void LayoutList(int x, int y, int width, int height)
{
    int header = Dip(48), button = Dip(140);
    if (button > width / 2)
        button = width / 2;
    Place(G.ListLabel, x, y + Dip(12), width - button, Dip(28));
    Place(G.FavoritesOnly, x + width - button, y, button, header - Dip(8));
    y += header;
    height -= header;
    if (height < Dip(96))
        height = Dip(96);
    Place(G.List, x, y, width, height);
    Place(G.ListEmpty, x + Dip(8), y + Dip(16), width - Dip(16), Dip(56));
}

static void Layout(void)
{
    RECT rc;
    int w, h, m = Dip(12);
    GetClientRect(G.Window, &rc);
    w = rc.right - rc.left;
    h = rc.bottom - rc.top;
    if (w > h + h / 8 && w >= Dip(720)) {
        /* Landscape: controls left, stations right. */
        int left = w * 11 / 20;
        LayoutControls(m, m, left - 2 * m);
        LayoutList(left, m, w - left - m, h - 2 * m);
    } else {
        int y = LayoutControls(m, m, w - 2 * m);
        LayoutList(m, y, w - 2 * m, h - y - m);
    }
    InvalidateRect(G.Window, NULL, TRUE);
}

/* ---------------- station list ---------------- */

static void RebuildList(void)
{
    UINT i;
    int select = -1;
    SendMessageW(G.List, WM_SETREDRAW, FALSE, 0);
    SendMessageW(G.List, LB_RESETCONTENT, 0, 0);
    for (i = 0; i < G.Stations.Count; i++) {
        const FmStation *s = &G.Stations.Items[i];
        LRESULT index;
        if (G.Settings.FavoritesOnly && !(s->Flags & FM_STATION_FAVORITE))
            continue;
        index = SendMessageW(G.List, LB_ADDSTRING, 0, (LPARAM)s->FrequencyKHz);
        if (index >= 0 && s->FrequencyKHz == G.Core.FrequencyKHz)
            select = (int)index;
    }
    SendMessageW(G.List, LB_SETCURSEL, (WPARAM)select, 0);
    SendMessageW(G.List, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(G.List, NULL, TRUE);
    ShowWindow(G.ListEmpty, SendMessageW(G.List, LB_GETCOUNT, 0, 0) > 0 ? SW_HIDE : SW_SHOW);
}

static void SelectCurrentStation(void)
{
    LRESULT n = SendMessageW(G.List, LB_GETCOUNT, 0, 0), i;
    for (i = 0; i < n; i++) {
        if ((uint32_t)SendMessageW(G.List, LB_GETITEMDATA, (WPARAM)i, 0) == G.Core.FrequencyKHz) {
            if (SendMessageW(G.List, LB_GETCURSEL, 0, 0) != i)
                SendMessageW(G.List, LB_SETCURSEL, (WPARAM)i, 0);
            return;
        }
    }
    SendMessageW(G.List, LB_SETCURSEL, (WPARAM)-1, 0);
}

static void StationText(const FmStation *s, WCHAR *text, size_t cap)
{
    WCHAR mhz[16];
    const FmChar *label = FmStationLabel(s);
    FmFormatMHz(mhz, 16, s->FrequencyKHz);
    FmStrCopy(text, cap, (s->Flags & FM_STATION_FAVORITE) ? L"\x2605  " : L"\x2606  ");
    lstrcatW(text, mhz);
    if (label[0]) {
        lstrcatW(text, L"    ");
        lstrcatW(text, label);
    }
}

static void DrawStation(const DRAWITEMSTRUCT *d)
{
    WCHAR text[FM_TEXT_MAX];
    RECT r = d->rcItem;
    uint32_t kHz = (uint32_t)d->itemData;
    int index = FmStationsFind(&G.Stations, kHz);
    BOOL selected = (d->itemState & ODS_SELECTED) != 0;
    if (d->itemID == (UINT)-1 || index < 0) {
        FillRect(d->hDC, &r, GetSysColorBrush(COLOR_WINDOW));
        return;
    }
    FillRect(d->hDC, &r, GetSysColorBrush(selected ? COLOR_HIGHLIGHT : COLOR_WINDOW));
    SetBkMode(d->hDC, TRANSPARENT);
    SetTextColor(d->hDC, GetSysColor(selected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT));
    SelectObject(d->hDC, kHz == G.Core.FrequencyKHz ? G.BoldFont : G.Font);
    StationText(&G.Stations.Items[index], text, FM_TEXT_MAX);
    r.left += Dip(12);
    r.right -= Dip(8);
    DrawTextW(d->hDC, text, -1, &r, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    if (d->itemState & ODS_FOCUS)
        DrawFocusRect(d->hDC, &d->rcItem);
}

/* ---------------- owner-drawn display ---------------- */

static BOOL ReceiverOn(void)
{
    return G.Core.Powered && G.Core.WantOn;
}

static void DrawFrequency(const DRAWITEMSTRUCT *d)
{
    WCHAR mhz[16], unit[16];
    RECT r = d->rcItem;
    SIZE big, unitSize;
    int x, y, n;
    FillRect(d->hDC, &r, GetSysColorBrush(COLOR_WINDOW));
    SetBkMode(d->hDC, TRANSPARENT);
    SetTextColor(d->hDC, GetSysColor(ReceiverOn() ? COLOR_WINDOWTEXT : COLOR_GRAYTEXT));
    n = (int)FmFormatMHz(mhz, 16, G.Core.FrequencyKHz);
    FmLoadString(IDS_MHZ, unit, 16);
    SelectObject(d->hDC, G.BigFont);
    GetTextExtentPoint32W(d->hDC, mhz, n, &big);
    SelectObject(d->hDC, G.Font);
    GetTextExtentPoint32W(d->hDC, unit, lstrlenW(unit), &unitSize);
    x = r.left + (r.right - r.left - big.cx - Dip(8) - unitSize.cx) / 2;
    y = r.top + (r.bottom - r.top - big.cy) / 2;
    SelectObject(d->hDC, G.BigFont);
    TextOutW(d->hDC, x, y, mhz, n);
    SelectObject(d->hDC, G.Font);
    TextOutW(d->hDC, x + big.cx + Dip(8), y + big.cy - unitSize.cy - Dip(10), unit, lstrlenW(unit));
}

static void DrawIndicators(const DRAWITEMSTRUCT *d)
{
    WCHAR text[64];
    RECT r = d->rcItem, bar;
    BOOL on = ReceiverOn() && G.Core.HaveStatus;
    uint32_t bars = on ? FmSignalBars(G.Core.Status.RssiDbm) : 0, i;
    int x = r.left + (r.right - r.left) / 2 - Dip(120), unitW = Dip(6), gap = Dip(3), h = r.bottom - r.top - Dip(8);
    HBRUSH full = GetSysColorBrush(COLOR_WINDOWTEXT), empty = GetSysColorBrush(COLOR_3DSHADOW);
    FillRect(d->hDC, &r, GetSysColorBrush(COLOR_WINDOW));
    for (i = 0; i < 4; i++) {
        int bh = h * (int)(i + 1) / 4;
        bar.left = x + (int)i * (unitW + gap);
        bar.right = bar.left + unitW;
        bar.bottom = r.bottom - Dip(4);
        bar.top = bar.bottom - bh;
        FillRect(d->hDC, &bar, i < bars ? full : empty);
    }
    x += 4 * (unitW + gap) + Dip(16);
    SetBkMode(d->hDC, TRANSPARENT);
    SelectObject(d->hDC, G.Font);
    if (on) {
        SetTextColor(d->hDC, GetSysColor(COLOR_WINDOWTEXT));
        FmLoadString(G.Core.Status.Stereo ? IDS_STEREO : IDS_MONO_INDICATOR, text, 64);
        TextOutW(d->hDC, x, r.top + Dip(4), text, lstrlenW(text));
        x += Dip(96);
        SetTextColor(d->hDC, GetSysColor(G.Core.Status.RdsSync ? COLOR_WINDOWTEXT : COLOR_GRAYTEXT));
        FmLoadString(IDS_RDS, text, 64);
        TextOutW(d->hDC, x, r.top + Dip(4), text, lstrlenW(text));
    }
}

/* ---------------- state to controls ---------------- */

static void UpdateStatus(void)
{
    WCHAR text[FM_TEXT_MAX], extra[256], arg[16];
    UINT shell = G.ShellAudioMessage ? G.ShellAudioMessage : G.Note;
    text[0] = 0;
    if (G.Core.Message != FM_MSG_NONE) {
        WCHAR format[256];
        FmLoadString(IDS_CORE_BASE + G.Core.Message, format, 256);
        FmFormatUInt(arg, 16, G.Core.MessageArg);
        wsprintfW(text, format, arg);
    }
    if (shell) {
        FmLoadString(shell, extra, 256);
        if (text[0])
            lstrcatW(text, L"\r\n");
        lstrcatW(text, extra);
    }
    SetTextIfChanged(G.Status, text);
}

static void UpdateControls(void)
{
    WCHAR mhz[16];
    BOOL busy = FmCoreBusy(&G.Core), favorite = FmStationsIsFavorite(&G.Stations, G.Core.FrequencyKHz);
    SetTextId(G.Power, (G.Core.WantOn || G.Core.AutoOffAntenna) ? IDS_POWER_OFF : IDS_POWER_ON);
    SetTextId(G.Scan, busy ? IDS_SCAN_CANCEL : IDS_SCAN);
    SetTextId(G.Favorite, favorite ? IDS_FAVORITE_REMOVE : IDS_FAVORITE_ADD);
    SendMessageW(G.Mute, BM_SETCHECK, G.Core.Mute ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(G.Mono, BM_SETCHECK, G.Core.Mono ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(G.FavoritesOnly, BM_SETCHECK, G.Settings.FavoritesOnly ? BST_CHECKED : BST_UNCHECKED, 0);
    EnableWindow(G.Mono, !G.Core.HaveInfo || (G.Core.Info.Capabilities & MTK_FM_CAP_STEREO));
    EnableWindow(G.SeekDown, !G.Core.HaveInfo || (G.Core.Info.Capabilities & MTK_FM_CAP_SEEK));
    EnableWindow(G.SeekUp, !G.Core.HaveInfo || (G.Core.Info.Capabilities & MTK_FM_CAP_SEEK));
    EnableWindow(G.Scan, !G.Core.HaveInfo || (G.Core.Info.Capabilities & MTK_FM_CAP_SCAN));
    /* Screen readers read the display's window text. */
    FmFormatMHz(mhz, 16, G.Core.FrequencyKHz);
    lstrcatW(mhz, L" MHz");
    SetTextIfChanged(G.Frequency, mhz);
    SetTextIfChanged(G.Ps, ReceiverOn() ? G.Core.Ps : L"");
    SetTextIfChanged(G.Rt, ReceiverOn() ? G.Core.Rt : L"");
    InvalidateRect(G.Frequency, NULL, FALSE);
    InvalidateRect(G.Indicators, NULL, FALSE);
    UpdateStatus();
}

static void ApplyChanges(uint32_t changes)
{
    if (changes & FM_CHANGED_SCAN) {
        FmStationsApplyScan(&G.Stations, &G.Core.Band, G.Core.ScanFound, G.Core.ScanCount);
        MarkDirty();
        RebuildList();
    }
    if ((changes & FM_CHANGED_RDS) && G.Core.Ps[0] && FmStationsSetPs(&G.Stations, G.Core.FrequencyKHz, G.Core.Ps)) {
        MarkDirty();
        InvalidateRect(G.List, NULL, FALSE);
    }
    if (changes & FM_CHANGED_FREQUENCY) {
        if (G.Settings.FrequencyKHz != G.Core.FrequencyKHz || G.Settings.SpacingKHz != G.Core.SpacingKHz) {
            G.Settings.FrequencyKHz = G.Core.FrequencyKHz;
            G.Settings.SpacingKHz = G.Core.SpacingKHz;
            MarkDirty();
        }
        SelectCurrentStation();
        InvalidateRect(G.List, NULL, FALSE);
    }
    if (changes)
        UpdateControls();
}

/* ---------------- audio ---------------- */

static int FindEndpoint(const WCHAR *id, uint32_t flow)
{
    UINT i;
    for (i = 0; i < G.EndpointCount; i++)
        if (G.Endpoints[i].Flow == flow && FmStrEqNoCase(G.Endpoints[i].Id, id))
            return (int)i;
    return -1;
}

static void StopAudio(void)
{
    if (!G.Audio)
        return;
    if (!FmAudioStop(G.Audio)) {
        G.AudioHolds++;
        SetTimer(G.Window, FM_TIMER_AUDIO_HOLD, FM_AUDIO_HOLD_MS, NULL);
    }
    G.Audio = NULL;
    G.AudioSession++;
}

/* Starts or stops the FM audio stream to match the receiver: capture runs
 * only while the receiver is on and no POWER request is outstanding. */
static void UpdateAudio(void)
{
    BOOL want = FmCoreAudioShouldRun(&G.Core);
    const WCHAR *capture = NULL, *render = NULL;
    int out = -1;

    G.ShellAudioMessage = 0;
    G.OutputMissing = FALSE;
    if (G.FmEndpoint >= 0)
        capture = G.Endpoints[G.FmEndpoint].Id;
    if (G.Settings.OutputId[0]) {
        out = FindEndpoint(G.Settings.OutputId, FM_FLOW_RENDER);
        if (out >= 0 && G.Endpoints[out].State == FM_STATE_ACTIVE)
            render = G.Endpoints[out].Id;
        else
            G.OutputMissing = TRUE;
    }
    if (!render && G.DefaultRenderId[0])
        render = G.DefaultRenderId;

    if (want && !capture)
        G.ShellAudioMessage = G.FmEndpointStatus == FM_ENDPOINT_INACTIVE ? IDS_AUDIO_DISABLED : IDS_AUDIO_NO_ENDPOINT;
    else if (want && !render)
        G.ShellAudioMessage = IDS_AUDIO_NO_OUTPUT;
    else if (want && G.OutputMissing)
        G.ShellAudioMessage = IDS_OUTPUT_GONE;
    if (want && G.AudioWaitRetry && !G.ShellAudioMessage)
        G.ShellAudioMessage = IDS_AUDIO_FAILED;

    if (G.Audio && (!want || !capture || !render || !FmStrEqNoCase(capture, G.AudioCaptureId) ||
                    !FmStrEqNoCase(render, G.AudioRenderId)))
        StopAudio();
    if (want && capture && render && !G.Audio && !G.AudioWaitRetry) {
        G.AudioSession++;
        FmStrCopy(G.AudioCaptureId, FM_ENDPOINT_ID_CHARS, capture);
        FmStrCopy(G.AudioRenderId, FM_ENDPOINT_ID_CHARS, render);
        G.AudioStartedAt = GetTickCount();
        G.Audio = FmAudioStart(G.Window, G.AudioSession, capture, render, G.Settings.VolumePercent, G.Core.Mute);
    }
}

static void AudioFailed(void)
{
    StopAudio();
    if (GetTickCount() - G.AudioStartedAt > FM_AUDIO_STABLE_MS || !G.AudioBackoffMs)
        G.AudioBackoffMs = FM_AUDIO_BACKOFF_MIN_MS;
    else if (G.AudioBackoffMs < FM_AUDIO_BACKOFF_MAX_MS)
        G.AudioBackoffMs *= 2;
    G.AudioWaitRetry = TRUE;
    SetTimer(G.Window, FM_TIMER_AUDIO_RETRY, G.AudioBackoffMs, NULL);
}

static void RebuildOutputs(void)
{
    WCHAR text[FM_TEXT_MAX];
    UINT i;
    int select = 0;
    SendMessageW(G.Output, CB_RESETCONTENT, 0, 0);
    FmLoadString(IDS_OUTPUT_DEFAULT, text, FM_TEXT_MAX);
    SendMessageW(G.Output, CB_SETITEMDATA, (WPARAM)SendMessageW(G.Output, CB_ADDSTRING, 0, (LPARAM)text), (LPARAM)-1);
    for (i = 0; i < G.EndpointCount; i++) {
        const FmEndpointInfo *e = &G.Endpoints[i];
        LRESULT index;
        if (e->Flow != FM_FLOW_RENDER || e->State != FM_STATE_ACTIVE)
            continue;
        index = SendMessageW(G.Output, CB_ADDSTRING, 0, (LPARAM)(e->Name[0] ? e->Name : e->Id));
        if (index < 0)
            continue;
        SendMessageW(G.Output, CB_SETITEMDATA, (WPARAM)index, (LPARAM)i);
        if (G.Settings.OutputId[0] && FmStrEqNoCase(G.Settings.OutputId, e->Id))
            select = (int)index;
    }
    SendMessageW(G.Output, CB_SETCURSEL, (WPARAM)select, 0);
}

/* ---------------- controller pump ---------------- */

static void Submit(const FmCommand *c)
{
    FmDeviceSubmit(G.Device, c);
    SetTimer(G.Window, FM_TIMER_RESULT_WATCH, c->TimeoutMs + FM_RESULT_MARGIN_MS, NULL);
}

static void Pump(void)
{
    FmCommand c;
    if (G.Device && FmCoreTakeCancel(&G.Core))
        FmDeviceCancel(G.Device);
    if (G.Device && !G.HeldCommandValid && FmCoreNextCommand(&G.Core, &c)) {
        BOOL power = c.Type == FM_CMD_POWER_ON || c.Type == FM_CMD_POWER_OFF;
        if (power)
            UpdateAudio(); /* capture stops before any POWER request */
        if (power && G.AudioHolds) {
            G.HeldCommand = c;
            G.HeldCommandValid = TRUE;
        } else {
            Submit(&c);
        }
    }
    if (G.Device && G.HeldCommandValid && !G.AudioHolds) {
        G.HeldCommandValid = FALSE;
        Submit(&G.HeldCommand);
    }
    UpdateAudio();
    ApplyChanges(FmCoreTakeChanges(&G.Core) | FM_CHANGED_UI);
}

static void RefreshEndpoints(void)
{
    KillTimer(G.Window, FM_TIMER_ENDPOINTS);
    G.EndpointCount = FmAudioEnumerate(G.Endpoints, FM_ENDPOINTS_MAX);
    G.FmEndpoint = FmSelectFmEndpoint(G.Endpoints, G.EndpointCount, &G.FmEndpointStatus);
    FmAudioDefaultRenderId(G.DefaultRenderId, FM_ENDPOINT_ID_CHARS);
    FmCoreSetAntenna(&G.Core, FmHeadsetState(G.Endpoints, G.EndpointCount, G.FmEndpoint));
    RebuildOutputs();
    Pump();
}

/* ---------------- device ---------------- */

static void RegisterInterfaceNotification(void)
{
    DEV_BROADCAST_DEVICEINTERFACE_W f;
    FmZero(&f, sizeof f);
    f.dbcc_size = sizeof f;
    f.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    f.dbcc_classguid = GUID_DEVINTERFACE_MTK_FM_RADIO;
    G.InterfaceNotify = RegisterDeviceNotificationW(G.Window, &f, DEVICE_NOTIFY_WINDOW_HANDLE);
}

static void ForgetRemoving(void)
{
    if (G.RemovingNotify)
        UnregisterDeviceNotification(G.RemovingNotify);
    G.RemovingNotify = NULL;
}

/* keepNotify: on a query-remove the handle goes but its notification stays,
 * the only way to hear that the removal failed and reopen. */
static void CloseDevice(BOOL gone, BOOL keepNotify)
{
    if (!G.Device)
        return;
    StopAudio(); /* before the handle closes and powers the receiver down */
    KillTimer(G.Window, FM_TIMER_RESULT_WATCH);
    G.HeldCommandValid = FALSE;
    if (G.HandleNotify) {
        if (keepNotify) {
            ForgetRemoving();
            G.RemovingNotify = G.HandleNotify;
        } else {
            UnregisterDeviceNotification(G.HandleNotify);
        }
        G.HandleNotify = NULL;
    }
    FmDeviceClose(G.Device);
    G.Device = NULL;
    G.Session++;
    if (gone)
        FmCoreDeviceGone(&G.Core);
}

static void OpenDevice(void)
{
    DWORD error = 0;
    DEV_BROADCAST_HANDLE f;
    /* Never during a removal this app agreed to: the handle would hold it. */
    if (G.Device || G.Exiting || G.RemovingNotify)
        return;
    G.Session++;
    G.Device = FmDeviceOpen(G.Window, G.Session, &error);
    KillTimer(G.Window, FM_TIMER_OPEN_RETRY);
    G.OpenBusy = FALSE;
    if (!G.Device) {
        /* A second handle gets ERROR_SHARING_VIOLATION. The INF lets
         * interactive users read and write, so ERROR_ACCESS_DENIED means
         * a driver package without that grant: no retry helps. */
        BOOL busy = error == ERROR_SHARING_VIOLATION || error == ERROR_BUSY;
        G.OpenBusy = busy;
        FmCoreDeviceOpenFailed(&G.Core, busy ? FM_OPEN_BUSY : error == ERROR_ACCESS_DENIED ? FM_OPEN_DENIED
                                                                                         : FM_OPEN_ABSENT);
        /* Another app holding the receiver sends no notification when it
         * lets go: try again now and then. */
        if (busy)
            SetTimer(G.Window, FM_TIMER_OPEN_RETRY, FM_OPEN_RETRY_MS, NULL);
        Pump();
        return;
    }
    FmZero(&f, sizeof f);
    f.dbch_size = sizeof f;
    f.dbch_devicetype = DBT_DEVTYP_HANDLE;
    f.dbch_handle = FmDeviceHandle(G.Device);
    G.HandleNotify = RegisterDeviceNotificationW(G.Window, &f, DEVICE_NOTIFY_WINDOW_HANDLE);
    FmCoreDeviceOpened(&G.Core);
    Pump();
}

static BOOL IsHandleNotify(const DEV_BROADCAST_HDR *h, HDEVNOTIFY notify)
{
    return h && h->dbch_devicetype == DBT_DEVTYP_HANDLE && notify &&
           ((const DEV_BROADCAST_HANDLE *)h)->dbch_hdevnotify == notify;
}

/* The device failed while its interface stayed (no arrival will come):
 * reopen a few times. */
static void CloseGone(void)
{
    CloseDevice(TRUE, FALSE);
    if (G.GoneReopens < FM_GONE_REOPENS) {
        G.GoneReopens++;
        SetTimer(G.Window, FM_TIMER_OPEN_RETRY, FM_OPEN_RETRY_MS, NULL);
    }
}

static LRESULT OnDeviceChange(WPARAM event, const DEV_BROADCAST_HDR *h)
{
    switch (event) {
    case DBT_DEVICEARRIVAL:
        if (h && h->dbch_devicetype == DBT_DEVTYP_DEVICEINTERFACE && !G.Device) {
            G.GoneReopens = 0;
            OpenDevice();
        }
        break;
    case DBT_DEVICEQUERYREMOVE:
        /* Let the device go: the receiver powers down with the handle. */
        if (IsHandleNotify(h, G.HandleNotify)) {
            CloseDevice(TRUE, TRUE);
            Pump();
        }
        break;
    case DBT_DEVICEQUERYREMOVEFAILED:
        if (IsHandleNotify(h, G.RemovingNotify)) {
            ForgetRemoving();
            if (!G.Device)
                OpenDevice();
        }
        break;
    case DBT_DEVICEREMOVEPENDING:
    case DBT_DEVICEREMOVECOMPLETE:
        if (IsHandleNotify(h, G.HandleNotify)) {
            CloseDevice(TRUE, FALSE);
            Pump();
        } else if (IsHandleNotify(h, G.RemovingNotify)) {
            ForgetRemoving();
        }
        break;
    default:
        break;
    }
    return TRUE;
}

/* ---------------- dialogs ---------------- */

static void BandText(WCHAR *text, UINT id)
{
    WCHAR format[128], lo[16], hi[16];
    FmLoadString(id, format, 128);
    FmFormatMHz(lo, 16, G.Core.Band.MinKHz);
    FmFormatMHz(hi, 16, G.Core.Band.MaxKHz);
    wsprintfW(text, format, lo, hi);
}

static INT_PTR CALLBACK FrequencyDialog(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    WCHAR text[256];
    (void)lp;
    switch (msg) {
    case WM_INITDIALOG:
        BandText(text, IDS_ENTRY_HINT);
        SetDlgItemTextW(dlg, IDC_DLG_HINT, text);
        SetWindowTextW(dlg, L"");
        FmLoadString(IDS_ENTRY, text, 256);
        SetWindowTextW(dlg, text);
        SendDlgItemMessageW(dlg, IDC_DLG_EDIT, EM_LIMITTEXT, 16, 0);
        SetFocus(GetDlgItem(dlg, IDC_DLG_EDIT));
        return FALSE;
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            uint32_t kHz = 0;
            int r;
            GetDlgItemTextW(dlg, IDC_DLG_EDIT, text, 64);
            r = FmParseFrequency(text, &G.Core.Band, &kHz);
            if (r == FM_PARSE_OK) {
                EndDialog(dlg, (INT_PTR)kHz);
            } else if (r != FM_PARSE_EMPTY) {
                if (r == FM_PARSE_OUT_OF_BAND)
                    BandText(text, IDS_ENTRY_RANGE);
                else
                    FmLoadString(IDS_ENTRY_INVALID, text, 256);
                SetDlgItemTextW(dlg, IDC_DLG_ERROR, text);
                SendDlgItemMessageW(dlg, IDC_DLG_EDIT, EM_SETSEL, 0, -1);
                SetFocus(GetDlgItem(dlg, IDC_DLG_EDIT));
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) {
            EndDialog(dlg, 0);
            return TRUE;
        }
        break;
    default:
        break;
    }
    return FALSE;
}

static INT_PTR CALLBACK RenameDialog(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    static FmChar *Name;
    WCHAR text[128];
    switch (msg) {
    case WM_INITDIALOG:
        Name = (FmChar *)lp;
        FmLoadString(IDS_MENU_RENAME, text, 128);
        SetWindowTextW(dlg, text);
        FmLoadString(IDS_RENAME_HINT, text, 128);
        SetDlgItemTextW(dlg, IDC_DLG_HINT, text);
        SendDlgItemMessageW(dlg, IDC_DLG_EDIT, EM_LIMITTEXT, FM_NAME_CHARS - 1, 0);
        SetDlgItemTextW(dlg, IDC_DLG_EDIT, Name);
        SendDlgItemMessageW(dlg, IDC_DLG_EDIT, EM_SETSEL, 0, -1);
        SetFocus(GetDlgItem(dlg, IDC_DLG_EDIT));
        return FALSE;
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            GetDlgItemTextW(dlg, IDC_DLG_EDIT, Name, FM_NAME_CHARS);
            EndDialog(dlg, 1);
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) {
            EndDialog(dlg, 0);
            return TRUE;
        }
        break;
    default:
        break;
    }
    return FALSE;
}

static void ShowInfo(void)
{
    WCHAR text[FM_TEXT_MAX], title[64], format[256], caps[256], one[64], chip[16], lo[16], hi[16];
    static const struct {
        uint32_t Bit;
        UINT Id;
    } names[] = {{MTK_FM_CAP_RDS, IDS_CAP_RDS},
                 {MTK_FM_CAP_STEREO, IDS_CAP_STEREO},
                 {MTK_FM_CAP_SEEK, IDS_CAP_SEEK},
                 {MTK_FM_CAP_SCAN, IDS_CAP_SCAN},
                 {MTK_FM_CAP_SPACING_50, IDS_CAP_SPACING_50},
                 {MTK_FM_CAP_SHORT_ANTENNA, IDS_CAP_SHORT_ANTENNA}};
    UINT i;
    FmLoadString(IDS_INFO_TITLE, title, 64);
    if (!G.Core.HaveInfo) {
        FmLoadString(IDS_INFO_NONE, text, FM_TEXT_MAX);
    } else {
        caps[0] = 0;
        for (i = 0; i < sizeof names / sizeof names[0]; i++) {
            if (!(G.Core.Info.Capabilities & names[i].Bit))
                continue;
            FmLoadString(names[i].Id, one, 64);
            if (caps[0])
                lstrcatW(caps, L", ");
            lstrcatW(caps, one);
        }
        FmLoadString(IDS_INFO_FORMAT, format, 256);
        wsprintfW(chip, L"0x%04X", G.Core.Info.ChipId);
        FmFormatMHz(lo, 16, G.Core.Info.BandMinKHz);
        FmFormatMHz(hi, 16, G.Core.Info.BandMaxKHz);
        wsprintfW(text, format, chip, lo, hi, caps, G.Core.Info.Version);
    }
    MessageBoxW(G.Window, text, title, MB_OK | MB_ICONINFORMATION);
}

/* ---------------- commands ---------------- */

static void UserChangedStations(void)
{
    MarkDirty();
    RebuildList();
    UpdateControls();
}

static void ToggleFavorite(uint32_t kHz)
{
    FmStationsSetFavorite(&G.Stations, kHz, !FmStationsIsFavorite(&G.Stations, kHz));
    UserChangedStations();
}

static void RenameStation(uint32_t kHz)
{
    FmChar name[FM_NAME_CHARS];
    int i = FmStationsFind(&G.Stations, kHz);
    if (i < 0)
        i = FmStationsAdd(&G.Stations, kHz);
    if (i < 0)
        return;
    FmStrCopy(name, FM_NAME_CHARS, G.Stations.Items[i].Name);
    if (DialogBoxParamW(FmInstance, MAKEINTRESOURCEW(IDD_RENAME), G.Window, RenameDialog, (LPARAM)name) != 1)
        return;
    FmStationsRename(&G.Stations, kHz, name);
    G.Note = IDS_RENAMED;
    UserChangedStations();
}

static void ShowMoreMenu(void)
{
    WCHAR text[128];
    HMENU menu = CreatePopupMenu(), spacing = CreatePopupMenu(), deemphasis = CreatePopupMenu();
    RECT r;
    UINT cmd;
    BOOL has50 = G.Core.HaveInfo && (G.Core.Info.Capabilities & MTK_FM_CAP_SPACING_50);
    if (!menu || !spacing || !deemphasis) {
        if (menu)
            DestroyMenu(menu);
        if (spacing)
            DestroyMenu(spacing);
        if (deemphasis)
            DestroyMenu(deemphasis);
        return;
    }
    FmLoadString(IDS_MENU_SPACING_100, text, 128);
    AppendMenuW(spacing, MF_STRING | (G.Core.SpacingKHz == 100 ? MF_CHECKED : 0), IDM_SPACING_100, text);
    FmLoadString(IDS_MENU_SPACING_200, text, 128);
    AppendMenuW(spacing, MF_STRING | (G.Core.SpacingKHz == 200 ? MF_CHECKED : 0), IDM_SPACING_200, text);
    FmLoadString(IDS_MENU_SPACING_50, text, 128);
    AppendMenuW(spacing, MF_STRING | (G.Core.SpacingKHz == 50 ? MF_CHECKED : 0) | (has50 ? 0 : MF_GRAYED),
                IDM_SPACING_50, text);
    FmLoadString(IDS_MENU_SPACING, text, 128);
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)spacing, text);
    FmLoadString(IDS_MENU_DEEMPHASIS_75, text, 128);
    AppendMenuW(deemphasis, MF_STRING | (G.Core.Deemphasis75 ? MF_CHECKED : 0), IDM_DEEMPHASIS_75, text);
    FmLoadString(IDS_MENU_DEEMPHASIS_50, text, 128);
    AppendMenuW(deemphasis, MF_STRING | (G.Core.Deemphasis75 ? 0 : MF_CHECKED), IDM_DEEMPHASIS_50, text);
    FmLoadString(IDS_MENU_DEEMPHASIS, text, 128);
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)deemphasis, text);
    FmLoadString(IDS_MENU_SOUND, text, 128);
    AppendMenuW(menu, MF_STRING, IDM_SOUND_SETTINGS, text);
    FmLoadString(IDS_MENU_INFO, text, 128);
    AppendMenuW(menu, MF_STRING, IDM_INFO, text);
    GetWindowRect(G.More, &r);
    cmd = (UINT)TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTALIGN | TPM_TOPALIGN, r.right, r.bottom, G.Window, NULL);
    DestroyMenu(menu);
    if (cmd)
        SendMessageW(G.Window, WM_COMMAND, cmd, 0);
}

static void ShowStationMenu(LPARAM lp)
{
    WCHAR text[128];
    POINT pt;
    LRESULT index;
    uint32_t kHz;
    HMENU menu;
    UINT cmd;
    /* From the keyboard both coordinates are -1; test them as the 16-bit
     * values Windows packs, whatever the width of LPARAM. */
    if ((short)LOWORD(lp) == -1 && (short)HIWORD(lp) == -1) {
        RECT r;
        index = SendMessageW(G.List, LB_GETCURSEL, 0, 0);
        if (index < 0)
            return;
        SendMessageW(G.List, LB_GETITEMRECT, (WPARAM)index, (LPARAM)&r);
        pt.x = r.left + Dip(24);
        pt.y = r.bottom;
        ClientToScreen(G.List, &pt);
    } else {
        POINT local;
        LRESULT hit;
        pt.x = (short)LOWORD(lp);
        pt.y = (short)HIWORD(lp);
        local = pt;
        ScreenToClient(G.List, &local);
        hit = SendMessageW(G.List, LB_ITEMFROMPOINT, 0, MAKELPARAM(local.x, local.y));
        if (HIWORD(hit))
            return;
        index = LOWORD(hit);
    }
    kHz = (uint32_t)SendMessageW(G.List, LB_GETITEMDATA, (WPARAM)index, 0);
    if (FmStationsFind(&G.Stations, kHz) < 0 || !(menu = CreatePopupMenu()))
        return;
    FmLoadString(IDS_MENU_PLAY, text, 128);
    AppendMenuW(menu, MF_STRING, IDM_STATION_PLAY, text);
    FmLoadString(FmStationsIsFavorite(&G.Stations, kHz) ? IDS_FAVORITE_REMOVE : IDS_FAVORITE_ADD, text, 128);
    AppendMenuW(menu, MF_STRING, IDM_STATION_FAVORITE, text);
    FmLoadString(IDS_MENU_RENAME, text, 128);
    AppendMenuW(menu, MF_STRING, IDM_STATION_RENAME, text);
    FmLoadString(IDS_MENU_REMOVE, text, 128);
    AppendMenuW(menu, MF_STRING, IDM_STATION_REMOVE, text);
    cmd = (UINT)TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, pt.x, pt.y, G.Window, NULL);
    DestroyMenu(menu);
    switch (cmd) {
    case IDM_STATION_PLAY:
        FmCoreUserPlay(&G.Core, kHz);
        Pump();
        break;
    case IDM_STATION_FAVORITE:
        ToggleFavorite(kHz);
        break;
    case IDM_STATION_RENAME:
        RenameStation(kHz);
        break;
    case IDM_STATION_REMOVE:
        FmStationsRemove(&G.Stations, kHz);
        UserChangedStations();
        break;
    default:
        break;
    }
}

static void SetVolume(int percent)
{
    if (percent < 0)
        percent = 0;
    if (percent > 100)
        percent = 100;
    G.Settings.VolumePercent = (uint32_t)percent;
    SendMessageW(G.Volume, TBM_SETPOS, TRUE, percent);
    FmAudioSetVolume(G.Audio, G.Settings.VolumePercent, G.Core.Mute);
    MarkDirty();
}

static void SetMute(BOOL mute)
{
    FmCoreUserAudio(&G.Core, mute, G.Core.Mono);
    FmAudioSetVolume(G.Audio, G.Settings.VolumePercent, G.Core.Mute);
    Pump();
}

static void OnCommand(UINT id, UINT code, HWND control)
{
    (void)control;
    G.Note = 0;
    switch (id) {
    case IDC_SEEK_DOWN:
    case IDM_SEEK_DOWN:
        FmCoreUserSeek(&G.Core, 0);
        break;
    case IDC_SEEK_UP:
    case IDM_SEEK_UP:
        FmCoreUserSeek(&G.Core, 1);
        break;
    case IDC_STEP_DOWN:
    case IDM_STEP_DOWN:
        FmCoreUserStep(&G.Core, 0);
        break;
    case IDC_STEP_UP:
    case IDM_STEP_UP:
        FmCoreUserStep(&G.Core, 1);
        break;
    case IDC_POWER:
    case IDM_POWER:
        FmCoreUserPower(&G.Core, -1);
        break;
    case IDC_FAVORITE:
    case IDM_FAVORITE:
        ToggleFavorite(G.Core.FrequencyKHz);
        break;
    case IDC_ENTRY:
    case IDM_ENTRY: {
        INT_PTR kHz = DialogBoxParamW(FmInstance, MAKEINTRESOURCEW(IDD_FREQUENCY), G.Window, FrequencyDialog, 0);
        if (kHz > 0)
            FmCoreUserPlay(&G.Core, (uint32_t)kHz);
        break;
    }
    case IDC_SCAN:
    case IDM_SCAN:
        if (FmCoreBusy(&G.Core))
            FmCoreUserCancel(&G.Core);
        else
            FmCoreUserScan(&G.Core);
        break;
    case IDC_MORE:
        ShowMoreMenu();
        return;
    case IDC_MUTE:
    case IDM_MUTE:
        SetMute(!G.Core.Mute);
        return;
    case IDC_MONO:
        FmCoreUserAudio(&G.Core, G.Core.Mute, !G.Core.Mono);
        G.Settings.Mono = G.Core.Mono;
        MarkDirty();
        break;
    case IDM_VOLUME_UP:
        SetVolume((int)G.Settings.VolumePercent + 5);
        return;
    case IDM_VOLUME_DOWN:
        SetVolume((int)G.Settings.VolumePercent - 5);
        return;
    case IDC_FAVORITES_ONLY:
    case IDM_FAVORITES_ONLY:
        G.Settings.FavoritesOnly = !G.Settings.FavoritesOnly;
        MarkDirty();
        RebuildList();
        break;
    case IDC_OUTPUT:
        if (code == CBN_SELCHANGE) {
            LRESULT sel = SendMessageW(G.Output, CB_GETCURSEL, 0, 0);
            LRESULT data = sel >= 0 ? SendMessageW(G.Output, CB_GETITEMDATA, (WPARAM)sel, 0) : -1;
            if (data >= 0 && (UINT)data < G.EndpointCount)
                FmStrCopy(G.Settings.OutputId, FM_ENDPOINT_ID_CHARS, G.Endpoints[data].Id);
            else
                G.Settings.OutputId[0] = 0;
            MarkDirty();
        }
        break;
    case IDC_LIST:
        if (code == LBN_SELCHANGE) {
            LRESULT sel = SendMessageW(G.List, LB_GETCURSEL, 0, 0);
            if (sel >= 0)
                FmCoreUserPlay(&G.Core, (uint32_t)SendMessageW(G.List, LB_GETITEMDATA, (WPARAM)sel, 0));
        }
        break;
    case IDM_SPACING_100:
    case IDM_SPACING_200:
    case IDM_SPACING_50:
        FmCoreUserSpacing(&G.Core, id == IDM_SPACING_50 ? 50 : id == IDM_SPACING_200 ? 200 : 100);
        G.Settings.SpacingKHz = G.Core.SpacingKHz;
        MarkDirty();
        break;
    case IDM_DEEMPHASIS_75:
    case IDM_DEEMPHASIS_50:
        FmCoreUserDeemphasis(&G.Core, id == IDM_DEEMPHASIS_75);
        G.Settings.DeemphasisUs = id == IDM_DEEMPHASIS_75 ? 75 : 50;
        MarkDirty();
        break;
    case IDM_INFO:
        ShowInfo();
        return;
    case IDM_SOUND_SETTINGS:
        ShellExecuteW(G.Window, L"open", L"ms-settings:sound", NULL, NULL, SW_SHOWNORMAL);
        return;
    default:
        return;
    }
    Pump();
}

static BOOL OnAppCommand(UINT command)
{
    switch (command) {
    case APPCOMMAND_MEDIA_PLAY_PAUSE:
        FmCoreUserPower(&G.Core, -1);
        break;
    case APPCOMMAND_MEDIA_PLAY:
        FmCoreUserPower(&G.Core, 1);
        break;
    case APPCOMMAND_MEDIA_PAUSE:
    case APPCOMMAND_MEDIA_STOP:
        FmCoreUserPower(&G.Core, 0);
        break;
    case APPCOMMAND_MEDIA_NEXTTRACK:
        FmCoreUserSeek(&G.Core, 1);
        break;
    case APPCOMMAND_MEDIA_PREVIOUSTRACK:
        FmCoreUserSeek(&G.Core, 0);
        break;
    default:
        return FALSE;
    }
    Pump();
    return TRUE;
}

/* ---------------- window ---------------- */

static HWND Make(const WCHAR *cls, UINT textId, DWORD style, UINT id)
{
    WCHAR text[128];
    text[0] = 0;
    if (textId)
        FmLoadString(textId, text, 128);
    return CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, G.Window,
                           (HMENU)(UINT_PTR)id, FmInstance, NULL);
}

static void CreateControls(void)
{
    DWORD button = WS_TABSTOP | BS_PUSHBUTTON, toggle = WS_TABSTOP | BS_AUTOCHECKBOX | BS_PUSHLIKE;
    G.Status = Make(L"STATIC", 0, SS_LEFT | SS_NOPREFIX, IDC_STATUS);
    G.Frequency = Make(L"STATIC", 0, SS_OWNERDRAW, IDC_FREQUENCY);
    G.Indicators = Make(L"STATIC", 0, SS_OWNERDRAW, IDC_INDICATORS);
    G.Ps = Make(L"STATIC", 0, SS_CENTER | SS_NOPREFIX | SS_ENDELLIPSIS, IDC_PS);
    G.Rt = Make(L"STATIC", 0, SS_CENTER | SS_NOPREFIX, IDC_RT);
    G.SeekDown = Make(L"BUTTON", IDS_SEEK_DOWN, button, IDC_SEEK_DOWN);
    G.StepDown = Make(L"BUTTON", IDS_STEP_DOWN, button, IDC_STEP_DOWN);
    G.Power = Make(L"BUTTON", IDS_POWER_ON, button, IDC_POWER);
    G.StepUp = Make(L"BUTTON", IDS_STEP_UP, button, IDC_STEP_UP);
    G.SeekUp = Make(L"BUTTON", IDS_SEEK_UP, button, IDC_SEEK_UP);
    G.Favorite = Make(L"BUTTON", IDS_FAVORITE_ADD, button, IDC_FAVORITE);
    G.Entry = Make(L"BUTTON", IDS_ENTRY, button, IDC_ENTRY);
    G.Scan = Make(L"BUTTON", IDS_SCAN, button, IDC_SCAN);
    G.More = Make(L"BUTTON", IDS_MORE, button, IDC_MORE);
    G.Mute = Make(L"BUTTON", IDS_MUTE, toggle, IDC_MUTE);
    G.Mono = Make(L"BUTTON", IDS_MONO, toggle, IDC_MONO);
    G.VolumeLabel = Make(L"STATIC", IDS_VOLUME, SS_CENTERIMAGE | SS_NOPREFIX, IDC_VOLUME_LABEL);
    G.Volume = Make(TRACKBAR_CLASSW, 0, WS_TABSTOP | TBS_HORZ | TBS_NOTICKS | TBS_BOTH, IDC_VOLUME);
    G.OutputLabel = Make(L"STATIC", IDS_OUTPUT, SS_NOPREFIX, IDC_OUTPUT_LABEL);
    G.Output = Make(L"COMBOBOX", 0, WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, IDC_OUTPUT);
    G.ListLabel = Make(L"STATIC", IDS_LIST_LABEL, SS_NOPREFIX, IDC_LIST_LABEL);
    G.FavoritesOnly = Make(L"BUTTON", IDS_FAVORITES_ONLY, toggle, IDC_FAVORITES_ONLY);
    G.List = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
                             WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY |
                                 LBS_OWNERDRAWFIXED | LBS_NOINTEGRALHEIGHT,
                             0, 0, 0, 0, G.Window, (HMENU)(UINT_PTR)IDC_LIST, FmInstance, NULL);
    G.ListEmpty = Make(L"STATIC", IDS_LIST_EMPTY, SS_CENTER | SS_NOPREFIX, IDC_LIST_EMPTY);
    SetWindowPos(G.ListEmpty, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    SendMessageW(G.Volume, TBM_SETRANGE, FALSE, MAKELPARAM(0, 100));
    SendMessageW(G.Volume, TBM_SETPAGESIZE, 0, 10);
    SendMessageW(G.Volume, TBM_SETLINESIZE, 0, 5);
    SendMessageW(G.Volume, TBM_SETPOS, TRUE, (LPARAM)G.Settings.VolumePercent);
}

static void OnCreate(HWND window)
{
    G.Window = window;
    G.Dpi = GetDpiForWindow(window);
    G.FmEndpoint = -1;
    LoadSettings();
    CreateControls();
    CreateFonts();
    /* Started on open, like the stock app; the headset check runs before
     * the first power-up. */
    FmCoreInit(&G.Core, G.Settings.FrequencyKHz, G.Settings.SpacingKHz, G.Settings.Mono, 1);
    FmCoreUserDeemphasis(&G.Core, G.Settings.DeemphasisUs != 50);
    FmAudioInitialize(window);
    G.EndpointCount = FmAudioEnumerate(G.Endpoints, FM_ENDPOINTS_MAX);
    G.FmEndpoint = FmSelectFmEndpoint(G.Endpoints, G.EndpointCount, &G.FmEndpointStatus);
    FmAudioDefaultRenderId(G.DefaultRenderId, FM_ENDPOINT_ID_CHARS);
    FmCoreSetAntenna(&G.Core, FmHeadsetState(G.Endpoints, G.EndpointCount, G.FmEndpoint));
    RebuildOutputs();
    RebuildList();
    RegisterInterfaceNotification();
    SetTimer(window, FM_TIMER_TICK, FM_TICK_MS, NULL);
    Layout();
    OpenDevice();
}

static void OnDestroy(void)
{
    G.Exiting = TRUE;
    KillTimer(G.Window, FM_TIMER_TICK);
    StopAudio();
    CloseDevice(FALSE, FALSE);
    ForgetRemoving();
    if (G.InterfaceNotify)
        UnregisterDeviceNotification(G.InterfaceNotify);
    G.InterfaceNotify = NULL;
    FmAudioShutdown();
    SaveSettings();
    DeleteFonts();
    PostQuitMessage(0);
}

static LRESULT CALLBACK WindowProc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        OnCreate(w);
        return 0;
    case WM_SIZE:
        Layout();
        return 0;
    case WM_GETMINMAXINFO: {
        MINMAXINFO *m = (MINMAXINFO *)lp;
        UINT dpi = GetDpiForWindow(w);
        m->ptMinTrackSize.x = MulDiv(400, (int)dpi, 96);
        m->ptMinTrackSize.y = MulDiv(560, (int)dpi, 96);
        return 0;
    }
    case WM_DPICHANGED: {
        const RECT *r = (const RECT *)lp;
        G.Dpi = HIWORD(wp);
        CreateFonts();
        SetWindowPos(w, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        Layout();
        return 0;
    }
    case WM_MEASUREITEM: {
        MEASUREITEMSTRUCT *m = (MEASUREITEMSTRUCT *)lp;
        if (m->CtlID == IDC_LIST)
            m->itemHeight = (UINT)(G.ItemHeight ? G.ItemHeight : MulDiv(48, (int)GetDpiForWindow(w), 96));
        return TRUE;
    }
    case WM_DRAWITEM: {
        const DRAWITEMSTRUCT *d = (const DRAWITEMSTRUCT *)lp;
        if (d->CtlID == IDC_LIST)
            DrawStation(d);
        else if (d->CtlID == IDC_FREQUENCY)
            DrawFrequency(d);
        else if (d->CtlID == IDC_INDICATORS)
            DrawIndicators(d);
        return TRUE;
    }
    case WM_CTLCOLORSTATIC:
        SetBkColor((HDC)wp, GetSysColor(COLOR_WINDOW));
        SetTextColor((HDC)wp, GetSysColor((HWND)lp == G.ListEmpty ? COLOR_GRAYTEXT : COLOR_WINDOWTEXT));
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    case WM_COMMAND:
        OnCommand(LOWORD(wp), HIWORD(wp), (HWND)lp);
        return 0;
    case WM_HSCROLL:
        if ((HWND)lp == G.Volume) {
            G.Settings.VolumePercent = (uint32_t)SendMessageW(G.Volume, TBM_GETPOS, 0, 0);
            FmAudioSetVolume(G.Audio, G.Settings.VolumePercent, G.Core.Mute);
            MarkDirty();
        }
        return 0;
    case WM_CONTEXTMENU:
        if ((HWND)wp == G.List)
            ShowStationMenu(lp);
        return 0;
    case WM_APPCOMMAND:
        if (OnAppCommand(GET_APPCOMMAND_LPARAM(lp)))
            return TRUE;
        break;
    case WM_TIMER:
        switch (wp) {
        case FM_TIMER_TICK:
            FmCoreTick(&G.Core, GetTickCount());
            Pump();
            break;
        case FM_TIMER_ENDPOINTS:
            RefreshEndpoints();
            break;
        case FM_TIMER_AUDIO_RETRY:
            KillTimer(w, FM_TIMER_AUDIO_RETRY);
            G.AudioWaitRetry = FALSE;
            Pump();
            break;
        case FM_TIMER_SAVE:
            SaveSettings();
            break;
        case FM_TIMER_OPEN_RETRY:
            OpenDevice();
            break;
        case FM_TIMER_AUDIO_HOLD:
            /* Waited long enough for the stream thread: go on. */
            KillTimer(w, FM_TIMER_AUDIO_HOLD);
            G.AudioHolds = 0;
            Pump();
            break;
        case FM_TIMER_RESULT_WATCH:
            KillTimer(w, FM_TIMER_RESULT_WATCH);
            if (G.Device && G.Core.InFlight != FM_CMD_NONE) {
                CloseGone();
                Pump();
            }
            break;
        default:
            break;
        }
        return 0;
    case WM_FM_RESULT: {
        FmCommandResult *r = (FmCommandResult *)lp;
        if (wp == G.Session && G.Device) {
            KillTimer(w, FM_TIMER_RESULT_WATCH);
            FmCoreCommandDone(&G.Core, r, GetTickCount());
            if (r->Result == FM_RES_GONE)
                CloseGone();
        }
        HeapFree(GetProcessHeap(), 0, r);
        Pump();
        return 0;
    }
    case WM_FM_EVENT: {
        MTK_FM_EVENT *e = (MTK_FM_EVENT *)lp;
        if (wp == G.Session && G.Device)
            FmCoreEvent(&G.Core, e, GetTickCount());
        HeapFree(GetProcessHeap(), 0, e);
        Pump();
        return 0;
    }
    case WM_FM_DEVICE_LOST:
        if (wp == G.Session && G.Device) {
            CloseGone();
            Pump();
        }
        return 0;
    case WM_FM_AUDIO_EXITED:
        if (G.AudioHolds && --G.AudioHolds == 0) {
            KillTimer(w, FM_TIMER_AUDIO_HOLD);
            Pump();
        }
        return 0;
    case WM_FM_ENDPOINTS:
        SetTimer(w, FM_TIMER_ENDPOINTS, FM_ENDPOINTS_DEBOUNCE_MS, NULL);
        return 0;
    case WM_FM_AUDIO:
        if (wp != G.AudioSession || !G.Audio)
            return 0;
        if (LOWORD(lp) == FM_AUDIO_RUNNING) {
            G.ShellAudioMessage = 0;
            UpdateStatus();
        } else {
            AudioFailed();
            Pump();
        }
        return 0;
    case WM_DEVICECHANGE:
        return OnDeviceChange(wp, (const DEV_BROADCAST_HDR *)lp);
    case WM_ACTIVATE:
        /* Coming back to the window is a cheap moment to try again. */
        if (LOWORD(wp) != WA_INACTIVE && !G.Device)
            OpenDevice();
        break;
    case WM_QUERYENDSESSION:
        SaveSettings();
        return TRUE;
    case WM_ENDSESSION:
        if (wp)
            SaveSettings();
        return 0;
    case WM_DESTROY:
        OnDestroy();
        return 0;
    default:
        break;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

static BOOL ActivateRunningInstance(void)
{
    HWND other = FindWindowW(FM_APP_CLASS, NULL);
    if (!other)
        return FALSE;
    if (IsIconic(other))
        ShowWindow(other, SW_RESTORE);
    SetForegroundWindow(other);
    return TRUE;
}

static int RunApp(void)
{
    WNDCLASSEXW wc;
    INITCOMMONCONTROLSEX icc;
    HANDLE mutex;
    HWND w;
    MSG msg;
    WCHAR title[64];
    UINT dpi;

    mutex = CreateMutexW(NULL, FALSE, FM_APP_MUTEX);
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        ActivateRunningInstance();
        CloseHandle(mutex);
        return 0;
    }
    icc.dwSize = sizeof icc;
    icc.dwICC = ICC_STANDARD_CLASSES | ICC_BAR_CLASSES;
    InitCommonControlsEx(&icc);
    if (FAILED(CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)))
        return 1;
    SetCurrentProcessExplicitAppUserModelID(FM_APP_AUMID);

    FmZero(&wc, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = FmInstance;
    wc.hIcon = LoadIconW(FmInstance, MAKEINTRESOURCEW(IDI_APP));
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = FM_APP_CLASS;
    if (!RegisterClassExW(&wc)) {
        CoUninitialize();
        return 1;
    }
    FmLoadString(IDS_APP_TITLE, title, 64);
    G.Accelerators = LoadAcceleratorsW(FmInstance, MAKEINTRESOURCEW(IDA_MAIN));
    dpi = GetDpiForSystem();
    w = CreateWindowExW(0, FM_APP_CLASS, title, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
                        MulDiv(480, (int)dpi, 96), MulDiv(860, (int)dpi, 96), NULL, NULL, FmInstance, NULL);
    if (!w) {
        CoUninitialize();
        return 1;
    }
    ShowWindow(w, SW_SHOWDEFAULT);
    UpdateWindow(w);
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (G.Accelerators && TranslateAcceleratorW(w, G.Accelerators, &msg))
            continue;
        if (IsDialogMessageW(w, &msg))
            continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CoUninitialize();
    if (mutex)
        CloseHandle(mutex);
    return (int)msg.wParam;
}

static BOOL ArgIs(const WCHAR *arg, const WCHAR *name)
{
    if (arg[0] != L'/' && arg[0] != L'-')
        return FALSE;
    return FmStrEqNoCase(arg + 1, name);
}

void __cdecl FmEntry(void)
{
    int argc = 0, i, code;
    WCHAR **argv;
    const WCHAR *verb = NULL;
    BOOL quiet = FALSE;

    __security_init_cookie();
    FmInstance = GetModuleHandleW(NULL);
    HeapSetInformation(NULL, HeapEnableTerminationOnCorruption, NULL, 0);
    argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (i = 1; argv && i < argc; i++) {
        if (ArgIs(argv[i], L"quiet"))
            quiet = TRUE;
        else if (ArgIs(argv[i], L"install"))
            verb = L"install";
        else if (ArgIs(argv[i], L"register"))
            verb = L"register";
        else if (ArgIs(argv[i], L"uninstall"))
            verb = L"uninstall";
    }
    code = verb ? FmInstallMain(verb, quiet) : RunApp();
    if (argv)
        LocalFree(argv);
    ExitProcess((UINT)code);
}
