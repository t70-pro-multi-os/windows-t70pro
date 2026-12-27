// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Linq;
using System.Media;
using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Media;
using System.Windows.Threading;
using Forms = System.Windows.Forms;

namespace Cellular;

public partial class MainWindow : Window
{
    private static readonly Visibility Off = Visibility.Collapsed, On = Visibility.Visible;
    private static readonly FontFamily Symbol = new("Segoe MDL2 Assets");
    private Brush Blue => (Brush)FindResource("Ink");
    private Brush Muted => (Brush)FindResource("Quiet");
    private readonly DispatcherTimer clock = new() { Interval = TimeSpan.FromSeconds(1) };
    private readonly DispatcherTimer toast = new() { Interval = TimeSpan.FromSeconds(4) };
    private readonly DispatcherTimer hold = new() { Interval = TimeSpan.FromMilliseconds(600) };
    private readonly DispatcherTimer ring = new() { Interval = TimeSpan.FromSeconds(3) };
    private readonly Forms.NotifyIcon tray = new();
    private HwndSource? source;
    private SystemCallBridge? systemCalls;
    private DeviceState state = new() { Error = 21 };
    private bool running, quitting, shownTip, held, composing, alpha;
    private int phoneSlot, smsSlot;
    private string heldKey = "", peer = "";
    private Point? swipe;
    private const int Answer = 2, Hang = 3;
    private long started;
    private readonly Dictionary<string, string> favorites = new();
    private readonly List<CallEntry> calls = new();
    private readonly List<TextEntry> messages = new();
    private readonly Dictionary<(int Slot, string Peer), string> drafts = new();
    private TextEntry? outgoing;
    private CallEntry? current;
    private sealed class CallEntry(int sim, string number, int phase)
    {
        public int Slot = sim;
        public string Peer = number;
        public int First = phase;
        public DateTimeOffset At = DateTimeOffset.Now;
        public bool Talked;
    }
    private sealed class TextEntry(int sim, string number, string body)
    {
        public int Slot = sim;
        public string Peer = number, Body = body;
        public bool Sent, Unread, Alpha, Draft;
        public DateTimeOffset? At;
        public uint Index;
    }

    public MainWindow()
    {
        InitializeComponent();
        InitPad();
        clock.Tick += (_, _) => PaintCall();
        ring.Tick += (_, _) => { if (CurrentLine()?.CallState == 1) SystemSounds.Asterisk.Play(); };
        toast.Tick += (_, _) => { Notification.Visibility = Off; toast.Stop(); };
        hold.Tick += (_, _) => {
            hold.Stop();
            if (heldKey == "delete") DialNumber.Clear();
            else if (heldKey == "0" && DialNumber.Text.Length == 0) Insert("+");
            else return;
            held = true;
        };
        Tabs.PreviewMouseLeftButtonDown += (_, e) => swipe = e.GetPosition(Tabs);
        Tabs.PreviewMouseLeftButtonUp += (_, e) => {
            if (swipe is not Point begin) return;
            swipe = null;
            var dx = e.GetPosition(Tabs).X - begin.X;
            if (Math.Abs(dx) < 56) return;
            var pages = new[] { HistoryTab, SpeedTab, DialTab, TextTab };
            int next = Array.FindIndex(pages, p => p.IsChecked == true) + (dx > 0 ? -1 : 1);
            if (next >= 0 && next < pages.Length) OpenPage(pages[next]);
            e.Handled = true;
        };
        Loaded += (_, _) => { RefreshLineButtons(); RefreshDialer(); };
    }

    [DllImport("dwmapi.dll")]
    private static extern int DwmSetWindowAttribute(IntPtr hwnd, int attribute, ref int value, int bytes);

    protected override void OnSourceInitialized(EventArgs e)
    {
        base.OnSourceInitialized(e);
        var hwnd = new WindowInteropHelper(this).Handle;
        int dark = 1;
        DwmSetWindowAttribute(hwnd, 20, ref dark, 4);
        source = HwndSource.FromHwnd(hwnd);
        source?.AddHook(MessagesHook);
        var menu = new Forms.ContextMenuStrip();
        menu.Items.Add("전화와 메시지 열기", null, (_, _) => Restore());
        menu.Items.Add("완전히 종료", null, (_, _) => ExitApp());
        tray.ContextMenuStrip = menu;
        tray.Icon = System.Drawing.Icon.ExtractAssociatedIcon(Environment.ProcessPath!) ?? System.Drawing.SystemIcons.Application;
        tray.Text = Title;
        tray.Visible = true;
        tray.MouseClick += (_, a) => { if (a.Button == Forms.MouseButtons.Left) Restore(); };
        tray.BalloonTipClicked += (_, _) => Restore();
        Connect();
    }

