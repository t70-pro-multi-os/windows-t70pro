#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the tablet ACPI WWAN miniport package and its not-ready behavior."""
from pathlib import Path
import re
import subprocess

here=Path(__file__).resolve().parent
root=here.parents[1]
inf=(here/'MtkWwan.inf').read_text()
driver=(here/'Driver.c').read_text()
asl=(root/'Windows/MtkWwan/Tests/Fixtures/LegacyCellular.asl').read_text()
memory_map=(root/'Platforms/Teclast/t70proPkg/Library/MemoryMapLib/MemoryMapLib.c').read_text()
acpi_dir=root/'Silicium-ACPI/Platforms/Teclast/t70pro'
modem_asl=(acpi_dir/'Modem.asl').read_text()
mdm_inf=(here/'MtkMdm.inf').read_text()
mdm_device=(here/'MdmDevice.c').read_text()
memory_ranges=[]
for source_path in sorted(acpi_dir.glob('*.asl')):
    source_text=source_path.read_text()
    # Expand silicon descriptors into their board owners. The alternative USB
    # role devices are outside this default-profile resource scan.
    source_text=re.sub(
        r'^[ \t]*#include "(\.\./\.\./\.\./Silicon/MediaTek/MT6789/Resources/[^"\n]+\.asi)"[ \t]*$',
        lambda match: (source_path.parent/match[1]).read_text(), source_text, flags=re.M)
    source_text=re.sub(r'//.*$', '', source_text, flags=re.M)
    depth=0
    devices=[]
    pending_device=None
    for line in source_text.splitlines():
        for token in re.finditer(r'Device\s*\(\s*(\w+)\s*\)|[{}]',line):
            if token.group(1) is not None:
                pending_device=token.group(1)
            elif token.group(0)=='{':
                depth+=1
                if pending_device is not None:
                    devices.append((depth,pending_device))
                    pending_device=None
            else:
                while devices and devices[-1][0]==depth:
                    devices.pop()
                depth-=1
        owner=(source_path.name,tuple(name for _,name in devices))
        for match in re.finditer(
                r'Memory32Fixed\s*\(\s*(?:ReadOnly|ReadWrite)\s*,\s*(0x[0-9a-fA-F]+|[0-9]+)\s*,\s*(0x[0-9a-fA-F]+|[0-9]+)\s*\)',
                line, re.I):
            start=int(match.group(1),0)
            length=int(match.group(2),0)
            if length:
                access=match.group(0).partition('(')[2].partition(',')[0].strip()
                memory_ranges.append((start,start+length,owner,access))
memory_ranges.sort()

def acpi_overlap_allowed(left,right):
    # Windows reports overlapping ranges of two devices as a resource
    # conflict (Code 12); only one device's own ranges may overlap.
    return left[2]==right[2]

memory_ranges_disjoint=all(
    left[1] <= right[0] or acpi_overlap_allowed(left,right)
    for i,left in enumerate(memory_ranges)
    for right in memory_ranges[i+1:])
