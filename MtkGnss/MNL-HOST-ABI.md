# MNL host: the stock engine ABI and how the host meets it

This describes what the stock MediaTek MNL engine (`libmnl.so`, AArch64,
built for bionic, SHA-256 in `MnlHost.h`) expects from its process and
from `mnld`. It also describes how `engine/` provides each piece on Windows
ARM64 and on Linux AArch64. Addresses are virtual addresses in the stock
images: `l:` is `/vendor/lib64/mt6789/libmnl.so`, `m:` is `/vendor/bin/mnld`
from the same build. They are pointers for checking the stock behaviour,
not copies of it. No stock code, text or data is reproduced here or in
`engine/`.

## 1. Boundary

    provider (Driver.c)                    engine (engine/*.c)
    ---------------------------------      -------------------------------------
    Windows GNSS DDI, NMEA parsing,        ELF loader, bionic shim, mnld-like
    sessions, MtkConnRadioIo channel  <--  callback table and run/stop sequence,
    MNL_HOST_LOWER                    -->  MNL_HOST_OUTPUT (NMEA, events, log)

The provider calls `MnlHost*` from one thread at a time. The engine never
calls `MnlHost*` back. It calls `MNL_HOST_LOWER` and `MNL_HOST_OUTPUT` from
its own threads.

## 2. Image

- ELF64, AArch64, `ET_DYN`, no `PT_INTERP`, no `PT_TLS`, no `DT_INIT`, two
  `DT_FINI_ARRAY` entries (not run: the host never unloads into a live
  process).
- Relocations: `DT_ANDROID_RELR` (1668 relocated words), Android packed
  `APS2` RELA (10 entries, all `R_AARCH64_ABS64`), `DT_JMPREL` with 327
  `R_AARCH64_JUMP_SLOT`. Of the jump slots, 188 resolve inside the image,
  because exported functions are called through the PLT.
- 139 undefined symbols, all versioned `@LIBC` (libc and libm). Each one is bound to a shim (`engine/MnlShimList.h`). A missing
  shim fails the load with `MNL_E_SYMBOL` and names the symbol in
  `MNL_HOST_DIAG.MissingImports` and the log.
- One reservation for the whole span (0x99c000). Pages between segments
  stay reserved and inaccessible.
- Protections are the per-page union of the segment flags, then `PT_GNU_RELRO`
  loses write. No page is both writable and executable. The instruction cache
  is flushed over the executable range.

`engine/tests/check_relocations.py` re-derives the expected image from the
file with its own ELF/RELR/APS2 parser and compares it byte for byte with a
dump of the loaded image.

## 3. Execution model

**Thread pointer.** libmnl reads the stack-protector canary at
`[TPIDR_EL0 + 0x28]` (bionic TLS slot 5) at 1077 sites. It uses no other
TLS slot, no `x18`, no `svc` and no LSE atomics.

Every engine thread owns a 16-slot block (`MNL_THREAD.Tls`). Slot 5 holds a
per-host random canary with a zero low byte. Slot 12 holds the host's own
`TPIDR_EL0` value.

Guest code runs with `TPIDR_EL0` pointing at the block. Each import goes
through a gate stub (`MnlAsm.c`) that:

1. restores the host value;
2. calls the shim;
3. switches back.

On Windows, `TPIDR_EL0` is user-writable and preserved per thread. The TEB
is in `x18`. `MnlOsCheckThreadRegister` verifies this preservation across
waits before anything is loaded.

**Stacks.** Bionic code does not probe guard pages. Every thread that runs
guest code is therefore engine-owned, with a fully committed 1 MB stack. A
host control thread executes every provider request that enters libmnl
(start, stop, inject, delete aiding). The provider thread only posts the
request and waits, bounded.

**Varargs.** `printf`, `sscanf`, `vsnprintf` and `__vsnprintf_chk` arrive
with AAPCS64 placement. On Windows ARM64, by contrast, variadic arguments are
passed in general registers only. The two direct thunks store `x0`-`x7`,
`q0`-`q7` and the caller's stack pointer into an explicit AAPCS64 `va_list`
(`MNL_VA_LIST`). They then call `MnlFormatV` or `MnlScanV`. The `v*`
functions receive a pointer to the caller's AAPCS64 `va_list` and copy it.
The same formatter runs on both systems. It formats doubles exactly
(arbitrary precision), as bionic does.

**Leaving the engine.** None of the following ends the process:

- `abort`, `exit`, `__stack_chk_fail`;
- a failed fortify check (`__*_chk`);
- `free` of a block the heap did not hand out.

Each of them:

1. records the reason (`MNL_HOST_DIAG.LastAbort`);
2. raises `MNL_EVENT_ASSERT` with `MNL_ASSERT_*`;
3. unwinds the calling engine thread to its entry with `MnlLongJmp`.

The host is then faulted. The next stop abandons the engine instead of
calling `mtk_gps_mnl_uninit`, every other engine thread leaves at its next
import call, and the provider destroys the host. `setjmp`/`longjmp` are the
host's own. libmnl uses them only in its ASN.1 decoder.

**Forced stop.** `Terminating` is checked at every blocking shim (lock,
condition wait, sleep, DSP read and write, timer wait). Each blocking shim
waits in slices of at most 100 ms. A thread that is still in guest code when
the bound expires makes `MnlHostDestroy` return `MNL_E_POISONED`. The image
then stays mapped for the life of the process.

## 4. Bionic shim

| Area | What libmnl needs | Host behaviour |
|---|---|---|
| Threads | `pthread_create/join/exit/kill/self/equal`, sched params. Thread table l:0x748738, 0x20 per entry, handle at +8. The handle must be stored before the start routine runs. | Engine threads with tagged handles. `pthread_kill` on a finished thread gives `ESRCH`. |
| Signals | `SIGUSR1` with `SA_SIGINFO`, without `SA_RESTART`, wakes a thread to exit: `read` must fail with `EINTR`, condition waits and sleeps end early. `SIGRTMIN` (35), installed with `signal()`, runs a handler that calls `pthread_exit`. | Pending bits per thread, delivered at interruptible shims. `SA_RESTART` restarts the call. `SIG_DFL` only interrupts. |
| Timers | `timer_create(CLOCK_MONOTONIC, SIGEV_THREAD)`, relative one-shot. Uses: the L1 and L5 watchdogs (2 s, re-armed before each DSP read), the DSP2 halt timer, and a 1 s join timeout. | One helper thread per timer. The callback runs as an engine thread. |
| Locks | Bionic 40-byte mutex, 48-byte cond, `CLOCK_REALTIME` absolute timeouts. | Word locks and sequence condition variables (`MnlSync.c`). |
| Files | NV `mtkgps.dat` (`r+b`/`w+b`), cache files, EPO files. `MNL_Config.xml` is copied from `/vendor/etc/` to `/data/vendor/gps/` (`fgets`, `strtok`, `remove` + `rename`, `chmod`, `access`). | `/data/vendor/gps/*` maps to `DataDirectory` (read-write). `/vendor/etc/*` maps to `ConfigDirectory` (read-only). Everything else is `ENOENT`. `..` is refused, and so are control characters and Windows-reserved characters or names. |
| DSP fds | `open("/dev/stpgps")` (L1) and `"/dev/stpgps2"` (L5) are not opened by libmnl. They arrive as fds in the driver config. | Descriptors are bound to `MNL_HOST_LOWER` functions 2 and 6 (section 7). |
| Sockets, epoll, termios | Used only on the offload, debug-port and UART paths, which the config disables. | Sockets fail with `EACCES`. `epoll_create` fails with `ENOSYS`. Termios on a DSP fd fails with `EFAULT`, as stpgps does; libmnl ignores the result. |
| libc | `qsort` (BSD, not stable), `rand` (BSD `random` TYPE_3), `strtok` (per thread), `strtod`, time conversion, libm. | Same algorithms. Libm is the host's, so the last bit of a transcendental result may differ from bionic's. |

## 5. mnld sequence

1. **Capability.** mnld calls `mtk_gps_get_chipset_capability_v2`
   (l:0x52cd58) with `{identity*, capability*}` and size 0xd0. The struct
   is at m:0xa0830, the identity at m:0xfd6f8, the capability at m:0xfd7b8.
   - The identity holds the chip id as `"0x%04x"` at +0 and the A-die id at
     +0x5c. Hardware and firmware words at +0xb8 and +0xbc are 0.
   - libmnl searches its table at l:0x7484a8 (37 `{identity*, capability*}`
     pairs) and caches the result.
   - For MT6789 (`0x6789` with A-die `0x6631` or `0x6635`), the capability
     gives:

     | Offset | Value | Meaning |
     |---|---|---|
     | +4 | 1 | DSP device kind |
     | +0xe | 0 | no L5 |
     | +0x14 | 0xffff6789 | chip word |
     | +0x18 | 0x2f0 | version word |

   The host passes the ids from `MTK_RADIO_INFO`. It omits an A-die id of 0,
   which matches the first entry for the chip.
2. **Register.** `mtk_gps_sys_function_register` (l:0x5427ec) takes the
   24-slot callback table. It fails if slot 0, 1 or any of 3-9 is NULL, so
   the host fills every slot.
3. **AP mode.** `mtk_gps_set_ofl_mode(0)` (l:0x53363c) writes the init
   config's mode byte (+0x68) and the global at l:0x748978. That global
   defaults to 1 (offload), and in offload mode `mtk_gps_mnl_run2` does not
   create the AP engine thread. mnld makes this call in its init path
   before run1.
4. **run1.** `mtk_gps_mnl_run1(init*, drv*)` (l:0x53dc68) copies 0x88 init
   bytes and 0x4e8 driver bytes and returns 0x12.
5. **run2.** `mtk_gps_mnl_run2()` (l:0x53dd94) starts the engine threads
   and returns 0x12 before the DSP boots. Other codes name the failed step:
   1 L1 fd, 2 NMEA tty, 3 debug tty, others a thread.
6. **Boot result.** Success is slot 6 type 3. Failure is slot 0 code 0xb.
   The engine thread boots the DSP and needs the DSP input thread to feed it
   replies.
7. **Stop.** mnld calls `mtk_gps_mnl_uninit` (l:0x540db0) first and closes
   the DSP fds afterwards. uninit does not close them.

### Init config (0x88 bytes)

| Offset | Value | Source |
|---|---|---|
| +0x00 | u32 1 | mnld initial bytes |
| +0x10 | u16 100 | mnld default |
| +0x13 | u8 0xff | clock type supplied by the driver |
| +0x14 | u16 2000 | clock drift |
| +0x18 | u32 26000000 | clock frequency |
| +0x1c | u32 115200 | link rate (unused on stpgps) |
| +0x20 | u32 1000 | mnld default (m:0xa0824 = 1). Above 999, libmnl keeps thread priorities. |
| +0x28 | capability +0x18, ORed with 0x80000000 | GNSS mode word. The OR comes from the table at m:0x26b9c, indexed by m:0xa0cb0 (default 1). |
| +0x2c | capability +0x18 | L5 only |
| +0x30 | capability +0x14 | chip word |
| +0x34 | capability +0x14 | L5 only |
| +0x38 | u32 2 | mnld default. 4 only when the vendor BeiDou-priority property is set. |
| +0x3c… | 0 | calibration from NVRAM (none) |
| +0x4c | u32 1 | |
| +0x54 | LNA pin | stpgps ioctl 16 (`MTK_RADIO_INFO.GpsLnaPin`) |
| +0x5a | u8 1 | normal mode (not META) |
| +0x68 | u8 0 | AP mode |

### Driver config (0x4e8 bytes)

| Offset | Value |
|---|---|
| +0x04 | 0: no debug files, ports or raw dumps |
| +0x10 | L1 DSP fd |
| +0x14 | L5 DSP fd, or -1 |
| +0x1c, +0x20 | debug log size limits (0x1900000, 0x12c00000). Unused while +0x04 is 0. |
| +0x24 | 0xfffff: no debug socket thread |
| +0x28 | HAL version text, `"%.1f"`. 0.0 before a HAL reports one. |
| +0x46 | mnld version text |
| +0x64, +0x68 | ADC capture window: `EmiInit` address and address + 0x50000 (mnld reads it from the EMI device, ioctl 4) |
| +0x6d | 0: hardware suspend through slot 15 off (mnld config default) |
| +0xc8 | load type 0 (user). Watchdog timeouts log instead of asserting. |
| +0xcc | 0xffffffff |
| +0xd0 | extension header: `d2 00 06 00 55 aa 02 01` |
| +0xd8, +0x108, +0x138 | NV, offload NV and debug paths under `/data/vendor/gps/` |
| +0x1b8, +0x1d6 | L1 and L5 device names. +0x1d6 is `none` for L1-only. |
| +0x1f4 | `UseCallback`: NMEA goes to slot 2 instead of a tty |
| +0x212 | NMEA tty name (unused with `UseCallback`) |
| +0x230, +0x44c | data directory |
| +0x24e + 0x30·i | the ten EPO/QEPO/MTKNAV file paths |
| +0x42e | configuration directory |

mnld's `CLKEXT_NIOnly` XML parameter sets only an mnld-internal flag
(m:0xfbc50). It is not reproduced. The 0x44 bytes at +0x70 come from mnld
state m:0xfd9a4, and +0xb4/+0xb8 are float/double tuning values. All three
stay zero, as in mnld before any HAL configuration.

## 6. Callback table

| Slot | Prototype | Meaning | Host |
|---|---|---|---|
| 0 | `int f(int code)` | engine status: 0 fix ready, 7 fix prohibited, 0xb engine init failed (no DSP), 0xd mnld should restart | 0 and 7: `MNL_EVENT_EPOCH`, which arms the provider's counterpart of mnld's 10 s NMEA monitor (m:0x56b90, on expiry m:0x602f0). 0xb: boot failed. 0xd: `MNL_EVENT_RESET_NEEDED` / `MNL_RESET_ENGINE`. |
| 1 | `int f(const char*, int)` | debug text, also copies of NMEA | `Output.Log` |
| 2 | `int f(const char*, int)` | NMEA, one or more sentences ending in `*hh\r\n`. Only with `UseCallback`. | Split on LF and NUL, CR trimmed. Each `$` sentence goes to `Output.Nmea`. |
| 6 | `int f(int type, int len, const u8*)` | AGPS dispatcher: type 3 engine started; type 5 needs data (bit 0 UTC time, bit 1 location) | Type 3: start done. Type 5: re-inject the cached time and location. |
| 14 | `int f(const char*, int)` | proprietary `$PMTK8xx` replies meant for mnld's socket | `Output.Log` |
| 15 | hardware suspend | disabled by driver config +0x6d | returns 0 |
| others | offload, MCU, SUPL, debug-file and energy hooks; slots 20 and 22 are never read | returns 0 |

## 7. Aiding

- **Time.** `mtk_gps_inject_ntp_time` (l:0x526ee0) takes
  `{i64 UTC ms, i64 boot-clock ms at that UTC, i32 uncertainty ms}`.
  - The host keeps the provider's `(UTC, reference)` pair.
  - It re-bases the pair to "now" on the engine clock. The `BOOTTIME`
    shim is the monotonic clock.
- **Location.** `mtk_gps_inject_nlp_location` (l:0x5271bc) takes
  `{double lat, double lon, float accuracy, u32 sec, u32 nsec, u8 0, u8 1}`,
  with the time on the monotonic clock.
- **Before start.** Both injections are cached. They are given when libmnl
  asks (slot 6 type 5) and on any later inject.
- **Delete aiding.** mnld (m:0x7474c-0x747fc) turns the Android
  `GPS_DELETE_*` mask into a restart type for `mtk_gps_set_param(5, &type)`
  (l:0x523510):

  | Android mask | Restart type |
  |---|---|
  | 0 or 0x400 | 1 (hot) |
  | 1 | 2 |
  | 3 | 7 |
  | 5 or 0x7d | 3 (cold) |
  | 8 | 8 |
  | 0x3f or 0xf7ff | 6 |
  | 0xffff | 4 (full) |
  | any other mask | `mtk_gps_delete_nv_data(mask)` (l:0x52c078), then type 1 |

  `MNL_AIDING_*` bits equal the Android bits, and `MNL_AIDING_ALL` maps
  to 0xffff.
- **Start type.** `MnlHostStart`'s start type is applied the same way after
  the boot: warm 2, cold 3, full 4. Hot leaves the NV data as it is.

## 8. Lower channel

### ioctls libmnl issues on a DSP fd

| stpgps ioctl | Meaning | `MNL_HOST_LOWER` |
|---|---|---|
| 7, 8 | IC hardware / firmware version (`int*`) | `MTK_RADIO_INFO.IcHwVersion` / `IcFwVersion` |
| 9 | D1 eFuse (return value) | `MTK_RADIO_INFO.EfuseD1` |
| 10 | RTC low-power flag | `Flags & RTC_LOW_POWER` |
| 11 | co-clock flag | `MTK_RADIO_INFO.CoClockFlag` |
| 12 | trigger a CONN assert, with a reason. libmnl aborts unless this returns 0. | Returns 0 and raises `MNL_EVENT_RESET_NEEDED` with `MNL_RESET_ASSERT \| reason`. The provider asserts with `IOCTL_MTK_RADIO_TRIGGER_ASSERT`, then stops and restarts the engine. |
| 13 | WMT status query | After a lower call returns `MNL_E_RESET`: fails with the resetting errno (888); otherwise 0. |
| 14, 15 | wake lock | 0 (the provider holds power while started) |
| 16 | LNA pin (`int*`) | `MTK_RADIO_INFO.GpsLnaPin` |
| 18, 19 | hardware suspend / resume | `SetSuspend` (unused: slot 15 is off) |
| 22 | L5 LNA control | `SetLna` |
| 0x17-0x1a, 0x1d, 0x26, 0x27 | ATF and GNSS mode flag (not in stock stpgps) | `EFAULT`, as stock |

`MTK_RADIO_INFO` is queried once per start. It must report:

- `State == READY`;
- function 2 in `Functions`;
- the chip and A-die ids;
- `MaxWrite`.

`McuCommand` is not used: libmnl has no MCU path on this chip.

### Writes

`data_output` in libmnl writes the contiguous part of its 4096-byte
transmit ring in one `write`, so a single write can exceed 1996 bytes. The
escaped firmware-code frames of the DSP boot reach about 2.6 KB.

libmnl treats the fd as a byte stream:

| `write` result | libmnl response |
|---|---|
| short count | continues with the rest |
| 0 | yields, then retries |
| error | sleeps 10 ms, then retries |

So the host clamps each `write` to `MTK_RADIO_INFO.MaxWrite` (1996 when 0)
and returns the short count, and frames stay intact.

The boot frames have this layout:

1. `AA F0`;
2. an escaped length;
3. the escaped command with `FE`, then the payload;
4. an escaped checksum;
5. `AA 0F`.

The escape rule is: `AA` becomes `DE DF`, and `DE` becomes `DE E0`.
`MNL_HOST_DIAG.BootAttempts` counts handshake frames (command 8).

### Reads

The DSP input thread reads up to 512 bytes:

| `read` result | libmnl response |
|---|---|
| data | parses it |
| 0 | sleeps 20 ms |
| `EINTR` | exits |
| other errors | sleeps 50 ms |

The host reads in 100 ms slices, so a stop signal is seen promptly.

### L1-only

L1-only is the stock behaviour on MT6789, because capability +0xe is 0.
Function 6 is opened only when all three hold:

- `MNL_HOST_ENABLE_L5` is set;
- the capability reports L5;
- `MTK_RADIO_INFO.Functions` has bit 6.

Otherwise:

- driver config +0x14 is -1 and +0x1d6 is `none`;
- the init config's L5 words stay 0;
- libmnl creates no L5 threads or timers.

If opening function 6 fails, the start continues as L1-only.

## 9. NMEA

With `UseCallback`, slot 2 carries:

- `GGA`, `GSA`, `GSV`, `RMC` and `VTG` with talkers `GP`, `GL`, `GA`,
  `BD` and `GN`;
- the vendor `ACCURACY` sentence per talker.

`$PMTK` replies go to slot 14, not to `Output.Nmea`. Every sentence passed
to `Output.Nmea` starts with `$` and carries its checksum. CR LF is
removed.

## 10. Hosting in WUDFHost

- **Executable memory.** The host needs `PAGE_EXECUTE_READ` on private
  memory. A process with arbitrary-code-guard or a dynamic-code policy makes
  `MnlHostCreate` fail with `MNL_E_EXEC`; nothing is loaded.
- **Thread register.** `TPIDR_EL0` must stay per thread and untouched by
  the OS. `MnlOsCheckThreadRegister` refuses to load otherwise.
- **No unwind data.** Guest code has no unwind data. A fault in libmnl, or
  a host exception crossing guest frames, takes down the WUDFHost process,
  as any user-mode driver crash does. UMDF restarts the driver, and the next
  start reloads the engine.
- **Poisoned host.** After `MNL_E_POISONED`, the image and its threads
  remain. A clean reload needs a new host process.
- **Footprint.** The image is about 10 MB mapped. Each engine thread
  (libmnl's threads, one helper per armed timer type, the control thread;
  at most 40) commits 1 MB of stack.
- **Writable data directory.** `DataDirectory` must be writable by the
  driver's account. NV data and EPO files persist there. A fresh directory
  means a cold first fix.
- **Libm.** The host's libm differs from bionic's in the last bits of some
  results.

## 11. Building and testing

- `engine/build_engine.py --libmnl PATH` takes the build lock. It then:
  1. compiles the engine with `build.py`'s flags and links a check DLL;
  2. verifies the import list;
  3. builds `tests/MnlPortableTest.c` as a freestanding ARM64 PE;
  4. runs it under Unicorn (`tests/unicorn_run.py`).

  That last run exercises the Windows-compiled formatter, scanner, AAPCS64
  thunks and ELF loader, and checks the loaded image with
  `check_relocations.py`.

  `compile_engine(run, flags, workdir)` returns the engine objects for the
  provider's link. The provider also links `synchronization.lib`.
- `engine/tests/run_host_tests.py --libmnl PATH --config-dir DIR --work-dir NEW`
  runs on Linux AArch64. It covers:
  - the portable tests, with every expectation also checked against glibc;
  - `MnlHostTest` against a mock lower channel: load, import binding,
    protections, direct exports, path mapping, start against a silent DSP
    (L1, L5 requested with and without function 6, small `MaxWrite`), lower
    reset, abort unwinding, and stop and destroy bounds;
  - the relocation check.

The stock library and `MNL_Config.xml` are inputs only and are never added
to the repository.
