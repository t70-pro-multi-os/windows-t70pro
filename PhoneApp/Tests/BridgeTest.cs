// SPDX-License-Identifier: BSD-2-Clause-Patent
#nullable enable
using System;
using System.Runtime.InteropServices;
using System.Runtime.CompilerServices;
using Cellular;
using static Cellular.PhoneInterop;

internal static class BridgeTest
{
    private const string Dll = "Cellular.Native.dll";
    [DllImport(Dll)] private static extern void BridgeScenario(int scenario);
    [DllImport(Dll)] private static extern int BridgeCount(int which);
    [DllImport(Dll)] private static extern IntPtr BridgeBorrow(int kind);

    private static int checks;
    private static void Check(bool condition, [CallerLineNumber] int line = 0)
    {
        ++checks;
        if (!condition) throw new InvalidOperationException($"Bridge assertion failed at line {line}");
    }

    private static void Reject(DeviceState snapshot, int slot)
    {
        int count = BridgeCount(5) + BridgeCount(6) + BridgeCount(7) + BridgeCount(8);
        Check(!Call(snapshot, slot, 1, "+123"));
        Check(!Audio(snapshot, slot, 3));
        Check(!Data(snapshot, slot));
        Check(Send(snapshot, slot, "+123", "가나다") < 0);
        Check(count == BridgeCount(5) + BridgeCount(6) + BridgeCount(7) + BridgeCount(8));
    }

