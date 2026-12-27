# SPDX-License-Identifier: BSD-2-Clause-Patent
# Package an existing self-contained ARM64 build. This script never builds,
# installs, provisions, or changes the certificate trust store.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidateScript({ Test-Path -LiteralPath $_ -PathType Leaf })]
    [string] $CellularExe,

    [Parameter(Mandatory = $true)]
    [ValidatePattern('^[0-9A-Fa-f ]{40,60}$')]
    [string] $CertificateThumbprint,

    [ValidateSet('CurrentUser', 'LocalMachine')]
    [string] $CertificateStore = 'CurrentUser',

    [Parameter(Mandatory = $true)]
    [string] $OutputPath,

    [ValidatePattern('^\d+\.\d+\.\d+\.\d+$')]
    [string] $PackageVersion = '0.1.0.0',

    [string] $MakeAppxPath,
    [string] $SignToolPath
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Resolve-WindowsSdkTool {
    param([Parameter(Mandatory = $true)][string] $Name)

    $available = Get-Command -Name $Name -CommandType Application -ErrorAction SilentlyContinue
    if ($available) {
        return $available.Source
    }

    $kitsRoot = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Windows Kits\10\bin'
    if (!(Test-Path -LiteralPath $kitsRoot -PathType Container)) {
        throw "Windows SDK tools not found. Install or specify $Name explicitly."
    }

    $versions = @(
        Get-ChildItem -LiteralPath $kitsRoot -Directory |
            Where-Object { $_.Name -match '^\d+\.\d+\.\d+\.\d+$' } |
            Sort-Object { [version]$_.Name } -Descending
    )
    foreach ($version in $versions) {
        foreach ($architecture in @('x64', 'arm64', 'x86')) {
            $candidate = Join-Path $version.FullName "$architecture\$Name"
            if (Test-Path -LiteralPath $candidate -PathType Leaf) {
                return $candidate
            }
        }
    }

    throw "Could not find $Name under $kitsRoot. Pass its full path explicitly."
}

function Invoke-SdkTool {
    param(
        [Parameter(Mandatory = $true)][string] $Executable,
        [Parameter(Mandatory = $true)][string[]] $Arguments
    )

    & $Executable @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "$([IO.Path]::GetFileName($Executable)) failed with exit code $LASTEXITCODE."
    }
}

function Write-PackageLogos {
    param(
        [Parameter(Mandatory = $true)][string] $Executable,
        [Parameter(Mandatory = $true)][string] $Directory
    )

    Add-Type -AssemblyName System.Drawing
    $icon = [System.Drawing.Icon]::ExtractAssociatedIcon($Executable)
    if (!$icon) {
        throw 'Could not read the application icon from Cellular.exe.'
    }

    try {
        $source = $icon.ToBitmap()
        try {
            foreach ($spec in @(
                @{ Name = 'StoreLogo.png'; Size = 50 },
                @{ Name = 'Square44x44Logo.png'; Size = 44 },
                @{ Name = 'Square150x150Logo.png'; Size = 150 }
            )) {
                $bitmap = New-Object System.Drawing.Bitmap($spec.Size, $spec.Size)
                try {
                    $graphics = [System.Drawing.Graphics]::FromImage($bitmap)
                    try {
                        $graphics.Clear([System.Drawing.Color]::FromArgb(0, 120, 215))
                        $graphics.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
                        $graphics.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
                        $graphics.DrawImage($source, 0, 0, $spec.Size, $spec.Size)
                    }
                    finally {
                        $graphics.Dispose()
                    }

                    $path = Join-Path $Directory $spec.Name
                    $bitmap.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
                }
                finally {
                    $bitmap.Dispose()
                }
            }
        }
        finally {
            $source.Dispose()
        }
    }
    finally {
        $icon.Dispose()
    }
}

$exe = (Resolve-Path -LiteralPath $CellularExe).Path
$stream = [IO.File]::OpenRead($exe)
try {
    $reader = [IO.BinaryReader]::new($stream)
    if ($stream.Length -lt 64 -or $reader.ReadUInt16() -ne 0x5A4D) {
        throw 'Expected a Windows ARM64 Cellular.exe.'
    }
    $stream.Position = 0x3C
    $pe = $reader.ReadUInt32()
    if ($pe -lt 64 -or $pe -gt ($stream.Length - 24)) {
        throw 'Invalid executable header in Cellular.exe.'
    }
    $stream.Position = $pe
    if ($reader.ReadUInt32() -ne 0x4550 -or $reader.ReadUInt16() -ne 0xAA64) {
        throw 'Expected a Windows ARM64 Cellular.exe.'
    }
}
finally {
    $stream.Dispose()
}

