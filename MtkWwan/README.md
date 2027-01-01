# MT6789 LTE modem

Build the ARM64 mobile broadband package for Windows 11 24H2 with an existing WDK.

```sh
python3 Windows/MtkWwan/build-mdm.py --output-dir /path/to/new/output
python3 Windows/MtkWwan/test-ring.py
```

`MtkMdm` binds to the combined modem device `ACPI\HANA67B8`. Use it with a
firmware that provides the MDM0 SSDT, the CCCI runtime handoff and the modem
PRM module, and with `MtkSpm` for the power and regulator interfaces. The
driver checks LK's reserved tag and the shared-memory ranges before it
programs the modem, follows the stock `fsm_routine_start` through handshake 1
and 2, exposes MBIM over the modem's UART2 channel and transfers raw IPv4 and
IPv6 over the DPMAIF v1 queues. Windows assigns the PDP sessions through
MBBCx. When the modem confirms SIM removal, the driver clears the subscriber
and network state and drops active data sessions. It drains any AT command in
progress before handling new requests. The SIM event notifications trigger a
fresh subscriber query.

During initialization Windows can query readiness and radio state without
waiting behind the AT setup. Two quick retries of a missing SIM response
are followed by retries after 2, 5 and 15 seconds. Exhaustion stops the
timer. A display wake can recheck that slot once. Removing the SIM or
turning the radio off cancels the timeout retry. A wake with RF already on
and no registration refreshes registration without cycling the radio.

The ARM64 package build, ACPI resource comparison and host tests use synthetic modem traffic. Device qualification for this revision still needs cold boot, both SIM slots, registration, data, calls and SMS, and recovery after a power transition.

## Dual SIM

MtkMdm 0.1.5.36 connects two slot-specific clients to one [multiplexed UART](SIM-MUX.md). See [DSDS](DSDS.md) for the Android reference, the Windows data executor, slot selection and recovery behavior.

## Cellular calls and messages

[Cellular](../PhoneApp/README.md) uses the existing MBIM SMS service and a separate versioned device interface for one voice call at a time. The MBIM function reports `MBIM_VOICE_CLASS_NO_VOICE`. The target Windows image lacks the RIL components for exposing a cellular line to PhoneSvc. Cellular can publish the modem's current call to PhoneSvc as an app call session. It sends answer, reject and end requests through the same SIM-specific driver interface. See [the Windows component check](../PhoneApp/RECOVERY.md#windows-phone-service).