    private static void Main()
    {
        BridgeScenario(0);
        Check(UpdateMessage == 0x8010 && TextMessage == 0x8011);
        Check(Read().Error != 0 && Refresh() < 0);
        Check(!Start(IntPtr.Zero) && !Start(7));
        Check(!Start(9) && BridgeCount(2) == 0);
        Check(Start(1) && BridgeCount(2) == 1);
        Check(Refresh() == 0 && BridgeCount(2) == 2 && BridgeCount(4) == 1);
        Check(Start(1) && !Start(2) && BridgeCount(0) == 2 && BridgeCount(2) == 2);
        DeviceState original = Read();
        Check(original.Lines.Length == 2 && original.Active == 2 && original.DataSlot == 0);
        Check(original.Flags == 1 && !original.Legacy && !original.Busy && !original.CommandDone);
        Check(original.AudioPhase == 3 && original.AudioRoute == 2 && original.AudioError == 5);
        Check(original.Error == 0 && original.SwitchError == 0xf0010002);
        SimState second = original.Lines[1];
        Check(second.State == 3 && second.Ims == 2 && second.CallState == 0 && second.Pending == 0);
        Check(second.Number == "+123" && second.Registered && second.Result == 11);
        Check(second.Sequence == 0x80000002 && second.Generation == 0xf0000022);
        original.Lines[1] = original.Lines[0];
        Check(original.Lines[1] == second);
        Reject(original, -1);
        Reject(original, 2);
        Reject(new DeviceState(), 0);
        Check(!Call(original, 1, 1, "+123\0x") && !Call(original, 1, 1, "#123"));
        Check(!Call(original, 1, 9, "") && !Call(original, 1, 2, ""));
        Check(Call(original, 1, 1, "(+1) 2-3") && Call(original, 0, 4, ""));
        Check(!Audio(original, 1, 0) && !Audio(original, 1, 6));
        Check(Data(original, 1) && !Data(original, 0));

        BridgeScenario(1); // replacement SIM
        Reject(original, 1);
        BridgeScenario(2); // different call sequence
        Check(!Call(original, 1, 1, "+123") && !Audio(original, 1, 3));
        BridgeScenario(3); // legacy SIM1 and dual-SIM slot zero both have generation 0
        Reject(original, 0);
        DeviceState legacy = Read();
        Check(legacy.Legacy && Call(legacy, 0, 1, "+123"));
        Reject(legacy, 1);
        BridgeScenario(0);
        Reject(legacy, 0);
        BridgeScenario(4); // PhoneRead consumes a completion during preflight
        Reject(original, 1);
        DeviceState completion = Read();
        Check(completion.CommandDone && completion.DataCommand && completion.CommandSlot == 1);
        Check(completion.CommandError == 0xf0020003 && !Read().CommandDone);
        BridgeScenario(5);
        DeviceState talking = Read();
        Check(talking.Active == 1 && talking.Lines[1].CallState == 3);
        Check(Audio(talking, 1, 3) && Call(talking, 1, 3, ""));
        Check(Send(talking, 1, "+123", "가나다") < 0);
        BridgeScenario(6);
        Reject(original, 1);
        BridgeScenario(7);
        Check(!Data(original, 1) && Send(original, 1, "+123", "가나다") < 0);
        BridgeScenario(8);
        Reject(original, 1);
        Check(Read().Error == 0xf0030004 && Read().Lines[1].Number.Length == 0);
        BridgeScenario(9);
        Reject(original, 1);
        BridgeScenario(10);
        Check(Call(Read(), 1, 2, ""));
        BridgeScenario(11);
        Check(Read().Lines[1].Pending == 4 && Send(original, 1, "+123", "가나다") < 0);
        BridgeScenario(12); // wrong thread
        Reject(original, 1);
        Check(Read().Error != 0 && Refresh() < 0 && Receive(BridgeBorrow(1), true) is null);
        Stop();
        Check(BridgeCount(1) == 0);
        BridgeScenario(13);
        Check(Refresh() == 0 && BridgeCount(3) == 1 && BridgeCount(2) == 3);
        BridgeScenario(14);
        Check(Read().DataSlot == 1 && !Data(original, 1));

        BridgeScenario(0);
        Check(Send(original, 1, "+123\0x", "가나다") < 0 && Send(original, 1, "+123", "가나다\0x") < 0);
        Check(BridgeCount(8) == 0);
        Check(Send(original, 1, "+123", "거절") < 0 && BridgeCount(8) == 1);
        Check(Send(original, 1, "+1(2)-3", "가나다") == 0 && BridgeCount(8) == 2);
        Check(Receive(BridgeBorrow(5), false) is { Slot: 0, Completed: true });
        Check(!Data(original, 1) && BridgeCount(8) == 2);
        Check(Send(original, 1, "+123", "가나다") < 0 && !Data(original, 1));
        BridgeScenario(13);
        Check(Refresh() < 0 && BridgeCount(3) == 1); // preserve the pending completion
        Check(Receive(0, true) is null && Receive(123, true) is null);
        Check(Receive(BridgeBorrow(3), true) is null);
        IntPtr borrowed = BridgeBorrow(1);
        SmsEvent? incoming = Receive(borrowed, true);
        BridgeBorrow(0); // overwrite all native strings immediately
        Check(Receive(borrowed, true) is null);
        Check(incoming is { Incoming: true, Slot: 1, Index: 0xf0000005, Alpha: true,
                            Sent: false, Draft: false, Completed: false });
        Check(incoming is { Body: "가나다", Peer: "TEST", Line: "합성 알림" });
        Check(Receive(BridgeBorrow(4), false) is { Incoming: false, Sent: true, Draft: true });
        SmsEvent? done = Receive(BridgeBorrow(2), false);
        Check(done is { Completed: true, Slot: 1, Result: < 0, Body: "", Peer: "" });
        Check(Data(original, 1));
        Stop();
        Stop();
        Check(BridgeCount(1) == 1 && BridgeCount(3) == 2);
        Check(Receive(BridgeBorrow(1), true) is null && Read().Error != 0);
        Check(Start(1));
        Reject(original, 1); // stale snapshot after restart
        Check(Call(Read(), 1, 1, "+123"));
        Stop();
        Console.WriteLine($".NET 10 managed/native bridge passed {checks} checks");
    }
}
