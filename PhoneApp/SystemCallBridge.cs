// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Channels;
using System.Threading.Tasks;
using System.Windows.Threading;
using Windows.ApplicationModel.Calls;
using Windows.Foundation.Metadata;

namespace Cellular;

// Windows owns the application call session. The modem remains the source
// of call state and the only component that accepts or releases the SIM call.
internal sealed class SystemCallBridge : IDisposable
{
    private sealed class CallIdentity(bool incoming)
    {
        internal readonly bool Incoming = incoming;
        internal readonly string Context = Guid.NewGuid().ToString("N");
    }

    private sealed record Report(CallIdentity Identity, SystemCallTarget Target);

    private readonly Channel<Report?> updates = Channel.CreateBounded<Report?>(
        new BoundedChannelOptions(1) {
            SingleReader = true, SingleWriter = true, FullMode = BoundedChannelFullMode.DropOldest
        });
    private readonly Dispatcher dispatcher;
    private readonly Action<SystemCallTarget, SystemCallAction> request;
    private readonly Action<int> unavailable;
    private Report? desired;
    private bool stopped;

    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    [DllImport("kernel32.dll", ExactSpelling = true)]
    private static extern int GetCurrentPackageFullName(ref uint length, IntPtr fullName);

    private SystemCallBridge(Dispatcher dispatcher, Action<SystemCallTarget, SystemCallAction> request,
                             Action<int> unavailable)
    {
        this.dispatcher = dispatcher;
        this.request = request;
        this.unavailable = unavailable;
        _ = Task.Run(ProcessUpdates);
    }

    internal static SystemCallBridge? Create(Dispatcher dispatcher,
        Action<SystemCallTarget, SystemCallAction> request, Action<int> unavailable)
    {
        uint length = 0;
        const int insufficientBuffer = 122, noPackage = 15700;
        int result = GetCurrentPackageFullName(ref length, IntPtr.Zero);
        if (result == insufficientBuffer)
            return new SystemCallBridge(dispatcher, request, unavailable);
        if (result != noPackage)
            unavailable(unchecked((int)0x80070000) | (result & 0xffff));
        return null;
    }

    // Called on the window thread. Assign the call identity here so a skipped
    // intermediate report cannot merge calls across an observed idle state.
    internal void Observe(DeviceState previous, DeviceState snapshot)
    {
        if (stopped) return;
        Report? next = null;
        Report? current = Volatile.Read(ref desired);
        if (SystemCallTarget.Read(snapshot) is { } target) {
            if (current?.Target == target) return;
            if (current is not null &&
                target.Continues(current.Target, previous.At(target.Slot), snapshot.At(target.Slot))) {
                next = new Report(current.Identity, target);
            } else if (target.Phase is SystemCallPhase.Ringing or SystemCallPhase.Dialing) {
                next = new Report(new CallIdentity(target.Phase == SystemCallPhase.Ringing), target);
            }
        }
        if (current is null && next is null) return;
        Volatile.Write(ref desired, next);
        updates.Writer.TryWrite(next);
    }

    private void PostControl(Report? report, SystemCallAction action)
    {
        if (report is null || !report.Target.Accepts(action) || Volatile.Read(ref stopped)) return;
        dispatcher.BeginInvoke(new Action(() => {
            if (!stopped && ReferenceEquals(report, Volatile.Read(ref desired)))
                request(report.Target, action);
        }));
    }

    private void PostUnavailable(int error) => dispatcher.BeginInvoke(new Action(() => {
        if (!stopped) unavailable(error);
    }));

    private static bool PlatformError(Exception error) =>
        error is COMException or UnauthorizedAccessException or InvalidOperationException or
            ArgumentException or NotImplementedException or NotSupportedException or TypeLoadException;

