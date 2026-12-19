#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check CPU PEP service lifetime and early PPM registration policy."""
from pathlib import Path
import re

here=Path(__file__).resolve().parent
inf=(here/'MtkCpu.inf').read_text()
driver=(here/'Driver.c').read_text()
service=inf.split('[Service]',1)[1].split('[',1)[0]
shutdown=driver.partition('VOID CpuIdleShutdown(WDFDEVICE Device) {')[2].partition('\n}')[0]
started=driver.partition('case PEP_DPM_DEVICE_STARTED:')[2].partition('case PEP_DPM_DEVICE_POWER_STATE:')[0]
checks={
    'boot_start_pep': 'StartType=0' in service and
        'LoadOrderGroup=System Bus Extender' in service,
    # KMDF replaces DriverUnload after DriverEntry, so only a never-deleted
    # control device, created before the PEP exists, keeps the image loaded.
    'irreversible_pep_registration_pins_image':
        re.search(r'static NTSTATUS CpuKeepResident\(WDFDRIVER Driver\).*?WdfControlDeviceInitAllocate\('
                  r'.*?WdfDeviceCreate\(&Init.*?WdfControlFinishInitializing\(Control\)', driver, re.S) is not None and
        re.search(r'Status = CpuKeepResident\(WdfDriver\);\s*if \(!NT_SUCCESS\(Status\)\) return (?:Status|\(NTSTATUS\)T70_TRACE_RESULT\(Status\));'
                  r'.*?PoFxRegisterPluginEx\(&PepInformation', driver, re.S) is not None and
        'WdfDeviceDelete' not in driver and 'DriverUnload' not in driver.split('NTSTATUS DriverEntry',1)[1],
    'capability_query_before_mmio_domain_read':
        driver.index('if (Notification == PEP_NOTIFY_PPM_QUERY_CAPABILITIES)') <
        driver.index('if (CpuPpmBuildDomainLocked(CpuPpmDevice, Domain))'),
    'performance_query_has_bootstrap_range_before_prepare':
        driver.index('case PEP_NOTIFY_PPM_QUERY_PERF_CAPABILITIES:') <
        driver.index('if (CpuPpmBuildDomainLocked(CpuPpmDevice, Domain))') <
        driver.index('CPU_PPM_EARLY_HIGH_LITTLE : CPU_PPM_EARLY_HIGH_BIG;') <
        driver.index('case PEP_NOTIFY_PPM_PERF_CONSTRAINTS:'),
    'any_irql_notifications_never_take_ppm_lock':
        re.search(r'static BOOLEAN CpuPpmNotify\(.*?CpuPpmNotifyAnyIrql\(Handle, Notification, Data, &Accepted\)\)'
                  r' return Accepted;\s*KeAcquireSpinLock\(&CpuPpmLock', driver, re.S) is not None and
        all('case '+name+':' in driver.split('static BOOLEAN CpuPpmNotifyAnyIrql',1)[1].split('static BOOLEAN CpuPpmNotify(',1)[0]
            for name in ('PEP_NOTIFY_PPM_IS_PROCESSOR_HALTED','PEP_NOTIFY_PPM_INITIATE_WAKE',
                         'PEP_NOTIFY_PPM_QUERY_PLATFORM_STATE_RESIDENCIES','PEP_NOTIFY_PPM_IDLE_EXECUTE',
                         'PEP_NOTIFY_PPM_TEST_IDLE_STATE')),
    'kernel_callbacks_retained_for_late_constraints_refresh':
        'CpuPpmKernelInformation = KernelInformation;' in driver and
        'CpuPpmKernelInformation.RequestWorker(KernelHandle)' in driver and
        'CpuPpmPerfConstraintChange' in driver,
    # The idle path runs at HIGH_LEVEL with interrupts off: no lock, no
    # allocation, no registry, only the processor's own record slot.
    'deep_idle_execute_is_lock_free':
        all(word not in driver.split('static VOID CpuIdleExecute',1)[1].split('static BOOLEAN CpuPpmNotifyAnyIrql',1)[0]
            for word in ('KeAcquire','ExAllocate','Zw','ExAcquire')),
    'deep_idle_power_down_through_kernel_psci_halt':
        'PROCESSOR_HALT_VIA_PSCI_CPU_SUSPEND | PROCESSOR_HALT_CACHE_FLUSH_OVERRIDE' in driver and
        'CpuPpmKernelInformation.ProcessorHalt(CPU_IDLE_HALT_FLAGS,' in driver,
    # Deep states unlock only after the guard marker reached the disk.
    'deep_idle_armed_after_durable_marker':
        re.search(r'CpuIdleGuard\.Running = CpuIdleLevel;\s*if \(NT_SUCCESS\(CpuIdleWriteValue\(Key, L"DeepIdleRunning".*?'
                  r'&& NT_SUCCESS\(ZwFlushKey\(Key\)\)\) \{.*?'
                  r'InterlockedCompareExchange\(&CpuIdleAllowed, \(LONG\)CpuIdleLevel, 0\) == 0\)',
                  driver, re.S) is not None and
        '#define CPU_IDLE_HIVE_READY() T70SystemHiveOnDisk()' in driver,
    'guard_registry_io_at_passive_level':
        'static KMUTEX CpuIdleGuardLock;' in driver and 'ExAcquireFastMutex' not in driver,
    'deep_idle_needs_this_boots_timer':
        'MtkIdleTimerActive(CpuIdlePage)' in driver and 'CpuIdleStatesReported = Level != 0;' in driver,
    'release_never_enables_deep_idle_from_existing_policy':
        re.search(r'static ULONG CpuIdleStableBootLevel\(.*?return MTK_IDLE_STATE_WFI;', driver, re.S) is not None and
        'Level = CpuIdleStableBootLevel(&CpuIdleGuard, &Flags, TimerActive);' in driver,
    'pep_device_started_does_not_request_worker': bool(started) and 'CpuPpmRequestNextRefresh(' not in started,
    'clean_shutdown_disarms_first':
        re.search(r'InterlockedExchange\(&CpuIdleAllowed, CPU_IDLE_STOPPED\);'
                  r'.*?MtkIdleGuardClean\(.*?CpuIdleWriteGuard\(Key\)', shutdown, re.S) is not None and
        'ZwFlushKey' not in shutdown and
        'WdfControlDeviceInitSetShutdownNotification(Init, CpuIdleShutdown, WdfDeviceShutdown);' in driver,
    'ppm_requests_use_bounded_selector':
        'MtkCpuPpmSelect(&Dvfs->Table, Minimum,' in driver and
        'Request->MaximumPerformance, &FrequencyKhz' in driver,
}
failed=[name for name,passed in checks.items() if not passed]
if failed: raise SystemExit('MtkCpu package checks failed: '+', '.join(failed))
print('MtkCpu package checks passed: '+', '.join(checks))
