# MT6789 GNSS and A-GPS integration handoff

## Observed device provenance

From the existing hashed stock vendor_a GNSS extraction and ELF dynamic
symbols, not from network or receiver operation:

| Stock artifact | SHA-256 | Observed role |
| --- | --- | --- |
| gps_drv_stp.ko | 938639b15d88f4a2d777c14bdd777408c561c341cc8805c250c4db3568908260 | GPS character-device transport over WMT/STP; read/write transport uses channel 2 |
| mnld | 84a1fb54c907a5b67db931cadf2af674163110f7b30703c62fc27839fce2c390 | Imports the vendor assistance setters plus EPO/QEPO/MTKNAV update functions |
| libmnl.so | ae71dc763ef0f69ee2be01fde6dd7c48e4c4ddd2aab4cd3eeaa868d0abb3c319 | Exports EPO verification, extraction and update, along with assistance agents |
| android.hardware.gnss-impl-mediatek.so | 968f41196e50b2be082fc105435962f0676c75dcbe059f932d1a27fbaef28ef2 | Exports the MediaTek dispatcher for SUPL server settings and time/location injection, separate from its NMEA callback |

Static references do not prove that the stock modem firmware, assistance
network or position engine accepted a request. The STP payload is vendor
binary data, not a raw NMEA stream. The offline shared frame tests and
NMEA tests therefore cover different boundaries.

## Where the position engine runs

The CONN GNSS block is a DSP behind STP; it does not compute fixes:

- `gps_drv_stp.ko` exposes STP channel 2 (`/dev/stpgps`, WMT function 2) and
  channel 6 for L5 (`/dev/stpgps2`, WMT function 6). `/dev/gps_emi` maps
  consys EMI + 0x400000 (0xFFFFF bytes) for MPU setup and ADC-capture reads.
- `libmnl.so` (7.6 MB, AP side) carries the DSP images (`*_DSP_00*` tags such
  as `BONNACL1_DSP_0041_C299`), the boot code that loads them over the link
  (`_BootDSP_UART_V2`), and the measurement/PVT engine
  (`mtk_gnss_get_measurement`, `mtk_gps_get_position`,
  `mtk_gps_sys_nmea_output`). `mnld` runs it and emits NMEA to the HAL.
- The offload variants (`*_from_mcu`, `AP_OFL_MODE`, `/dev/gps2scp`) need
  `gps_scp`, which the stock `vendor_dlkm` does not contain.

Windows takes only `GNSS_FIXDATA` from the driver (`IOCTL_GNSS_LISTEN_NMEA`
is for OEM test tools, and NMEA logging does not replace fix data), so a
Windows GNSS driver for this chip needs its own DSP loader and a host
measurement-to-position engine equivalent to `libmnl.so`. Power control and
STP channel plumbing alone cannot produce a fix.

## Receiver feasibility on Windows

Power and transport, from `gps_drv_stp`, `wmt_drv` and `WMT_SOC.cfg`:

- `/dev/stpgps` is a byte pipe. Open turns on WMT function 2 (L1) and
  registers the channel 2 event callback, write is `mtk_wcn_stp_send_data`
  on channel 2, read is `mtk_wcn_stp_receive_data`. `/dev/stpgps2` does the
  same for function 6 and channel 6 (L5).
- `WMT_SOC.cfg` sets `wmt_gps_lna_enable=0` and `co_clock_flag=1`, so
  function-on first enables VCN28 (`mtk_wcn_consys_hw_vcn28_ctrl`), muxes
  GPS_SYNC, drives the host LNA pin (DT pinctrl states for GPIO 25 and 26)
  and then sends the WMT function-control command.
- The driver ioctls cover chip, hardware and firmware versions, the RTC,
  co-clock and eFuse flags, the LNA pin number, WMT GPS MCU commands
  (`mtk_wmt_gps_mcu_ctrl`: firmware log, hardware suspend and resume, L5
  LNA) and reset notifications.
