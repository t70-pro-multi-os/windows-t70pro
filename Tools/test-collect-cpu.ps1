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
