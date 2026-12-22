# FM receive audio path

The FM receiver in the connectivity combo chip (MT6631/MT6635 A-die) sends its
audio as I2S to the SoC audio front end (AFE). The receiver is the I2S master
and runs at 32 kHz. The AFE receives it on the CONNSYS I2S input as slave, an
asynchronous sample-rate converter (ASRC) converts it to the memif rate, and
the interconnect routes it into the UL3 record memif (VUL2), which writes a
DRAM ring and raises IRQ14.

```
receiver (I2S master, 32 kHz, connsys pad)
  -> AFE_CONNSYS_I2S (slave, I2S format, 16-bit)
  -> ASRC 2CH (in 32 kHz, out 48 kHz)
  -> interconnect I34/I35 -> O32/O33 (AFE_CONN32_1 bit 2, AFE_CONN33_1 bit 3)
  -> memif VUL2 (UL3), 48 kHz stereo 16-bit, DRAM ring
  -> IRQ14 every period
```

Sources: the MT6789 AFE kernel driver (`mt6789-dai-i2s.c`,
`mt6789-afe-pcm.c`, `mt6789-dai-src.c`, `mt6789-afe-clk.c`, `mt6789-reg.h`,
`mt6789-interconnection.h`, `mt6789_mt6366.c`), the audiosys clock driver
(`clk_mt6789_audiosys.c`), the stock FM module (`fmradio_drv_mt6631_6635.ko`:
`fm_cust_config_setup`, `mt6631_PowerUp`/`PowerDown`,
`mt6635_PowerUp`/`PowerDown`, `*_i2s_info_get`), the stock audio HAL device
and policy configuration, and the effective device tree. The device tree has
no FM-specific audio properties: the AFE node (0x11210000, 0x2000 bytes) and
its interrupt are the only inputs.

## 1. What the FM driver must send to the receiver

The receiver's audio interface is fixed by the stock configuration for both
chip types: path I2S, mode master, 32 kHz, pad connsys. It is not changed at
run time: MT6635 registers no I2S-set operation, and the stock HAL queries
the I2S information (rate, master/slave, pad) to configure the AFE side.

At the end of power-up, after the chip is running and before tuning, in this
order:

| Step | Access | Address | Value |
|---|---|---|---|
| 1 | FM core register write | 0x9B | 0xF9AB |
| 2 | connsys host register write | 0x81024064 | 0x00000014 |
| 3 | connsys host register write | 0x81024058 | MT6635: 0x888100C3. MT6631: 0x888100C3 if the value returned by the connectivity-ops query at the start of power-up (`fm_wcn_ops` slot at offset 0x60) is greater than 2, otherwise 0x888100F3 |
| 4 | connsys host register write | 0x81024054 | 0x00000100 |

At power-down, before the receiver power-down command sequence:

| Step | Access | Address | Value |
|---|---|---|---|
| 1 | connsys host register write | 0x81024064 | 0x00000004 |
| 2 | connsys host register write | 0x81024058 | 0x88800000 |
| 3 | connsys host register write | 0x81024054 | 0x00000180 |

The AFE side below assumes exactly this receiver output: I2S master, 32 kHz,
stereo, on the connsys pad. If the receiver ran at another rate, only
AFE_ASRC_2CH_CON4 (input rate) would change.

## 2. AFE side in the stock kernel

Register offsets are from the AFE base 0x11210000.

### 2.1 Clocks and power

* The AFE must be on (AUDIO_TOP_CON0 bit 2 ungated, AFE_DAC_CON0 AFE_ON), as
  for every other AFE path. MtkAudio's `MtkAfePowerOn` already does this.
* The ASRC clock `aud_connsys_i2s_asrc` is AUDIO_TOP_CON1 (0x004) bit 12
  (PDN_CONNSYS_I2S_ASRC; bit set means gated, no set/clear aliases). Its
  parent is `audio_ck`, the AFE's own clock, so nothing outside the AFE is
  needed. The stock AFE driver looks the clock up but never enables it, so
  the stock path runs with whatever state the gate has after boot.
