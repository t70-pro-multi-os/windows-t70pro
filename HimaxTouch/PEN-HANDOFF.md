# MT6789: active pen

## Evidence

The captured effective stock DT (SHA-256
a3dd45e28ee284f1995374091eca9634f68c88dfddc5ecd27a37cdcc877dd391)
has an enabled himax,hxcommon at /soc/i2c@11e00000/himax_ts@48.
It supplies the 1400 by 2240 geometry, touch report type and the signal
GPIOs. Neither that node nor the full captured effective DT contains a
stylus-func property, including the vendor-prefixed form.

The exact stock module hxchipset_i2c.ko (SHA-256
c1d7d3ae53580d3d3a0b7cfdd99e01785d5d8fd6b5fd42b5d89659c00bd64929)
has a conditional Himax pen implementation:

- himax_parse_dt_ic_info constructs a vendor-prefixed stylus-func property.
  Only a successful property read stores the configured stylus byte
  (.text offsets 0x1c634–0x1c65c).
- himax_mcu_touch_information converts the 0xff unset value to zero
  (0x14454–0x14460). himax_mcu_tp_info_check compares the configured value
  with a separate firmware observation (0x14274–0x14280); the pen-specific
  path is gated by the configured byte (0x142a0–0x142a4).
- himax_dev_set only allocates the separate himax-stylus input device
  when the configured byte is nonzero (0x1bf2c–0x1bf4c). The driver contains
  explicit hover, tip, pressure, tilt and side-button handling.

The firmware observation comes from the touch firmware itself. The stock
image Himax_firmware.bin (SHA-256
49852ca3bcc829247f319372003a7c12fac2b3b9a517d61a50c066a24df26add,
HX83132-D) carries its configuration block at flash 0x25500 (the CFG_VER
descriptor); the info registers read by himax_mcu_tp_info_check map onto it
as flash = SRAM - 0x10000400 + 0x2547a. In that block:

| Register (byte) | Flash | Value | Meaning |
|---|---|---|---|
| 0x1000059c (3) | 0x25619 | 1 | stylus function on |
| 0x100005fc (2) | 0x25678 | 1 | pen ID format 2 |
| 0x100005fc (3) | 0x25679 | 10 | pen coordinate ratio |

The same mapping gives rx 32, tx 40, ten points, rx_ic 2, tx_ic 1 and an
edge interrupt, the stock fixed defaults, which confirms it. The running
firmware therefore appends the 12-byte pen block (stock STYLUS_INFO_SZ) to
every event whether or not the AP parses it; the DT flag only decides
whether Android reads it and registers himax-stylus. The stock driver has no
stylus enable command (PEN_MODE_DATA is a diagnostic read), and nothing is
written to the controller for the pen.

## Windows implementation

Windows reads the live stylus-enable, format and ratio fields after the
firmware reaches its running state. The stock enabled format 2 at ratio
10 uses the full 68-byte event. Confirmed touch-only firmware uses the
short touch report. After a transport error the driver checks the format
again during event reads in the same D0 session, at least one second
apart. Each event-time probe shares a 20 ms SPB request budget and stops
sending transfers after the first error. Until the probe succeeds, the
driver keeps reading the full frame for touch.
An unsupported format from a successful register read is checked again
at the next D0 entry. The driver verifies the running state after SenseOn
at startup and after a failed retained-state check on resume.

The driver decodes the pen block as stock himax_parse_report_points format 2 (HmDecodeEvent in HimaxCore): big-endian
X, Y and pressure, signed X/Y tilt in degrees, a flag byte (bit0 hover,
bit1 barrel, bit2 second button, bit3 ID frame, bits 4–7 ID part), then the
battery byte or two ID bytes. The four ID parts form a 56-bit ID checked
with the stock wgp_pen_id_crc hash. The stock checksum covers all 68 bytes
when the stylus flag is set, so the pen block is accepted only under that
sum; the finger report is accepted under its own 56-byte sum or the 68-byte
sum. Coordinates past (max+1)*10-1 mean no pen, as in stock; an all-zero pen
block is also taken as no pen.

The VHF device adds a Digitizers Pen application collection with input
report 3 (HM_HID_PEN_REPORT): Tip, Barrel, Secondary Barrel, In Range, X/Y
over the finger screen's physical size at ten times its logical resolution
with the null state, Tip Pressure 0–4095, X/Y Tilt in 0.01 degree over
±60 degrees, and the pen ID as Transducer Serial Number and Part 2. Eraser
and Invert are absent because stock never reports them; the battery byte has
no known scale and is kept in HmDiag only. Pen and touch arbitration is left
to Windows; the driver does not suppress fingers while the pen is in range.
The pen leaves range after an interrupt fault, at D0 exit and after three
pen blocks that fail the sum, so a lost pen cannot keep touch rejected.

## Open on hardware

Only a tablet with a compatible pen can show: the pen block contents without
a pen (all zero or out-of-range coordinates), which checksum the firmware
writes (its own block sum or one 68-byte sum; HmDiag FramesWholeChecksum and
LastTail distinguish them), the tilt sign and axes, whether the second button
is a secondary barrel or an eraser button, the battery scale, the pen ID
format, and which pen protocol and pens the panel accepts.

## Exact Android-side selector

The stock parser reads himax,proj-name, falling back to the literal himax
when absent (.text 0x1c2bc–0x1c388). Both himax,proj-name and
himax,stylus-func are absent at the node in the captured DT. Thus this
variant's trial selector is the single 32-bit cell
himax,stylus-func = <1>; on that existing node, not a sibling node or an
unprefixed flag. A disposable, RAM-only dtc/fdtoverlay comparison confirmed
that it adds exactly that property and changes no other DT field. This
is a DT merge check only. It did not boot a modified image or prove any
pen events, and the stock DT file was unchanged.

## Firmware and DT integration

HimaxTouchDxe consumes the full 68-byte event as well. A pen in range
owns the single EFI pointer until it leaves. Hover releases contact.
The tip uses the portrait panel coordinates and pressure scaled to 0..255.
Windows continues to expose the independent full-resolution pen collection.

For the stock hxchipset_i2c driver, run the following from the package
directory with the original T70 Pro effective tree and touch firmware.

```sh
python3 Tools/build-himax-pen.py effective.dtb Himax_firmware.bin pen.dtbo
```

The tool checks both input hashes, compiles the overlay and validates a
temporary merge against every node and property before writing the DTBO.
It leaves the original DTB and the tablet untouched. Windows uses ACPI
and does not need this overlay.
