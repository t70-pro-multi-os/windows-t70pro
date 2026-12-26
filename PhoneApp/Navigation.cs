// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.Linq;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media;

namespace Cellular;

public partial class MainWindow
{
    private static TextBlock Label(string text, double size, Brush color) =>
        new() { Text = text, FontSize = size, Foreground = color, TextTrimming = TextTrimming.CharacterEllipsis };

    private void InitPad()
    {
        string[] letters = ["", "ABC", "DEF", "GHI", "JKL", "MNO", "PQRS", "TUV", "WXYZ", "", "+", ""];
        for (int i = 0; i < 12; i++) {
            string digit = "123456789*0#"[i].ToString();
            var button = new Button { Tag = digit, Padding = new Thickness(0), ToolTip = digit };
            var cluster = new StackPanel { Orientation = Orientation.Horizontal, HorizontalAlignment = HorizontalAlignment.Center };
            var key = Label(digit, 32, Brushes.White);
            key.FontFamily = new FontFamily("Segoe UI Light");
            key.FontWeight = FontWeights.Light;
            key.VerticalAlignment = VerticalAlignment.Center;
            var legend = Label(letters[i], i == 10 ? 20 : 13, Muted);
            if (i == 0) {
                // The two reels beside 1 share a baseline with the other legends.
                var reels = new System.Windows.Shapes.Path {
                    Data = Geometry.Parse("M 3,6 A 3,3 0 1 1 3,0 A 3,3 0 0 1 3,6 L 13,6 A 3,3 0 1 1 13,0 A 3,3 0 0 1 13,6"),
                    Stroke = Muted, StrokeThickness = 1, Margin = new Thickness(5,12,0,0), VerticalAlignment = VerticalAlignment.Center
                };
                cluster.Children.Add(key);
                cluster.Children.Add(reels);
            }
            legend.VerticalAlignment = VerticalAlignment.Center;
            legend.Margin = new Thickness(4, 10, 0, 0);
            if (i != 0) cluster.Children.Add(key);
            if (letters[i].Length != 0) cluster.Children.Add(legend);
            button.Content = cluster;
            button.PreviewMouseLeftButtonDown += HoldBegin;
            button.PreviewMouseLeftButtonUp += HoldEnd;
            button.LostMouseCapture += HoldEnd;
            button.Click += (_, _) => { if (!held) Insert(digit); held = false; };
            Numbers.Children.Add(button);
        }
    }
    private void HoldBegin(object sender, MouseButtonEventArgs e)
    {
        heldKey = (string)((Button)sender).Tag;
        held = false;
        if (heldKey is "delete" or "0") hold.Start();
    }
    private void HoldEnd(object sender, MouseEventArgs e) => hold.Stop();
    private void Insert(string digit)
    {
        if (DialNumber.Text.Length >= DialNumber.MaxLength) return;
        int at = DialNumber.IsKeyboardFocused ? DialNumber.CaretIndex : DialNumber.Text.Length;
        DialNumber.Text = DialNumber.Text.Insert(at, digit);
        DialNumber.CaretIndex = at + 1;
    }

    private void EraseNumber(object sender, RoutedEventArgs e)
    {
        if (!held && DialNumber.Text.Length > 0) DialNumber.Text = DialNumber.Text[..^1];
        held = false;
    }
    private void NumberChanged(object sender, TextChangedEventArgs e) { if (IsLoaded) RefreshDialer(); }
    private void RefreshDialer()
    {
        string n = Normalize(DialNumber.Text);
        DialNumber.FontSize = n.Length > 16 ? 17 : n.Length > 11 ? 22 : 28;
        string? best = n.Length == 0 ? null :
            favorites.Keys.Concat(calls.Select(c => c.Peer)).FirstOrDefault(x => x.StartsWith(n, StringComparison.Ordinal));
        MatchText.Text = best == null ? "" : favorites.TryGetValue(best, out var name) ? $"{name}   {(best == n ? DialNumber.Text : best)}" : best;
        Suggestion.Tag = best;
        Suggestion.IsEnabled = best != null;
        PinNumber.IsEnabled = Dialable(n);
        PinNumber.Content = favorites.ContainsKey(n) ? "\uE735" : "\uE74E";
        PinNumber.ToolTip = favorites.ContainsKey(n) ? "단축번호에서 제거" : "단축번호에 저장";
        DialButton.IsEnabled = Dialable(n) && !state.Busy && state.Active == 2 && (state.Flags & 2) == 0;
    }
    private void UseSuggestion(object sender, RoutedEventArgs e)
    {
        if (Suggestion.Tag is string n) DialNumber.Text = n;
    }

