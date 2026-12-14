# MT6631/MT6635 FM receiver protocol (MT6789)

This is the wire protocol between the host and the FM receiver in the
MT6631 or MT6635 A-die. It describes what the stock MT6789 driver
(`fmradio_drv_mt6631_6635.ko`) sends and expects. `FmCore.c` implements it,
and `Tests/FmMock.c` models the receiver side.

Notation: `fm[xx]` is a 16-bit receiver register. `top[xxx]` is a 32-bit
CONN top register in bank 5. `host[xxxxxxxx]` is a 32-bit CONN bus address.
The connsys MCU performs every access on the host's behalf. Frequencies are
in 10 kHz units (8750 = 87.50 MHz). All values are little endian.

## 1. Transport

- The channel is STP type 1 through `MtkConnRadioIo.h` on `MTK\MT6789_FM`.
  - `IOCTL_MTK_RADIO_OPEN` with `MTK_RADIO_FUNCTION_FM` is the stock
    `mtk_wcn_wmt_func_on(FM)`.
  - CLOSE is `func_off`.
  - WRITE/READ carry the bytes below.
- READ is a byte stream. Event boundaries are found by parsing.
- The largest FM command is 518 bytes (a 512-byte download segment), which
  is under the v1 `MaxWrite` of 1996. The client still splits any write
  above the session's `MaxWrite`.
- The FM host needs nothing else from the supplier:
  - the chip id (0x6789);
  - the A-die id (`MTK_RADIO_INFO.AdieId`);
  - reset notification.
  All CONN register writes below travel inside FM commands.
- One command is outstanding at a time. The host waits until all completion
  flags of the command are set:
  - The deadline is 3 s, or 6 s for the soft-mute tune.
  - `FmCore` sends each command once and reports a missed deadline as a
    timeout.

## 2. Framing

```
command  01 <op> <len lo> <len hi> <payload>
event    04 <op> <len lo> <len hi> <payload>
```

- Bytes before an `04` lead byte are skipped.
- One READ may hold several events, or parts of one.
- Each event sets completion flags:
  - By default an event sets bit `op` (1 << op).
  - Exceptions are listed in the table below.

| op | command | payload | event | completion flag |
|---|---|---|---|---|
| 0x03 | register read | `addr` | `val16` | 1<<3 |
| 0x04 | register write | `addr val16` | empty | 1<<4 |
| 0x07 | sequence ("enable") | steps | empty | 1<<7 |
| 0x09 | tune | steps | empty, then `01` | 1<<9 and 1<<28 |
| 0x0D | (RDS data) | — | RDS groups | 1<<13 |
| 0x0E | ramp down | steps | empty | 1<<14 |
| 0x11 | modify | one modify step | empty | 1<<17 |
| 0x12 | patch segment | `count id data` | empty | 1<<18 |
| 0x13 | coefficient segment | `count id data` | empty | 1<<19 |
| 0x17 | soft-mute tune | `01 freq16` | CQI (≥ 24 bytes) | 1<<23 |
| 0x18 | host read | `addr32` | `val32` | 1<<24 |
| 0x19 | host write | `addr32 val32` | empty | 1<<25 |
| 0x20 | top write | `05 addr16 val32` | empty | 1<<26 |
| 0x21 | top read | `05 addr16` | `val32` | 1<<22 |

Event lengths are 16-bit. The longest event the receiver sends is an RDS
event of 4 + 12 × 12 bytes. The core drops longer events as oversize.

### Sequence steps (payload of 0x07, 0x09, 0x0E and 0x11)

| step | layout | meaning |
|---|---|---|
| 0x80 | `80 03 addr val16` | `fm[addr] = val` |
| 0x81 | `81 04 us32` | wait `us` microseconds |
| 0x82 | `82 05 addr mask16 val16` | wait until `fm[addr] & mask == val` |
| 0x83 | `83 05 addr and16 or16` | `fm[addr] = fm[addr] & and | or` |
| 0x85 | `85 07 05 addr16 val32` | `top[addr] = val` |
| 0x86 | `86 0b 05 addr16 mask32 val32` | wait until `top[addr] & mask == val` |