    private async Task ProcessUpdates()
    {
        CallSession? session = null;
        CallIdentity? failed = null;
        try {
            const string coordinatorClass = "Windows.ApplicationModel.Calls.VoipCallCoordinator";
            if (!ApiInformation.IsMethodPresent(coordinatorClass, "RequestNewAppInitiatedCall")) {
                PostUnavailable(unchecked((int)0x80004001)); // E_NOTIMPL
                return;
            }
            bool hasOutgoingOptions = ApiInformation.IsMethodPresent(coordinatorClass,
                                                                      "RequestNewOutgoingCallWithOptions");
            VoipCallCoordinator? coordinator = null;
            await foreach (var report in updates.Reader.ReadAllAsync().ConfigureAwait(false)) {
                if (Volatile.Read(ref stopped)) break;
                if (!ReferenceEquals(report, Volatile.Read(ref desired))) continue;
                if (session is not null && !ReferenceEquals(session.Identity, report?.Identity)) {
                    session.Close();
                    session = null;
                }
                if (report is null || ReferenceEquals(report.Identity, failed)) continue;
                try {
                    if (session is null) {
                        coordinator ??= VoipCallCoordinator.GetDefault();
                        if (Volatile.Read(ref stopped) ||
                            !ReferenceEquals(report.Identity, Volatile.Read(ref desired)?.Identity))
                            continue;
                        var call = CreateCall(coordinator, report, hasOutgoingOptions);
                        session = new CallSession(report.Identity, call, PostControl);
                        session.Attach();
                    }
                    if (report.Target.Phase == SystemCallPhase.Connected && !session.Connected) {
                        if (session.Identity.Incoming) session.Call.NotifyCallAccepted(VoipPhoneCallMedia.Audio);
                        session.Call.NotifyCallActive();
                        session.Connected = true;
                    }
                    Volatile.Write(ref session.Published, report);
                } catch (Exception error) when (PlatformError(error)) {
                    session?.Close();
                    session = null;
                    coordinator = null;
                    failed = report.Identity;
                    PostUnavailable(error.HResult);
                }
            }
        } catch (Exception error) when (PlatformError(error)) {
            PostUnavailable(error.HResult);
        } finally {
            session?.Close();
        }
    }

    private static VoipPhoneCall CreateCall(VoipCallCoordinator coordinator, Report report,
                                            bool hasOutgoingOptions)
    {
        const string service = "전화와 메시지";
        string line = $"SIM {report.Target.Slot + 1}";
        // Windows can keep a call history. Pass the slot label only.
        if (report.Identity.Incoming)
            return coordinator.RequestNewAppInitiatedCall(report.Identity.Context, line, string.Empty,
                                                          service, VoipPhoneCallMedia.Audio);
        if (hasOutgoingOptions) {
            return coordinator.RequestNewOutgoingCallWithOptions(new OutgoingVoipPhoneCallOptions {
                Context = report.Identity.Context,
                ContactName = line,
                ServiceName = service,
                Media = VoipPhoneCallMedia.Audio
            });
        }
        return coordinator.RequestNewOutgoingCall(report.Identity.Context, line, service, VoipPhoneCallMedia.Audio);
    }

    public void Dispose()
    {
        Volatile.Write(ref stopped, true);
        Volatile.Write(ref desired, null);
        updates.Writer.TryComplete();
    }

    private sealed class CallSession(CallIdentity identity, VoipPhoneCall call,
                                     Action<Report?, SystemCallAction> control)
    {
        internal readonly CallIdentity Identity = identity;
        internal readonly VoipPhoneCall Call = call;
        internal Report? Published;
        internal bool Connected;

        internal void Attach()
        {
            Call.AnswerRequested += Answer;
            Call.RejectRequested += Reject;
            Call.EndRequested += End;
        }

        private void Answer(VoipPhoneCall sender, CallAnswerEventArgs args) =>
            control(Volatile.Read(ref Published), SystemCallAction.Answer);

        private void Reject(VoipPhoneCall sender, CallRejectEventArgs args) =>
            control(Volatile.Read(ref Published), SystemCallAction.Reject);

        private void End(VoipPhoneCall sender, CallStateChangeEventArgs args) =>
            control(Volatile.Read(ref Published), SystemCallAction.End);

        internal void Close()
        {
            Volatile.Write(ref Published, null);
            Cleanup(() => Call.AnswerRequested -= Answer);
            Cleanup(() => Call.RejectRequested -= Reject);
            Cleanup(() => Call.EndRequested -= End);
            Cleanup(Call.NotifyCallEnded);
        }

        private static void Cleanup(Action action)
        {
            try { action(); }
            catch (Exception error) when (PlatformError(error)) { }
        }
    }
}