    private void Connect()
    {
        try {
            running = PhoneInterop.Start(new WindowInteropHelper(this).Handle);
            if (!running) Notice("전화 모듈을 시작하지 못했습니다.");
            else systemCalls = SystemCallBridge.Create(Dispatcher, OnSystemCallRequest,
                error => Notice($"Windows 통화 연동을 사용할 수 없습니다  (0x{error:X8})"));
        } catch (Exception e) when (e is DllNotFoundException or EntryPointNotFoundException or BadImageFormatException) {
            running = false;
            Notice("전화 모듈을 열 수 없습니다. ARM64 설치 파일을 확인하세요.");
        }
    }

    internal void Disconnect()
    {
        if (quitting) return;
        quitting = true;
        ring.Stop(); hold.Stop(); clock.Stop(); toast.Stop();
        source?.RemoveHook(MessagesHook);
        systemCalls?.Dispose();
        systemCalls = null;
        if (running) PhoneInterop.Stop();
        tray.Visible = false;
        tray.ContextMenuStrip?.Dispose();
        tray.Dispose();
        messages.Clear(); calls.Clear(); drafts.Clear(); favorites.Clear();
        Draft.Clear(); DialNumber.Clear(); Recipient.Clear();
    }

    internal void Restore()
    {
        if (quitting) return;
        if (!IsVisible) Show();
        if (WindowState == WindowState.Minimized) WindowState = WindowState.Normal;
        Activate();
    }

    protected override void OnClosing(CancelEventArgs e)
    {
        if (!quitting) {
            e.Cancel = true;
            Hide();
            if (!shownTip) {
                tray.ShowBalloonTip(2500, Title, "수신 대기 중입니다. 알림 영역에서 앱을 완전히 종료할 수 있습니다.", Forms.ToolTipIcon.Info);
                shownTip = true;
            }
        }
        base.OnClosing(e);
    }

    private void ExitApp()
    {
        Restore();
        if (state.Active < 2 || outgoing != null) {
            Confirm("앱 종료", "마이크와 수신 대기를 끕니다. 통화는 자동으로 끊기지 않으며 문자 전송이 중단될 수 있습니다.", "종료", Terminate);
        } else Terminate();
    }

    private void Terminate()
    {
        Disconnect();
        Application.Current.Shutdown();
    }

    private IntPtr MessagesHook(IntPtr hwnd, int msg, IntPtr wp, IntPtr lp, ref bool handled)
    {
        if (quitting) return IntPtr.Zero;
        if (msg == PhoneInterop.UpdateMessage) {
            handled = true;
            Dispatcher.BeginInvoke(new Action(() => { if (running && !quitting) UpdateRadio(PhoneInterop.Read()); }));
        } else if (msg == PhoneInterop.TextMessage) {
            handled = true;
            var text = PhoneInterop.Receive(lp, wp == (IntPtr)1);
            if (text != null) Dispatcher.BeginInvoke(new Action(() => { if (!quitting) OnText(text); }));
        }
        return IntPtr.Zero;
    }

    private void Notice(string text)
    {
        NoticeText.Text = text;
        Notification.Visibility = On;
        toast.Stop(); toast.Start();
    }

    private static string Normalize(string input) =>
        input.Replace(" ", "").Replace("-", "").Replace("(", "").Replace(")", "");
    private static bool Dialable(string n)
    {
        var body = Normalize(n);
        if (body.StartsWith('+')) body = body[1..];
        return body.Length is >= 1 and <= 20 && body.All(char.IsAsciiDigit);
    }
    private string DisplayName(string n) => string.IsNullOrWhiteSpace(n) ? "발신자 정보 없음" :
        favorites.GetValueOrDefault(Normalize(n), n);
    private static string Sim(int slot) => $"SIM {slot + 1}";
    private bool Ready(int slot) => running && state.LineReady(slot);
    private string Status(int slot)
    {
        if (!running) return "연결 안 됨";
        if (state.Error == 5) return "권한 필요";
        if (state.Error != 0) return "연결 대기";
        if (state.Legacy) return slot == 0 ? "기존 드라이버" : "미지원";
        var line = state.At(slot);
        return line.State switch {
            1 => "없음", 2 => "잠김", 3 when line.Registered => "등록됨",
            3 => "망 검색 중", 4 => "오류", _ => slot == 1 && (state.Flags & 1) == 0 ? "확인 불가" : "확인 중"
        };
    }