* No APLL, no PMIC, no GPIO: CONNSYS I2S is slave (bit clock from the
  receiver) and its pad selection 0 is the internal connsys connection.

### 2.2 CONNSYS I2S and ASRC configuration (BE hw_params)

| Register | Offset | Stock write |
|---|---|---|
| AFE_CONNSYS_I2S_CON | 0xc78 | write 0x0000000C: I2S_FMT=1 (I2S, bit 3), I2S_SRC=1 (slave, bit 2), WLEN=0 (16-bit, bit 1), INV_PAD_CTRL=0, I2SIN_PAD_SEL=0 (connsys, bit 28), I2S_EN=0 |
| AFE_CONNSYS_I2S_CON | 0xc78 | I2S_BYPSRC (bit 6) = 0: use the ASRC |
| AFE_CONNSYS_I2S_CON | 0xc78 | I2S_MODE (bits 8..11) = rate code of the output rate (48 kHz: 10), giving 0x00000A0C |
| AFE_ASRC_2CH_CON3 | 0xc8c | output rate: 0x001E0000 (48 kHz), 0x001B9000 (44.1 kHz) |
| AFE_ASRC_2CH_CON4 | 0xc90 | input rate: 0x00140000 (32 kHz) |
| AFE_ASRC_2CH_CON9 | 0xca4 | 0x00036000 |
| AFE_ASRC_2CH_CON10 | 0xca8 | 0x0002FC00 |
| AFE_ASRC_2CH_CON6 | 0xc98 | 0x00007EF4 |
| AFE_ASRC_2CH_CON5 | 0xc94 | 0x00FF5986 (CALI_EN, bit 0, still 0) |
| AFE_ASRC_2CH_CON2 | 0xc88 | CHSET_IS_MONO (bit 16) = 0: stereo |

The rate values are the frequency divided by 1600 in 16.16 fixed point
(48000/1600 = 30 = 0x1E0000, 32000/1600 = 20 = 0x140000); the general ASRC
driver uses the same encoding with CON3 as output and CON4 as input.

Rate codes (memif MODE, I2S_MODE, IRQ MODE): 8k=0, 11.025k=1, 12k=2,
384k=3, 16k=4, 22.05k=5, 24k=6, 352.8k=7, 32k=8, 44.1k=9, 48k=10.

### 2.3 Interconnect (DAPM path power-up, before trigger)

| Mixer | Register | Offset | Bit |
|---|---|---|---|
| UL3_CH1 <- CONNSYS_I2S_CH1 (I34) | AFE_CONN32_1 | 0x980 | 2 |
| UL3_CH2 <- CONNSYS_I2S_CH2 (I35) | AFE_CONN33_1 | 0x984 | 3 |

The other UL3 inputs (DL1/DL2/DL3 in AFE_CONN32 0x4cc and AFE_CONN33 0x408)
stay 0. The bits are cleared when the path powers down.

### 2.4 Memif VUL2 (UL3) and IRQ14

| Register | Offset | Use |
|---|---|---|
| AFE_VUL2_CON0 | 0x20c | MODE bits 24..27 = 10 (48 kHz), MONO bit 8 = 0, HALIGN bit 4 = 0, HD_MODE bits 0..1 = 0 (16-bit). Bit 15 (SW_CLEAR_BUF_FULL) is a command and is never written back. |
| AFE_VUL2_BASE_MSB / BASE | 0x210 / 0x214 | ring start, high / low 32 bits |
| AFE_VUL2_CUR_MSB / CUR | 0x218 / 0x21c | write pointer (read only) |
| AFE_VUL2_END_MSB / END | 0x220 / 0x224 | last byte of the ring |
| AFE_AGENT_ON / _SET / _CLR | 0x1b00 / 0x1b04 / 0x1b08 | VUL2_ON is bit 19 |
| AFE_IRQ_MCU_CNT14 | 0x60c | bits 0..17: frames per period |
| AFE_IRQ_MCU_CON2 | 0x2e8 | IRQ14 MODE bits 24..27 = rate code |
| AFE_IRQ_MCU_CON0 | 0x3a0 | IRQ14_MCU_ON bit 14 |
| AFE_IRQ_MCU_STATUS / CLR | 0x3a4 / 0x3a8 | bit 14 |
| AFE_IRQ_MCU_EN / SCP_EN | 0x3b4 / 0x3d4 | bit 14: route IRQ14 to the AP, not the SCP |