"mod a &K |B" below means one 0x11 command carrying step 0x83.

## 3. Identification

- **CONNAC code.** The SoC chip id is 0x6789. Stock maps it to CONNAC code 6
  through its `get_hw_version` operation. `MTK_RADIO_INFO.ChipId` carries
  it; no extra field is needed.
  - Codes above 2 select the sequences in this document.
  - Codes 1–2 use `host[8102600c]=800f`, I2S value `888100f3` and another
    clock-hop branch. `FmCore` rejects them.
- **A-die.** The A-die (0x6631 or 0x6635) comes from the WMT A-die query,
  which is `MTK_RADIO_INFO.AdieId`.
- **Checks after the A-die clock is on.**
  - The MT6631 top register `top[024]` must read `6631xxxx`.
  - `fm[62]` must read the A-die id.

## 4. Power up

Before power-up the client OPENs the FM function.

### 4.1 Clock on

**Common head:**
- `host[8102600c] = 801f`
- `host[81021500] = 3`
- `host[81021200] |= 00800000` (read, then write)

**MT6631:**
- `top[0c0] |= 18000000`
- `top[a10] = ffffffff`
- `top[024] >> 16 == 6631`, else fail
- then sequence 0x07:
  - `top[060]` = 30, 35, wait 10, 15, 05, wait 10, 45
  - `fm[7f] = 801f`, wait 3000
  - `fm[60] = 0007`
  - `fm[70] = 0040`
  - `mod 61 &efff |D`, where D = 1000 for 75 µs de-emphasis, else 0

**MT6635:**
- `top[a18] |= 0c000000`, then `|= 3e000000`, then `|= 00001000`
- then sequence 0x07:
  - `top[a00] = ffffffff`
  - the same five writes and waits on `top[160]`
  - then the same FM register steps as MT6631

**Diagnostic reads after the sequence.** Stock reads these for its log; the
driver keeps them in its diagnostic record.
- MT6631: `host[81024030 81021234 81021138]`, `top[0c0 0c8 060 0a0]`,
  `fm[7f 62 60 61]`.
- MT6635: `host[8102600c 81021500 81021200]`, `top[03c a18 160]`,
  `fm[7f 62 60]`.

Then `fm[62]` must equal the A-die id. Stock reports a mismatch as -1005.

### 4.2 ROM version and firmware

- Start the DSP:
  - `mod 61 &7fff |8000`
  - `mod 61 &fffd |0002`
  - `mod 61 &fffe |0000`
- Poll until `fm[84] == 1`: wait 1 ms before each read, at most 100 reads.
  Stock does not bound this loop.
- `rom = fm[83] >> 8`.
- Stop the DSP:
  - `mod 61 &7fff |0000`
  - `mod 61 &fffc |0001`

**Files** are named `mt6631_fm_vN_patch.bin` and `mt6631_fm_vN_coeff.bin`
(`mt6635_...` on MT6635):
- If `rom` ≤ 4, only `vN = rom + 1` is valid; a missing file fails (stock
  -1009).
- A higher `rom` takes the highest of v5..v1 present. Patch and coefficients
  are searched separately.
- Stock reads at most 24576 bytes. The stock image ships v1 only, and the
  6631 and 6635 copies are identical.

**Download:**
- Each file goes in 512-byte segments: `01 12|13 len 00 count id data`, with
  `count = size / 512 + 1`.
- The last segment holds `size % 512` bytes and may be empty.
- The patch is sent first, then the coefficients.
- Then: `fm[92] = 0`, `fm[90] = 0040`, `fm[90] = 0`.

### 4.3 Digital start

Sequence 0x07:
- `fm[21]=e000 d8=03f0 d9=3f04 da=0014 db=2a38 23=4000 6a=0021 6b=0021 60=000f`
- `mod 61 &fffd |2`, `mod 61 &fffe |0`
- wait 100 ms
- wait `fm[64] & 1f == 2`