    private void RefreshLineButtons()
    {
        bool sms = TextTab.IsChecked == true;
        foreach (var b in new[] { First, Second }) {
            int slot = b == First ? 0 : 1;
            bool selected = slot == (sms ? smsSlot : phoneSlot);
            b.Content = (selected ? "●  " : "") + Sim(slot) + "   " + Status(slot);
            b.Foreground = selected ? Blue : Muted;
            b.ToolTip = $"{Sim(slot)} · {(sms ? "문자" : "전화")} 발신 회선";
        }
        TextSim.Content = $"보낼 회선   {Sim(smsSlot)}   ⌄";
        CallCaption.Text = $"통화  ·  {Sim(phoneSlot)}";
        UpdateSend();
    }

    private void ChooseLine(object sender, RoutedEventArgs e)
    {
        int slot = sender == First ? 0 : 1;
        if (!Ready(slot)) { Notice($"{Sim(slot)}  {Status(slot)}"); return; }
        if (TextTab.IsChecked == true) smsSlot = slot;
        else phoneSlot = slot;
        RefreshLineButtons();
        RefreshDialer();
    }

    private void NextSmsLine(object sender, RoutedEventArgs e)
    {
        int other = 1 - smsSlot;
        if (alpha || !Ready(other)) { Notice($"다른 회선을 선택할 수 없습니다. {Status(other)}"); return; }
        int from = smsSlot;
        Confirm("발신 회선 변경", $"{Sim(from)} 대신 {Sim(other)}에서 이 문자를 보냅니다.", "변경", () => {
            if (!Ready(other)) { Notice("회선 상태가 바뀌었습니다."); return; }
            smsSlot = other;
            RefreshLineButtons();
            RenderBubbles();
        });
    }

    private void UpdateRadio(DeviceState next)
    {
        var old = state;
        state = next;
        if (old.Session == 0 || old.Error != 0 || (!old.Legacy && old.Lines.All(l => l.State != 3))) {
            if (!Ready(phoneSlot) && Ready(1 - phoneSlot) && DialNumber.Text.Length == 0) phoneSlot = 1 - phoneSlot;
            if (!Ready(smsSlot) && Ready(1 - smsSlot) && !composing) smsSlot = 1 - smsSlot;
        }
        if (next.CommandDone && next.CommandError != 0)
            Notice($"{Sim(next.CommandSlot)} 요청 실패  (0x{next.CommandError:X8})");
        else if (next.SwitchError != 0 && next.SwitchError != old.SwitchError)
            Notice("데이터 회선을 변경하지 못했습니다. 기존 연결을 확인하세요.");
        else if (old.Session != 0 && old.DataSlot != next.DataSlot && next.Error == 0)
            Notice($"데이터 회선이 {Sim(next.DataSlot)}로 변경되었습니다.");
        for (int i = 0; i < 2; i++) {
            if (next.At(i).Result != 0 && old.At(i).Result != next.At(i).Result && next.Active == 2 && next.Error == 0)
                Notice($"{Sim(i)} 통화 요청을 완료하지 못했습니다.");
        }
        RefreshLineButtons(); RefreshDialer();
        var line = CurrentLine();
        if (current != null && (line == null || current.Slot != state.Active ||
            old.At(current.Slot).Generation != state.At(current.Slot).Generation)) {
            calls.Insert(0, current);
            if (calls.Count > 128) calls.RemoveAt(calls.Count - 1);
            current = null;
            clock.Stop(); ring.Stop();
            InCall.Visibility = Off;
            Dismiss();
            if (HistoryTab.IsChecked == true) RenderList();
        }
        if (line != null) {
            if (current == null) {
                Dismiss();
                current = new CallEntry(state.Active, line.Number, line.CallState);
                if (line.CallState == 1) {
                    SystemSounds.Asterisk.Play();
                    ring.Start();
                    Restore();
                }
                InCall.Visibility = On;
                clock.Start();
            }
            if (!string.IsNullOrEmpty(line.Number)) current.Peer = line.Number;
            if (line.CallState != 1) ring.Stop();
            if (line.CallState == 3 && !current.Talked) {
                current.Talked = true;
                started = Environment.TickCount64;
            }
            PaintCall();
            AudioButtons();
        }
        systemCalls?.Observe(old, next);
        Title = tray.Text = state.AudioPhase switch {
            2 => "마이크 켜짐 · 전화와 메시지", 3 => "마이크 음소거 · 전화와 메시지", _ => "전화와 메시지"
        };
    }

