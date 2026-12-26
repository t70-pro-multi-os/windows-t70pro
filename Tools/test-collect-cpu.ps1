# SPDX-License-Identifier: BSD-2-Clause-Patent
# PowerShell 7 host test. Never invokes a Windows system API.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'Collect-T70Cpu.ps1')
$b = [byte[]]::new(8*32+8)
[BitConverter]::GetBytes([uint32]8).CopyTo($b,0)
$b[4]=99 # unknown record type
foreach ($i in 0..7) {
    $p=8+32*$i
    $b[$p]=32
    $b[$p+8]=100+$i
    $b[$p+14]=$i
    $b[$p+15]=$i
    if ($i -ge 6) { $b[$p+18]=1 }
}
$b[8+32*6+19]=1
$b[8+32*7+19]=2
$rows=[T70CpuView]::Decode($b,$b.Length)
if ($rows.Count -ne 8 -or $rows[5].Efficiency -ne 0 -or $rows[6].Efficiency -ne 1 -or
    $rows[6].Parked -ne 1 -or $rows[6].Index -ne 6 -or $rows[7].Allocated -ne 1 -or $rows[7].Id -ne 107) {
    throw 'Unexpected CPU set mapping'
}
$b[8]=0
$bad=$false
try { [void][T70CpuView]::Decode($b,$b.Length) } catch { $bad=$true }
if (!$bad) { throw 'Zero size was accepted' }
$record=[byte[]]::new(40)
$i=0
foreach ($field in 0,0,0,3,24,2000,0,3,16,2200) {
    [BitConverter]::GetBytes([uint32]$field).CopyTo($record,$i)
    $i+=4
}
$text=@(Format-T70Dvfs $record)
if ($text.Count -ne 2 -or $text[0] -notlike '*opps=24 tableMaxMHz=2000' -or
    $text[1] -notlike '*opps=16 tableMaxMHz=2200') { throw 'Unexpected domain decode' }
if ((Format-T70Dvfs $null) -notmatch 'unavailable') { throw 'Missing record misreported' }
Write-Host 'Passed CPU sets, parking flags, mixed record sizes and both DVFS domains.'

$sample=[byte[]]::new(168)
$i=0
foreach ($v in 2,3,72,187,374,748,1000000,1000000,748,187,92,725,2200,2200,2200000,725000,2200,725) {
    [BitConverter]::GetBytes([uint32]$v).CopyTo($sample,$i)
    $i+=4
}
# Windows: cpu6 0/2200/2200, parked cpu7 725/1700/2200.
foreach ($m in @(@(6,0,2200,2200),@(7,725,1700,2200))) {
    [BitConverter]::GetBytes([uint32]$m[1]).CopyTo($sample,72+12*$m[0])
    [BitConverter]::GetBytes([uint32]$m[2]).CopyTo($sample,76+12*$m[0])
    [BitConverter]::GetBytes([uint32]$m[3]).CopyTo($sample,80+12*$m[0])
}
$parsed=[T70CpuView]::FormatController($sample)
if ($parsed.Count -ne 4 -or $parsed[1] -notlike '*LP=6-7 requests=92*desired=2200*targetKHz=2200000 selectedKHz=725000*' -or
    $parsed[2] -notlike '*windows domain=0 cpu0=0/0/0*cpu5=0/0/0*' -or
    $parsed[3] -notlike '*windows domain=1 cpu6=0/2200/2200 cpu7=725/1700/2200*') {
    throw 'A76 selector vs request comparison failed.'
}
$sample[4]=1
if ([T70CpuView]::FormatController($sample)[1] -notmatch 'targetKHz=\? selectedKHz=\?') {throw 'An offline cluster was shown as active.'}
$sample[0]=3
if ([T70CpuView]::FormatController($sample)[0] -notlike '*unavailable') {throw 'Unknown snapshot version.'}
Write-Output 'CPFM cluster records, member windows and unavailable cases passed.'

