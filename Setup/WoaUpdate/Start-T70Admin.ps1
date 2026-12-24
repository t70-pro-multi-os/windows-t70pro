# SPDX-License-Identifier: BSD-2-Clause-Patent
# Native Windows PowerShell 5.1. Only the actions of this update set can
# cross the UAC boundary. Never pass a command string or a caller's %*.
[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [ValidateSet('Stage-Set','Set-T70Cpu','Set-T70Display','Enable-T70Debug','Disable-T70Debug','Collect-T70Debug','Remove-Old')]
    [string]$Tool,
    [switch]$Check, [switch]$RepairRadios, [switch]$ConfirmGraphics,
    [switch]$Watchdog, [switch]$WithGraphics,
    [ValidateSet('Basic','Restore','Copy','RestoreCopy','Work')][string]$Mode,
    [string]$Report, [string]$ListFile, [string]$Log,
    [switch]$WaitForKey, [switch]$Relaunched, [switch]$IfNeeded
)

$ErrorActionPreference = 'Stop'
function Test-T70Admin {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    try {
        $principal = [Security.Principal.WindowsPrincipal]::new($identity)
        return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
    } finally { $identity.Dispose() }
}

function Get-T70PowerShell {
    # Sysnative is visible only to a redirected 32-bit process.
    $exe = 'WindowsPowerShell\v1.0\powershell.exe'
    $native = Join-Path $env:SystemRoot "Sysnative\$exe"
    if (Test-Path -LiteralPath $native -PathType Leaf) { return $native }
    return Join-Path $env:SystemRoot "System32\$exe"
}

function Get-T70ToolArguments($Bound) {
    $allowed = switch ($Tool) {
        'Stage-Set'       { 'Check','RepairRadios','ConfirmGraphics','Report' }
        'Set-T70Display'  { 'Mode' }
        'Set-T70Cpu'      { 'Mode' }
        'Enable-T70Debug' { 'Watchdog' }
        'Remove-Old'      { 'ListFile','Log','WithGraphics' }
    }
    foreach ($key in 'Check','RepairRadios','ConfirmGraphics','Report','Mode','Watchdog','ListFile','Log','WithGraphics') {
        if (-not $Bound.ContainsKey($key)) { continue }
        if ($key -notin @($allowed)) { throw "Unsupported argument -$key for $Tool." }
        $value = $Bound[$key]
        if ($value -is [switch]) {
            if ($value.IsPresent) { "-$key" }
        } else {
            if ($key -ne 'Mode') {
                if ([string]::IsNullOrWhiteSpace($value) -or $value -match '["\r\n\x00]' -or $value -match '[\\/]$') {
                    throw "Invalid file name for -$key."
                }
                $value = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($value)
            }
            "-$key"
            $value
        }
    }
}

$code = 1
try {
    $admin = Test-T70Admin
    # Invoked from a .ps1 directly or by another tool already elevated.
    if ($IfNeeded -and $admin) { return }
    $exe = Get-T70PowerShell
    $options = @(Get-T70ToolArguments $PSBoundParameters)
    if ($admin) {
        # Give the original script its own process and preserve its exit code.
        $target = Join-Path $PSScriptRoot ($Tool + '.ps1')
        & $exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $target @options
        $code = $LASTEXITCODE
    } else {
        if ($Relaunched) { throw 'Administrator access was not granted. No action was run.' }
        $items = @('-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-File',$PSCommandPath,
                   '-Tool',$Tool,'-Relaunched') + $options
        if ($WaitForKey) { $items += '-WaitForKey' }
        # Start-Process joins ArgumentList. Quote each token explicitly so
        # paths with spaces, apostrophes or shell metacharacters stay data.
        $line = ($items | ForEach-Object { '"' + $_ + '"' }) -join ' '
        $process = Start-Process -FilePath $exe -Verb RunAs -ArgumentList $line -WorkingDirectory $PSScriptRoot -Wait -PassThru -ErrorAction Stop
        if ($null -eq $process.ExitCode) { throw 'Windows did not return a process exit code.' }
        $code = $process.ExitCode
        $WaitForKey = $false  # the elevated console displayed the result
    }
} catch {
    $reason = $_.Exception
    while ($reason.InnerException) { $reason = $reason.InnerException }
    if ($reason -is [ComponentModel.Win32Exception] -and $reason.NativeErrorCode -eq 1223) {
        $code = 1223
        Write-Host 'Administrator request cancelled. No action was run.'
    } else {
        Write-Host $_.Exception.Message -ForegroundColor Red
    }
}
if ($IfNeeded) { return $code }
if ($WaitForKey -and $code -ne 1223) {
    if ($code -ne 0) { Write-Host "$Tool exited with code $code." -ForegroundColor Red }
    & (Join-Path $env:SystemRoot 'System32\cmd.exe') /d /c pause
}
exit $code