A [nonempty reference string](https://learn.microsoft.com/en-us/windows-hardware/drivers/netcx/netadaptercx-limitations) keeps NDIS from claiming opens of the phone interface. The preprocessor forwards other IOCTLs, checks the requesting token and the fixed buffered layouts, and serializes with the ordinary MBIM control lock. The interface never takes arbitrary serial commands.

A request only indicates user intent. The queue revalidates the sequence and the call list before acting. An unsolicited call or SIM change can invalidate a pending request. The modem reports registration using CIREG and progress through unsolicited events and CLCCS or CLCC. Registration queries do not establish an operator-specific IMS bearer. Diagnostics on the phone interface report SMS setup and store availability and a count of indications. No number, URI or message body is added to the registry snapshot.

[MD1 speech](VOICE.md) uses PCM control channels 4 and 5 on the existing CCIF transport. It starts only on an explicit audio request for a confirmed call. Cellular checks the paired response before enabling the [PCM2 audio path](../MtkAudio/SPEECH.md). These exchanges have been exercised offline.

## Screen-off operation in S0

With LTE requested, RF still on, or a data session up, MtkMdm holds
one [nonblocking WDF power reference](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdfdevice/nf-wdfdevice-wdfdevicestopidle).
A registered phone needs unsolicited CCIF messages even with no IP bearer.
After a confirmed radio-off with all sessions down, both child devices
release their references. If the display is off and the parent is already
running, the parent retains its existing reference until display wake.
This avoids a fresh firmware boot during S0 idle. Screen-off alone never
starts an idle device. The driver records failed power requests and
releases only successful requests (including STATUS_PENDING).

The Linux references are eccci/fsm/modem_sys1.c and the noirq callbacks in
eccci/hif/ccci_hif_ccif.c and ccci_dpmaif_com.c. Ordinary suspend preserves
the modem. Linux also programs wake IRQs and can restore DPMAIF registers
after power loss. The current Windows MDM0 resources have no documented
Dx wake interrupt. The T70 keeps the paths accessible in D0. It does not
advertise packet filtering, protocol offload or wake from D3. D0 retention
may cost more standby power and limit deep idle. A system S4, removal or
directed D0 exit still drains DMA, drops sessions and powers off the modem.

At rest the control thread waits on CCIF, host activity, cooling, faults
or a real MBIM deadline. The data worker runs on DPMAIF interrupts, with
one initial drain after HS2. Outstanding uplink descriptors and blocked
control replies use a 10 ms recheck. When the screen is off and all pending
uplink queues have stalled for a second, the uplink recheck backs off to
250 ms. New sends, progress and display wake restore the fast check. Empty
queues need no timer. Reading a buffered MBIM reply lets MBBCx consume
the next fragment without waking the modem thread.

While the display is off, the driver caches default signal-bar updates.
Custom thresholds, host queries, SIM changes, calls, SMS and actual
registration changes still run. Repeated home registration reports with
the same radio technology share one refresh when the display or Windows
network idle hint permits it. Windows can still request radio off during
standby. This ends the data session even when the parent stays in D0.

Run `Collect-T70Cellular.cmd` before screen-off and after resume. Compare
`D0Entries` within the same device lifetime, `RadioHeld` and
`RadioHoldStatus`. LastDx and LastPowerAction retain the most recent exit,
possibly from a previous start. PowerActionNone by itself cannot distinguish
ordinary runtime idle from screen-off S0. When the display returns from
off, the driver checks radio state for initialized SIMs with a pending
Windows preference for RF on. It reapplies RF on if the modem reports
functionality 0 or 4. A Windows radio-off request cancels this recovery. A held reference shows a WDF
request. Network registration and power draw need separate device testing.

## Windows state after recovery

Each MBIM OPEN starts a new record of the indications sent to that client.
The physical SIM state stays with its slot. After a temporary subscription
gap or a full response queue, the driver rebuilds the pending ready status
from the current card. A child returning to D0 signals unread output again.
During the first local runtime recovery Windows sees initialization in
progress. A failed shutdown of the engine or a second failure in the same
D0 interval ends recovery and reports failure. Boot and exception drains
do not deliver AT responses to the runtime parser.

After an unclassified modem rejection of activation with no assigned
context, the next Windows activation can reapply the current dual-SIM
data settings. This also covers a restored radio and incomplete data
setup during initialization. Both data paths must be idle and the slot
assignment confirmed. A rejected setup ends that request. The driver
does not automatically repeat activation, change the APN or cycle RF.
The offline tests inject CME 5847 without assuming a carrier cause.
Hardware validation requires a new data session and a separate screen-off
cycle with matching Windows and modem readiness and registration.

In 0.1.5.61 a Windows CONNECT that overlaps standby shutdown of an
active bearer can wait up to 20 seconds for RF and packet registration.
The driver completes the original request on the same SIM and starts
it as soon as the radio and packet network are ready. A newer radio-off,
deactivation, SIM change or MBIM close cancels the waiting request.
Slot selection and APN setup start after these readiness checks.
DWORDs 47 and 48 count held CONNECT requests and activations started
after waiting. A failed screen-off request invalidates the
cached network status. Resume checks RF first. If the modem reports RF
on, the driver still waits for fresh packet registration before allowing
an activation. A voice-only registration cannot satisfy this check. With
RF confirmed off, the driver restores only the accepted Windows request.
The driver schedules up to three additional checks after 1, 3 and 10
seconds. A new radio-off request cancels the timer. No timer selects a
carrier or starts a data connection.

0.1.5.62 also holds a Windows CONNECT for the current SIM during RF or
packet recovery before the first bearer comes up. If boot or wake finds
an already requested radio off, the driver retries that request with a
bounded delay. A shared modem's CFUN=1 response does not confirm an
individual SIM's radio. If the client was unsubscribed or the response
queue was full, the driver publishes the latest registration and packet
state when the client can receive it. Windows still supplies the data
profile and sends CONNECT.

In 0.1.5.63 a fresh Windows CONNECT can restart paused or exhausted RF
recovery. Unrelated modem and call notifications leave the radio retry
deadline intact. Disconnect, packet detach and radio-off cancel queued
activations. An activation already using the AT port finishes the in-flight
command before releasing its PDN and APN table lock. Cleanup has reserved
queue space. SIM handover first drains accepted local SMS and modem cleanup
work. It keeps a separate deadline, and a late reply to an expired handover
cannot advance the next one.

An AT write rejected before it reached the modem retries up to three times
at 10 ms intervals. The response timeout starts once the modem ring has
accepted the command. CMUX flow-off suspends channel reopen until flow-on.
Ring pressure can delay a channel reopen without using up the peer retry
budget. The runtime control-ring reader yields after a bounded round-robin
pass so modem traffic cannot indefinitely delay MBIM or CMUX work.

0.1.5.64 writes MBIM alignment bytes individually. A Windows 0x1E dump
from 0.1.5.63 located the fault at a CRT memset call in DEVICE_CAPS string
padding. The writer validates its buffer and remaining space before a
write. The ARM64 test checks the basic and extended capability replies,
including the zero bytes after odd-length UTF-16 strings.

A missing or unrecognized status on a successful SIM status query uses
the bounded SIM read retry schedule. A subsequent display wake can start
another check on a failed line. Absent and PIN-locked cards stay untouched.
Starting in 0.1.5.65, a bare ERROR on the subscriber read after a usable SIM
status also follows that retry schedule before Windows sees a failure.

In 0.1.5.66, an early CONNECT on the selected data SIM waits for
subscriber readiness and packet registration using the existing 20-second
deadline. For a request with no APN, the driver resolves the current
SIM's provisioned context when starting activation. SIM removal cancels
the request.

Zero-based DWORDs 35 through 38 in MtkMdmMbimDiag record the recovery
phase (0 idle, 1 waiting for RF, 2 waiting for packet registration), the
number of failed radio-off requests, the number of activations blocked
during recovery or radio transitions, and the number of incomplete SIM
status answers. These counters contain no subscriber information.

Starting in 0.1.5.57, a SIM status received through the notification pipe
can complete the current slot's pending status read, including one arriving
up to 500 ms after OK. A negative result or card removal takes precedence.
An unlocked status still requires a fresh subscriber read. Repeated events
during that operation or its retry delay share the original retry budget.
DWORDs 39 through 43 count status lines from notifications, missing lines,
unparsed status lines, merged SIM events and empty subscriber reads.

A screen-off network policy transition cannot save an OFF preference
while the display is off. Windows retains control of the live RF state.
A retryable first handshake timeout leaves both Windows endpoints in
initialization while local recovery runs. An active file service can
extend the 30-second budget up to 120 seconds, with a five-second
inactivity limit after the original deadline.

Starting in 0.1.5.58, an OK that precedes information on a SIM,
radio or registration query starts a 500 ms wait on that command.
The first unexpected OK establishes the deadline. Subsequent OKs cannot
extend it. For a subscriber identity or network result that arrives late,
a new final response must follow the data. An ordinary SET has no such
delay. Readbacks with a leading reporting mode are kept separate from
registration events. DWORDs 44 through 46 count premature OKs, information
received during the wait and registration readbacks on the event path.
No response contents are logged.

## DPMAIF receive completion

Starting in 0.1.5.60 the worker follows the MT6789 Android receive
sequence in dpmaif_rxq_data_collect and dpmaif_rxq_tasklet. After it
returns credits, it acknowledges only the masked queue-done bit and
checks the producer again. It clears the IP-busy latch before enabling
interrupts. One final read detects packets that arrived during unmask.
An outstanding batch gets a bounded follow-up through the existing
service timer. An empty queue requires no periodic check. Bit 6 in
MtkMdmDataDiag's first DWORD records a late arrival during completion.

The ARM64 model exercises a second packet on another session during
credit return, a packet arriving at unmask, and a continuous producer
spanning the work budget. Check network counters and Windows connection
state separately on hardware. A connected bearer alone cannot establish
that an application can send and receive through the selected interface.

## Services the modem needs while it starts

Between the handshakes the modem already calls the AP. A missing or wrong
answer makes it assert, so each service follows its stock counterpart:

- File service (`FsServer.c`, stock `ccci_mdinit`): the operations, argument
  counts and error numbers in `FsProtocol.h`. The files live in the Windows
  device data directory, one folder per drive letter (`MD-Z`, `MD-X`, ...).
- NVRAM (`MdmDisk.c`, `Ext4Read.c`): on the first start the driver copies this
  tablet's own files from the `nvdata`, `protect1`, `protect2` and `nvcfg`
  partitions into those folders. It opens the internal disk for reading only;
  the Android partitions never change, and the modem's later writes stay in
  the Windows copy. `Imported-<drive>` marks a finished copy. The folders hold
  the same device identity and calibration as the partitions: do not share them.
  The modem starts only when all five drives are copied, so that it never runs
  on, or creates, an empty NVRAM. Disk arrival wakes the modem thread. It also
  checks every 250 ms while storage becomes readable, since a disk interface
  can appear before Windows can read its GPT or partitions. A permanent
  import error ends the start.
- RPC (`MdRpc.c`, stock `port_rpc.c` and `ccci_rpcd`): device-tree GPIO and
  interrupt data, and the `md1drdi` part of the modem image LK loaded. As
  `ccci_rpcd` does, the driver loads this part before releasing the modem.
  It waits for temporary storage errors and reports incompatible or malformed
  images through `DrdiLoadStatus`. ADC requests get -1:
  no stock image has the driver behind `md-auxadc`.
- System channel, once the modem is up (`port_sysmsg.c`, `ccci_swtp.c`): battery
  voltage, the two echo tests and the transmit-power request.

## Start and exception diagnostics

MtkMdm binds SPM during resource preparation. Each D0 entry creates the modem
thread, the stock `fsm_main_thread`. It resolves modem PRM, starts the modem,
serves the control plane (file, RPC and system requests, AT channel) and runs
the exception flow; D0 exit ends it. The data path is a work item that never
waits for a file request. While `prm.sys` is not started yet (`PrmStatus`
0xC0EE020D) the thread waits for the arrival of its device interface (`Stage` 6,
`Status` 0x103). No modem power lease or CCIF startup occurs while waiting.

After a start and after a runtime fault the driver writes one value per
`MDM_DIAG` field (`MdmDiag.h` explains them) to the device's
`Device Parameters` key, named `MtkMdm` plus the field name. `Stage`,
`Substep`, `BootResult` and `WaitTimeDetail` tell how far the modem got;
`FsRequestFlags`, `RpcRequestFlags` and the `Fs*`/`Rpc*` values which services
it used and which request failed; `SystemMessageDetail` is the last message on
the system channel that nothing here receives. `NvImportStatus` has four bits per
drive, `Z`, `V`, `X`, `Y`, `S` from bit 0: 0 copied, 0xf no such partition, else
the `MTK_EXT4_STATUS` of `Ext4Read.h`. `Stage` 15 with `Status` 0x103 is the wait
for the internal disk.

`MtkMdmMbimDiag` and `MtkMdmDataDiag` hold the `MBIM_CORE_SNAPSHOT`
(`MbimCore.h`) and the `MDM_DATA_SNAPSHOT` (`MdmData.h`): SIM, registration, data
sessions, the last failed AT command and how far the traffic got. They follow
every change and get the final counts when the device stops. `MtkMdmPowerStopStep`
is the `MTK_MD_POWER_STEP` (`MdPower.h`) that failed at the stop. `MtkMdmRadioOff`
keeps the Windows software radio switch across restarts. Only DWORD 1
means off. A queued radio command is tentative until it succeeds. Boot
preferences are held in memory until initialization finishes. The driver
writes off only when both Windows executors have accepted off and the host
reports no active radio or data session. The setting affects RF after the
firmware handshakes. A new MBIM client rechecks a failed subscriber on a
powered line. On a repeated ON request the dual-executor driver verifies
the current radio before rewriting the shared power mask.

CMUX frame counts are sampled with changes in modem, transport or
connection state. Frame counts
alone do not schedule a registry write.

The boot record separates firmware reads before modem release
(`DrdiLoadMs`) from time servicing file requests during the HS2 wait
(`BootFsServiceMs`). Both are elapsed milliseconds. The firmware reader
uses aligned runs up to 64 KiB and falls back to 4 KiB if the disk
rejects larger transfers.

After SIM readiness and attach APN setup, the first registration refresh runs
ahead of background SMS and IMS setup. Zero-based DWORDs 30–32 of the MBIM
snapshot measure milliseconds from AT transport readiness to initialization,
SIM readiness and the first registered state. A zero means there is no timing
sample for that milestone yet. These timings are reset at modem boot.

Starting with 0.1.5.53, DWORDs 33 and 34 describe the last screen-off
interval on physical SIM 1 and SIM 2. Check for at least 140 bytes before
reading them. Bit 0 means the display is off. Bits 1 and 2 record registration
and an active data session at entry. Bit 3 records a host radio-off request,
bit 4 loss of registration and bit 5 the end of a data session. Wake clears
bit 0. The next display-off transition starts a new record.

For IMS diagnosis, set the `MtkMdmBlockHostIms` DWORD to 1 under
`HKLM\SYSTEM\CurrentControlSet\Services\MtkMdm\Parameters` and restart the
modem device. The driver rejects new
Windows IMS data sessions before issuing modem commands and records the
switch value and the number of rejected requests in `MtkMdmMbimDiag`.
Set the value to 0 and restart the modem device to restore normal handling.

When the modem raises an exception, its watchdog fires or a handshake times
out, the driver runs the stock exception flow (`MdException.c`:
`ccci_fsm_ee.c`, `mdee_dumper_v3.h`) and stores what the modem reports:

- `MtkMdmExReason`: 1 handshake 1 timeout, 2 handshake 2 timeout, 3 watchdog,
  4 exception; `MtkMdmExTimeDetail`: when (system time in 100 ns).
- `MtkMdmExFromMessage`: 1 when the modem sent the record in `MD_EX_REC_OK`, 0
  when it is what the shared memory holds.
- `MtkMdmExClassDetail`: 0 assert, 1 fatal, 2 custom, 3 no valid record.
- `MtkMdmExFileDetail` (`core|file|task`), `MtkMdmExLineDetail` and
  `MtkMdmExPara1Detail`..`3` for an assert; `MtkMdmExCode1Detail`..`3`, `Pc`,
  `Lr`, `Fault` and `Cause` for a fatal error.
- `MtkMdmExRecordDiag` and `MtkMdmExSramDiag`: the raw exception overview and
  the last 72 bytes of the CCIF SRAM with the modem's boot trace;
  `MtkMdmExMpuStatus0`..`2`: the EMI MPU violation registers before
  they are cleared; `MtkMdmExBootStatus0`/`1`: the modem's boot status.

A fault of the DPMAIF data path has its own values and leaves those of the modem
alone: `MtkMdmExDataTimeDetail`, `MtkMdmExDataStep` (`MdmDataFault*` in
`MdmData.h`) and `MtkMdmExDataDetail`, the value that belongs to the step.

A later start preserves the `MtkMdmEx*` values. Starting with 0.1.5.41 an
The receive BAT tables point to payload chunks of at most 60 KiB. The tables
stay contiguous and each descriptor has its own payload address. A failed
allocation releases buffers already allocated for that start. The device
records the allocation stage, index and byte count on failure.

The normal boot timeout is 30 seconds. After HS1, an accepted file or RPC
reply within the last five seconds permits more time for HS2, up to 90
seconds from release. BootLastReplyMs records the elapsed time of the
last accepted reply. HS1 or HS2 timeout before READY runs exception handling and the ordinary
DMA, CCIF and modem power teardown on the modem thread. Only a clean stop
allows one new boot in the same D0 entry. A second timeout keeps the failure
visible to MBIM. During HS2, a file or RPC reply with a busy CCIF notification
stays in its TX ring. The driver checks for unread replies and retries just
their notifications. `BootNotifyPending`, `BootNotifyDeferred` and
`BootNotifyKicks` describe these boot replies. After boot both SIMs use a
shared AT ring. A missed notification arms 10 ms rechecks for up to 250 ms.
The driver sends only the notification for unread commands. A concurrent
D0 exit cancels recovery and joins the modem thread before teardown.

Runtime CCIF, CMUX and DMA faults use the same bounded in-place recovery.
The two executor devices remain bound during recovery. This avoids
[automatic PnP removal and re-enumeration](https://learn.microsoft.com/en-us/windows-hardware/drivers/wdf/reporting-device-failures)
during a fault. A prior removal of the executor devices was followed by a
0xCE stop in an unloaded MbbCx callback. The stop and any retry keep the DMA
buffer ownership checks. Install the MtkMdm and MtkMdmNet packages as a
matched pair.

A Windows shutdown or restart notification closes the control and packet
paths before file system flush. The modem thread checks for cancellation
between storage reads. A file service request releases the AT lock while
the file system processes it. Each executor closes new callback admission
on D0 exit and drains the callbacks already in progress. Parent D0 exit
joins the modem and data workers before stopping DMA and powering off the
modem. During system shutdown the parent skips registry diagnostics and
the wait on their writer.

A stop at `Stage` 7, `Substep` 18 means that LK's tables lack a CCISM ring or
place it outside the mapped memory. `MtkMdmSmemReason` names the region
(1 normal ring, 2 exception ring, 5 CCB control blocks), `MtkMdmSmemRegion`,
`MtkMdmSmemBase` and `MtkMdmSmemBytes` describe it, and `MtkMdmSmemLayoutDiag`
(REG_BINARY, at most 4 KiB) holds the parsed `nc_smem_layout` and
`c_smem_layout` entries in the `MtkMdSmemDescribe` format of `MdSmem.h`. The
driver never clears the shared memory: the stock 6.12 `md_cd_start` does not,
and LK flags RAW_DFD `SMEM_ATTR_NO_MAP`.

## LTE amplifier temperature

The T70 device tree supplies a passive trip at 113500 m°C in ltepa_ntc
and a single MUTT cooler in md-cooler/pa1. It has no cooling map for
that zone. The Windows port binds MDM0 to LTPA in the modem SSDT. TPA1
uses MtkThermal 0.1.5.0 or later to sample AUXADC channel 1 via NTC0.
The 5 s control period and coefficients follow the existing board policy.

The passive callback records the Windows performance percentage. The
modem thread applies it only after the modem is running, using
the existing queue and sequence numbers. At 100 percent, a prior limit
is released. At lower percentages the reduction is mapped to the first
seven throughput limits. The last two stock levels restrict IMS service
and are excluded. This mapping is a Windows policy choice.

build-mdm.py runs ARM64 tests of the data path, the shared-memory layout, the
control plane (`Tests/MdmControlTest.c`) and the driver object with its thread
(`Tests/MdmDeviceTest.c`) in an emulator. The optional
--test-cooling switch adds the cooling callbacks and memory-backed queues. Run the platform test
Tests/test-modem-cooling.py with the merged DTB, vendor_dlkm directory
and kernel reference checkout to compare the messages to the stock
module calculations. Successful enqueue does not demonstrate that the
physical modem accepted a request or changed its throughput.

## Legacy NDIS transport and portable cores

`CcciRing.c` implements the shared-memory ring layout and CCIF frame checks
used by the stock CCCI control transport. It validates guard words, pointer
ranges, packet markers, minimum message size, alignment, wraparound, and free
space before exposing a message. DpmaifRing.c ports the stock BAT/PIT/DRB
producer, consumer and release index arithmetic, including the one-empty-slot
rule and stale hardware-index rejection. DpmaifBatCore tracks BAT slot and
buffer-token ownership and validates PIT buffer IDs, DMA address ranges, offsets
and lengths. DpmaifResources validates the four stock DPMAIF MMIO windows, the
level/high exclusive interrupt, and the fixed 64-byte CCCI handoff resource
from the HANA6797 ACPI _CRS. UEFI reads only LK's CCCI header-count and
header-table tags, reserves the parsed MD_SYS1 range, and publishes its
validated address and length in the handoff record. The Windows miniport maps
and validates that record and uses its MD1 boot flags to decide whether it may
touch DPMAIF or CCIF at all. DpmaifWdmDma.c requests a WDM DMA adapter using
DEVICE_DESCRIPTION_VERSION3 and the kernel-derived 36-bit address width. It
provides common-buffer allocation/free, alignment and address-range checks,
WDM scatter/gather map/put lifetime, and conversion of the returned list to
DPMAIF TX segments. DpmaifSgCore coalesces adjacent ranges and rejects length,
byte-count, capacity, and DMA-aperture errors before modifying the list. The
mapping reference stays held until PutScatterGatherList, and adapter release
returns busy while any mapping or common buffer remains outstanding. The raw
descriptor codec continues to represent the full 40-bit wire field.

**Legacy build only.** The build checks the pinned historical ACPI reference in
`Tests/Fixtures/LegacyCellular.asl`; it is not compiled into the current firmware.
Current EFI exposes MDM0/HANA67B8 to MtkMdm. Do not add the split devices
alongside MDM0 or retarget this INF: the two designs claim the same modem resources.

MtkWwan is an NDIS miniport INF/SYS bound to ACPI HANA6797 (DPM0) and
HANA6798 (CCF0). The tablet stock DT (`mt6789-modem.dtsi`) sets
`mediatek,dpmaif_ver = <1>`, so `ccci_hif_dpmaif_comm.c` runs
`ccci_hif_dpmaif_v1.c`, `dpmaif_drv_v1.c` and `dpmaif_reg_v1.h` (MT6297
undefined, HW_FRG_FEATURE_ENABLE, HW_CHECK_SUM_ENABLE, BAT_CNT_BURST_UPDATE).
The earlier v3-derived plans in DpmaifHwCore.c do not describe this block and
are not used by the miniport.

DPM0 (DPMAIF, GSIV 273): MiniportInitializeEx maps the four DPMAIF pages
(ao_ul with ao_dl at +0x400, pd_ul with pd_dl at +0x100 and pd_misc at +0x400,
pd_md_misc, pd_sram) and the CCCI handoff record. Only when the record is a v2
record with MD1_IMAGE_LOAD_OK and MD1_BOOT_STATUS_MATCHED does it touch the
hardware; otherwise the adapter stays down with no register, DMA or interrupt
use. With a booted modem it reads (never writes) INFRACFG_AO
MODULE_SW_CG_3_STA bit 26 (CLK_IFRAO_DPMAIF_MAIN) and TOPCKGEN CLK_CFG_13 bit
31 (dpmaif_main_sel PDN); a gated clock fails the device (Code 10). It then
allocates the v1 tables (2048-entry PIT, 1024-entry request and fragment BATs,
four 2048-entry DRBs), posts 1023 request buffers of 1664 bytes and 1023
fragment buffers of 1920 bytes, and applies the dpmaif_start sequence:
drv1_dpmaif_intr_hw_init, dpmaif_rx_hw_init, the burst BAT add/enable and
dpmaif_tx_hw_init. Every poll is bounded (1 us steps, 20 ms per plan phase,
PASSIVE_LEVEL). The line interrupt is then registered with
NdisMRegisterInterruptEx, as stock enables its IRQ after dpmaif_start. The ISR
performs the dpmaif_irq_cb reads, IP-busy clear, UL/DL status acknowledge and
queue-done masks; 32 consecutive empty interrupts mask every source and remove
the adapter instead of storming. Halt deregisters the interrupt, masks all
sources, disables UL arbitration and both DL BAT queues and waits for UL/DL
idle before any DMA memory is freed; if idle is not reached the memory is kept.
The stock INFRA reset and the INFRA_DPMAIF_CTRL wakeup routing write are not
performed because INFRACFG_AO belongs to MtkMali.

CCF0 (CCIF, GSIV 258 and 259): the same SYS binds it as a hidden adapter with
no bindings. With a booted modem and CLK_IFRAO_CCIF_AP/CCIF_MD on (INFRACFG_AO
MODULE_SW_CG_1_STA bits 23/26, read only), it maps the AP CCIF page and
connects both lines with IoConnectInterruptEx under one spin lock. Line 0 is
md_ccif_isr (acks RCHNUM bits 0..15), line 1 md_cd_ccif_isr (bits 15..30).
RCHNUM bits 24..30 lie outside the 24 decoded channels but are acked like
stock md_cd_ccif_isr does, so they cannot trip the empty-interrupt guard.
The CCIF cores are compiled into Driver.c because build.py has a fixed source
list.

The v1 receive table allocates 12 bytes per PIT. On the first receive
interrupt the driver snapshots one producer-owned entry and logs its type
and decode status. Receive credits and packet delivery are disabled until
the consumer and BAT replacement path are connected. DRB submission, CCIF
SRAM/ring-buffer start, the CCCI handshake and MBIM/WWAN OIDs are pending.
DriverCaps and DeviceCaps return NOT_SUPPORTED.

Microsoft recommends WDF/WDM DMA for ARM64 rather than NDIS scatter/gather
DMA; the implementation follows that recommendation
([IoGetDmaAdapter](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-iogetdmaadapter),
[DMA_OPERATIONS](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/ns-wdm-_dma_operations),
[GetScatterGatherList](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nc-wdm-pget-scatter-gather-list)).

The wire format is based on the stock reference files
`kernel-reference/mindone/modules/ccci_ccif/ccci_ringbuf.c` and
`kernel-reference/mindone/modules/ccci_md_all/hif/ccci_ringbuf.h`. The
15-bit receive sequence check follows `kernel-reference/mindone/modules/ccci_md_all/hif/ccci_hif_cldma.c`;
the 16-byte header layout follows
`kernel-reference/mindone/modules/include/drivers/misc/mediatek/include/mt-plat/mtk_ccci_common.h`.
Their SHA-256 values at the time of this port were
`e1fd1b18fa30bc2558eaed4b8156bed6070c9d1251e07c998857b6ea1f552c7d`,
`eeb7deb3d8be64b2cc8a4925de4b922cdf92a990adea1f482a6e37fd156eebc3`,
`78acfedd59053f62a281a04d771280006bab63e614ba2bb5c66ad443a130ae00`, and
`f422efd13e6e8c7eb8725dfc1634c5b953a800b95dba517e975e09fd1919ad36`.
The ring implementation retains the source license (`GPL-2.0-only`).

Run the production C core under address and undefined-behavior sanitizers with:

```sh
python3 Windows/MtkWwan/test-ring.py
```

`python3 Windows/build.py --wwan-ring-test --output-dir Build/NAME` also
compiles the CCCI ring, CCMNI table, DPMAIF cores, WDM DMA adapter and NDIS miniport into ARM64 Windows objects and an unsigned SYS/INF package. Host checks exercise the portable cores; Windows DMA callbacks and NDIS loading are not executed.

CcciNet.c ports the stock CCMNI index-to-channel table plus reverse lookup by
RX or TX channel. It preserves index 8 as the unused LAN-replica placeholder,
per-interface DL-ACK choices, no-ACK sentinels, and the MD_SYS1 multi-queue flag. The tablet stock DT sets
mediatek,md_generation to 0x1897 (6295), which selects the non-6293 port table.
The mapping source hashes are port_net.c
56ce39691d52d6cc34766a7659ae74b0ff76f17d6aa3b31c8bc6ffbfabbc687c,
port_cfg.c dcc5521fb81e00a866b9b94cdf59c43757459f3a3a917cc45af25a78571700f6,
ccci_core.h b2a861230ae814a20f5c14e4390a69d5818168b0e9d5f0ffe3c7895a65c0fefa,
and mt6789.dtsi c4439005ebcb7a8e5e64fde976214209eaffcfc9b157b5d7b89741c8dd2a9f09.
The channel table is now used by the NDIS miniport package described below; the channel map itself still does not provide a working network path.

The 16-byte CCCI message header is decoded without treating `data[1]` as an
RX length. The stock 15-bit per-channel receive-sequence check is also
implemented; it reports a gap without selecting modem recovery policy. The
ASan/UBSan host checks cover all 22 CCMNI indices, ACK sentinels, the MD_SYS1
multi-queue flag, ring initialization, exact frame layout, TX backpressure,
RX/TX wraparound, malformed markers and lengths, incomplete messages, and
read-buffer size errors. The combined CCCI/CCMNI test passes 236 checks. The
ARM64 Windows kernel objects built by the command above are CCCI ring 6,653
bytes, CCMNI map 2,339 bytes, DPMAIF descriptor 6,236 bytes, ring lifecycle
3,648 bytes, BAT ownership 4,866 bytes, TX packet plan 1,679 bytes, ACPI resource mapper 3,412 bytes, SG normalizer 1,055 bytes, and WDM DMA adapter 8,033 bytes. The PnP miniport invokes WDM common-buffer allocation during initialization
when LK reports no MD1 image-load error. This flag does not prove live modem power or boot. The production WDM common-buffer-vector callbacks are exercised by the host
harness: allocation/free lifetime, indexed-element address/alignment checks,
out-of-range addresses, null allocation, unsupported callbacks and failure
cleanup pass 86 checks. Scatter/gather mapping is not yet used by the miniport. BAT refill/reclaim, packet completion and Windows MBIM behavior remain unimplemented.

## DPMAIF v3 descriptor decoder

DpmaifDescriptor.c decodes normal and message PIT entries, BAT entries, and uplink data/message descriptors as explicit little-endian words. It encodes BAT addresses plus the stock uplink message/data descriptors emitted by set_drb_msg/set_drb_payload. Field layouts come from MT6789 kernel-reference commit a71515dbaf0d539ffb36416f14186dad17eef743, header mindone/modules/include/drivers/misc/mediatek/eccci/hif/ccci_hif_dpmaif_v3.h (SHA-256 b3d8edac78acc50b77b3c7d5a212e05d378c5f76dab649317a90b99868f889b4). The decoder preserves reserved fields and combines buffer-ID extension bits. MtkDpmaifRxWalkStep carries message-PIT channel/checksum metadata across data PIT entries and marks c_bit=0 as packet completion. DpmaifRing ports stock RX PIT observation/consumption/credit release and TX DRB reserve/commit/completion/release index arithmetic, including the one-empty-slot producer rule. The WDM adapter wrapper requests the source-derived 36-bit DMA width, allocates and frees common buffers, maps MDLs to WDM scatter/gather lists, and retains its lifetime reference until PutScatterGatherList. DpmaifWdmNormalizeScatterGatherList converts and validates mapped ranges before the existing TX packet planner. CcciCcifCore ports the stock 24-channel AP CCIF send busy check/write order and normal/exception receive acknowledgement masks. Its host checks cover busy/no-space/invalid channels, write order, both IRQ masks, the per-line ISR service with its empty-interrupt guard, and the CCIF clock-gate check; the miniport's CCF0 adapter calls it from both ISRs. The HANA6798 resource mapper validates the two stock CCIF MMIO windows and both level/high IRQs for that adapter. DpmaifHwCore now plans the stock common SRAM clear and MD_SYS1 remap, interrupt masking, RX PIT/request+fragment BAT, four TX DRB queues, and final init-done writes. Its bounded callback executor is tested with fake MMIO for register updates, masked polls, timeout, cancellation, malformed plans, and I/O errors. The miniport applies the v1 plans described above instead; the v3 builders remain only as tested reference code. Host ASan/UBSan tests cover 73 descriptor/PIT/TX/BAT encode checks, 84 ring lifecycle checks, 71 BAT slot/ownership checks, 66 TX packet-plan checks and 15 WDM SG-list normalization checks, all including 36-bit DMA boundary cases where applicable, plus 22 HANA6797 ACPI resource-map checks, 13 CCCI memory-handoff checks, 32 separate-table layout checks, and 446 DPMAIF v3/v1 plan, ISR, stop and fake-MMIO executor checks, 113 CCCI CCIF send/ack/line-service checks, and 16 HANA6798 CCIF resource-map checks.

python3 Windows/MtkWwan/test-ring.py runs the portable CCCI/CCIF send/ack, CCMNI, DPMAIF descriptor, ring, BAT, TX, DMA, HANA6797/HANA6798 resource-map, startup-plan, and fake-MMIO suites under ASan/UBSan. Windows/build.py --wwan-ring-test compiles those portable cores and the queue-layout helper as ARM64 objects and does not link NDIS. Windows/build.py --wwan-driver builds and links the unsigned NDIS miniport and runs source/INF package checks. The v1 interrupt-init, RX-init, BAT-start, TX-init, stop, ISR and mask helpers are checked against fake MMIO by DpmaifHwCoreTest.c, and the CCIF line service and clock helpers by CcciCcifCoreTest.c. Neither target loads the driver.


### MtkMdm DPMAIF diagnostics

For a PnP start failure at MtkMdm stage 7/substep 9, use the existing
diagnostic collector on Device Parameters. MtkMdmDpmaifStartStep distinguishes
not reached (0), already armed (1), BAT encoding (2), plan building (3),
plan execution (4), and complete (5). BAT kinds are normal (0) and fragment
(1), and BAT descriptor indices are zero-based. Result is the native
descriptor, ring-plan, or execution result for that step. Execution records
the one-based operation index, region, operation kind, offset, mask,
expected value and last observed value (only when valid). These are existing
reads; no additional hardware read or retry is issued.

MtkMdmDpmaifStop* uses the same trace and includes not armed (6). The raw
data-stop, reset, board power-off and both lease-return statuses are
separate from the boot failure; 0x103 means a reset or release was not
attempted. Start/stop uptime fields indicate when each snapshot was written.
The boot power-provider release count, last result, and first failure are
separate from acquire and PRM execution. Neither an unobserved release nor
a Busy result identifies another owner. Live IHVDRIVER output includes
boot state, execution and cleanup, with no network payloads or IMSI.
