# SPDX-License-Identifier: BSD-2-Clause-Patent
# Exercise the embedded installer without a registry, a GPU or a staging call.
$ErrorActionPreference = 'Stop'

class T70InstallApi {
    static [int]$Result
    static [int]$Calls
    static [int]Stage([string]$Folder, [ref]$Reboot) {
        [T70InstallApi]::Calls++
        $Reboot.Value = 1
        return [T70InstallApi]::Result
    }
    static [hashtable]$Plan = @{}
    static [hashtable]$Windows = @{}
    static [int]$Writes
    static [int]$Applied
    static [int]$PowerCaps
    static [int] PowerCapabilities() { return [T70InstallApi]::PowerCaps }
    static [guid]ActivePlan() { return [guid]'381b4222-f694-41f0-9685-ff5bb260df2e' }
    static [int]Value([hashtable]$From, [guid]$Setting, [bool]$Ac) {
        $value = $From["$Setting $Ac"]
        if ($null -eq $value) { return -1 }
        return $value
    }
    static [int]ReadCpu([guid]$Plan, [guid]$Setting, [bool]$Ac) { return [T70InstallApi]::Value([T70InstallApi]::Plan, $Setting, $Ac) }
    static [int]DefaultCpu([guid]$Plan, [guid]$Setting, [bool]$Ac) { return [T70InstallApi]::Value([T70InstallApi]::Windows, $Setting, $Ac) }
    static [bool]WriteCpu([guid]$Plan, [guid]$Setting, [bool]$Ac, [uint32]$Data) {
        [T70InstallApi]::Writes++
        [T70InstallApi]::Plan["$Setting $Ac"] = [int]$Data
        return $true
    }
    static [void]ApplyPlan([guid]$Plan) { [T70InstallApi]::Applied++ }
}
class FakeGpuKey {
    [hashtable]$Values = @{}
    [int]$Flushes
    [object] GetValue([string]$Name) { return $this.Values[$Name] }
    [void] SetValue([string]$Name, [object]$Data, [Microsoft.Win32.RegistryValueKind]$Kind) {
        if ($Kind -ne 'DWord') { throw 'Unexpected registry type' }
        $this.Values[$Name] = $Data
    }
    [void] DeleteValue([string]$Name, [bool]$Strict) { $this.Values.Remove($Name) }
    [void] Flush() { $this.Flushes++ }
    [void] Close() {}
}

function Check([bool]$Result, [string]$Label) { if (-not $Result) { throw $Label } }
function Refused([scriptblock]$Action) {
    try { $null = & $Action } catch { return }
    throw "Expected refusal: $Action"
}

$cmd = [IO.File]::ReadAllText((Join-Path $PSScriptRoot 'WoaUpdate/Install.cmd'))
$body = $cmd.Substring($cmd.IndexOf('#__PS__'))
$parseErrors = $null
$tree = [Management.Automation.Language.Parser]::ParseInput($body, [ref]$null, [ref]$parseErrors)
if ($parseErrors) { throw $parseErrors[0] }
foreach ($item in $tree.EndBlock.Statements) {
    if ($item -is [Management.Automation.Language.FunctionDefinitionAst]) {
        . ([scriptblock]::Create($item.Extent.Text))
    }
}
Check (-not (Test-T70PlatformDefaults @('mtkvcu.inf','MaliWddm.inf'))) 'graphics only leaves system settings alone'
Check (-not (Test-T70PlatformDefaults @('MtkUfs.inf','EmuTpmNv.inf'))) 'SD protection leaves system settings alone'
Check (Test-T70PlatformDefaults @('mtkvcu.inf','maliwddm.inf','MtkCpu.inf')) 'full set still applies settings'
Check (Test-T70PlatformDefaults @('MtkCpu.inf')) 'CPU update still applies its defaults'
Check (-not (Test-T70PlatformDefaults @('MtkCamera.inf','MtkCameraHub.inf','MtkI2c.inf','MtkGnss.inf'))) 'camera and GNSS update leaves system settings alone'

