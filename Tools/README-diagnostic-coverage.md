# T70 Pro full-package diagnostic verification

Scope: the 32 INF packages in the signed full Windows kit, not the
eight-package update. Microsoft TPM is tracked separately. An entry below
is not a completion mark. Capturing package identity and PnP status is not a
substitute for a driver's first failing phase and exact return status.

Acceptance for each package: pin installed INF/SYS (or DLL/EXE and service
identity); trigger one success and one controlled failure; show the first
failure, raw status and cleanup status in a bounded, read-only report for the
same boot. Distinguish absent, unsupported, unhealthy and stale rather than
printing all four as missing. Do not write registry telemetry at elevated
IRQL or under device locks; never export frame, file, packet, key, or identity
payloads. Keep storage boot paths and HAL initialization non-blocking.

| Package | Evidence path or verified gap |
|---|---|
| EmuTpmNv | ACPI HANA67C0 NV sync metadata; do not read slot contents. Test save/refuse/error without touching the TPM device. |
| HimaxTouch | Service HmDiag frame/timing counters; decode and verify poll resume and repeated-I/O failure. |
| MtkAudio | WDM phase/scalar and MtkRenderDiag; check render, capture, codec and amp rollback separately. |
| MtkBattery | BAT0 sample and Busy records; OTP=1 reproduced. Small Busy record is an older snapshot than some sample counters. |
| MtkBtif | BTIF stage/vendor bytes plus CONN acquire denial reason in .18; need same-boot failure capture. |
| MtkButtons | Buttons blob; verify sample/retry/IRQ source and sleep wake results. |
| MtkCamera | Capture lifecycle trace; offline first DMA/stop failure and cleanup not yet demonstrated. |
| MtkCameraHub | Hub record; validate record and per-sensor source against a controlled child start failure. |
| MtkConn | Attempt guard plus PMIC stage and .18 radio lease denial; guard A/B reproduced. Need physical cold boot. |
| MtkCpu | DeepIdle policy/guard values and pages, and DvfsRecord; separately capture observed HAL state where supported. |
| MtkFm | UMDF debugger and persisted fields (`MtkFm` below Device Parameters, collected as "FM, GNSS and sensor driver records"); verify physical tuner startup failure/route, not just audio endpoint visibility. |
| MtkGnss | UMDF debugger and persisted fields (`MtkGnss`, same section); verify a fabricated framework request failure, no location payload. |
| MtkGpio | Service MtkGpioDiag counter record; validate boot timestamp, interrupt masking and resume path. |
| MtkI2c | 0.1.4.5 separate per-instance D0 entry/exit success/failure records, including raw IRDY/IRCK/IRRS status and clock. Confirm on target. |
| MtkMdm | Detailed DPMAIF/boot stage, SMEM reason only in new modem candidate; verify failed mapping versus modem boot. |
| MtkPmicWake | 0.1.0.4 bounded arm/ack/quarantine/provider records, including release and remaining mask; unobserved slots omitted, no timestamps. Confirm on target. |
| MtkSd | Service init, slot and I/O records; verify failure during boot and restore with active storage. |
| MtkSensors | UMDF debugger and `MtkSensorsDiag` (`MtkSensors`, same section, without the calibration values); verify readiness, worker shutdown and preservation through suspend. |
| MtkSpm | SoC power record; verify PRM acquisition, operation and cleanup status separately. |
| MtkSystTimer | HAL extension registration and DLL; boot-sequenced SIDG raw timer evidence is not exported by ordinary service enumeration. |
| MtkThermal | 0.1.6.2 AUXADC and LVTS D0 transitions, original ACPI failure and cleanup status; failed I/O sampling after successful D0 is separate and not captured here. |
| MtkUfs | StorPort adapter MtkFindAdapter, MtkInit, MtkIo; confirm actual Windows path and decoding without extra I/O. |
| MtkUfsPower | 0.2.6.3 System event preserves first failed lower IRP, miniport, PRM, preflight/rollback and restore phases per operation; verify event persistence on target. |
| MtkUsb | MtkUsb service boot/power and bounded Type-C diagnostics; no payloads. Verify loaded host alias. |
| MtkUsbConnector | Separately built SYS from host source; own service diagnostics and role state. |
| MtkUsbFunction | UFX lifecycle debugger; needs offline lease, peer-ready mask, core init and release outcomes. |
| MtkUsbMtp | T70UsbMtp Win32 service, not a kernel service; needs bounded offline open/setup/teardown without files or paths. |
| MtkUsbRole | URS role records for route, park, drain, and D0 transition/cleanup with separate success/failure keys. Offline collector marks records potentially stale; verify Windows target. |
| MtkUsbUrsHost | Same SYS as MtkUsb in archived kit; same diagnostic path, separate INF and service identity. |
| MtkWlan | WLAN front stage/blob plus CONN acquire denial in .18; local early refusal remains distinct. |
| maliwddm | External WDDM probe journal and 16 KiB Mt6789Record; archived SYS provenance is not proof of installed execution. |
| mtkvcu | External VCU 16 KiB Mt6789Record; verify active binary and initialization/IOMMU stage from actual report. |

Microsoft TPM: collect its PnP status and TPM/TPM-WMI events; HANA67C0 is a
different device. A successful NV snapshot does not prove CRB command startup.

`Setup/WoaUpdate/Collect-T70Debug.ps1` and `T70-Collect-WoA-Full-Diagnostics.cmd`
export every value named `Mtk*` except identities, so a new record in a device
key needs no change there. A new service key goes into the full collector's
`$serviceDiagnostics`. `test-collect-records.py [path to pwsh]` runs both on a
mocked registry with the value names of the driver sources.

Offline collector coverage is not yet a 32/32 runtime result. Pin and validate
collected records with controlled tests and a Windows report before closing
a row. Preserve the separate known-good EFI and do not require test signing or
driver installation merely to run a read-only collector.