`fm[62]` must again read the A-die id. If it doesn't, the A-die lost its
clock after the DSP took over: stock says "check VCN28" and returns -1012.

Fine tune, sequence 0x07:
- `fm[60]=0007 01=bee8 03=f6ed 15=0d80 16=0068 17=092a 34=807f 35=311e`
- MT6635 adds `fm[40]=0100 03=faf5 05=7a80`.
- Finally `fm[60]=000f`.

### 4.4 Audio output (I2S)

At the end of power-up:

| write | value |
|---|---|
| `fm[9b]` | `f9ab` |
| `host[81024064]` | `14` |
| `host[81024058]` | `888100c3` (CONNAC ≤ 2 would use `888100f3`) |
| `host[81024054]` | `100` |

- The receiver is the I2S master at 32 kHz on the CONN pad. The stock audio
  configuration is path I2S, mode master, rate 32 kHz, pad CONN.
- MT6635 has no separate I2S-set operation.
- The AFE side is the CONNSYS I2S input as slave with ASRC (see
  `Windows/MtkAudio/FM-AUDIO-PATH.md` on the audio branch). Nothing on that
  side goes through this channel.

## 5. Tune

A tune is a ramp-down followed by a set-frequency.

### 5.1 Ramp down

- Clock back to 26 MHz (§6).
- Modify steps:
  - `mod 60 &fff0 |7`
  - `mod 0f &f800 |0`
  - `mod 60 &fff0 |f`
  - `mod 63 &fff0 |0`
  - `mod 63 &ffef |10`
- Writes: `fm[6a] = 0`, `fm[6b] = 0`.
- Sequence 0x0E:
  - `mod 63 &fff0 |0`
  - `mod 63 &ffff |0100`
  - wait `fm[69] & 1 == 1`
  - `mod 63 &feff |0`
  - `mod 69 &ffff |1`
- Writes: `fm[6b] = 0021`, `fm[6a] = 0021`.

### 5.2 Set frequency

**VCO calibration:**
- `mod 60 &fff0 |7`; wait 5 µs.
- `fm[37]=f68c 38=0b53`
- `mod 30 &c0ff |1400`, `mod 30 &bfff |4000`
- `fm[40]=010f`; wait 5 µs.
- `fm[36]=037a 32=8000`; wait 200 µs.
- `mod 3d &fffb |4`; `fm[32]=0`

**DC offset, sequence 0x07:**
- `mod 33 &fdff |0`
- `fm[60]=7 40=01af 03=faf5`
- MT6635: `fm[07]=0100`
- `fm[01]=eee8 3f=3221`; wait 1 ms.
- wait `fm[3f] & 1f == 1`
- `fm[3f]=0220 40=0100 01=aee8 30=0 36=017a`
- MT6635: `mod 3f &0fff |4000`, `mod 33 &fdff |0200`
- `fm[60]=000f`

**Channel:**
- `mod 60 &fff0 |7`, `mod 0f &f800 |0455`
- `mod 30 &fff3 |T`, where T = 8 on a TDD channel, else 0
- `mod 60 &fff0 |f`
- `mod 65 &fc00 |ch`, where `ch = (freq − 6400) × 2 / 10`
- `mod 65 &0fff |P<<12`, where P is the channel parameter
- On a hop channel, the 64 MHz clock (§6).

**Snapshot and tune:**
- Snapshot: `mod 60 &fff0 |7`, read `fm[62 64 69 6a 6b 9b]`,
  `mod 60 &ff00 |f`.
- Tune: `01 09 0d 00 83 05 63 f8 ff 01 00 81 04 a0 86 01 00`. This is
  `mod 63 &fff8 |1`, wait 100 ms. Wait for both the empty event and the event
  carrying `01`.
- Then the same snapshot again.