usb_handoff=next((r for r in memory_ranges if r[0]==0x43F7F100),None)
ccci_handoff=next((r for r in memory_ranges if r[0]==0x43F7F180),None)
checks={
 'legacy_and_live_acpi_bindings_are_distinct':(
     re.search(r'Device\s*\(MDM0\).*?Name\s*\(_HID,\s*"HANA67B8"\)',modem_asl,re.S) is not None
     and r'ACPI\HANA67B8' in mdm_inf and r'ACPI\HANA67B8' not in inf
     and not any(re.search(r'Name\s*\(_HID,\s*"HANA679[78]"\)',p.read_text())
                 for p in acpi_dir.glob('*.asl'))
     and 'Modem.asl' in (acpi_dir/'AcpiTables.inf').read_text()
     and 'Cellular.asl' not in (acpi_dir/'AcpiTables.inf').read_text()),
 'mdm_data_path_has_its_control_and_interface':all(v in mdm_device for v in (
     'D->Data.Control = &D->Control;','MdmDataSetInterface(&D->Data, Session, Info->Interface);')),
 'net_setup_class':'Class=Net' in inf and 'ClassGuid={4D36E972-E325-11CE-BFC1-08002BE10318}' in inf,
 'acpi_hana6797_binding':'ACPI\\HANA6797' in inf and
     re.search(r'Device\s*\(DPM0\).*?Name\s*\(_HID,\s*\"HANA6797\"\)',asl,re.S) is not None,
 'dpm0_noncoherent_dma_declared':re.search(r'Device\s*\(DPM0\).*?Name\s*\(_CCA,\s*Zero\)',asl,re.S) is not None,
 'acpi_interfaces_enabled':all(re.search(
     r'Device\s*\('+name+r'\).*?Name\s*\(_STA,\s*0x0F\)',asl,re.S) is not None
     for name in ('DPM0','CCF0')),
 'mb_raw_ip_inf_contract':all(v in inf for v in (
     '*IfType=243','*MediaType=9','*PhysicalMediaType=8','EnableDhcp=0',
     'UpperRange,0,"flpp4, flpp6"','LowerRange,0,"ppip"')),
 'ndis_service_binding':all(v in inf for v in (
     'AddService=MtkWwan,2,ServiceInstall','ServiceType=1','StartType=3',
     'ServiceBinary=%12%\\MtkWwan.sys','LoadOrderGroup=NDIS')),
 'source_derived_dma_and_resources':all(v in driver for v in (
     'MtkDpmaifMapResources','MtkDpmaifWdmDmaInitialize',
     'MtkDpmaifWdmAllocateCommonBuffer','MtkDpmaifWdmFreeCommonBuffer',
     'MtkDpmaifWdmAllocateCommonBufferVector',
     'MtkDpmaifWdmGetCommonBufferVectorElement',
     'MtkDpmaifWdmFreeCommonBufferVector','MtkDpmaifBatPostInitialBuffers',
     'MtkDpmaifQueueMemorySizes','MtkDpmaifBuildQueueLayout',
     'WwInitializeQueueMemory','PitMemory','RequestBatMemory',
     'FragmentBatMemory','TxDrbMemory','RequestBatBuffers',
     'FragmentBatBuffers','RequestBatSlots','FragmentBatSlots',
     'WwInitializeRxBatPools','MtkDpmaifV1BuildStartupPlan',
     'StartupPlanCount','StartupPlanBuilt',
     'MtkCcciMemoryHandoffIsValid','CcciHandoffLength',
     'NdisMSendNetBufferListsComplete(Adapter->NdisHandle',
     'NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL','MtkWwSendCompleteFlags',
     'MtkWwCopyFromDeviceMemory',
     'NdisMGetDeviceProperty','NdisMMapIoSpace','MtkWwZeroDeviceMemory','NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2',
     'NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2')),
 'dsdt_ssdt_memory32fixed_resources_do_not_conflict':(
     memory_ranges_disjoint and usb_handoff is not None and
     usb_handoff[1]-usb_handoff[0]==0x40 and
     ccci_handoff is not None and ccci_handoff[1]-ccci_handoff[0]==0x40 and
     'Memory32Fixed (ReadOnly, 0x43F7F180, 0x40)' in modem_asl and
     'Memory32Fixed (ReadOnly, 0x43F7F100, 0x40)' in
         (acpi_dir/'DSDT.asl').read_text()),
 'firmware_reserves_md1_handoff':(
     'Memory32Fixed (ReadOnly, 0x43F7F180, 0x40)' in asl and
     'MTK_CCCI_MEMORY_HANDOFF_ADDRESS' in driver and
     'PublishCcciMemoryHandoff (TRUE)' in memory_map and
     'MtkCcciMemoryHandoffIsValid' in driver),
 'firmware_discovers_and_reserves_lk_md1':(
     'ParseCcciMdMemory' in memory_map and
     'RANGE_OWNER_MODEM_MEMORY' in memory_map and
     'mCcciTagReader (Base, InfoBytes' in memory_map and
     'ArmMmuEnabled ()' in memory_map and
     'LoadExistingCcciHandoff' in memory_map),
 'unsupported_device_caps_do_not_claim_modem_ready':re.search(
     r'case OID_WWAN_DEVICE_CAPS:.*?return NDIS_STATUS_NOT_SUPPORTED;',driver,re.S) is not None,
  "packet_filter_set_query_state_matches":(
     "MtkWwPacketFilterStore(Value, &PacketFilter)" in driver and
     "Adapter->PacketFilter = (ULONG)PacketFilter;" in driver and
     "*Current = Requested;" in (here/"NdisCallbackCore.h").read_text()),
 'driver_model_not_advertised_until_complete':all(
     re.search(r'case '+oid+r':.*?return NDIS_STATUS_NOT_SUPPORTED;',driver,re.S)
     is not None for oid in ('OID_WWAN_DRIVER_CAPS','OID_WWAN_DEVICE_CAPS')),
}
try:
    stock_modem_dt=subprocess.check_output(['git','-C',str(root.parent/'kernel-reference'),
        'show','HEAD:mindone/dts/mt6789-modem.dtsi'],text=True,stderr=subprocess.DEVNULL)
