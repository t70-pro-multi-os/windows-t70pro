# SPDX-License-Identifier: BSD-2-Clause-Patent
# Opt-in T70 work profile: keep every core of both classes unparked. No
# resident process, no firmware or thermal writes, no performance floors.
[CmdletBinding()]
param([ValidateSet('Work','Restore')][string]$Mode='Work')
$ErrorActionPreference='Stop'
if ($MyInvocation.InvocationName -ne '.') {
    $elevation = & (Join-Path $PSScriptRoot 'Start-T70Admin.ps1') -Tool Set-T70Cpu -IfNeeded @PSBoundParameters
    if ($null -ne $elevation) { exit $elevation }
}
if (-not ('T70WorkPolicy' -as [type])) {
Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
public static class T70WorkPolicy {
    [DllImport("powrprof.dll")] static extern uint PowerGetActiveScheme(IntPtr root, out IntPtr scheme);
    [DllImport("powrprof.dll")] static extern uint PowerSetActiveScheme(IntPtr root, ref Guid scheme);
    [DllImport("kernel32.dll")] static extern IntPtr LocalFree(IntPtr ptr);
    [DllImport("powrprof.dll")] static extern uint PowerReadACValueIndex(IntPtr root, ref Guid plan, ref Guid group, ref Guid id, out uint val);
    [DllImport("powrprof.dll")] static extern uint PowerReadDCValueIndex(IntPtr root, ref Guid plan, ref Guid group, ref Guid id, out uint val);
    [DllImport("powrprof.dll")] static extern uint PowerWriteACValueIndex(IntPtr root, ref Guid plan, ref Guid group, ref Guid id, uint val);
    [DllImport("powrprof.dll")] static extern uint PowerWriteDCValueIndex(IntPtr root, ref Guid plan, ref Guid group, ref Guid id, uint val);
    static Guid processor = new Guid("54533251-82be-4824-96c1-47b60b740d00");
    static void Check(uint rc) { if (rc != 0) throw new Win32Exception((int)rc); }
    public static Guid Active() {
        IntPtr p;
        Check(PowerGetActiveScheme(IntPtr.Zero, out p));
        try { return (Guid)Marshal.PtrToStructure(p, typeof(Guid)); }
        finally { LocalFree(p); }
    }
    public static int Read(Guid plan, Guid setting, bool ac) {
        uint value;
        uint rc = ac ? PowerReadACValueIndex(IntPtr.Zero, ref plan, ref processor, ref setting, out value)
                     : PowerReadDCValueIndex(IntPtr.Zero, ref plan, ref processor, ref setting, out value);
        if (rc == 2 || rc == 1168) return -1;
        Check(rc);
        return checked((int)value);
    }
    public static void Write(Guid plan, Guid setting, bool ac, uint value) {
        Check(ac ? PowerWriteACValueIndex(IntPtr.Zero, ref plan, ref processor, ref setting, value)
                 : PowerWriteDCValueIndex(IntPtr.Zero, ref plan, ref processor, ref setting, value));
    }
    public static void Apply(Guid plan) {
        if (Active()!=plan) throw new InvalidOperationException("Active power plan changed.");
        Check(PowerSetActiveScheme(IntPtr.Zero, ref plan));
    }
}
'@
}
# winnt.h core parking limits, both efficiency classes (suffix 1 = class 1).
# Nothing else is rewritten: Windows and the PEP own the rest.
$CpuKeys=[ordered]@{
    CPMAXCORES='ea062031-0e34-4ff1-9b6d-eb1059334028'
    CPMINCORES='0cc5b647-c1df-4637-891a-dec35c318583'
    CPMAXCORES1='ea062031-0e34-4ff1-9b6d-eb1059334029'
    CPMINCORES1='0cc5b647-c1df-4637-891a-dec35c318584'
}
function Read-PolicyValue($plan,$name,$source) {
    [T70WorkPolicy]::Read($plan,$CpuKeys[$name],($source -eq 'AC'))
}
function Write-PolicyValue($plan,$name,$source,$value) {
    [T70WorkPolicy]::Write($plan,$CpuKeys[$name],($source -eq 'AC'),$value)
    if ((Read-PolicyValue $plan $name $source) -ne $value) { throw "Readback failed for $name on $source." }
}
function Apply-Policy($plan) { [T70WorkPolicy]::Apply($plan) }
function Read-Backup($plan) {
    $key=[Microsoft.Win32.Registry]::LocalMachine.OpenSubKey('SOFTWARE\T70Pro\CpuWork')
    if (!$key) { return }
    try { $key.GetValue([string]$plan) } finally { $key.Close() }
}
function Save-Backup($plan,$json) {
    $key=[Microsoft.Win32.Registry]::LocalMachine.CreateSubKey('SOFTWARE\T70Pro\CpuWork')
    try {
        if ($null -eq $json) { $key.DeleteValue([string]$plan,$false) }
        else { $key.SetValue([string]$plan,[string]$json,[Microsoft.Win32.RegistryValueKind]::String) }
    } finally { $key.Close() }
}
function Get-Changes($plan) {
    foreach ($source in 'AC','DC') {
        foreach ($class in '','1') {
            $ceiling=Read-PolicyValue $plan ('CPMAXCORES'+$class) $source
            $floor=Read-PolicyValue $plan ('CPMINCORES'+$class) $source
            # Keep every core of both classes unparked; floors are only raised.
            if ($ceiling -ge 0 -and $floor -ge 0 -and $floor -lt $ceiling) {
                [pscustomobject]@{Source=$source; Name='CPMINCORES'+$class; Original=$floor; Work=$ceiling}
            }
        }
    }
}
function Restore-Policy($plan,$items) {
    foreach ($i in $items) {
        if ($i.Source -notin 'AC','DC' -or $i.Name -notin 'CPMINCORES','CPMINCORES1' -or
            [int]$i.Original -lt 0 -or [int]$i.Original -gt 100) { throw 'Invalid CPU policy backup.' }
        $v=Read-PolicyValue $plan $i.Name $i.Source
        if ($v -eq $i.Work) { Write-PolicyValue $plan $i.Name $i.Source $i.Original }
        elseif ($v -ne $i.Original) { Write-Warning "Preserved a later change to $($i.Name) on $($i.Source)." }
    }
    Apply-Policy $plan
    Save-Backup $plan $null
}
function Set-WorkPolicy($plan,$mode) {
    $backup=Read-Backup $plan
    if ($mode -eq 'Restore') {
        if ($backup) { Restore-Policy $plan @($backup | ConvertFrom-Json) }
        Write-Host 'CPU work profile released.'
        return
    }
    if ($backup) { throw 'A CPU backup exists for this plan. Run Restore-T70Cpu.cmd before applying again.' }
    $changes=@(Get-Changes $plan)
    if (!$changes.Count) { Write-Host 'No supported CPU values need changing.'; return }
    Save-Backup $plan (ConvertTo-Json -InputObject $changes -Compress)
    try {
        foreach ($i in $changes) {
            Write-PolicyValue $plan $i.Name $i.Source $i.Work
            Write-Host "$($i.Source) $($i.Name) $($i.Original) -> $($i.Work)"
        }
        Apply-Policy $plan
    } catch {
        Restore-Policy $plan $changes
        throw
    }
    Write-Host 'CPU work profile active. Run Restore-T70Cpu.cmd to undo it.'
}
if ($MyInvocation.InvocationName -ne '.') {
    if ($Mode -eq 'Work' -and -not (Test-Path 'HKLM:\SYSTEM\CurrentControlSet\Enum\ACPI\HANA6799')) { throw 'T70 CPFM device not found.' }
    $mutex = New-Object Threading.Mutex($false,'Global\T70ProCpuWorkPolicy')
    try {
        try { $owner=$mutex.WaitOne(0) } catch [Threading.AbandonedMutexException] { $owner=$true }
        if (!$owner) { throw 'Another CPU profile change is running.' }
        try { Set-WorkPolicy ([T70WorkPolicy]::Active()) $Mode } finally { $mutex.ReleaseMutex() }
    } finally { $mutex.Dispose() }
}