The memif has no agent-disable or MSB-enable register. All AFE interrupts
share the one AFE interrupt line.

### 2.5 Start and stop order

The capture front end uses DPCM trigger order PRE for both directions, so the
memif (FE) is triggered before CONNSYS I2S (BE) on start and on stop.

Start:

1. memif: AGENT_ON VUL2_ON = 1; then `udelay(300)` because the period is at
   most 10 ms; then IRQ14 count, IRQ14 mode, IRQ14_MCU_ON = 1.
2. CONNSYS I2S: AFE_CONNSYS_I2S_CON I2S_EN (bit 0) = 1; AFE_ASRC_2CH_CON5
   CALI_EN (bit 0) = 1; AFE_ASRC_2CH_CON0 (0xc80) CHSET_STR_CLR (bit 4) = 1;
   AFE_ASRC_2CH_CON0 ASM_ON (bit 0) = 1.

Stop:

1. memif: VUL2_ON = 0, IRQ14_MCU_ON = 0, IRQ14 status cleared.
2. CONNSYS I2S: ASM_ON = 0; CALI_EN = 0; I2S_EN = 0; I2S_BYPSRC = 1.

CHSET_STR_CLR is set on start and left set on stop.

### 2.6 Rates, formats and the stock HAL

* The CONNSYS I2S DAI offers 44.1 and 48 kHz on the memif side; the ASRC
  input is always 32 kHz. Data is two channels; the memif stores 16-bit
  samples (HD_MODE 0).
* The HAL records FM through the CONNSYS-to-capture-3 path: CONNSYS I2S into
  UL3 (VUL2), the `Capture_3` front end. An alternative path through hardware
  gain 1 into UL6 (VUL4, `Capture_6`) exists; hardware gain 1 is otherwise
  used only by the hostless FM-to-speaker path (CONNSYS I2S -> GAIN1 -> DL
  outputs), which plays without the CPU.
* The policy configuration offers the FM tuner input as 16-bit, mono or
  stereo, 8 to 48 kHz.

## 3. Windows capture endpoint design

### 3.1 Data path and format

UL3/VUL2 as in the stock recording path, ASRC output 48 kHz, stereo, 16-bit:
the same format, ring geometry and period arithmetic as the microphone
(VUL12). The existing `MtkCaptureMiniport`/`MtkCaptureStream` (48 kHz stereo
S16 only, one stream, `MtkCaptureHost` interface) are reused unchanged. Ring
192000 bytes, 10 ms period = 1920 bytes = 480 frames. The hostless path and
hardware gain 1 are not used: the app renders to the output it chooses.

### 3.2 Hardware sequences

All register accesses run under the AFE interrupt lock (`Execute`), as the
microphone's do, and every expect is a single readback (no polling).

Start, after the platform access check:

