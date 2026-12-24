param([Parameter(Mandatory)][string]$ListFile, [Parameter(Mandatory)][string]$Log, [switch]$WithGraphics)
# Removes third-party driver packages whose original INF name is listed in
# $ListFile (one name per line, # starts a comment) from the driver store.
# Exits 1 when the list or the driver store cannot be read or a listed
# package is not deleted, so that Install.cmd reports the failure; a listed
# name that is not in the store is already gone.
$ErrorActionPreference = 'Stop'
$elevation = & (Join-Path $PSScriptRoot 'Start-T70Admin.ps1') -Tool Remove-Old -IfNeeded @PSBoundParameters
if ($null -ne $elevation) { exit $elevation }
$failed = $false
try {
    $names = @(Get-Content -LiteralPath $ListFile |
        ForEach-Object { $_.Trim().ToLowerInvariant() } |
        Where-Object { $_ -and -not $_.StartsWith('#') })
    $drivers = @(Get-WindowsDriver -Online)
    $bound = @()
    if ($WithGraphics) {
        $names += @('mtkdisplay.inf','malikm.inf')
        $bound = @(Get-CimInstance -ClassName Win32_PnPSignedDriver -ErrorAction Stop |
            ForEach-Object { $_.InfName } | Where-Object { $_ })
    }
} catch {
    "cannot read the list or the driver store: $_" | Out-File -LiteralPath $Log -Append -Encoding utf8
    exit 1
}
foreach ($d in $drivers) {
    $orig = [IO.Path]::GetFileName($d.OriginalFileName).ToLowerInvariant()
    if ($names -contains $orig) {
        if ($d.Driver -notmatch '^oem[0-9]+\.inf$') { exit 1 }
        if ($WithGraphics -and $d.Driver -in $bound) {
            "in use $($d.Driver) $orig" | Out-File -LiteralPath $Log -Append -Encoding utf8
            continue
        }
        "remove $($d.Driver) $orig $($d.Version)" | Out-File -LiteralPath $Log -Append -Encoding utf8
        $ErrorActionPreference = 'Continue'
        & pnputil.exe /delete-driver $d.Driver 2>&1 | Out-File -LiteralPath $Log -Append -Encoding utf8
        $rc = $LASTEXITCODE
        $ErrorActionPreference = 'Stop'
        "exit code $rc" | Out-File -LiteralPath $Log -Append -Encoding utf8
        # 0 = deleted, 3010 = deleted, restart needed
        if ($rc -ne 0 -and $rc -ne 3010) {
            "FAILED: $($d.Driver) $orig" | Out-File -LiteralPath $Log -Append -Encoding utf8
            # A recheck in the caller defers the new display if still in use.
            if (-not $WithGraphics -or $orig -notin @('mtkdisplay.inf','malikm.inf','mtkmali.inf','mtkmaliboard.inf','mtkmalisoc.inf')) {
                $failed = $true
            }
        }
    }
}
if ($failed) { exit 1 }
exit 0
