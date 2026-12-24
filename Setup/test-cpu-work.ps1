# SPDX-License-Identifier: BSD-2-Clause-Patent
# No access to live registry or power schemes.
$ErrorActionPreference='Stop'
. (Join-Path $PSScriptRoot 'WoaUpdate/Set-T70Cpu.ps1')
$script:store=@{}
$script:prior=$null
$script:fail=''
$script:applied=0
function Read-PolicyValue($plan,$name,$source) { $script:store["$name-$source"] }
function Write-PolicyValue($plan,$name,$source,$value) {
    $script:store["$name-$source"]=[int]$value
    if ($script:fail -eq "$name-$source") { $script:fail=''; throw 'Write failed.' }
}
function Apply-Policy($plan) { $script:applied++ }
function Read-Backup($plan) { return $script:prior }
function Save-Backup($plan,$json) { $script:prior=$json }
foreach ($source in 'AC','DC') {
    foreach ($k in $CpuKeys.Keys) {
        $store["$k-$source"]=switch -Regex ($k) {
            'MAX' {100;break}
            'THROTTLEMIN' {5;break}
            'CPMIN' {0;break}
            'SCHEDPOLICY' {5;break}
            'INCTHRESHOLD' {if ($source -eq 'AC') {60} else {90};break}
            'DECTHRESHOLD' {30;break}
            default {throw $k}
        }
    }
}
$old=$store.Clone()
Set-WorkPolicy demo Work
if (!$prior -or $applied -ne 1) { throw 'Plan not saved or applied.' }
foreach ($source in 'AC','DC') {
    if ($store["CPMINCORES1-$source"] -ne 100 -or $store["PROCTHROTTLEMIN-$source"] -ne 50 -or
        $store["PROCTHROTTLEMIN1-$source"] -ne 50 -or $store["SCHEDPOLICY-$source"] -ne 2 -or
        $store["PERFINCTHRESHOLD1-$source"] -ne 60 -or $store["PERFINCTHRESHOLD-$source"] -ne 60) { throw 'Policy target.' }
}
$blocked=$false
try { Set-WorkPolicy demo Work } catch { $blocked=$true }
if (!$blocked) {throw 'Overwrote backup.'}
Set-WorkPolicy demo Restore
foreach ($k in $old.Keys) { if ($store[$k] -ne $old[$k]) { throw "Restore $k" } }
$script:fail='PROCTHROTTLEMIN-DC'
$threw=$false
try { Set-WorkPolicy demo Work } catch { $threw=$true }
if (!$threw -or $prior) { throw 'Failed rollback.' }
foreach ($k in $old.Keys) { if ($store[$k] -ne $old[$k]) { throw "Rollback $k" } }
$store['PROCTHROTTLEMAX1-DC']=40
$store['CPMAXCORES1-DC']=50
$store['PROCTHROTTLEMIN-AC']=75
$store['SCHEDPOLICY-DC']=3
$store['PERFINCTHRESHOLD1-AC']=-1
Set-WorkPolicy demo Work
if ($store['PROCTHROTTLEMIN1-DC'] -ne 40 -or $store['CPMINCORES1-DC'] -ne 50 -or
    $store['PROCTHROTTLEMIN-AC'] -ne 75 -or $store['SCHEDPOLICY-DC'] -ne 3 -or
    $store['PERFINCTHRESHOLD1-AC'] -ne -1) { throw 'Ceiling or unsupported setting.' }
$store['CPMINCORES1-AC']=75
Set-WorkPolicy demo Restore
if ($store['CPMINCORES1-AC'] -ne 75 -or $prior) { throw 'Overwrote a later user change.' }
Write-Host 'Work profile, restore, rollback and existing limits passed.'