# CPU power settings: what Windows ships, on AC and on battery, and what older sets left.
$settings = @{
    '0cc5b647-c1df-4637-891a-dec35c318583' = 10, 10, 100; '0cc5b647-c1df-4637-891a-dec35c318584' = 0, 0, 100
    '893dee8e-2bef-41e0-89c6-b55d0929964c' = 5, 5, 50;    '893dee8e-2bef-41e0-89c6-b55d0929964d' = 5, 5, 50
    '06cadf0e-64ed-448a-8927-ce7bf90eb35d' = 60, 90, 40;  '06cadf0e-64ed-448a-8927-ce7bf90eb35e' = 60, 90, 60
    '36687f9e-e3a5-4dbf-b1dc-15eb381c6863' = 33, 50, 33;  '36687f9e-e3a5-4dbf-b1dc-15eb381c6864' = 33, 50, 33
    '93b8b6dc-0698-4d1c-9ee4-0644e900c85d' = 5, 5, 2;     'bae08b81-2d5e-4688-ad6a-13243356654b' = 5, 5, 2
}
foreach ($g in $settings.Keys) {
    [T70InstallApi]::Windows["$g True"], [T70InstallApi]::Windows["$g False"] = $settings[$g][0..1]
    [T70InstallApi]::Plan["$g True"] = [T70InstallApi]::Plan["$g False"] = $settings[$g][2]
}
Check (Reset-T70CpuPolicy) 'values of older sets go'
foreach ($k in [T70InstallApi]::Windows.Keys) { Check ([T70InstallApi]::Plan[$k] -eq [T70InstallApi]::Windows[$k]) "Windows default back: $k" }
Check ([T70InstallApi]::Applied -eq 1) 'plan applied once'
[T70InstallApi]::Writes = 0
Check (-not (Reset-T70CpuPolicy)) 'a clean Windows needs nothing'
$floor = '0cc5b647-c1df-4637-891a-dec35c318584'; $rise = '06cadf0e-64ed-448a-8927-ce7bf90eb35d'; $place = '93b8b6dc-0698-4d1c-9ee4-0644e900c85d'
[T70InstallApi]::Plan["$floor True"] = 50
[T70InstallApi]::Plan.Remove("$rise False")
[T70InstallApi]::Plan["$place True"] = 2
[T70InstallApi]::Windows.Remove("$place True")
Check (-not (Reset-T70CpuPolicy)) 'other values, missing settings and unknown defaults stay'
Check ([T70InstallApi]::Writes -eq 0 -and [T70InstallApi]::Applied -eq 1) 'nothing written without a reason'

# Exercise the policy without touching the running machine's power configuration.
& {
    $systemDrive = $env:SystemDrive
    try {
        $env:SystemDrive = 'C:'
        $boot = $true
        $bus = 'SD'
        $hostId = 'ACPI\HANA6792\0'
        $cardId = 'SD\DISK\CARD'
        $calls = [Collections.Generic.List[string]]::new()
        $exitCode = 0
        $apply = $true
        function Get-Partition($DriveLetter, $ErrorAction) {
            Check ($DriveLetter -eq 'C') 'use the running Windows partition'
            @{ IsBoot = $boot; DiskNumber = 1 }
        }
        function Get-Disk($Number, $ErrorAction) {
            Check ($Number -eq 1) 'query the backing disk of Windows'
            @{ BusType = $bus; Number = $Number }
        }
        function Get-CimInstance($ClassName, $Filter, $ErrorAction) {
            Check ($ClassName -eq 'Win32_DiskDrive' -and $Filter -eq 'Index=1') 'map the backing disk to PnP'
            @{ PNPDeviceID = $cardId }
        }
        function Get-PnpDeviceProperty($InstanceId, $KeyName, $ErrorAction) {
            Check ($KeyName -eq 'DEVPKEY_Device_Parent') 'walk parents from the boot disk'
            if ($InstanceId -eq $cardId) { @{ Data = $hostId } }
        }
        function Test-Powercfg {
            $calls.Add(($args -join ' '))
            $global:LASTEXITCODE = $exitCode
            if ($apply -and $exitCode -eq 0) { [T70InstallApi]::PowerCaps = 1 }
        }
        $text = ${function:Set-T70SdSleep}.ToString()
        $native = "& (Join-Path " + '$System32' + " 'powercfg.exe')"
        Check ($text.Contains($native)) 'the policy invokes the Windows power tool'
        ${function:Set-T70SdSleep} = [scriptblock]::Create($text.Replace($native, 'Test-Powercfg'))

        [T70InstallApi]::PowerCaps = 3
        $boot = $false
        Check (-not (Set-T70SdSleep 'test')) 'skip a disk without the running Windows partition'
        $boot = $true
        $bus = 'UFS'
        Check (-not (Set-T70SdSleep 'test')) 'skip a UFS installation'
        $bus = 'SD'
        $hostId = 'PCI\VEN_0000\0'
        Check (-not (Set-T70SdSleep 'test')) 'skip another SD controller'
        $hostId = 'ACPI\HANA6792\0'
        [T70InstallApi]::PowerCaps = 2
        Check (-not (Set-T70SdSleep 'test')) 'skip firmware without Modern Standby'
        Check ($calls.Count -eq 0) 'no power change outside the supported T70 SD boot'

        [T70InstallApi]::PowerCaps = 3
        Check (Set-T70SdSleep 'test') 'disable S4 on the on-board boot SD'
        Check (Set-T70SdSleep 'test') 'retry with S4 already unavailable'
        Check ($calls.Count -eq 1 -and $calls[0] -eq '/hibernate off') 'use the supported command once'
        [T70InstallApi]::PowerCaps = 3
        $exitCode = 5
        Refused { Set-T70SdSleep 'test' }
        $exitCode = 0
        $apply = $false
        Refused { Set-T70SdSleep 'test' }
    } finally { $env:SystemDrive = $systemDrive }
}