    private void Favorite(object sender, RoutedEventArgs e)
    {
        var n = Normalize(DialNumber.Text);
        if (!Dialable(n)) return;
        if (favorites.ContainsKey(n)) {
            Confirm("단축번호에서 제거", DisplayName(n), "제거", () => { favorites.Remove(n); RefreshDialer(); });
            return;
        }
        BeginSheet("단축번호 추가", $"{n}\n앱을 완전히 종료할 때까지 보관합니다.");
        var input = new TextBox { Style = (Style)FindResource("Box"), MaxLength = 40, Margin = new Thickness(0,2,0,16) };
        Actions.Children.Add(input);
        Pair("저장", () => {
            favorites[n] = string.IsNullOrWhiteSpace(input.Text) ? n : input.Text.Trim();
            RefreshDialer();
            Notice("단축번호에 저장했습니다.");
        });
        input.Focus();
    }

    private void Navigate(object sender, RoutedEventArgs e) => OpenPage((RadioButton)sender);
    private void ShowHistory(object sender, RoutedEventArgs e) => OpenPage(HistoryTab);
    private void OpenPage(RadioButton page)
    {
        if (state.Active != 2) return;
        if (composing) RememberDraft();
        composing = false;
        page.IsChecked = true;
        Home.Visibility = On; Thread.Visibility = Off;
        Dialer.Visibility = page == DialTab ? On : Off;
        Library.Visibility = page == DialTab ? Off : On;
        Filter.Visibility = Off;
        Filter.Clear();
        LibraryScroll.ScrollToHome();
        RefreshLineButtons();
        RefreshDialer();
        if (page != DialTab) RenderList();
    }

    private Button IconButton(string symbol, string label, Action work)
    {
        var button = new Button { Style = (Style)FindResource("Icon"), Content = symbol, ToolTip = label };
        System.Windows.Automation.AutomationProperties.SetName(button, label);
        button.Click += (_, _) => work();
        return button;
    }

    private void AddRow(string title, string subtitle, string initials, bool highlighted, Action select, Action? shortcut = null)
    {
        var grid = new Grid { Margin = new Thickness(14,6,7,6) };
        grid.ColumnDefinitions.Add(new ColumnDefinition());
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        var row = new DockPanel();
        var avatar = new Border { Background = (Brush)FindResource("Surface"), Width = 50, Height = 50,
            CornerRadius = new CornerRadius(25), Margin = new Thickness(0,0,13,0), VerticalAlignment = VerticalAlignment.Center };
        var monogram = Label(initials.Length == 0 ? "\uE77B" : initials, 21, Muted);
        if (initials.Length == 0) monogram.FontFamily = Symbol;
        monogram.HorizontalAlignment = HorizontalAlignment.Center;
        monogram.VerticalAlignment = VerticalAlignment.Center;
        avatar.Child = monogram;
        row.Children.Add(avatar);
        var details = new StackPanel { VerticalAlignment = VerticalAlignment.Center };
        var heading = Label(title, 19, highlighted ? Blue : Brushes.White);
        if (highlighted) heading.FontWeight = FontWeights.SemiBold;
        details.Children.Add(heading);
        var sub = Label(subtitle, 14, highlighted ? Blue : Muted);
        sub.Margin = new Thickness(0,1,0,0);
        details.Children.Add(sub);
        row.Children.Add(details);
        var hit = new Button { Content = row, Padding = new Thickness(0,5,0,5), HorizontalContentAlignment = HorizontalAlignment.Stretch };
        hit.Click += (_, _) => select();
        grid.Children.Add(hit);
        if (shortcut != null) {
            var action = IconButton("\uE8BD", "메시지 쓰기", shortcut);
            Grid.SetColumn(action,1); grid.Children.Add(action);
        }
        Rows.Children.Add(grid);
    }

