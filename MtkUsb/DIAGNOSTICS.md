# MtkUsb lifecycle diagnostics

Read DWORDs from HKLM\\SYSTEM\\CurrentControlSet\\Services\\MtkUsb\\Parameters\\Diag
(or the MtkUsbConnector service for the standalone Type-C owner).
Prepare, Release, and Resume fields are per device start and are copied
to their matching MtkUsbPrev* fields when the next device start rolls
the journal. Zero stage is unrecorded, not success. Existing Stage,
D0FailedAt, D0Failed, TcStage and D0ExitFailed remain unchanged.

* MtkUsbPrepareStage and MtkUsbPrepareStatus: resource-list count (1),
  descriptor (2), URS memory (3), memory count/access/shape (4–7), IRQ
  (8), connection and resource type (9–12), required apertures (13),
  Type-C resources/bind (14–15), provider (16), MAC/handoff/PHY mappings
  (17–19), interrupt creation (20), complete (21). MtkUsbPrepareDetail
  identifies the descriptor index for 2–12, the resource mask/count for
  13, or the original TCPC bind NTSTATUS for 15.
* MtkUsbReleaseStage and MtkUsbReleaseStatus: stop worker (1), release
  host lease (2), quiesce (3), halt (4), cold path stop (5), complete (6).
* MtkUsbResumeStage and MtkUsbResumeStatus: absent retained context (1),
  clock restore (2), session signals (3), session deferred to worker (4),
  source or clock changed (5), session restart result (6), retained
  signals (7), requested cold fallback (8), VBUS transition failure (9),
  VBUS deferred to worker (10), host restore result (11). The retained
  result is not the final cold fallback result; use Stage and D0Failed
  to see the final path. Deferred does not mean the port is ready.

Debugger IHVDRIVER messages record failure status from passive paths.
No additional USB transfers or register accesses are required. Diagnostic
registry values are visible immediately. Windows persists them on its regular
schedule, so a sudden power loss can omit the latest entries.

## Worker and USB-C timing

A one-shot timer backs up port interrupts. An idle host checks VBUS
and session health every 100 ms. A port interrupt or newly queued request
schedules work directly. Active PIO and isochronous transfers can request
1 ms service. The independent Type-C timer follows its protocol deadlines.

Use T70DeviceCheck's 15-second measurement for current activity.
IOCTL_MTK_USB_READ_STATS returns a 64-byte versioned snapshot under
EndpointLock. Counter differences include completed worker runs, busy
and spin microseconds, IN pipe packets, claimed interrupts, completion
DPCs and pipe faults. Spin time is included in worker time. The query
does not sample USB registers or copy transfer contents.

The registry holds the last window with a new pipe fault. A new interrupt
mask fault, spurious interrupt or quiesce saves the ISR counters at most
once per second. Normal traffic, Type-C probe counts and timing peaks
alone do not update the registry. Old values can outlive the current run.

* MaxXferUs and MaxXferEp: the longest control transfer or single EP1
  PIO transfer in the 10-second window, and its endpoint (engine status
  << 24, device address << 16, endpoint address << 8, type).
  PeakMaxXferUs and PeakXferEp: the same since start. A control transfer
  counts from its SETUP packet to its end; the worker serves the other
  endpoints meanwhile. On EP1 a NAKing OUT endpoint busy waits for its
  whole slice (bulk 4 ms, interrupt two polls at most).
* LastPipeFault: where the last of PipeFaults was (site << 28: 1 close,
  2 isochronous retire, 3 receive, 4 open, 5 fault with no URB) and the
  endpoint as above.
* TcStepPeakUs: the longest USB-C step (charger query, Type-C and PD
  step, accessory publication) since start; TcQueryPeakUs: the longest
  charger VBUS query in it. A PD partner waits 24-30 ms for an answer.
  While a PD sequence is in flight the record waits until
  it ends, or one second at most.
* TcOwnerDefers: steps that answered PD as a sink without calling BAT0.
  BAT0 holds its charger lock through a whole poll, so while a PD
  sequence can be in flight, and in Ready until the port has been quiet
  for 100 ms (one second at most), the owner query and the port report
  wait. A Hard Reset or a power role swap does not wait.
* TcOwnerBusy: steps that found a BAT0 charger poll holding the owner and
  went on with the last sample instead of waiting (QueryVbusSource with
  MTK_CHARGER_QUERY_NO_WAIT). A plain port report in that time is kept by
  BAT0 and recorded when the poll ends (MTK_CHARGER_INPUT_NO_WAIT).
* TcOwnerErrors: steps whose charger query failed. They served the port
  with the last report.
* TcI2cRetry, TcI2cStatus: HUSB311 transfers sent again (five attempts,
  100 us apart, as in the stock driver) and the status of the last failed
  attempt.
* TcChipFault: how often FAULT_STATUS was cleared << 8, and every bit seen
  in it.
* TcPdRecoveryRun: Type-C error recoveries with this partner. Above
  four the port stays on Type-C current.
* TcPdHrAt, TcPdHrError, TcPdHrLog0-7: the Hard Reset that began the
  last run of them, sent or received (state << 24, received << 16,
  valid bit 15, Hard Reset count), LastError then, and the message log
  before it, oldest first.

`Platforms/Teclast/t70proPkg/Tools/decode-usb-diag.py` decodes them.
