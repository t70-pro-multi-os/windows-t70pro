# Two standby lines on one modem

The Android vendor image declares `persist.radio.multisim.config=dsds`, `ro.vendor.radio.max.multisim=dsds` and `ro.telephony.sim.count=2`. Windows has one movable data function. The private phone and SMS paths maintain independent standby state for both physical slots. A single voice route can be active. Data and calls may limit the second subscription's availability on air.

## Evidence and boundaries

- S1. [UART2 multiplexing](SIM-MUX.md) follows the stock daemon and the radio library. The channels carry ordinary AT command lines. Each slot has its own reply parser and a separate unsolicited-event parser. The source channel determines the line even when identical responses or indices arrive on both SIMs.
- S2. In the stock `libmtk-ril.so` with SHA-256 `b4383da384605ee7e6f6ddb6f8e6b37ce165473a06785071a1e0f670f11311a2`, `RfxBaseHandler::getSender` at 0x241a50 selects groups of 12. `RfxReader::handleUnsolicited` at 0x23a794 uses the reader group. `RfxSender::writeline` at 0x24aa8c appends CR. `RfxChannelManager` references the path table at 0x14c3e8. These are static observations.
- S3. `enableMdProtocol` at 0x324290 selects protocol mask 3 for two slots. `requestRadioPower` at 0x3248a0 constructs a bit mask from slot power and major-SIM configuration. The port targets the default MD1 mapping and requests mask 3. Other radio-capability remaps need separate qualification. `requestSyncDataSettingsToMd` at 0x3b1560 converts the zero-based default data SIM to one-based `EDALLOW=2,n`. The separate vendor RF-occupancy policy and alternate major-SIM remapping are outside this implementation.
- S4. The [Microsoft multi-SIM model](https://learn.microsoft.com/en-us/windows-hardware/drivers/network/mb-multi-sim-operations) describes extension CIDs 5 through 8. The driver reports one Windows data executor with two physical slots and a locally generated persistent modem ID. Each slot has separate call, registration, IMS, SMS and subscriber state. Phone and message selection are independent from packet routing.

## Transactions

The control lock serializes the two AT engines, CMUX and the data switch. A data change requires an idle bearer, no active or pending call, no SMS in progress and a ready destination. The driver releases data on the original line if present, selects and enables the requested line, and then applies data settings. Only after successful modem replies does the Windows protocol link move. APNs, subscriber state and messages remain on their physical line. Windows receives the mapping completion and fresh subscriber and network state. The confirmed data slot is saved in device parameters.

A rejection triggers rollback after a partially completed switch. Uncertain state blocks data activation instead of silently using another plan. Explicit CMUX refusal keeps only the raw SIM1 channel. A saved SIM2 preference does not authorize SIM1 packet service. After an ambiguous CMUX transition no raw commands can be sent on that session.

[SimIo.h](SimIo.h) uses zero-based physical slots and generation numbers. A change invalidates stale UI commands. An SMS operation is bound to a process, SIM generation and ticket. FETCH never initiates a send. Each line has its own flash message and bounded read results. Partial indications are discarded at card changes. No subscriber or equipment identifier is included in the new slot-status interface. The legacy single-line interface continues to target SIM1.

## Tests

Run `python3 -B MtkWwan/test-ring.py` with TMPDIR under the dedicated build output. `SimMuxTest` exercises framing, refusal and flow control. `SimWireTest` interleaves a SIM1 SMS read with a SIM2 call. `DualCoreTest` exercises presence changes, stale requests, the four extension CIDs, SIM2-only use, persisted mapping and data rollback. `build-mdm.py` also exercises Windows ARM64 IOCTL dispatch and response sizes. See [the app recovery guide](../PhoneApp/RECOVERY.md) for the companion build.

The tests are offline. Validate the modem's CMUX response, both networks, card replacement, IMS, data switching and standby on the real device separately before treating this as Android parity.