- `/dev/gps_emi` opens EMI MPU region 29 over consys EMI + 0x400000
  (0xFFFFF bytes) to the AP and CONN domains and has ioctls that copy MNL
  NVRAM data between a file and that region. mnld opens it while setting up its ports.

Host software, from `mnld` and `libmnl.so`:

- mnld opens the device nodes. `libmnl.so` names none of them and reaches
  the link through a 24-slot callback table registered with
  `mtk_gps_sys_function_register`.
- libmnl boots the DSP over the link (`_BootDSP_UART_V2`: code fragments,
  start and exec addresses, a cipher key). It carries 44 chip-specific DSP
  images.
- After boot, acquisition assistance, channel assignment, measurement
  decoding, navigation-word parity and the ephemeris store all run on the
  host (`vApply_ACQ_ASS`, `AssignedC0`, `MEAS_DEC`,
  `mtk_gps_get_word_parity`, `AMDNA_EPH_*`). The DSP stream is
  tracking-loop data for that code, not pseudoranges or decoded ephemeris,
  and its format is not published.

An open single-point engine needs pseudoranges and broadcast ephemeris.
Producing them without libmnl means re-implementing its receiver control
and measurement formation against an undocumented, chip-specific protocol,
so that route is not a workable target.

The remaining route is to run the stock `libmnl.so` unchanged inside the
Windows provider. Its ELF properties make that possible:

- It needs only libc and libm: 139 imports, no C++ runtime imports.
- It has no TLS segment and no `tpidr_el0`, `x18` or system-call
  instructions.
- Relocations are BIND_NOW: RELR, 10 `R_AARCH64_ABS64` and 327
  `R_AARCH64_JUMP_SLOT`.

It also needs:

- An ELF loader.
- A bionic-ABI shim with LP64 type layouts. It must read AAPCS64 `va_list`
  for the printf and scanf family, because Windows ARM64 passes variadic
  floating-point arguments in integer registers.
- A replacement for mnld's callback layer.
- A `libmnl.so` staged with a SHA-256 check and never committed.

This is the route taken: the engine host behind [MnlHost.h](MnlHost.h)
runs the stock `libmnl.so` (see `MNL-HOST-ABI.md` with the engine sources).

Either route needs the same lower interface from the STP, WMT and EMI owner:

1. An STP client for channels 2 and 6: open, close, write, blocking read
   with cancellation, and reset start and end notification.
2. WMT functions 2 and 6 on and off, including the VCN28, GPS_SYNC and
   host-LNA steps above.
3. Pass-through for the WMT GPS MCU command and the version, RTC,
   co-clock and eFuse queries.
4. The GPS EMI window (consys EMI + 0x400000, 0xFFFFF bytes) opened to the
   AP and CONN domains, with read and write access for the NVRAM copy.

The CONN bus owner offers this as the radio channel interface
(`Silicon/MediaTek/MediaTekPkg/Include/MtkConnRadioIo.h`,
`Platforms/Teclast/t70proPkg/Docs/CONN-RADIO-CLIENT-INTERFACE.md`).

## The Windows provider

- [Lower.c](Lower.c) is the radio channel client and the engine's
  `MNL_HOST_LOWER`. It opens the GNSS PDO's local target, reads QUERY_INFO
  after every open and keeps one WAIT_EVENT pending for later changes. Every
  request names the session that OPEN returned: `STATUS_INVALID_HANDLE`
  means an unknown or old session and `STATUS_CONNECTION_RESET` an old
  generation (CLOSE ignores the generation, and a stale CLOSE never closes
  a newer open). Writes are split at the reported MaxWrite (1996 in
  version 1) and retried with a bounded backoff while the STP window is
  full; reads run in slices of at most 500 ms. TRIGGER_ASSERT passes the
  engine's CONN assert request to the supplier on an open session.