    private void RenderList()
    {
        Rows.Children.Clear();
        ListCommands.Children.Clear();
        string query = Filter.Text.Trim();
        bool Contains(string text) => text.Contains(query, StringComparison.CurrentCultureIgnoreCase);
        string Initial(string number) => favorites.TryGetValue(Normalize(number), out var s) && s.Length != 0
            ? System.Globalization.StringInfo.GetNextTextElement(s) : "";
        string empty;
        if (TextTab.IsChecked == true) {
            empty = "아직 대화가 없습니다.";
            var header = Label("대화", 16, Brushes.White);
            header.FontWeight = FontWeights.SemiBold; header.Margin = new Thickness(15,2,0,8);
            Rows.Children.Add(header);
            foreach (var group in messages.GroupBy(m => (m.Slot, m.Peer))) {
                if (!Contains(DisplayName(group.Key.Peer)) && !group.Any(m => Contains(m.Body) || Contains(m.Peer))) continue;
                var m = group.First();
                string when = m.At is {} at ? "  ·  " + at.ToLocalTime().ToString("HH:mm") : "";
                AddRow(DisplayName(m.Peer), $"{Sim(m.Slot)}{when}   {m.Body.Replace('\n',' ')}", Initial(m.Peer),
                       group.Any(t => t.Unread), () => OpenText(m.Peer, m.Slot, m.Alpha));
            }
            ListCommands.Children.Add(IconButton("\uE710", "새 메시지", () => OpenText("", smsSlot, false)));
            ListCommands.Children.Add(IconButton("\uE72C", "문자 불러오기", () => LoadSms(this, new RoutedEventArgs())));
        } else if (SpeedTab.IsChecked == true) {
            empty = "전화번호판에서 저장한 단축번호가 여기에 표시됩니다.";
            foreach (var entry in favorites.Where(f => Contains(f.Key) || Contains(f.Value)).OrderBy(f => f.Value)) {
                AddRow(entry.Value, entry.Key, Initial(entry.Key), false,
                    () => EnterNumber(entry.Key, phoneSlot), () => OpenText(entry.Key, smsSlot, false));
            }
            ListCommands.Children.Add(IconButton("\uE710", "번호 추가", () => { OpenPage(DialTab); DialNumber.Focus(); }));
        } else {
            empty = "걸거나 받은 전화가 여기에 표시됩니다.";
            foreach (var c in calls.Where(c => Contains(c.Peer) || Contains(DisplayName(c.Peer)))) {
                bool missed = c.First == 1 && !c.Talked;
                string kind = missed ? "부재중 전화" : c.First == 2 ? "발신" : "수신";
                var local = c.At.ToLocalTime();
                string time = local.Date == DateTime.Today ? local.ToString("HH:mm") : local.ToString("MM/dd HH:mm");
                AddRow(DisplayName(c.Peer), $"{Sim(c.Slot)}   ·   {kind}   {time}", Initial(c.Peer), missed,
                    () => EnterNumber(c.Peer, c.Slot), Dialable(c.Peer) ? () => OpenText(c.Peer, c.Slot, false) : null);
            }
            ListCommands.Children.Add(IconButton("\uE75F", "전화번호판", () => OpenPage(DialTab)));
        }
        if (Rows.Children.Count == (TextTab.IsChecked == true ? 1 : 0)) {
            var label = Label(query == "" ? empty : "검색 결과가 없습니다.", 18, Muted);
            label.TextWrapping = TextWrapping.Wrap; label.Margin = new Thickness(16,24,16,10);
            Rows.Children.Add(label);
        }
        ListCommands.Children.Add(IconButton("\uE721", "검색", () => {
            Filter.Visibility = Filter.IsVisible ? Off : On;
            if (Filter.Visibility == On) Filter.Focus(); else Filter.Clear();
        }));
        ListCommands.Children.Add(IconButton("\uE712", "더 보기", () => Options(this, new RoutedEventArgs())));
    }

    private void EnterNumber(string number, int slot)
    {
        if (!Dialable(number)) { Notice("이 번호로 전화를 걸 수 없습니다."); return; }
        phoneSlot = slot;
        DialNumber.Text = number;
        OpenPage(DialTab);
    }
    private void SearchChanged(object sender, TextChangedEventArgs e)
    {
        if (IsLoaded && Library.IsVisible) RenderList();
    }

    private void BeginSheet(string title, string info)
    {
        hold.Stop();
        Actions.Children.Clear();
        SheetTitle.Text = title;
        SheetInfo.Text = info;
        Sheet.Visibility = On;
        Notification.Visibility = Off;
        Home.IsEnabled = Thread.IsEnabled = InCall.IsEnabled = false;
        Sheet.Focus();
    }
    private void Dismiss()
    {
        Sheet.Visibility = Off;
        Home.IsEnabled = Thread.IsEnabled = InCall.IsEnabled = true;
        Actions.Children.Clear();
    }
    private Button Choice(string text, Action callback, bool main = false)
    {
        var b = new Button { Style = (Style)FindResource("BarText"), Content = text };
        if (main) b.Background = (Brush)FindResource("Accent");
        b.Click += (_, _) => { Dismiss(); callback(); };
        return b;
    }
    private void Pair(string label, Action accepted)
    {
        var group = new System.Windows.Controls.Primitives.UniformGrid { Rows = 1 };
        group.Children.Add(Choice(label, accepted, true));
        var cancel = Choice("취소", () => { });
        group.Children.Add(cancel);
        Actions.Children.Add(group);
        cancel.Focus();
    }
    private void Confirm(string title, string message, string accept, Action callback)
    {
        BeginSheet(title, message);
        Pair(accept, callback);
    }
    private void LightDismiss(object sender, MouseButtonEventArgs e)
    {
        if (e.OriginalSource == Sheet) Dismiss();
    }

