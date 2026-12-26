# MD1 call audio

Cellular keeps call signaling, modem speech and the [audio adapter](../MtkAudio/SPEECH.md) separate. `IOCTL_MDM_VOICE` accepts only the three versioned operations in `VoiceIo.h`. There is no interface for arbitrary CCCI, AT or tuning payloads. It shares the existing elevated caller check and modem lock. Per-call state and tokens remain in memory.

## Start and stop

1. An unambiguous CLCCS or CLCC list establishes the active call. While active, a new list is requested every four seconds. A failed or ambiguous list clears voice eligibility immediately. A stalled control channel invalidates it after ten seconds. Radio shutdown, SIM loss, hangup or a call epoch change revoke access.
2. The user selects wired or speaker output. The app checks the matching audio adapter and asks it to PROBE the route without powering the mic. BEGIN binds the selected route, process, call epoch and current UI sequence to a lease. The modem thread owns all transmission.
3. The modem must reply to the outstanding 48 kHz request. The app accepts only the matching lease and route, then starts and checks the AP path. The window title and call panel reflect microphone state. The app does not switch to speaker on jack loss.
4. The modem lease lasts 4.5 seconds between KEEP operations. The independent microphone lease expires earlier. If a stop is requested locally the app disconnects the physical path and closes its filter handle before requesting modem speech-off. A network disconnect can initiate speech-off directly in the driver. The app never redials or reconnects audio after a failure.
5. A full transmit ring can be retried for 250 ms. After enqueue only the doorbell may be retried. Each response is bounded by three seconds. There is no transaction number in the speech ACK. If the driver cannot confirm a stop, it refuses another session until modem restart. An ordinary SMS or IMS notification does not change the call epoch.

## Transport evidence

Offline analysis used the stock vendor image's `/lib64/hw/audio.primary.mediatek.so`, SHA-256 `2e8db767ba4f36d86729ce909e859cb6ea1209ea2bc7fe6c6296718a1387b190`. The addresses below are RVAs in that build. No vendor bytes or calibration tables are included.

| Evidence | Observation |
| --- | --- |
| V1 · `SpeechOnByApplication` 0x1c0c00, `SpeechOffByApplication` 0x1c13a0 | Normal call scenario 0. Speech-on sends 0x2f20, parameter 0x19 and 128 bytes. Off sends 0x2f21 with a zero-argument mailbox. |
| V2 · `configSpeechInfo` 0x1b9260, sample-rate converter 0x2cbf40, mask wrapper 0x1c7180 | 48 kHz maps to 3. The loopback delay is copied only for scenario 2. The non-Bluetooth path can operate without an AP tuning table. |
| V3 · `speechMessageToCcciMessage` 0x1cff30 and reverse conversion 0x1d00b0 | TX uses a six-byte inline header with marker 0xa2a2. RX supports a 16-byte mailbox or a length-checked envelope with marker 0x1234. |
| V4 · `isAckMessageInPairByID` 0x2ccb80, `processModemAckMessage` 0x1bc5a0 | 0xaf20 and 0xaf21 acknowledge start and stop. The ACK parser pairs IDs and updates the speech bit. A 0xaf2b mode response cannot fulfill either request. |
| V5 · reference kernel `ccci_md_all/port/port_cfg.c`, `port_char.c` and `ccci_core.h` | MD1 ccci_aud uses queue 0, RX 4 and TX 5. The user-header port replaces the inline length with the full 150-byte write size. CCIF applies channel sequence and assertion bits. |

Windows requests the normal non-Bluetooth route, no AP DSP offload, no acoustic loopback, no optional enhancement bits, no external echo-reference stream and no shared vendor tuning table. Two physical amplifiers are modeled. Output mode is 6 for a wired device and 0 for a speaker without a SmartPA echo reference. The AP still requires the board amplifier profile for speaker output. The ACK confirms acceptance of this specific request by ID. There is no independent clock measurement or audio quality report.

## Coverage and limits

The optional [HAL comparison](Tests/VoiceHalTest.py) runs the stock ARM64 configuration, payload, mailbox, CCCI and ACK-pair routines under Unicorn. Device vectors, absent optional features, the unavailable tuning-table branch and controller callbacks are simulated. It checks both output choices against frames from the production driver before CCIF sequence insertion. The test does not recover a live Android tuning profile.

The ARM64 driver tests run real CCIF rings with a simulated peer. [Client tests](../PhoneApp/Tests/VoiceTest.c) exercise stale requests, queue backpressure, malformed and late responses, lease expiry, route selection, mute, cancellation and stop failures. The Windows adapter simulation checks SetupAPI selection, pin queries, IOCTL sizes, closure and microphone gating. No test confirms the network's IMS provisioning, that this modem accepts the profile in the field, clock lock or audible two-way speech. A separate authorized device test is required for those observations.
