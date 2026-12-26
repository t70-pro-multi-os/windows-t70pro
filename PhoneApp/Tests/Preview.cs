// SPDX-License-Identifier: BSD-2-Clause-Patent
// Optional off-device WPF render. No Show(), HWND hook, native phone or modem.
using System;
using System.IO;
using System.Threading;
using System.Windows;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Threading;

namespace Cellular;

internal static class Preview
{
    [STAThread]
    public static int Main()
    {
        try {
            RenderOptions.ProcessRenderMode = System.Windows.Interop.RenderMode.SoftwareOnly;
            var app = new App();
            app.InitializeComponent();
            var w = new MainWindow();
            w.DrawSamples();
            app.Shutdown();
            return 0;
        } catch (Exception e) {
            File.WriteAllText("preview-error.txt", e.ToString());
            return 1;
        }
    }
}

public partial class MainWindow
{
    internal void DrawSamples()
    {
        void Save(string path) {
            Root.Measure(new Size(374, 646));
            Root.Arrange(new Rect(0, 0, 374, 646));
            Root.UpdateLayout();
            Dispatcher.Invoke(DispatcherPriority.ApplicationIdle, new Action(() => { }));
            var image = new RenderTargetBitmap(748, 1292, 192, 192, PixelFormats.Pbgra32);
            image.Render(Root);
            var encoder = new PngBitmapEncoder();
            encoder.Frames.Add(BitmapFrame.Create(image));
            using var stream = File.Create(path + ".png");
            encoder.Save(stream);
        }
        const string number = "010-0000-0000";
        state = new DeviceState(new SimState { State = 3, Ims = 2, Registered = true },
                                new SimState { State = 3, Ims = 2, Registered = true }) { Flags = 1 };
        running = true;
        phoneSlot = 1;
        favorites[Normalize(number)] = "민서";
        DialNumber.Text = number;
        RefreshLineButtons(); RefreshDialer();
        Save("pad");
        if (!DialButton.IsEnabled || phoneSlot != 1 || Numbers.Children.Count != 12)
            throw new InvalidOperationException("dial target");
        messages.Add(new TextEntry(1, number, "네, 세 시에 만나요.") { Sent = true });
        messages.Add(new TextEntry(1, number, "오늘 세 시에 도서관 앞에서 볼까요?"));
        OpenText(number, 1, false);
        Save("conversation");
        if (smsSlot != 1 || Bubbles.Children.Count != 2) throw new InvalidOperationException("wrong SIM thread");
        OpenPage(TextTab);
        Save("inbox");
        OpenPage(HistoryTab);
        calls.Add(new CallEntry(1, number, 1) { Talked = true });
        calls.Add(new CallEntry(0, "02-000-0000", 1));
        RenderList();
        Save("recent");
        state = new DeviceState(new SimState(), new SimState { State = 3, Registered = true, CallState = 3 }) {
            Active = 1, Flags = 1, AudioRoute = 1, AudioPhase = 2
        };
        current = new CallEntry(1, number, 1) { Talked = true };
        started = Environment.TickCount64 - 78000;
        InCall.Visibility = On;
        PaintCall(); AudioButtons();
        Save("voice");
        if (AudioKeys.Children.Count != 2 || Pickup.Visibility != Off || !MicState.Text.Contains("켜짐"))
            throw new InvalidOperationException("speech controls");
        state = new DeviceState(new SimState { State = 3, Registered = true, CallState = 1 }, new SimState()) { Active = 0 };
        current = new CallEntry(0, number, 1);
        PaintCall(); AudioButtons();
        Save("incoming");
        if (Pickup.Visibility != On || AudioKeys.Children.Count != 0)
            throw new InvalidOperationException("incoming call controls");
        running = false;
        Disconnect();
    }
}