**Channel tables.** Only 100 kHz channels are listed; others use 0.
- Channel parameter P:
  - MT6631: 7680:1 7690:1 7800:8 7810:2 7820:2 7900:1 8210:2 8250:2 8330:2
    8370:2 8440:1 8450:1 8720:2 8830:1 9210:1 9220:1 9230:1 9550:2 9600:3
    9830:8 9840:2 9940:2 9980:1 9990:1 10260:2 10370:1 10400:8 10410:2
    10590:2 10750:1 10760:1
  - MT6635: 7680:1 7800:8 7810:2 7820:2 7900:1 8210:2 8330:2 8370:2 8440:1
    8450:1 8850:2 9210:1 9220:1 9550:2 9890:2 9940:2 9980:1 9990:1 10400:8
    10590:2 10750:1 10760:1 10770:1
- TDD channels:
  - MT6631: 8400–8410, 9040–9100, 9790–9940, 10690–10800.
  - MT6635: the same with 9040–9110.
- Hop channels (both): 7780–7820, 9090–9120, 10380–10420.

## 6. CONN SPI clock hop

**26 MHz** (start of every ramp-down and of power-down):
- `host[81026004] &= ~4`, then `&= ~1`.
- Poll `host[81026004] & 18 == 08`: up to 100 reads, continuing on failure.
- `id = host[80021010] >> 16`.
- If id is 0x1005 or 0x1002: `host[80023008] &= ~(1<<21)`.
- Otherwise: `host[81021128] &= ~1` and `host[81024040] &= ~3`.

**64 MHz** (hop channels, in tune and soft-mute tune):
- Read the id the same way.
- Set the bits above: `|= 1<<21`, or `|= 1` and `|= 3`.
- Poll `host[80021118]` bit 27, up to 100 reads. Without it the hop is
  abandoned and the tune continues.
- `host[81026004] |= 1`.
- Poll `host[81026004] & 18 == 10`, up to 100 reads.
- `host[81026004] |= 4`.

## 7. Search

### Pre-search and restore

- **Pre-search:** ramp down, `host[80101054] = 0`, `fm[9b] = 0`. Audio is off
  during the search.
- **Restore:** ramp down, `fm[9b] = f9ab`, `host[80101054] = 3f35`.

### Soft-mute tune

- `mod 65 &0fff |P<<12`. Here P is 2 if the tune table gives 2, else 0.
- On a hop channel, the 64 MHz clock.
- Then `01 17 03 00 01 freq16`.

**CQI answer.** The answer carries two bytes, then eleven u16 fields:

| field | bits | notes |
|---|---|---|
| channel | | |
| RSSI | signed 10-bit | |
| PAMD | signed 9-bit | |
| PR | | |
| FPAMD | | |
| MR | signed 9-bit | |
| ATDC | signed 16-bit | magnitude used |
| PRX | | low byte used |
| ATDEV | | |
| SMG | | |
| DRSSI | | |

**A channel is a station when:**
- PAMD ≤ -12;
- |ATDC| ≤ 3496;
- RSSI ≥ -296;
- MR ≥ -67;
- PRX ≥ 64;
- |ATDC| ≤ ATDEV;
- SMG ≥ 16421.

**Desense channels:** 7680 7800 8450 9210 9220 9230 9590 9600 9830 9900
9980 9990 10400 10750 10760. These also need RSSI ≥ -240.

These thresholds are the stock `fm_cust.cfg` values, which equal the
built-in defaults.

### Seek and scan

The stock kernel driver has no seek or scan for these A-dies; the stock app
steps through channels itself. `FmCore` does the same:

1. pre-search;
2. one soft-mute tune per channel on the band raster;
3. restore;
4. tune to the station found, or back to the start.

Every search is bounded by a deadline and checks for cancellation before each
channel.

## 8. Signal, audio and RDS

**Signal:**
- `fm[6c]` bits 9:0 are RSSI (signed). dBm = ⌊RSSI × 6 / 16⌋.
- Bit 12 is the stereo pilot.

**Audio:**
- Mute: read `fm[9c]`, write it with bits 1:0 set, or cleared to unmute.
- Volume: `fm[7d]` = gain[v], v = 0..15. Stock clamps v at 15.
  `0000 0519 066a 0814 0a2b 0ccd 101d 1449 198a 2027 287a 32f5 4027 50c3 65ad 7fff`.
