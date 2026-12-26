// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.Linq;
using System.Media;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Shapes;

namespace Cellular;

public partial class MainWindow
{
    private void UpdateUnread()
    {
        int n = messages.Count(m => m.Unread);
        TextTab.Content = n > 0 ? $"메시지 {n}" : "메시지";
    }

    private void OnText(SmsEvent sms)
    {
        if (sms.Slot is < 0 or > 1) return;
        if (sms.Completed) {
            if (outgoing is {} pending && pending.Slot == sms.Slot) {
                outgoing = null;
                if (sms.Result >= 0) {
                    pending.At = DateTimeOffset.Now;
                    messages.Insert(0, pending);
                    drafts.Remove((pending.Slot, pending.Peer));
                    if (composing && peer == pending.Peer && smsSlot == pending.Slot && Draft.Text == pending.Body)
                        Draft.Clear();
                }
                MessageState.Text = sms.Result >= 0 ? "보냄" : "전송 실패";
            }
            Notice($"{Sim(sms.Slot)}   {sms.Line}");
        } else if (string.IsNullOrEmpty(sms.Peer)) {
            Notice($"{Sim(sms.Slot)}   {sms.Line}");
            return;
        } else {
            bool visible = composing && peer == sms.Peer && smsSlot == sms.Slot && IsActive && state.Active == 2;
            var item = new TextEntry(sms.Slot, sms.Peer, sms.Body) {
                Alpha = sms.Alpha, Sent = sms.Sent, Draft = sms.Draft, Index = sms.Index,
                At = sms.Incoming ? DateTimeOffset.Now : null, Unread = sms.Incoming && !visible
            };
            if (sms.Index is > 0 and < uint.MaxValue) {
                var previous = messages.Find(m => m.Slot == sms.Slot && m.Index == sms.Index);
                if (previous != null && previous.Body == item.Body && previous.Peer == item.Peer &&
                    previous.Sent == item.Sent && !sms.Incoming) return;
                if (previous != null) messages.Remove(previous);
            }
            messages.Insert(0, item);
            if (sms.Incoming && !visible && state.Active == 2) {
                SystemSounds.Asterisk.Play();
                if (IsActive) Notice($"{Sim(sms.Slot)}에 새 메시지가 도착했습니다.");
                else tray.ShowBalloonTip(3500, "메시지", $"{Sim(sms.Slot)}에 새 메시지가 도착했습니다.",
                                         System.Windows.Forms.ToolTipIcon.Info);
            }
        }
        while (messages.Count > 128) messages.RemoveAt(messages.Count - 1);
        UpdateUnread(); UpdateSend();
        if (composing) RenderBubbles();
        else if (TextTab.IsChecked == true) RenderList();
    }

    private void RenderBubbles()
    {
        Bubbles.Children.Clear();
        var thread = messages.Where(t => t.Slot == smsSlot && t.Peer == peer).Reverse();
        foreach (var m in thread) {
            if (IsActive && state.Active == 2) m.Unread = false;
            var fill = m.Sent ? new SolidColorBrush(Color.FromRgb(0, 77, 133)) : (Brush)FindResource("Accent");
            var cluster = new StackPanel {
                Margin = m.Sent ? new Thickness(48,6,0,2) : new Thickness(0,6,48,2),
                HorizontalAlignment = m.Sent ? HorizontalAlignment.Right : HorizontalAlignment.Left
            };
            var text = new StackPanel { Margin = new Thickness(11,7,11,6) };
            text.Children.Add(new TextBlock { Text = m.Body, FontSize = 17, TextWrapping = TextWrapping.Wrap });
            string label = m.Draft ? "임시 저장" : m.Sent ? "보냄" : "받음";
            var subtitle = Label(m.At is {} at ? $"{label}  ·  {at.ToLocalTime():HH:mm}" : label, 12, Brushes.White);
            subtitle.Opacity = .8;
            subtitle.Margin = new Thickness(0,5,0,0);
            text.Children.Add(subtitle);
            var tail = new Polygon {
                Fill = fill, Width = 13, Height = 8, Stretch = Stretch.Fill,
                HorizontalAlignment = m.Sent ? HorizontalAlignment.Right : HorizontalAlignment.Left,
                Margin = new Thickness(12,0,12,0),
                Points = m.Sent ? new PointCollection { new(0,0), new(13,0), new(13,8) } :
                                  new PointCollection { new(0,0), new(0,8), new(13,8) }
            };
            if (!m.Sent) cluster.Children.Add(tail);
            cluster.Children.Add(new Border { Background = fill, Child = text });
            if (m.Sent) cluster.Children.Add(tail);
            Bubbles.Children.Add(cluster);
        }
        UpdateUnread();
        BubblesScroll.ScrollToEnd();
    }

