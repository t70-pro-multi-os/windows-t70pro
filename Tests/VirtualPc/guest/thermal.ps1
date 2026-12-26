# SPDX-License-Identifier: BSD-2-Clause-Patent
# Read the virtual tablet's normal driver interfaces. The host changes the
# temperature in QEMU. This script never writes a policy or sensor value.
param([Parameter(Mandatory)][ValidateRange(30,900)][int]$RunSeconds)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'Collect-T70Cpu.ps1')
$out = Join-Path $PSScriptRoot 'out'
$report = [IO.StreamWriter]::new((Join-Path $out 'samples.csv'), $false, [Text.Encoding]::ASCII)
try {
    $report.WriteLine('ms,board,soc,r0,lo0,d0,hi0,target0,sel0,r1,lo1,d1,hi1,target1,sel1')
    Set-Content (Join-Path $out 'ready.txt') 'ready' -Encoding ASCII
    Write-VolumeCache -DriveLetter $PSScriptRoot[0] -ErrorAction SilentlyContinue
    $timer = [Diagnostics.Stopwatch]::StartNew()
    while ($timer.Elapsed.TotalSeconds -lt $RunSeconds) {
        $ms = $timer.ElapsedMilliseconds
        $t = [T70CpuView]::Temperatures()
        $v = [T70CpuView]::Controller()
        if (!$v -or $v.Length -ne 168 -or [BitConverter]::ToUInt32($v, 0) -ne 2 -or
            [BitConverter]::ToUInt32($v, 4) -ne 3) { throw 'Missing live CPFM domains.' }
        if ($t -notmatch '^THERMAL SKN0_C=(\S+) SOC0_C=(\S+)$') { throw "Bad thermal sample $t" }
        $row = @($ms, $Matches[1], $Matches[2])
        foreach ($pos in 8,12,16,20,24,28,40,44,48,52,56,60) {
            $row += [BitConverter]::ToUInt32($v, $pos)
        }
        $report.WriteLine(($row -join ','))
        Start-Sleep -Milliseconds 770
    }
} finally {
    $report.Dispose()
}
