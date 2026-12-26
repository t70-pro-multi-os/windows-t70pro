// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.Threading;
using System.Windows;
using System.Windows.Threading;

namespace Cellular;

public partial class App : Application
{
    private EventWaitHandle? show;
    private RegisteredWaitHandle? watcher;
    private Mutex? owner;

    protected override void OnStartup(StartupEventArgs e)
    {
        base.OnStartup(e);
        owner = new Mutex(false, @"Local\Cellular.Desktop", out bool first);
        show = new EventWaitHandle(false, EventResetMode.AutoReset, @"Local\Cellular.Show");
        if (!first) {
            show.Set();
            Shutdown();
            return;
        }
        var window = new MainWindow();
        MainWindow = window;
        watcher = ThreadPool.RegisterWaitForSingleObject(show, (_, _) => {
            if (!Dispatcher.HasShutdownStarted) Dispatcher.BeginInvoke(new Action(window.Restore));
        }, null, Timeout.Infinite, false);
        window.Show();
    }

    protected override void OnSessionEnding(SessionEndingCancelEventArgs e)
    {
        (MainWindow as MainWindow)?.Disconnect();
        base.OnSessionEnding(e);
    }

    protected override void OnExit(ExitEventArgs e)
    {
        watcher?.Unregister(null);
        show?.Dispose();
        owner?.Dispose();
        base.OnExit(e);
    }
}