$target = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputPath)
if ([IO.Path]::GetExtension($target) -ine '.msix') {
    throw 'OutputPath must end with .msix.'
}
if (Test-Path -LiteralPath $target) {
    throw "Refusing to overwrite $target."
}

$thumbprint = ($CertificateThumbprint -replace '\s', '').ToUpperInvariant()
$storePath = "Cert:\$CertificateStore\My"
$certificate = @(
    Get-ChildItem -LiteralPath $storePath |
        Where-Object { $_.Thumbprint -and $_.Thumbprint.ToUpperInvariant() -eq $thumbprint }
)
if ($certificate.Count -ne 1) {
    throw "Expected exactly one signing certificate with thumbprint $thumbprint in $storePath."
}
$certificate = $certificate[0]
if (!$certificate.HasPrivateKey) {
    throw 'The selected certificate does not have its private signing key available.'
}
if ($certificate.NotBefore -gt (Get-Date) -or $certificate.NotAfter -lt (Get-Date)) {
    throw 'The selected signing certificate is not currently valid.'
}

if (!$MakeAppxPath) {
    $MakeAppxPath = Resolve-WindowsSdkTool -Name 'MakeAppx.exe'
}
elseif (!(Test-Path -LiteralPath $MakeAppxPath -PathType Leaf)) {
    throw "MakeAppx not found: $MakeAppxPath"
}
if (!$SignToolPath) {
    $SignToolPath = Resolve-WindowsSdkTool -Name 'SignTool.exe'
}
elseif (!(Test-Path -LiteralPath $SignToolPath -PathType Leaf)) {
    throw "SignTool not found: $SignToolPath"
}

$MakeAppxPath = (Resolve-Path -LiteralPath $MakeAppxPath).Path
$SignToolPath = (Resolve-Path -LiteralPath $SignToolPath).Path

$parent = Split-Path -Parent $target
$work = Join-Path $parent ('.cellular-package-' + [guid]::NewGuid().ToString('N'))
$stage = Join-Path $work 'contents'
$package = Join-Path $work 'Cellular.msix'
try {
    $assets = Join-Path $stage 'Assets'
    [IO.Directory]::CreateDirectory($assets) | Out-Null

    Copy-Item -LiteralPath $exe -Destination (Join-Path $stage 'Cellular.exe')
    Write-PackageLogos -Executable $exe -Directory $assets

    $publisher = [Security.SecurityElement]::Escape($certificate.Subject)
    $template = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'Package.appxmanifest.in') -Raw -Encoding UTF8
    $manifestText = $template.Replace('__PUBLISHER__', $publisher).Replace('__VERSION__', $PackageVersion)
    if ($manifestText.Contains('__PUBLISHER__') -or $manifestText.Contains('__VERSION__')) {
        throw 'Package manifest substitution did not complete.'
    }
    $manifest = Join-Path $stage 'AppxManifest.xml'
    Set-Content -LiteralPath $manifest -Value $manifestText -Encoding UTF8

    Invoke-SdkTool -Executable $MakeAppxPath -Arguments @(
        'pack', '/no', '/d', $stage, '/p', $package
    )

    $signArguments = @('sign', '/fd', 'SHA256', '/sha1', $thumbprint, '/s', 'My')
    if ($CertificateStore -eq 'LocalMachine') {
        $signArguments += '/sm'
    }
    $signArguments += $package
    Invoke-SdkTool -Executable $SignToolPath -Arguments $signArguments
    Invoke-SdkTool -Executable $SignToolPath -Arguments @('verify', '/pa', '/v', $package)

    # Publish only a verified archive. File.Move will reject an existing file.
    [IO.File]::Move($package, $target)

    [pscustomobject]@{
        Package = $target
        Version = $PackageVersion
        Publisher = $certificate.Subject
        Thumbprint = $thumbprint
        Architecture = 'arm64'
        Signed = $true
        Installed = $false
    }
}
finally {
    if (Test-Path -LiteralPath $work) {
        Remove-Item -LiteralPath $work -Recurse -Force
    }
}