# Compare the collector with the driver declaration, including every Data4 byte.
$ioHeader = Join-Path (Split-Path $PSScriptRoot -Parent) 'MtkThermal/ThermalIo.h'
if (Test-Path -LiteralPath $ioHeader -PathType Leaf) {
    $header = Get-Content -LiteralPath $ioHeader -Raw
    if ($header -notmatch 'DEFINE_GUID\(GUID_DEVINTERFACE_MTK_NTC,([^)]+)\)') { throw 'Missing NTC interface definition.' }
    $words = @([regex]::Matches($Matches[1], '0x[0-9a-fA-F]+') | ForEach-Object { $_.Value.Substring(2) })
    if ($words.Count -ne 11) { throw 'Invalid NTC interface definition.' }
    $declared = [guid]($words -join '')
    if ([T70CpuView]::ThermalInterface -ne $declared) { throw 'NTC interface differs from the driver.' }
}

# MTK_NTC_READING stores raw, signed milli-Celsius and rounded tenths of K.
function Test-T70Temperature([uint32]$Raw,[int]$Milli,[uint32]$Kelvin,[bool]$Soc,[string]$Expected) {
    $reading=[byte[]]::new(12)
    [BitConverter]::GetBytes($Raw).CopyTo($reading,0)
    [BitConverter]::GetBytes($Milli).CopyTo($reading,4)
    [BitConverter]::GetBytes($Kelvin).CopyTo($reading,8)
    if ([T70CpuView]::FormatTemperature($reading,$Soc) -ne $Expected) {
        throw "Unexpected temperature for $Raw $Milli $Kelvin $Soc"
    }
}
Test-T70Temperature 1024 58500 3317 $false '58.500'
Test-T70Temperature 1060 61000 3342 $false '61.000'
Test-T70Temperature 12345 85000 3582 $true '85.000'
Test-T70Temperature 3900 -1250 2719 $false '-1.250'
Test-T70Temperature 12345 85000 3581 $true '?'
Test-T70Temperature 4096 61000 3342 $false '?'
Test-T70Temperature 65536 85000 3582 $true '?'
Test-T70Temperature 0 0 2732 $true '?'
Test-T70Temperature 1 125001 3982 $true '?'
if ([T70CpuView]::FormatTemperature($null,$false) -ne '?' -or
    [T70CpuView]::FormatTemperature([byte[]]::new(11),$true) -ne '?') { throw 'Incomplete sample accepted.' }
Write-Output 'Board and SoC temperature records and unavailable cases passed.'

# PDH is optional. An old or unavailable performance counter must never
# hide the CPU sets or fake an idle processor.
if ([T70CpuView+Perf]::Value(0,0,0.0) -ne 0 -or
    [T70CpuView+Perf]::Value(0,1,124.875) -ne 124.88) {throw 'Invalid PDH value conversion.'}
if ($null -ne [T70CpuView+Perf]::Value(1,0,22.0) -or
    $null -ne [T70CpuView+Perf]::Value(0,2,22.0) -or
    $null -ne [T70CpuView+Perf]::Value(0,0,[double]::NaN) -or
    $null -ne [T70CpuView+Perf]::Value(0,0,[double]::PositiveInfinity) -or
    $null -ne [T70CpuView+Perf]::Value(0,0,-1)) {throw 'Failed PDH sample reported as data.'}
$cpus = @([T70CpuView+Cpu]::new(),[T70CpuView+Cpu]::new())
$cpus[0].Index = 6
$cpus[0].Parked = 1
$cpus[1].Index = 2
$f = [T70CpuView+Perf+Frame]::new()
$f.Samples['0,2'] = [Nullable[double][]]@(23.5,35,2000,100,1070,2.3,0)
$captured = @(Get-T70CpuSample -Frame $f -Processors $cpus)
if ($captured.Count -ne 2 -or $captured[0].Parked -ne 1 -or $null -ne $captured[0].Busy -or
    $captured[1].Busy -ne 23.5 -or $captured[1].InterruptsSec -ne 1070 -or
    (Format-T70CpuSample $captured[0]) -notmatch 'busy=\? utility=\?' -or
    (Format-T70CpuSample $captured[1]) -notmatch 'interruptsSec=1070 interruptPct=2.3 dpcPct=0') {
    throw 'Lost an LP or attached performance data to another CPU.'
}
$missing = @(Get-T70CpuSample -Processors $cpus)
if ($missing.Count -ne 2 -or $null -ne $missing[1].ReportedMHz) { throw 'Stale PDH frame reused.' }
Write-Output 'PDH availability, processor identity and interrupt formatting passed.'