- Mono: `fm[60]=7`, `mod 75 &fff7 |(mono ? 8 : 0)`, `fm[60]=f`.
- Antenna: `fm[61]` bit 4 selects the short antenna, written by read-modify-
  write. Stock uses it only from the engineering menu. The wired headset is
  the antenna; the stock app asks for headphones before it plays.
- Antenna path: FM has no antenna, LNA or switch control of its own (the
  device tree has no `mediatek,fmradio` node, so no `fm_lna_gpio`). The
  headset reaches the board through a USB-C analog switch driven by two SoC
  GPIOs, which the accdet driver sets when the Type-C port reports an audio
  accessory (Ra/Ra): GPIO46 (`headset-lr-en-gpio`) to 1, and GPIO47
  (`headset-mic-sw-gpio`) to 1 when the microphone line reads 399 mV or less
  (plug orientation); both return to 0 when the accessory leaves. Whether
  the antenna tap sits behind the switch is board wiring, so FM on Windows
  assumes the owner of that switch has put the port in audio accessory mode.

**RDS:**
- On: read `fm[80]`, `fm[80] = 6`, read `fm[63]`, write it with bit 4 set.
- Off: read `fm[63]`, write it with bit 4 cleared.
- While on, the receiver sends event 0x0D: `u16 sin, u16 cos`, then up to 12
  groups of `u16 A, B, C, D, corrected bits, good blocks`. Good-block bits
  are A = 8, B = 4, C = 2, D = 1.

**RDS decoding in `FmCore`:**
- A group counts only if block B is good. The group type is B >> 12, and bit
  11 marks version B.
- PI comes from block A, or from block C of a version B group. It is accepted
  after two equal values. A new PI clears PS and RT.
- PTY is bits 9:5 of block B.
- PS: 0A/0B segments (B bits 1:0) are taken from a good block D in the order
  0, 1, 2, 3. A gap or a bad block D restarts; segment 3 completes the text.
- RT: 2A carries 4 characters per segment (blocks C and D, both good); 2B
  carries 2 (block D). A change of the A/B flag (B bit 4) or of version
  starts a new text, and the shown text stays until the new one is complete.
  The text ends at 0x0D, or after 64 (2A) or 32 (2B) characters.
- Characters outside 0x20–0x7e show as `?`.
- AF: block C of a good 0A group carries two alternative-frequency codes,
  as the stock driver reads them. 224 + N announces a list of N entries,
  1–204 is 87.6–107.9 MHz, 250 marks an LF/MF entry (counted, not kept) and
  205 is filler. The list is shown once all N entries arrived; repeated
  entries (method B) are kept once. 224 alone means no AF, and a new PI
  clears the list.

## 9. Power down and reset

**Power down:**
- Audio off: `host[81024064]=4`, `host[81024058]=88800000`,
  `host[81024054]=180`.
- Clock back to 26 MHz.
- `host[81021200] &= ~00800000`.
- Sequence 0x07:
  - `mod 9b &fff8 |0`
  - `fm[60]=330f`
  - `mod 61 &fffd |1`
  - `mod 6e &fff8 |0`, four times
  - `fm[60]` = 0, 4000, 0
  - `top[060|160]` = 05, 15, 35, 30
  - wait `top[060|160] & a == 0`
- MT6635 then clears `top[a18]` bit 12.
- Then CLOSE (stock `func_off`).

**CONN reset:**
- A reset loses all receiver state.
- The supplier fails I/O on the old session with `STATUS_CONNECTION_RESET`.
  READ also returns `STATUS_DATA_OVERRUN` after a receive overflow, which
  equally needs a new session.
- The client then:
  1. forgets its state;
  2. CLOSEs (CLOSE ignores the generation);
  3. waits until `QUERY_INFO` reports READY with the FM function (the
     RESET_END state);
  4. OPENs again and repeats the full power-up before tuning.