$mock = [FakeGpuKey]::new()
function Open-T70GpuKey { return $script:mock }
function Get-PnpDevice { param([switch]$PresentOnly,$ErrorAction)
    if (-not $PresentOnly) { throw 'devices that are gone must not count' }
    foreach ($i in $script:shown) { [pscustomobject]@{InstanceId=$i} } }
function Get-PnpDeviceProperty { param($InstanceId,$KeyName,$ErrorAction)
    if ($InstanceId -eq 'ACPI\HANA67C8\0') {
        @{KeyName='DEVPKEY_Device_Service';Data='mtkvcu'}
        @{KeyName='DEVPKEY_Device_DriverVersion';Data=$script:videoVersion}
        return
    }
    @{KeyName='DEVPKEY_Device_Service';Data=$script:service}
    @{KeyName='DEVPKEY_Device_DriverVersion';Data=$script:version} }

$folder = [IO.Directory]::CreateDirectory((Join-Path ([IO.Path]::GetTempPath()) ('gpu-stage-'+[guid]::NewGuid().ToString('N'))))
try {
    $service = 'maliwddm'
    $version = '1.0.103.0'
    $shown = 'ACPI\HANA679A\0','ACPI\HANA678E\0'
    $display = Join-Path $folder.FullName 'maliwddm.inf'
    $video = Join-Path $folder.FullName 'mtkvcu.inf'
    $line = 'DriverVer   = 12/26/2026,1.0.104.0'
    [IO.File]::WriteAllText($display,$line)
    [IO.File]::WriteAllText($video,$line,[Text.Encoding]::Unicode)
    $files = @(Get-ChildItem $folder.FullName)
    Check (-not (Test-T70GpuPackage @())) 'no graphics in set'
    Refused { Test-T70GpuPackage @($files[0]) }
    [IO.File]::WriteAllText($video,'DriverVer=12/26/2026,1.0.103.0')
    Refused { Test-T70GpuPackage $files }
    [IO.File]::WriteAllText($video,$line,[Text.Encoding]::Unicode)
    Check (Test-T70GpuPackage $files) 'new version'
    $version = '1.0.105.0'
    Refused { Test-T70GpuPackage $files }
    $service = 'malikm'
    Refused { Test-T70GpuPackage $files }
    $service = 'maliwddm'
    $version = '1.0.104.0'
    Check (Test-T70GpuPackage $files) 'same version'
    # Without the driver of the GPU's power Windows does not show the GPU.
    $shown = @('ACPI\HANA679A\0')
    Refused { Test-T70GpuPackage $files }
    $power = Join-Path $folder.FullName 'MtkSpm.inf'
    [IO.File]::WriteAllText($power,'DriverVer=12/26/2026,0.1.2.20')
    $whole = @(Get-ChildItem $folder.FullName)
    Check (Test-T70GpuPackage $whole) 'a set that brings the power of the GPU'
    $shown = @('ACPI\HANA679A\0','ACPI\HANA678E\0')
    $version = '1.0.105.0'
    Refused { Test-T70GpuPackage $whole }
    $version = '1.0.114.0'
    $videoVersion = '1.0.117.0'
    $shown += 'ACPI\HANA67C8\0'
    [IO.File]::WriteAllText($display,'DriverVer=12/28/2026,1.0.114.0')
    [IO.File]::WriteAllText($video,'DriverVer=12/28/2026,1.0.117.0')
    Check (Test-T70GpuPackage $whole) 'hardware-validated display 114 and VCU 117'
    $videoVersion = '1.0.118.0'
    Refused { Test-T70GpuPackage $whole }
    $videoVersion = '1.0.117.0'
    [IO.File]::WriteAllText($video,'DriverVer=12/28/2026,1.0.114.0')
    Refused { Test-T70GpuPackage $whole }
    [IO.File]::WriteAllText($video,'DriverVer=12/28/2026,1.0.116.0')
    Refused { Test-T70GpuPackage $whole }
    $mock.Values = @{Mt6789Probation=3;Mt6789ProbationBoots=2;Mt6789ProbationBuild=103;Mt6789GuardOverride=1}
    [T70InstallApi]::Result = 5
    Refused { Invoke-T70Stage 'test' $true }
    Check ($mock.Values.Count -eq 4 -and $mock.Flushes -eq 0) 'no registry changes on failure'
    [T70InstallApi]::Result = 0
    $null = Invoke-T70Stage 'test' $false
    Check ($mock.Values.Count -eq 4 -and $mock.Flushes -eq 0) 'no registry changes without graphics'
    Check ((Invoke-T70Stage 'test' $true) -eq 1) 'reboot flag'
    Check ($mock.Values.Count -eq 1 -and $mock.Values.Mt6789GuardOverride -eq 1) 'remove only obsolete limit'
    Check ($mock.Flushes -eq 1) 'flush the cleanup'
    $null = Invoke-T70Stage 'test' $true
    Check ($mock.Values.Count -eq 1 -and $mock.Values.Mt6789GuardOverride -eq 1) 'no limit on repeat'
    Check ([T70InstallApi]::Calls -eq 4) 'one staging call per install'
    # A package the driver store holds while its device runs an older driver.
    $script:gone = @(); $script:used = @()
    function Test-Pnputil { $script:gone += $args[1]; $global:LASTEXITCODE = [int]($script:used -contains $args[1]) }
    $text = ${function:Remove-T70PassedOver}.ToString()
    $tool = "& (Join-Path `$env:SystemRoot 'System32\pnputil.exe')"
    Check ($text.Contains("$tool /delete-driver `$name")) 'only the package leaves, and never by force'
    Check ($text -notmatch '/force|/uninstall') 'a package in use stays'
    ${function:Remove-T70PassedOver} = [scriptblock]::Create($text.Replace($tool, 'Test-Pnputil'))
    function Inf([string]$Path, [string]$Version, [string]$Id, [string]$Extension) {
        $null = [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($Path))
        $lines = @('[Version]', "DriverVer = $Version ; built", $(if ($Extension) { "ExtensionId={$Extension}" }), '[Models.NTarm64]',
            "%Name% = Install.NT, $Id ; device", '[Install.NT]', 'AddReg=One, Two', '[Strings]', 'Name="a, b\c"')
        [IO.File]::WriteAllText($Path, ($lines -join "`r`n"), [Text.Encoding]::Unicode)
        return Get-Item $Path
    }
    function Get-WindowsDriver { param([switch]$Online,$ErrorAction)
        Get-ChildItem -LiteralPath $store -Directory | ForEach-Object {
            [pscustomobject]@{Driver="$($_.Name).inf";OriginalFileName=(Get-ChildItem -LiteralPath $_.FullName -Filter '*.inf').FullName} } }
    function Get-PnpDevice { param([switch]$PresentOnly,$ErrorAction)
        if (-not $PresentOnly) { throw 'devices that are gone must not count' }
        [pscustomobject]@{InstanceId='ACPI\HANA1\0';HardwareID=@('ACPI\VEN_HANA&DEV_1','ACPI\hana1');CompatibleID=$null}
        [pscustomobject]@{InstanceId='ACPI\HANA2\0';HardwareID=$null;CompatibleID=@('ACPI\HANA2')} }
    function Get-PnpDeviceProperty { param($InstanceId,$KeyName,$ErrorAction)
        Check ($InstanceId -eq 'ACPI\HANA1\0') 'only a device of the package is asked'
        @{KeyName='DEVPKEY_Device_DriverInfPath';Data=$script:bound}
        @{KeyName='DEVPKEY_Device_ExtendedConfigurationIds';Data=$script:extensions} }
    $set = [IO.Directory]::CreateDirectory((Join-Path $folder.FullName 'set')).FullName
    $store = Join-Path $folder.FullName 'store'
    $one = Inf "$set/one.inf" '12/26/2026,1.0.105.0' 'ACPI\HANA1'
    $none = Inf "$set/none.inf" '12/26/2026,1.0.105.0' 'ACPI\HANA3'
    $null = Inf "$store/oem1/one.inf" '12/26/2026,1.0.104.0' 'ACPI\HANA1'
    $null = Inf "$store/oem9/one.inf" '12/25/2026,1.0.200.0' 'ACPI\HANA1'
    $null = Inf "$store/oem8/one.inf" '12/26/2026,1.0.106.0' 'ACPI\HANA1'
    $script:bound = 'oem1.inf'
    Check (@(Remove-T70PassedOver @($one,$none)).Count -eq 0) 'a new package comes in by itself'
    function Hold($Inf, [string]$As) { Copy-Item $Inf.FullName (Join-Path ([IO.Directory]::CreateDirectory("$store/$As")).FullName $Inf.Name) }
    Hold $one 'oem2'; Hold $none 'oem3'
    foreach ($behind in 'oem1.inf','oem9.inf','basicdisplay.inf',$null) {
        $script:gone = @(); $script:bound = $behind
        Check ("$(Remove-T70PassedOver @($one,$none))" -eq 'one.inf' -and "$gone" -eq 'oem2.inf') "comes in again over '$behind'"
    }
    foreach ($served in 'oem2.inf','oem8.inf') {
        $script:gone = @(); $script:bound = $served
        Check (@(Remove-T70PassedOver @($one,$none)).Count -eq 0 -and -not $gone.Count) "stays under $served"
    }
    $script:bound = 'oem1.inf'; $script:used = @('oem2.inf')
    Check (@(Remove-T70PassedOver @($one) 3>$null).Count -eq 0) 'a refusal is not reported as done'
    $script:used = @()
    $more = Inf "$set/more.inf" '12/22/2026,0.2.6.5' 'ACPI\HANA1' 'a9de8512-55ce-4a61-ab3f-6f8cc0b25470'
    Hold $more 'oem4'
    $null = Inf "$store/oem5/more.inf" '12/26/2026,9.0.0.0' 'ACPI\HANA1' '00000000-55ce-4a61-ab3f-6f8cc0b25470'
    $null = Inf "$store/oem6/more.inf" '12/23/2026,0.2.6.6' 'ACPI\HANA1' 'a9de8512-55ce-4a61-ab3f-6f8cc0b25470'
    foreach ($lacks in $null,'oem5.inf:acpi\hana1,Install.NT') {
        $script:extensions = $lacks
        Check ("$(Remove-T70PassedOver @($more))" -eq 'more.inf') 'an extension the device lacks comes in again'
    }
    foreach ($has in 'oem4.inf:acpi\hana1,Install.NT','oem6.inf:acpi\hana1,Install.NT') {
        $script:extensions = @('oem5.inf:acpi\hana1,Install.NT',$has)
        Check (@(Remove-T70PassedOver @($more)).Count -eq 0) 'an extension on the device stays'
    }
    'Standalone installer tests passed'
} finally { $folder.Delete($true) }