    private void Options(object sender, RoutedEventArgs e)
    {
        string Line(int i)
        {
            var sim = state.At(i);
            var ims = sim.Ims == 2 ? "IMS 등록됨" : sim.Ims == 1 ? "IMS 미등록" : "IMS 확인 전";
            return $"{Sim(i)}   {Status(i)}   {ims}";
        }
        var snap = state;
        int target = 1 - snap.DataSlot;
        bool connected = (snap.Flags & 4) != 0;
        string data = snap.Error != 0 || snap.Legacy || (snap.SwitchError != 0 && (snap.Flags & 1) == 0)
            ? "확인 필요" : Sim(snap.DataSlot);
        BeginSheet("회선 설정", $"{Line(0)}\n{Line(1)}\n\n데이터   {data}" +
            (connected ? "   ·   전환 전 셀룰러 데이터를 끊으세요." : ""));
        var switcher = Choice($"{Sim(target)} 데이터로 변경", () =>
            Confirm("데이터 회선 변경", $"{Sim(target)}의 데이터 요금제가 적용됩니다.", "변경", () => {
                if (!PhoneInterop.Data(snap, target)) Notice("데이터를 바꿀 수 없습니다. 연결과 SIM 상태를 확인하세요.");
            }));
        switcher.IsEnabled = !snap.Legacy && Ready(target) && (snap.Flags & 7) == 1 && !snap.Busy && snap.Active == 2;
        Actions.Children.Add(switcher);
        Actions.Children.Add(Choice("회선 상태 새로 고침", () => {
            if (!running) Connect();
            if (running) RequestCall(snap, composing || TextTab.IsChecked == true ? smsSlot : phoneSlot, 4);
        }));
        if (!composing && (TextTab.IsChecked == true || HistoryTab.IsChecked == true)) {
            bool sms = TextTab.IsChecked == true;
            Actions.Children.Add(Choice(sms ? "대화 목록 비우기" : "통화 기록 지우기", () =>
                Confirm("목록 지우기", "앱에 표시된 기록만 지웁니다.", "지우기", () => {
                    if (sms) { messages.Clear(); UpdateUnread(); } else calls.Clear();
                    RenderList();
                })));
        }
        Actions.Children.Add(Choice("수신 대기 안 함 · 완전히 종료", ExitApp));
        Actions.Children.Add(Choice("닫기", () => { }));
    }

    private void Back(object sender, RoutedEventArgs e)
    {
        if (Sheet.Visibility == On) Dismiss();
        else if (state.Active < 2) WindowState = WindowState.Minimized;
        else if (composing) OpenPage(TextTab);
        else if (Filter.IsVisible) { Filter.Clear(); Filter.Visibility = Off; }
        else if (DialTab.IsChecked != true) OpenPage(DialTab);
        else Close();
    }

    private void HandleKeys(object sender, KeyEventArgs e)
    {
        if (e.Key == Key.Escape) { Back(sender, e); e.Handled = true; return; }
        if (Sheet.IsVisible || state.Active < 2 || !Dialer.IsVisible || DialNumber.IsKeyboardFocusWithin) return;
        if (e.Key == Key.Back) { EraseNumber(sender, e); e.Handled = true; }
        else if (e.Key is >= Key.NumPad0 and <= Key.NumPad9) { Insert(((int)e.Key - (int)Key.NumPad0).ToString()); e.Handled = true; }
        else if (e.Key is >= Key.D0 and <= Key.D9) {
            int n = (int)e.Key - (int)Key.D0;
            Insert(Keyboard.Modifiers == ModifierKeys.Shift && n == 3 ? "#" :
                   Keyboard.Modifiers == ModifierKeys.Shift && n == 8 ? "*" : n.ToString());
            e.Handled = true;
        } else if (e.Key is Key.OemPlus or Key.Add) { Insert("+"); e.Handled = true; }
    }
}