| # | Register | Operation |
|---|---|---|
| 1 | 0x004 | read; if bit 12 is set, clear it and remember that this path cleared it; expect bit 12 = 0 |
| 2 | 0x214, 0x224, 0x210, 0x220 | ring base low, end low, base high, end high (32-bit DMA, high = 0) |
| 3 | 0x20c | update MODE=10, MONO=0, HALIGN=0, HD_MODE=0, never bit 15; expect those fields |
| 4 | 0xc78 | write 0x0000000C, then update bits 8..11 = 10, bit 6 = 0; expect 0x00000A0C in bits 0..11 and bit 28 = 0 |
| 5 | 0xc8c, 0xc90, 0xca4, 0xca8, 0xc98, 0xc94 | 0x001E0000, 0x00140000, 0x00036000, 0x0002FC00, 0x00007EF4, 0x00FF5986 |
| 6 | 0xc88 | update bit 16 = 0 |
| 7 | 0x980, 0x984 | update bit 2 = 1, bit 3 = 1 |
| 8 | 0x3d4, 0x3b4 | update bit 14 = 0, update bit 14 = 1; expect 0x3b4 bit 14 |
| 9 | 0x1b04 | write 0x00080000; expect 0x1b00 bit 19 |
| 10 | (sleep) | at least 300 µs, outside the lock |
| 11 | 0x60c, 0x2e8, 0x3a0 | count = period frames (bits 0..17), IRQ14 mode bits 24..27 = 10, bit 14 = 1 |
| 12 | 0xc78, 0xc94, 0xc80, 0xc80 | bit 0 = 1, bit 0 = 1, bit 4 = 1, bit 0 = 1 |

The FM interrupt service is attached in the same locked step as 9, as the
microphone attaches its service with the memif enable. Whether step 1 cleared
the converter clock gate is kept until the stop and reported in the
diagnostic record (3.7).

Stop (also the rollback of a failed start, from the failed step back):

| # | Register | Operation |
|---|---|---|
| 1 | 0x1b08, 0x3a0, 0x3b4, 0x3a8 | write 0x00080000; update bit 14 = 0; update bit 14 = 0; write 0x00004000; expect 0x1b00 bit 19 = 0 |
| 2 | 0xc80, 0xc94, 0xc78, 0xc78 | bit 0 = 0, bit 0 = 0, bit 0 = 0, bit 6 = 1 |
| 3 | 0x980, 0x984 | bit 2 = 0, bit 3 = 0 |
| 4 | 0x004 | set bit 12 again only if start cleared it |

Stop step 1 detaches the interrupt service in the same locked step, after
reading the final position. Position: with VUL2_ON set, read 0x218, 0x21c,
0x218 (high, low, high; up to three attempts while the high word changes),
offset = cursor - base rounded down to 16 bytes, valid only inside
[base, end]. This is the VUL12 position code with the VUL2 offsets.

### 3.3 Interrupt

IRQ14 goes through the shared AFE interrupt handler like IRQ13. The handler
owns IRQ0, IRQ13 and IRQ14 (`Owned` 0x6001) and handles an
`FmService`/`FmFaulted` slot for status bit 0x4000 exactly like
`CaptureService`.

* Start step 8 routes IRQ14 to the AP in the locked step that attaches the
  service; stop step 1 turns IRQ14 off, unroutes it and detaches the service
  in one locked step. While the FM stream runs, IRQ14 is a serviced source:
  each selected IRQ14 notifies the stream's service and is cleared with every
  other selected bit, after the notification, as stock does.
* Otherwise IRQ14 is unrouted (AFE_IRQ_MCU_EN bit 14 clear): an IRQ14 status
  bit is never selected, so the handler neither claims nor clears it.
* A refused FM notification turns IRQ14 off, detaches the service and latches
  `FmFaulted`; the speaker and microphone keep their interrupts and the
  handler is not faulted. The next FM start clears the latch.
* The storm protection is unchanged: once faulted, the handler notifies no
  one, turns IRQ0, IRQ13 and IRQ14 off and clears every selected bit,
  claiming the line only when it did so.
* `LastError` is written and read only through interlocked operations, since
  the render diagnostic record reads it outside the interrupt lock.

### 3.4 Filters, topology and name

* Wave filter: `MtkCaptureMiniport` registered as `MtkWaveFm`.
* Topology filter (`FmTopology`, a copy of `MicTopology` with three changes):
  bridge pin 0 category `KSNODETYPE_FM_RX`
  {834A733C-F485-41C0-A62B-513025014E40}, bridge pin 0 `Name` =
  {046238F9-955C-4FEC-AAD6-4E6475A49BA7}, jack channel mapping stereo.
  Registered as `MtkTopologyFm`; physical connection topology pin 1 -> wave
  pin 1. `KSNODETYPE_FM_RX` is an endpoint (pin category) type, like
  `KSNODETYPE_MICROPHONE`; no processing node is added.