- L5 is off unless `Device Parameters\MtkGnss\EnableL5` is 1: stock libmnl
  on MT6789 reports no L5 capability and runs L1 only. With it set, the
  engine is built with `MNL_HOST_ENABLE_L5` when QUERY_INFO offers function
  6; the engine opens function 6 only when libmnl also reports L5, and runs
  L1 when OPEN(6) fails, after which later engines are built for L1 until
  ResetEngine.
- [Nmea.c](Nmea.c) assembles the engine's GGA, RMC, GSA, GSV and ACCURACY
  sentences into one fix per epoch. The first ACCURACY field is the
  horizontal accuracy at 68 percent (Android's Location accuracy).
- [Driver.c](Driver.c) is the GNSS DDI (UMDF 2.33):
  - capabilities: single-shot sessions only; no tracking, distance or
    geofence sessions, breadcrumbs, NMEA listening or blob injection;
  - GET_FIXDATA with basic, accuracy and satellite data. HorizontalAccuracy
    is the 95 percent radius: the 68 percent value times 1.6214623 (circular
    normal); a fix is final once that radius meets the requested accuracy
    at the requested confidence, or at the response time. A deadline without
    a fresh position yields a final event with STATUS_IO_TIMEOUT and no fix
    details, including while waiting for CONN. After a final fix or the last
    stop, the worker releases GPS and L5 unless another session needs them.
    The final event remains available until consumed or expired. See
    [IOCTL_GNSS_STOP_FIXSESSION](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/gnssdriver/ni-gnssdriver-ioctl_gnss_stop_fixsession).
  - SetLocationServiceEnabled (no engine until the platform enables
    location), ResetEngine (rebuilds the engine host) and ClearAgnssData
    (deletes the engine's aiding data; the next start is cold);
  - LISTEN_AGNSS asks for time, then position, after each engine start;
    INJECT_AGNSS takes time (`MnlHostInjectTime`, referenced to the
    request's arrival in QueryPerformanceCounter milliseconds) and position
    (`MnlHostInjectLocation`, the 95 percent radius converted to 68
    percent). A busy engine fails the injection with `STATUS_IO_TIMEOUT`
    and the data is asked for again.
- Engine events: `MNL_EVENT_RESET_NEEDED` stops and restarts the engine
  (after TRIGGER_ASSERT when its detail is `MNL_RESET_ASSERT`) for as long
  as a session needs it: stock mnld exits for a restart (0x602f0) and init
  starts it again, without a count. An engine that was positioning and
  finishes no epoch (`MNL_EVENT_EPOCH`) for 10 s is restarted the same way;
  that limit and the 35 s start and 30 s stop bounds are mnld's timers
  (0xa0844, 0xa0840, 0x59280). `MNL_EVENT_ASSERT` (libmnl aborted)
  destroys the engine and fails the device so that it restarts in a new host
  process. The event and NMEA callbacks take only the fix spin lock and
  queue work, so they never wait on the engine lock held around
  `MnlHostStart` and `MnlHostStop`.
- The engine runs inside this driver's WUDFHost process, which the INF keeps
  to itself (`UmdfHostProcessSharing=ProcessSharingDisabled`). An engine that
  does not stop, or that aborted, fails the device so that it restarts in a
  new host process. The framework stops restarting a device that keeps
  failing within a short time (MSDN "Reporting Device Failures").
- Diagnostics: `Device Parameters\MtkGnss` holds the record
  ([Diag.h](Diag.h)); `Platforms/Teclast/t70proPkg/Tools/decode-gnss-diag.py`
  decodes it. The driver leaves disk persistence to the registry lazy writer.
  `stage-gnss-package.py` adds the two stock files to a package
  after checking their SHA-256. `Windows/Setup/build-signed-update.py` runs it
  on the stock vendor image, so every signed set contains the package.

Windows references: [driver requirements](https://learn.microsoft.com/en-us/windows-hardware/drivers/gnss/gnss-driver-requirements),
[AGNSS injection](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/gnssdriver/ni-gnssdriver-ioctl_gnss_inject_agnss),
and [device capabilities](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/gnssdriver/ns-gnssdriver-gnss_device_capability).