    private SimState? CurrentLine() => state.Error == 0 && state.Active is 0 or 1 ? state.At(state.Active) : null;
    private void PaintCall()
    {
        var line = CurrentLine();
        if (line == null || current == null) return;
        CallLine.Text = $"{Sim(current.Slot)}    {Status(current.Slot)}";
        Caller.Text = DisplayName(current.Peer);
        var time = TimeSpan.FromMilliseconds(Math.Max(0, Environment.TickCount64 - started));
        Phase.Text = line.CallState switch { 1 => "수신 전화", 2 => "연결 중", 3 => time.ToString(time.TotalHours >= 1 ? @"h\:mm\:ss" : @"mm\:ss"), _ => "종료 중" };
        AcceptColumn.Width = new GridLength(line.CallState == 1 ? 1 : 0, GridUnitType.Star);
        Pickup.Visibility = line.CallState == 1 ? On : Off;
        Hangup.Content = line.CallState == 1 ? "거절" : "통화 종료";
        Hangup.IsEnabled = Pickup.IsEnabled = !state.Busy && line.Pending == 0 && line.CallState != 4;
        MicState.Foreground = state.AudioPhase == 2 ? Blue : Muted;
        MicState.Text = line.CallState != 3 ? "" : state.AudioPhase switch {
            1 => "음성 연결 중", 2 => $"{(state.AudioRoute == 2 ? "스피커" : "유선 이어폰")}  ·  마이크 켜짐",
            3 => "마이크 음소거", _ => state.AudioError switch {
                0 => "출력을 선택하면 마이크가 켜집니다.", 2 => "이어폰과 오디오 장치를 확인하세요.",
                3 => "모뎀이 음성을 시작하지 못했습니다.", 6 => "모뎀 응답 시간이 지났습니다.",
                8 => "음성 종료 확인이 필요합니다.", _ => "음성 연결이 끊겼습니다. 출력을 다시 선택하세요."
            }
        };
    }

    private Button Tile(string glyph, string label, Action action)
    {
        var panel = new StackPanel();
        panel.Children.Add(new TextBlock { FontFamily = Symbol, FontSize = 25, Text = glyph, HorizontalAlignment = HorizontalAlignment.Center });
        panel.Children.Add(new TextBlock { Text = label, FontSize = 14, Margin = new Thickness(0,8,0,0), HorizontalAlignment = HorizontalAlignment.Center });
        var button = new Button { Content = panel, ToolTip = label };
        button.Click += (_, _) => action();
        return button;
    }

    private void AudioButtons()
    {
        AudioKeys.Children.Clear();
        if (CurrentLine()?.CallState != 3) return;
        void Add(string icon, string name, int action)
        {
            var captured = state;
            AudioKeys.Children.Add(Tile(icon, name, () => {
                if (!PhoneInterop.Audio(captured, captured.Active, action)) Notice("통화 상태가 바뀌었습니다.");
            }));
        }
        switch (state.AudioPhase) {
            case 0: Add("\uE7F6", "유선 이어폰", 1); Add("\uE767", "스피커", 2); break;
            case 1: Add("\uE711", "연결 취소", 5); break;
            case 2: Add("\uE720", "음소거", 3); Add("\uE778", "음성 끄기", 5); break;
            case 3: Add("\uE720", "음소거 해제", 4); Add("\uE778", "음성 끄기", 5); break;
        }
    }

    private void OnSystemCallRequest(SystemCallTarget target, SystemCallAction action)
    {
        if (quitting || !running || state.Busy ||
            SystemCallTarget.Read(state) != target || !target.Accepts(action)) return;
        RequestCall(state, target.Slot, action == SystemCallAction.Answer ? Answer : Hang);
    }

    private void PickUp(object sender, RoutedEventArgs e) => RequestCall(state, state.Active, Answer);
    private void HangUp(object sender, RoutedEventArgs e) => RequestCall(state, state.Active, Hang);

    private void RequestCall(DeviceState snap, int slot, int action, string number = "")
    {
        if (slot is < 0 or > 1 || !PhoneInterop.Call(snap, slot, action, number))
            Notice("통화 상태가 달라졌습니다. 회선을 다시 확인하세요.");
    }

    private void Dial(object sender, RoutedEventArgs e)
    {
        var snap = state;
        int slot = phoneSlot;
        var number = Normalize(DialNumber.Text);
        if (!Ready(slot)) { Notice($"{Sim(slot)}  {Status(slot)}"); return; }
        if (snap.At(slot).Ims != 2) { Notice($"{Sim(slot)}의 IMS 등록을 확인하세요."); return; }
        if (!Dialable(number)) { Notice("발신 가능한 전화번호를 입력하세요."); return; }
        Confirm("전화 걸기", $"{Sim(slot)}에서 {number} 번호로 전화를 걸까요?", "통화", () => RequestCall(snap, slot, 1, number));
    }
}