    private void RememberDraft()
    {
        var key = (smsSlot, peer);
        if (string.IsNullOrEmpty(Draft.Text)) drafts.Remove(key);
        else {
            if (drafts.Count >= 32 && !drafts.ContainsKey(key)) drafts.Remove(drafts.Keys.First());
            drafts[key] = Draft.Text;
        }
    }

    private void OpenText(string number, int slot, bool readOnly)
    {
        Dismiss();
        smsSlot = slot;
        peer = number;
        alpha = readOnly;
        composing = true;
        Home.Visibility = Off; Thread.Visibility = On;
        bool fresh = number.Length == 0;
        RecipientField.Visibility = fresh ? On : Off;
        PeerTitle.Text = fresh ? "새 메시지" : DisplayName(number);
        Recipient.Text = number;
        Draft.IsReadOnly = readOnly;
        Draft.Text = drafts.TryGetValue((smsSlot, peer), out string? value) ? value : "";
        TextSim.IsEnabled = !readOnly;
        Hint.Text = readOnly ? "읽기 전용 메시지" : "메시지 입력";
        TextToCall.IsEnabled = Dialable(number) && !alpha;
        RefreshLineButtons(); RenderBubbles(); UpdateSend();
        if (fresh) Recipient.Focus(); else if (!readOnly) Draft.Focus();
    }

    private void FromDialer(object sender, RoutedEventArgs e)
    {
        var n = Normalize(DialNumber.Text);
        if (n.Length > 0 && !Dialable(n)) { Notice("전화번호를 확인하세요."); return; }
        OpenText(n, phoneSlot, false);
    }
    private void FromThread(object sender, RoutedEventArgs e) => EnterNumber(peer, smsSlot);
    private void RecipientChanged(object sender, TextChangedEventArgs e)
    {
        if (!composing || !IsLoaded) return;
        peer = Normalize(Recipient.Text);
        TextToCall.IsEnabled = !alpha && Dialable(peer);
        RenderBubbles(); UpdateSend();
    }
    private void DraftChanged(object sender, TextChangedEventArgs e) { if (IsLoaded) UpdateSend(); }
    private void UpdateSend()
    {
        if (Hint == null) return;
        Hint.Visibility = Draft.Text.Length == 0 ? On : Off;
        SendButton.IsEnabled = outgoing == null && !alpha && Dialable(peer) && Draft.Text.Length > 0;
        MessageState.Text = outgoing != null ? "보내는 중" : Draft.Text.Length == 0 ? "" : $"{Draft.Text.Length}자";
    }
    private void LoadSms(object sender, RoutedEventArgs e)
    {
        if (!running) Connect();
        if (running && PhoneInterop.Refresh() < 0) Notice("문자를 불러오지 못했습니다. SIM 상태를 확인하세요.");
    }

    private void Send(object sender, RoutedEventArgs e)
    {
        if (!SendButton.IsEnabled || outgoing != null) return;
        var snap = state;
        int slot = smsSlot;
        string n = Normalize(peer), body = Draft.Text;
        if (!Ready(slot)) { Notice($"{Sim(slot)}  {Status(slot)}"); return; }
        Confirm("문자 보내기", $"{Sim(slot)}에서 {n} 번호로 보낼까요?\n긴 문자는 여러 건으로 나뉘며 건별 요금이 발생할 수 있습니다.", "보내기", () => {
            if (outgoing != null || Normalize(peer) != n || slot != smsSlot || Draft.Text != body) return;
            outgoing = new TextEntry(slot, n, body) { Sent = true };
            int result = PhoneInterop.Send(snap, slot, n, body);
            if (result < 0) {
                outgoing = null;
                Notice(result == unchecked((int)0x80070057) ? "전화번호와 문자를 확인하세요. 이모지는 지원하지 않습니다." :
                        $"문자를 보낼 수 없습니다. (0x{result:X8})");
            }
            UpdateSend();
        });
    }
}
