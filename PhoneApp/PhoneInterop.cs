// SPDX-License-Identifier: BSD-2-Clause-Patent
#nullable enable

using System;
using System.Runtime.InteropServices;

namespace Cellular;

// Ordinary immutable objects avoid including numbers and message contents in
// a record's generated ToString(). Nothing here stores a borrowed native pointer.
internal sealed class SimState
{
    public int State { get; init; }
    public int Ims { get; init; }
    public int CallState { get; init; }
    public int Pending { get; init; }
    public int Result { get; init; }
    public bool Registered { get; init; }
    public string Number { get; init; } = string.Empty;
    public uint Generation { get; init; }
    public uint Sequence { get; init; }
}

internal sealed class DeviceState
{
    private readonly SimState first;
    private readonly SimState second;

    internal DeviceState() : this(new SimState(), new SimState()) { }
    internal DeviceState(SimState first, SimState second)
    {
        this.first = first;
        this.second = second;
    }

    // A caller changing its array cannot change the line used by a command.
    public SimState[] Lines => [first, second];
    internal SimState At(int slot) => slot == 0 ? first : second;

    internal bool LineReady(int slot) => Error == 0 && slot is 0 or 1 &&
        (Legacy ? slot == 0 : At(slot).State == 3 && (slot == DataSlot || (Flags & 1) != 0));

    internal uint Session { get; init; }
    public int Active { get; init; } = 2;
    public int DataSlot { get; init; }
    public int Flags { get; init; }
    public int AudioPhase { get; init; }
    public int AudioRoute { get; init; }
    public int AudioError { get; init; }
    public int CommandSlot { get; init; }
    public uint Error { get; init; }
    public uint CommandError { get; init; }
    public uint SwitchError { get; init; }
    public bool Busy { get; init; }
    public bool Legacy { get; init; }
    public bool CommandDone { get; init; }
    public bool DataCommand { get; init; }
}

internal sealed class SmsEvent
{
    public int Slot { get; init; }
    public bool Incoming { get; init; }
    public bool Sent { get; init; }
    public bool Draft { get; init; }
    public bool Alpha { get; init; }
    public bool Completed { get; init; }
    public uint Index { get; init; }
    public string Line { get; init; } = string.Empty;
    public string Peer { get; init; } = string.Empty;
    public string Body { get; init; } = string.Empty;
    public int Result { get; init; }
}

internal static class PhoneInterop
{
    internal const int UpdateMessage = 0x8010;
    internal const int TextMessage = 0x8011;

    private const string Dll = "Cellular.Native.dll";
    private const DllImportSearchPath Search = DllImportSearchPath.AssemblyDirectory |
                                               DllImportSearchPath.System32;
    private const int InvalidArgument = unchecked((int)0x80070057);