except (OSError,subprocess.CalledProcessError):
    stock_modem_dt=''
ccif_inf=inf.partition('[InstallCcif.NT]')[2].partition('[InstallCcif.NT.Services]')[0]
checks.update({
 # dpmaif_ver selects ccci_hif_dpmaif_v1.c in ccci_hif_dpmaif_comm.c.
 'stock_dt_selects_dpmaif_v1':'mediatek,dpmaif_ver = <0x01>;' in stock_modem_dt and
     'interrupts = <GIC_SPI 241 IRQ_TYPE_LEVEL_HIGH 0>;' in stock_modem_dt and
     'interrupts = <GIC_SPI 226 IRQ_TYPE_LEVEL_HIGH 0 GIC_SPI 227 IRQ_TYPE_LEVEL_HIGH 0>;' in stock_modem_dt,
 'acpi_hana6798_binding':'ACPI\\HANA6798' in inf and
     re.search(r'Device\s*\(CCF0\).*?Name\s*\(_HID,\s*\"HANA6798\"\)',asl,re.S) is not None and
     'Characteristics=0xC' in ccif_inf and 'AddReg=CcifReg' in ccif_inf and
     'HKR,Ndi\\Interfaces,UpperRange,0,"noupper"' in inf and
     'HKR,Ndi\\Interfaces,LowerRange,0,"nolower"' in inf,
 'driver_version_bumped':'DriverVer=11/26/2026,0.1.3.0' in inf,
 'dpmaif_v1_start_interrupt_and_stop':all(v in driver for v in (
     'WwModemBooted','WwCheckDpmaifClock','MtkDpmaifV1ClockReady',
     'Status = WwPrepareQueueStart(Adapter);','WwStartDpmaif','StartupArmIndex',
     'NdisMRegisterInterruptEx','NdisMDeregisterInterruptEx',
     'NDIS_CONNECT_LINE_BASED','MtkDpmaifV1ServiceInterrupt',
     'MtkDpmaifV1BuildStopPlan','WwStopDpmaif','DmaQuiesced',
     'NdisMRemoveMiniport','KeStallExecutionProcessor','MTK_WWAN_PLAN_BUDGET')),
 'ccif_interrupts_connected':all(v in driver for v in (
     '#include "CcciCcifCore.c"','#include "CcciCcifResources.c"',
     'MtkCcciCcifMapResources','MtkCcciCcifClocksReady',
     'MtkCcciCcifServiceLine','IoConnectInterruptEx','CONNECT_FULLY_SPECIFIED',
     'IoDisconnectInterruptEx','KeFlushQueuedDpcs','CcifInterruptLock')),
 # INFRACFG_AO/TOPCKGEN belong to MtkMali: MtkWwan maps them read-only.
 'soc_clock_pages_read_only':'PAGE_READWRITE' not in driver and
     'PAGE_READONLY | PAGE_NOCACHE' in driver and
     re.search(r'WwReadSocRegisters\s*\(\s*MTK_WWAN_INFRACFG_AO_BASE',driver) is not None,
})
failed=[name for name,passed in checks.items() if not passed]
if failed: raise SystemExit('MtkWwan package checks failed: '+', '.join(failed))
print('MtkWwan package checks passed: '+', '.join(checks))
