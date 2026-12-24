# SPDX-License-Identifier: BSD-2-Clause-Patent
# Read-only T70 CPU sample. Windows PowerShell 5.1, native ARM64.
[CmdletBinding()]
param([ValidateRange(0,2147483647)][int]$ProcessId=0, [ValidateRange(2,60)][int]$Seconds=12)
$ErrorActionPreference='Stop'
if (-not ('T70CpuView' -as [type])) {
Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Runtime.InteropServices;

public static class T70CpuView {
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool GetSystemCpuSetInformation([Out] byte[] data, uint length, out uint needed, IntPtr process, uint flags);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool GetProcessDefaultCpuSets(IntPtr process, [Out] uint[] sets, uint count, out uint needed);
    [DllImport("kernel32.dll")]
    static extern bool GetProcessAffinityMask(IntPtr process, out UIntPtr processMask, out UIntPtr systemMask);
    [DllImport("kernel32.dll")]
    static extern bool GetProcessInformation(IntPtr process, int type, [In,Out] uint[] data, uint size);
    [DllImport("kernel32.dll")] static extern IntPtr OpenProcess(uint access, bool inherit, uint id);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
    [DllImport("kernel32.dll")] static extern bool GetSystemPowerStatus([Out] byte[] status);
    [DllImport("user32.dll")] static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint pid);
    [DllImport("powrprof.dll")] static extern uint PowerGetActiveScheme(IntPtr root, out IntPtr scheme);
    [DllImport("powrprof.dll")] static extern uint PowerReadACValueIndex(IntPtr root, ref Guid scheme, ref Guid group, ref Guid id, out uint value);
    [DllImport("powrprof.dll")] static extern uint PowerReadDCValueIndex(IntPtr root, ref Guid scheme, ref Guid group, ref Guid id, out uint value);
    [DllImport("kernel32.dll")] static extern IntPtr LocalFree(IntPtr memory);

    public static uint ForegroundId() {
        uint id;
        return GetWindowThreadProcessId(GetForegroundWindow(),out id)==0 ? 0 : id;
    }
    public static string Power() {
        byte[] status = new byte[12];
        return GetSystemPowerStatus(status) ? "AC="+status[0]+" saver="+status[3] : "power unavailable";
    }
    public static string Setting(string id) {
        IntPtr p;
        if (PowerGetActiveScheme(IntPtr.Zero,out p)!=0) return "unavailable";
        try {
            Guid scheme = (Guid)Marshal.PtrToStructure(p,typeof(Guid));
            Guid group = new Guid("54533251-82be-4824-96c1-47b60b740d00");
            Guid setting = new Guid(id);
            uint ac,dc;
            uint a = PowerReadACValueIndex(IntPtr.Zero,ref scheme,ref group,ref setting,out ac);
            uint d = PowerReadDCValueIndex(IntPtr.Zero,ref scheme,ref group,ref setting,out dc);
            return "AC="+(a==0 ? ac.ToString() : "?")+" DC="+(d==0 ? dc.ToString() : "?");
        } finally { LocalFree(p); }
    }
    public class Cpu {
        public uint Id;
        public int Group, Index, Core, Efficiency, Parked, Allocated;
    }
    // winnt.h SYSTEM_CPU_SET_INFORMATION. Size includes future extensions.
    public static Cpu[] Decode(byte[] data, int used) {
        if (used<0 || used>data.Length) throw new ArgumentException("Invalid CPU set length");
        var list = new List<Cpu>();
        for (int pos=0; pos<used;) {
            if (used-pos<8) throw new ArgumentException("Truncated CPU set header");
            int n = BitConverter.ToInt32(data,pos);
            if (n<8 || n>used-pos) throw new ArgumentException("Invalid CPU set size");
            if (BitConverter.ToInt32(data,pos+4)==0) {
                if (n<32) throw new ArgumentException("Truncated CPU set");
                list.Add(new Cpu {Id=BitConverter.ToUInt32(data,pos+8),
                    Group=BitConverter.ToUInt16(data,pos+12),Index=data[pos+14],Core=data[pos+15],
                    Efficiency=data[pos+18],Parked=data[pos+19]&1,Allocated=(data[pos+19]>>1)&1});
            }
            pos+=n;
        }
        return list.ToArray();
    }
    public static Cpu[] Snapshot() {
        uint size;
        GetSystemCpuSetInformation(null,0,out size,IntPtr.Zero,0);
        if (size==0 || size>1048576) throw new Win32Exception(Marshal.GetLastWin32Error());
        byte[] data = new byte[size];
        if (!GetSystemCpuSetInformation(data,size,out size,IntPtr.Zero,0)) throw new Win32Exception(Marshal.GetLastWin32Error());
        return Decode(data,(int)size);
    }
    public static string TaskInfo(uint id) {
        IntPtr p = OpenProcess(0x1000,false,id); // PROCESS_QUERY_LIMITED_INFORMATION
        if (p==IntPtr.Zero) return "target unavailable";
        try {
            UIntPtr mask,all;
            string text = GetProcessAffinityMask(p,out mask,out all)
                ? String.Format("affinity=0x{0:X} system=0x{1:X}",mask.ToUInt64(),all.ToUInt64()) : "affinity=?";
            uint[] ids = new uint[64];
            uint used;
            if (GetProcessDefaultCpuSets(p,ids,(uint)ids.Length,out used) && used<=ids.Length) {
                Array.Resize(ref ids,(int)used);
                text+=" defaultCpuSets="+(used==0 ? "unrestricted" : String.Join(",",ids));
            } else text+=" defaultCpuSets=?";
            uint[] qos = {1,0,0}; // PROCESS_POWER_THROTTLING_STATE
            if (GetProcessInformation(p,4,qos,12))
                text+=" executionSpeed="+((qos[1]&1)==0 ? "managed" : (qos[2]&1)!=0 ? "EcoQoS" : "high");
            return text;
        } finally { CloseHandle(p); }
    }
}
'@
}
function Format-T70Dvfs([byte[]]$Bytes) {
    if (!$Bytes -or $Bytes.Length -ne 40) { return 'DvfsRecord unavailable' }
    foreach ($cluster in 0,1) {
        $i=8+$cluster*16
        'D0 domain={0} status=0x{1:X8} state=0x{2:X} opps={3} tableMaxMHz={4}' -f $cluster,
            [BitConverter]::ToUInt32($Bytes,$i),[BitConverter]::ToUInt32($Bytes,$i+4),
            [BitConverter]::ToUInt32($Bytes,$i+8),[BitConverter]::ToUInt32($Bytes,$i+12)
    }
}
function Get-T70CpuSample {
    $counters=@{}
    try {
        foreach ($c in (Get-CimInstance -ClassName Win32_PerfFormattedData_Counters_ProcessorInformation -ErrorAction Stop)) {
            if ($c.Name -match '^[0-9]+,[0-9]+$') { $counters[$c.Name]=$c }
        }
    } catch { Write-Warning 'Windows processor performance counters unavailable.' }
    foreach ($cpu in [T70CpuView]::Snapshot()) {
        $key='{0},{1}' -f $cpu.Group,$cpu.Index
        $c=$counters[$key]
        [pscustomobject]@{Processor=$key; SetId=$cpu.Id; Core=$cpu.Core; Class=$cpu.Efficiency;
            Parked=$cpu.Parked; Allocated=$cpu.Allocated; Busy=$c.PercentProcessorTime;
            Utility=$c.PercentProcessorUtility; ReportedMHz=$c.ProcessorFrequency; Limit=$c.PercentPerformanceLimit}
    }
}
if ($MyInvocation.InvocationName -eq '.') { return }
$settings=[ordered]@{
    SCHEDPOLICY='93b8b6dc-0698-4d1c-9ee4-0644e900c85d'
    SHORTSCHEDPOLICY='bae08b81-2d5e-4688-ad6a-13243356654b'
    HETEROPOLICY='7f2f5cfa-f10c-4823-b5e1-e93ae85f46b5'
    CPMAXCORES='ea062031-0e34-4ff1-9b6d-eb1059334028'
    CPMAXCORES1='ea062031-0e34-4ff1-9b6d-eb1059334029'
    CPMINCORES='0cc5b647-c1df-4637-891a-dec35c318583'
    CPMINCORES1='0cc5b647-c1df-4637-891a-dec35c318584'
    PROCTHROTTLEMAX='bc5038f7-23e0-4960-96da-33abaf5935ec'
    PROCTHROTTLEMAX1='bc5038f7-23e0-4960-96da-33abaf5935ed'
    PERFEPP='36687f9e-e3a5-4dbf-b1dc-15eb381c6863'
    PERFEPP1='36687f9e-e3a5-4dbf-b1dc-15eb381c6864'
}
$lines = New-Object 'System.Collections.Generic.List[string]'
$lines.Add('T70 processor sample in UTC. Frequency is the Windows-reported value.')
$lines.Add([T70CpuView]::Power())
foreach ($entry in $settings.GetEnumerator()) {
    $lines.Add($entry.Key+' '+[T70CpuView]::Setting($entry.Value))
}
$record=Get-ItemProperty -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Services\MtkCpu\Parameters' -Name DvfsRecord -ErrorAction SilentlyContinue
foreach ($row in (Format-T70Dvfs $record.DvfsRecord)) { $lines.Add($row) }
if (!$ProcessId) {
    Write-Host 'Switch to the busy application within 5 seconds. Only numeric CPU data will be logged.'
    Start-Sleep -Seconds 5
    $ProcessId=[T70CpuView]::ForegroundId()
}
if ($ProcessId) {
    $lines.Add("Target PID $ProcessId "+[T70CpuView]::TaskInfo($ProcessId))
}
Write-Host "Sampling CPU activity for $Seconds seconds."
$clock=[Diagnostics.Stopwatch]::StartNew()
$rows = New-Object 'System.Collections.Generic.List[object]'
do {
    $sample=@(Get-T70CpuSample)
    $time=[DateTime]::UtcNow.ToString('o')
    foreach ($cpu in $sample) {
        $rows.Add($cpu)
        $lines.Add(('{0} LP={1} set={2} core={3} class={4} parked={5} allocated={6} busy={7} utility={8} reportedMHz={9} limit={10}' -f
            $time,$cpu.Processor,$cpu.SetId,$cpu.Core,$cpu.Class,$cpu.Parked,$cpu.Allocated,$cpu.Busy,$cpu.Utility,$cpu.ReportedMHz,$cpu.Limit))
    }
    Start-Sleep -Milliseconds 950
} while ($clock.Elapsed.TotalSeconds -lt $Seconds)
foreach ($group in ($rows | Group-Object Processor | Sort-Object Name)) {
    $average=($group.Group | Where-Object { $null -ne $_.Busy } | Measure-Object -Property Busy -Average).Average
    $busy=if ($null -eq $average) { '?' } else { '{0:N1}%' -f $average }
    $line='LP {0} class {1} busy {2} parked {3}/{4} samples' -f $group.Name,$group.Group[0].Class,$busy,
        ($group.Group | Measure-Object -Property Parked -Sum).Sum,$group.Count
    $lines.Add($line)
    Write-Host $line
}
$desktop=[Environment]::GetFolderPath('DesktopDirectory')
if (!$desktop) { $desktop=$PSScriptRoot }
$report=Join-Path $desktop ('T70Cpu-{0}.txt' -f (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
$lines | Set-Content -LiteralPath $report -Encoding UTF8
Write-Host "Saved $report"
