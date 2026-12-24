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
            'CPMIN' {0;break}
            default {throw $k}
        }
    }
}
$old=$store.Clone()
Set-WorkPolicy demo Work
if (!$prior -or $applied -ne 1) { throw 'Plan not saved or applied.' }
foreach ($source in 'AC','DC') {
    if ($store["CPMINCORES-$source"] -ne 100 -or $store["CPMINCORES1-$source"] -ne 100) { throw 'Policy target.' }
}
$blocked=$false
try { Set-WorkPolicy demo Work } catch { $blocked=$true }
if (!$blocked) {throw 'Overwrote backup.'}
Set-WorkPolicy demo Restore
foreach ($k in $old.Keys) { if ($store[$k] -ne $old[$k]) { throw "Restore $k" } }
$script:fail='CPMINCORES1-DC'
$threw=$false
try { Set-WorkPolicy demo Work } catch { $threw=$true }
if (!$threw -or $prior) { throw 'Failed rollback.' }
foreach ($k in $old.Keys) { if ($store[$k] -ne $old[$k]) { throw "Rollback $k" } }
# A lower parking ceiling still pins that class; the other class rises to 100.
$store['CPMAXCORES1-DC']=50
Set-WorkPolicy demo Work
if ($store['CPMINCORES1-DC'] -ne 50 -or $store['CPMINCORES-DC'] -ne 100) { throw 'Class floor target.' }
Set-WorkPolicy demo Restore
if ($store['CPMINCORES1-DC'] -ne 0 -or $prior) { throw 'Restore to the ceiling change.' }
# A floor a later change raised is raised again and put back verbatim.
$store['CPMINCORES-AC']=75
Set-WorkPolicy demo Work
if ($store['CPMINCORES-AC'] -ne 100) { throw 'Floor raised.' }
Set-WorkPolicy demo Restore
if ($store['CPMINCORES-AC'] -ne 75 -or $prior) { throw 'Overwrote a later user change.' }
Write-Host 'Work profile, restore, rollback and existing limits passed.'
