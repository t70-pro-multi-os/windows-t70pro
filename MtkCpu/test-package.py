#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check CPU PEP service lifetime and early PPM registration policy."""
from pathlib import Path
import re

here=Path(__file__).resolve().parent
inf=(here/'MtkCpu.inf').read_text()
driver=(here/'Driver.c').read_text()
service=inf.split('[Service]',1)[1].split('[',1)[0]
checks={
    'boot_start_pep': 'StartType=0' in service and
        'LoadOrderGroup=System Bus Extender' in service,
    # KMDF replaces DriverUnload after DriverEntry, so only a never-deleted
    # control device, created before the PEP exists, keeps the image loaded.
    'irreversible_pep_registration_pins_image':
        re.search(r'static NTSTATUS CpuKeepResident\(WDFDRIVER Driver\).*?WdfControlDeviceInitAllocate\('
                  r'.*?WdfDeviceCreate\(&Init.*?WdfControlFinishInitializing\(Control\)', driver, re.S) is not None and
        re.search(r'Status = CpuKeepResident\(WdfDriver\);\s*if \(!NT_SUCCESS\(Status\)\) return Status;'
                  r'.*?PoFxRegisterPluginEx\(&PepInformation', driver, re.S) is not None and
        'WdfDeviceDelete' not in driver and 'DriverUnload' not in driver.split('NTSTATUS DriverEntry',1)[1],
    'capability_query_before_mmio_domain_read':
        driver.index('if (Notification == PEP_NOTIFY_PPM_QUERY_CAPABILITIES)') <
        driver.index('if (CpuPpmBuildDomainsLocked(CpuPpmDevice, Domains))'),
    'performance_query_has_bootstrap_range_before_prepare':
        driver.index('case PEP_NOTIFY_PPM_QUERY_PERF_CAPABILITIES:') <
        driver.index('if (CpuPpmBuildDomainsLocked(CpuPpmDevice, Domains))') <
        driver.index('CPU_PPM_EARLY_HIGH_LITTLE : CPU_PPM_EARLY_HIGH_BIG;') <
        driver.index('case PEP_NOTIFY_PPM_PERF_CONSTRAINTS:'),
    'any_irql_notifications_never_take_ppm_lock':
        re.search(r'static BOOLEAN CpuPpmNotify\(.*?CpuPpmNotifyAnyIrql\(Notification, Data, &Accepted\)\)'
                  r' return Accepted;\s*KeAcquireSpinLock\(&CpuPpmLock', driver, re.S) is not None and
        all('case '+name+':' in driver.split('static BOOLEAN CpuPpmNotifyAnyIrql',1)[1].split('static BOOLEAN CpuPpmNotify(',1)[0]
            for name in ('PEP_NOTIFY_PPM_IS_PROCESSOR_HALTED','PEP_NOTIFY_PPM_INITIATE_WAKE',
                         'PEP_NOTIFY_PPM_QUERY_PLATFORM_STATE_RESIDENCIES','PEP_NOTIFY_PPM_IDLE_EXECUTE',
                         'PEP_NOTIFY_PPM_TEST_IDLE_STATE')),
    'kernel_callbacks_retained_for_late_constraints_refresh':
        'CpuPpmKernelInformation = KernelInformation;' in driver and
        'CpuPpmKernelInformation.RequestWorker(KernelHandle)' in driver and
        'CpuPpmPerfConstraintChange' in driver,
    'ppm_requests_use_bounded_selector':
        'T70CpuPpmSelect(&Domains[Domain], Minimum,' in driver and
        'Request->DesiredPerformance, Request->MaximumPerformance' in driver,
}
failed=[name for name,passed in checks.items() if not passed]
if failed: raise SystemExit('MtkCpu package checks failed: '+', '.join(failed))
print('MtkCpu package checks passed: '+', '.join(checks))