* INF, next to the microphone's interfaces:

```
AddInterface=%AudioCategory%,MtkWaveFm,FmWaveInterface
AddInterface=%CaptureCategory%,MtkWaveFm,FmWaveInterface
AddInterface=%AudioCategory%,MtkTopologyFm,FmInterface
AddInterface=%TopologyCategory%,MtkTopologyFm,FmInterface
[FmWaveInterface.Reg]
HKR,,CLSID,,%KsProxy%
HKR,,FriendlyName,,"MT6789 AFE FM In"
[FmInterface.Reg]
HKR,,CLSID,,%KsProxy%
HKR,,FriendlyName,,%FmName%
HKR,EP\0,%EndpointAssociation%,,%FmRxCategory%
HKR,EP\0,%PKEY_AudioEngine_OEMFormat%,%REG_BINARY%,<same 48 kHz/16/2 blob as the microphone>
[FmName.Reg]  ; AddReg of the install section
HKR,%MediaCategories%\%FmNameGuid%,Name,,%FmName%
[Strings]
FmRxCategory="{834A733C-F485-41C0-A62B-513025014E40}"
FmNameGuid="{046238F9-955C-4FEC-AAD6-4E6475A49BA7}"
MediaCategories="MediaCategories"
FmName="FM 라디오"
```

  The pin name is registered under `MediaCategories` in the driver's
  software key, as the Windows audio driver samples do, so the package
  writes nothing under HKLM. Both values are plain REG_SZ strings. Setup
  reads an INF without a byte-order mark in the system code page, so the
  checked-in INF stays UTF-8 and `stage-audio-package.py` writes the staged
  INF as UTF-16LE with a byte-order mark. The configuration test allows text
  outside ASCII only on the `FmName` line.

### 3.5 Presence: always present, always connected

The endpoint is published when the driver starts and its jack reports
integrated, internal, connected (`{36,1,3,0,0,14,1,1,1}`: one description,
stereo, no colour, unknown connection, location not applicable, internal,
integrated device, connected). While the receiver is off or untuned the
endpoint delivers silence.

Reasons: MtkAudio has no channel from MtkFm and cannot learn when the
receiver powers up or down; an endpoint that is unplugged until power-up
could not be opened by the app in its natural order (open endpoint, power
receiver, start); deriving presence from AFE_CONNSYS_I2S_MON (0xc7c) would
need polling and an undocumented monitor bit. The app controls the receiver
through MtkFm and so already knows whether audio is flowing.

### 3.6 FMRX property set

`KSPROPSETID_FMRXTopology` is not implemented. Its state and volume
properties would need MtkAudio to control the receiver, which belongs to
MtkFm; its endpoint-ID properties would need MtkAudio to know the antenna and
output endpoints. The app uses plain capture plus the MtkFm IOCTLs.

### 3.7 Diagnostics

* `MtkFmCaptureStage`/`Status`/`Location`/`Value` DWORDs under Device
  Parameters (`FmRecord.c`). Stages: 0x30 ready, 0x31 ports, 0x32 clock,
  0x33 memif window, 0x34 CONNSYS I2S/ASRC configuration, 0x35
  interconnect, 0x36 IRQ14, 0x37 trigger, 0x38 stop, 0x39 first run of this
  boot (marker only), 0x3a a leftover marker was found (the open goes ahead).
* `MtkFmCaptureAttempt` = 0x100 | stage, written and flushed before the open
  and the first run, deleted afterwards. A leftover value is recorded and
  kept in the upper half of the ready value; `MtkFmCaptureRetry` and
  `MtkFmCaptureBuild` beside it work as for the speaker (`AudioAttempt.h`).