    // Bridge.c defines the ABI. All flags are 32-bit. The two line records
    // are inline, so neither the driver ABI nor a managed array crosses it.
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct NativeLine
    {
        public int State, Ims, CallState, Pending, Result, Registered;
        public uint Generation, Sequence;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string? Number;

        public readonly SimState Copy() => new()
        {
            State = State, Ims = Ims, CallState = CallState, Pending = Pending, Result = Result,
            Registered = Registered != 0, Number = Number ?? string.Empty,
            Generation = Generation, Sequence = Sequence
        };
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct NativeState
    {
        public NativeLine First, Second;
        public int Active, DataSlot, Flags, AudioPhase, AudioRoute, AudioError, CommandSlot;
        public uint Error, CommandError, SwitchError;
        public int Busy, Legacy, CommandDone, DataCommand;
        public uint Session;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct Target
    {
        public uint Session;
        public int Slot, Legacy;
        public uint Generation, Sequence;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct NativeText
    {
        public IntPtr Line, Peer, Body;
        public int Slot, Sent, Draft, Alpha, Completed;
        public uint Index;
        public int Result;
    }

    private static readonly uint StateSize = (uint)Marshal.SizeOf<NativeState>();
    private static readonly uint TextSize = (uint)Marshal.SizeOf<NativeText>();

    [DefaultDllImportSearchPaths(Search), DllImport(Dll, ExactSpelling = true)]
    private static extern int CellularStart(IntPtr hwnd);

    [DefaultDllImportSearchPaths(Search), DllImport(Dll, ExactSpelling = true)]
    private static extern void CellularStop();

    [DefaultDllImportSearchPaths(Search), DllImport(Dll, ExactSpelling = true)]
    private static extern int CellularRead(out NativeState state, uint size);

    [DefaultDllImportSearchPaths(Search), DllImport(Dll, ExactSpelling = true, CharSet = CharSet.Unicode)]
    private static extern int CellularCall(in Target target, int action, string number);

    [DefaultDllImportSearchPaths(Search), DllImport(Dll, ExactSpelling = true)]
    private static extern int CellularAudio(in Target target, int command);

    [DefaultDllImportSearchPaths(Search), DllImport(Dll, ExactSpelling = true)]
    private static extern int CellularData(in Target target);

    [DefaultDllImportSearchPaths(Search), DllImport(Dll, ExactSpelling = true, CharSet = CharSet.Unicode)]
    private static extern int CellularSend(in Target target, string number, string text);

    [DefaultDllImportSearchPaths(Search), DllImport(Dll, ExactSpelling = true)]
    private static extern int CellularRefresh();

    [DefaultDllImportSearchPaths(Search), DllImport(Dll, ExactSpelling = true)]
    private static extern int CellularReceive(IntPtr borrowed, out NativeText message, uint size);

    internal static bool Start(IntPtr hwnd) => CellularStart(hwnd) != 0;
    internal static void Stop() => CellularStop();

    internal static DeviceState Read()
    {
        if (CellularRead(out NativeState s, StateSize) == 0)
            return new DeviceState { Error = 21 }; // ERROR_NOT_READY
        return new DeviceState(s.First.Copy(), s.Second.Copy())
        {
            Session = s.Session, Active = s.Active, DataSlot = s.DataSlot, Flags = s.Flags,
            AudioPhase = s.AudioPhase, AudioRoute = s.AudioRoute, AudioError = s.AudioError,
            CommandSlot = s.CommandSlot, Error = s.Error, CommandError = s.CommandError,
            SwitchError = s.SwitchError, Busy = s.Busy != 0, Legacy = s.Legacy != 0,
            CommandDone = s.CommandDone != 0, DataCommand = s.DataCommand != 0
        };
    }

    // Keep the exact snapshot from the prompt, including when the user
    // confirms later. The native controller validates it against live state.
    private static bool TryTarget(DeviceState snapshot, int slot, out Target target)
    {
        target = default;
        if (snapshot is null || snapshot.Session == 0 || snapshot.Error != 0 ||
            slot is < 0 or > 1 || (snapshot.Legacy && slot != 0))
            return false;
        SimState line = snapshot.At(slot);
        target = new Target
        {
            Session = snapshot.Session, Slot = slot, Legacy = snapshot.Legacy ? 1 : 0,
            Generation = line.Generation, Sequence = line.Sequence
        };
        return true;
    }

    internal static bool Call(DeviceState snapshot, int slot, int action, string number) =>
        number is not null && !number.Contains('\0') && TryTarget(snapshot, slot, out Target target) &&
        CellularCall(in target, action, number) != 0;

    internal static bool Audio(DeviceState snapshot, int slot, int command) =>
        TryTarget(snapshot, slot, out Target target) && CellularAudio(in target, command) != 0;

    internal static bool Data(DeviceState snapshot, int slot) =>
        TryTarget(snapshot, slot, out Target target) && CellularData(in target) != 0;

    internal static int Send(DeviceState snapshot, int slot, string number, string text)
    {
        if (string.IsNullOrEmpty(number) || string.IsNullOrEmpty(text) ||
            number.Contains('\0') || text.Contains('\0') || !TryTarget(snapshot, slot, out Target target))
            return InvalidArgument;
        return CellularSend(in target, number, text);
    }

    internal static int Refresh() => CellularRefresh();

    // Must run synchronously inside the HWND hook, before returning from
    // TextMessage. Only the resulting managed object can leave the callback.
    internal static SmsEvent? Receive(IntPtr borrowed, bool incoming)
    {
        if (borrowed == IntPtr.Zero || CellularReceive(borrowed, out NativeText m, TextSize) == 0)
            return null;
        return new SmsEvent
        {
            Slot = m.Slot, Incoming = incoming, Sent = m.Sent != 0, Draft = m.Draft != 0,
            Alpha = m.Alpha != 0, Completed = m.Completed != 0, Index = m.Index, Result = m.Result,
            Line = Marshal.PtrToStringUni(m.Line) ?? string.Empty,
            Peer = Marshal.PtrToStringUni(m.Peer) ?? string.Empty,
            Body = Marshal.PtrToStringUni(m.Body) ?? string.Empty
        };
    }
}
