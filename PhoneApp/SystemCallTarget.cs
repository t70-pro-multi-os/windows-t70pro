// SPDX-License-Identifier: BSD-2-Clause-Patent
#nullable enable

namespace Cellular;

internal enum SystemCallPhase { Ringing = 1, Dialing = 2, Connected = 3, Ending = 4 }

internal enum SystemCallAction { Answer, Reject, End }

internal readonly record struct SystemCallTarget(
    uint Session,
    int Slot,
    bool Legacy,
    uint Generation,
    uint Sequence,
    SystemCallPhase Phase,
    int Pending)
{
    private const int SimSwitching = 2;

    internal static SystemCallTarget? Read(DeviceState snapshot)
    {
        int slot = snapshot.Active;
        if (snapshot.Session == 0 || (snapshot.Flags & SimSwitching) != 0 ||
            !snapshot.LineReady(slot)) return null;

        SimState active = snapshot.At(slot);
        SystemCallPhase phase = active.CallState switch
        {
            1 => SystemCallPhase.Ringing,
            2 => SystemCallPhase.Dialing,
            3 => SystemCallPhase.Connected,
            4 => SystemCallPhase.Ending,
            _ => 0
        };
        if ((int)phase == 0) return null;

        return new SystemCallTarget(snapshot.Session, slot, snapshot.Legacy,
                                    active.Generation, active.Sequence, phase, active.Pending);
    }

    // Call progress changes the Sequence, Phase and Pending fields. The
    // slot identity remains stable for that call, until the SIM generation
    // changes or the phone session is replaced.
    internal bool SameLine(SystemCallTarget other) =>
        Session == other.Session && Slot == other.Slot && Legacy == other.Legacy &&
        Generation == other.Generation;

    internal bool Continues(SystemCallTarget before, SimState previous, SimState current)
    {
        // A changed known peer or a return to ringing/dialing ends the system session.
        if (!SameLine(before) || unchecked((int)(Sequence - before.Sequence)) < 0 ||
            (previous.Number.Length != 0 && previous.Number != current.Number &&
             Phase != SystemCallPhase.Ending))
            return false;
        return before.Phase == Phase || Phase is SystemCallPhase.Connected or SystemCallPhase.Ending;
    }

    internal bool Accepts(SystemCallAction action)
    {
        if (Pending != 0) return false;
        return action switch
        {
            SystemCallAction.Answer => Phase == SystemCallPhase.Ringing,
            SystemCallAction.Reject => Phase == SystemCallPhase.Ringing,
            SystemCallAction.End => Phase is SystemCallPhase.Dialing or SystemCallPhase.Connected,
            _ => false
        };
    }
}