* The speaker's `MtkRenderDiag` record, version 2 (0x588 bytes: version 1
  followed by the FM part), carries the FM section: flags (opened,
  published, running, converter clock gate cleared by FM, pinned,
  notification refused, sealed), open status, time since its RUN,
  RUN/stop/start-failure/stop-failure counts, IRQ14 events, position calls
  and last position, ring and period, and the last FM error. Two snapshots of
  32 FM registers follow (0x000, 0x004, 0x010, 0x20c-0x224, 0x2e8, 0x3a0,
  0x3a4, 0x3b4, 0x3d4, 0x60c, 0x980, 0x984, 0xc78, 0xc7c, 0xc80-0xca8,
  0x1b00): just after its RUN, and the latest one, which is the runtime
  worker's timer read while it runs (2 s after its RUN, then on the speaker's
  schedule, with VUL2_CUR read again after a 2 ms wait and the time that
  really passed) and the FM owner's read just before the memif stops once it
  stopped. Reason 8 is written after an FM RUN, stop or failed start,
  reason 9 on the FM timer.
* `Platforms/Teclast/t70proPkg/Tools/decode-audio-diag.py` decodes both
  record versions and prints the FM section with plain readings of its
  registers; `RenderDiagTest.c` and `RenderDiagDecodeTest.py` test the
  layout and the decoder.

### 3.8 Tests

All run by `test-audio-config.py`, under `--linux-system-sanitizers`
(AddressSanitizer and UndefinedBehaviorSanitizer) and
`--linux-system-thread-sanitizer` (ThreadSanitizer and
UndefinedBehaviorSanitizer):

* `FmPathTest.c`: start and stop sequences against a register model (order,
  values, masks; bit 15 of 0x20c never written; clock bit restored only when
  start cleared it; rollback from every failing step; readback mismatch).
* `FmRecordTest.c`: the stage DWORDs. `AudioAttemptTest.c`: the marker.
* `FmCaptureTest.cpp`: publication, descriptors (FM_RX category, name GUID,
  jack), format admission, run, IRQ14 through the real handler, unrouted
  IRQ14, position, pause/resume, stop, D3 while running, start failure per
  stage, refused notification, refused stop pinning the stream, quiesce,
  seal and close, a leftover marker recorded only, one ring for every pin,
  the service DPC flushed before its group goes, a KS request racing the
  withdrawal; its diagnostic description at every step.
* `AfeDl1InterruptTest`, `AfeIrqSourceTest`, `StartRequestTest`,
  `DisableRequestTest`: IRQ14 ownership, masking, and DL1 start/stop beside
  VUL2_ON.
* `AudioDriverTest.cpp`: the FM owner opened after the microphone and never
  failing Start, its suspend/quiesce/close/seal order, and records 8 and 9.
* `AudioDuplexTest.cpp`: the real runtime, microphone and FM owners and the
  real ISR on one adapter. All 90 orders of render, microphone and FM
  open/close (closing after a stop or in RUN) with one IRQ13|IRQ14 period
  after each event; all three concurrently under an IRQ13/IRQ14 storm with
  spurious IRQ14 and empty interrupts; the same across D3/D0; a refused
  IRQ14 notification; a faulted handler; FM beside a stalled PMIC lease and
  a parked render reclaim; device release with both capture pins open; the
  lock graph (3.9).
* `test-audio-config.py` and `stage-audio-package-test.py`: twelve
  `AddInterface` lines, the FM strings, no HKLM, the UTF-16LE staged INF.

### 3.9 Lock order

The speaker runtime's order is StreamLock, then DiagOrder/DiagLock, then the
IRQ executor or AmpLock. The FM owner's mutex sits beside that chain, as the
microphone owner's mutex does:

* The runtime, microphone and FM locks are never nested in each other in
  either direction. The runtime calls the FM owner (open, suspend, quiesce,
  close, seal) only outside its own locks.
* PortCls calls NewStream, PowerChangeState and the SetState of a KS request
  with its device mutex held (a closing pin's SetState to STOP runs without
  it), and `PcUnregisterSubdevice` takes that mutex: the FM owner withdraws
  its filters only after it has dropped its own mutex.
