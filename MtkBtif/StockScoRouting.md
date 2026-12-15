# MT6789 stock Bluetooth SCO routing evidence

The effective stock DTB (SHA-256 `a3dd45e28ee284f1995374091eca9634f68c88dfddc5ecd27a37cdcc877dd391`)
describes `/mtk-btcvsd-snd@18050000` with `compatible = "mediatek,mtk-btcvsd-snd"`.
It is not disabled. The root interrupt parent is the GICv3 with four interrupt cells.

| Stock field | Value |
|---|---|
| CONN SCO control region | `0x18050000 / 0x1000` |
| BT audio SRAM region | `0x18080000 / 0x10000` |
| Interrupt | SPI `0x197` (407), level high; GSIV 439 |
| Infracfg reference | Stock phandle `0x2b` |
| mediatek,offset | `0xf00, 0x800, 0x140, 0x144, 0x148` |
| disable_write_silence | 1 |

The stock `vendor_dlkm_a/mtk-btcvsd.ko` (SHA-256
`95367cbe5b48ee4258159a6862a4432042d3120f2b18f3645432826cc9b960ab`)
exports the matching OF alias and contains the SCO IRQ handler, TX/RX
operations, and ASoC component registration. The exact MT6789 ISR performs
a read-modify-write with the keep mask 0x7E9FFFFF at text offset 0xC90 in
active service and at offsets 0xE60–0xE80 on the idle/error path. This
clears control bits 31, 24, 22 and 21. The separate TX underflow bit is
0x00800000. This is an independent path:
the stock AFE's `CONNSYS_I2S` DAI is capture-only, and its bidirectional
`PCM 2` routes are `PCM 2 Playback -> AFE_TO_MD1` and
`MD1_TO_AFE -> PCM 2 Capture`.

## Interrupt polarity at the parent GIC

The exact MT6789 stock object's `mtk_btcvsd_snd_probe` passes zero in AArch64
register `x4` at offset `0x1c4`, immediately before the call at `0x1cc`
to `devm_request_threaded_irq`. The request has no trigger override and
the module does not import `irq_set_irq_type`. The SCO node inherits the
root's direct `arm,gic-v3` parent (phandle 1); its DT interrupt tuple is
`<0 0x197 4 0>`. The effective stock DT has no explicit MediaTek SYSIRQ
controller in that path. Thus level-high at GSIV 439 follows the tablet
firmware-visible resource; the level-low flag in the published reference
driver is not a property of this MT6789 module. This says nothing about
the electrical signal before the GIC or undocumented boot-time setup.

The current Linux module archive contains the unmodified SCO module under
the audio plan. The node, module and archived bytes do not prove successful
binding, firmware handshakes, or simultaneous capture/playback.

The Windows `WCN0` ACPI resource `0x18000000 / 0x100000` already contains
both SCO MMIO ranges. Do not assign those same addresses to a second
ACPI resource owner. The WCN0 ACPI owner now carries both WLAN GSIV 441 and the distinct SCO
GSIV 439. Its WDF ISR services a lease for the encoded CVSD/mSBC sideband
under CONN ownership, using the 32-bit firmware RX and TX pointers at
0x18050140 and 0x18050144 and the 64 KiB SRAM at 0x18080000. The provider
masks GSIV 439 on stream release and stops access before D0 exit or loss
of the BTIF owner. The CVSD PCM interface provides 8 kHz mono audio. It uses
LSB-first Bluetooth packing, with zero for an upward decision and one for a
downward decision. The stock module preserves SRAM byte order. A live
headset trace is needed to verify the SRAM-to-air bit mapping. Windows HFP
WaveRT endpoints and mSBC PCM conversion remain pending. See the
[Microsoft BTHX capability contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/bthxddi/ns-bthxddi-_bthx_capabilities)
and the
[MediaTek Linux SCO PCM driver](https://android.googlesource.com/kernel/common/+/68fdd204428bfe38c87390956faf10b560db71a7/sound/soc/mediatek/common/mtk-btcvsd.c)
for the OS and reference-driver boundaries, respectively.