* Under the FM mutex only the IRQ executor is taken (every register
  transaction, a leaf the ISR shares) and spin locks: the FM owner's
  diagnostic spin lock and, through the record-request callback, the
  runtime's reference spin lock with the worker's event. The FM owner never
  takes the PMIC lease.
* The one call from inside the runtime's locks is the diagnostic copy
  (`MtkFmCaptureDescribe`) under DiagLock, which takes only the FM owner's
  diagnostic spin lock. That spin lock is a leaf below every other lock:
  only memory is copied under it.
* Adapter D3 refuses streams before it stops the FM path, so an FM RUN
  racing the callback is either stopped by it or refused.

`AudioDuplexTest` records every KMUTEX, spin lock, IRQ executor, PMIC and
PortCls device mutex acquisition and checks these rules and the absence of a
cycle.

## 4. Changes outside new files

1. Playback start and stop (`AfeStartRequest.c`, `AfeDisableRequest.c`):
   VUL2_ON (bit 19) is accepted beside DL1_ON and VUL12_ON and never written
   back; every other AFE_AGENT_ON bit is still refused.
2. Shared interrupt handler (`AfeDl1Interrupt`): `Owned` 0x6001, the
   `FmService`/`FmFaulted` slot, `Quiet` covering IRQ14, `LastError`
   interlocked (3.3).
3. Interrupt source mask (`AfeIrqSource.cpp`): disables 0x6001 and clears
   IRQ14 too.
4. Speaker runtime (`AudioCyclicStart.cpp`): opens the FM owner after the
   microphone (a refusal leaves the speaker and microphone running), suspends
   it on D3 after refusing streams, quiesces it before and closes it after
   the speaker board, seals it on surprise removal, counts it in the
   still-active check, and writes its diagnostic section.
5. Render diagnostics (`AudioRenderDiag.h`/`.c`, `decode-audio-diag.py`):
   record version 2.
6. `MtkAudio.inf`: the lines in 3.4; `stage-audio-package.py`: the UTF-16LE
   staged INF.

## 5. App rule for finding the endpoint

Enumerate active capture endpoints (`eCapture`, `DEVICE_STATE_ACTIVE`) and
take the one whose `PKEY_AudioEndpoint_JackSubType`
({1DA5D803-D492-4EDD-8C23-E0C0FFEE7F0E}, 8) equals
"{834A733C-F485-41C0-A62B-513025014E40}" (`KSNODETYPE_FM_RX`, compare without
case). Do not match on the display name: it is localizable and the user can
rename it. Open the stream after the MtkFm power-up IOCTL and stop it before
closing the MtkFm handle.

## 6. Only the device can confirm

* That the receiver's I2S reaches the AFE with the host register values in
  section 1 on this combo chip (which of the MT6631/MT6635 values applies).
* The boot state of AUDIO_TOP_CON1 bit 12 and whether the ASRC needs it
  cleared.
* ASRC lock and calibration with a 32 kHz input (AFE_CONNSYS_I2S_MON, no
  drift or periodic clicks over minutes).
* What the memif delivers while the receiver is off (expected: position
  advances, samples zero).
* How the endpoint builder treats a `KSNODETYPE_FM_RX` capture endpoint: that
  it is created and active, its form factor, and that the MediaCategories name
  becomes its description. If it is not created, the fallback bridge pin
  category is `KSNODETYPE_LINE_CONNECTOR`
  {DFF21FE3-F70F-11D0-B917-00A0C9223196}, and the app rule becomes the capture
  endpoint with that JackSubType on this adapter (MtkAudio exposes no other
  line input).
* FM capture, microphone capture and speaker playback running together on
  the real AFE: IRQ14 at the period rate beside IRQ0 and IRQ13, no xruns, no
  fault latched in the record.
* That the endpoint builder reads the pin name from the driver's software
  key, so the endpoint description is "FM 라디오".
