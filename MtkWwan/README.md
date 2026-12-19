# MT6789 LTE modem

Build the ARM64 mobile broadband package for Windows 11 24H2 with an existing WDK.

```sh
python3 Windows/MtkWwan/build-mdm.py --output-dir /path/to/new/output
python3 Windows/MtkWwan/test-ring.py
```

`MtkMdm` 0.1.5.5 binds to the combined modem device `ACPI\HANA67B8`. Use
the matching UEFI MDM0 SSDT, CCCI runtime handoff and modem PRM, together
with `MtkSpm` 0.1.2.2. The CCCI transport verifies the reserved LK tag and
shared-memory ranges before programming the modem. It performs the HS1 and
HS2 startup, exposes MBIM over the modem's UART2 channel and transfers raw
IPv4 and IPv6 over the DPMAIF v1 queues. Windows assigns the PDP sessions
through MBBCx. When the modem confirms SIM removal, the driver clears the
subscriber and network state and drops active data sessions. It drains any AT
command in progress before handling new requests. The SIM event notifications
trigger a fresh subscriber query. The modem file service stores per-device files in the Windows
device data directory, with drive roots named `MD-Z`, `MD-X`, etc. Device
calibration and provisioning data must match the modem on the tablet.

The qualification here is the ARM64 package build, ACPI resource comparison,
and host exercises with synthetic modem traffic. Hardware qualification
covers cold boot, SIM and carrier registration, data in both directions, and
restart after a Windows power transition.

## PRM readiness and startup

MtkMdm binds SPM during resource preparation and resolves modem PRM from
the asynchronous D0 boot worker. It retries only explicitly inaccessible
or contended PRM results (`0xC0EE020D`, `0xC0EE0202`, `0xC0EE0204`), with
a 20-second wait budget and cancellation checked before and after discovery.
Missing handlers and other failures do not retry. No modem power lease or
CCIF startup occurs while waiting.

Startup and runtime fault diagnostics are flushed to the device's
`Device Parameters` key (`MtkMdmStage`, `MtkMdmStatus`, `MtkMdmSubstep`,
`MtkMdmPrmStatus`, `MtkMdmPrmEfiStatus`, `MtkMdmAcquireStatus`,
`MtkMdmBootResult`, `MtkMdmBootState`, `MtkMdmPowerStep`, `MtkMdmPowerStatus`,
`MtkMdmLastValue`, `MtkMdmBromResult`, `MtkMdmBootStatus0`).

MtkMdm 0.1.5.13 and later record the Stage 8 / Substep 11 failure reason in
`MtkMdmSmemReason`: 1 normal CCISM ring, 2 exception CCISM ring,
3 clear-plan failure, 4 planned span outside the mapped apertures.
`MtkMdmSmemPlanResult` is the raw planner status (applicable to reason 3).
`MtkMdmSmemRegion`, `MtkMdmSmemBase` (QWORD), and `MtkMdmSmemBytes`
describe the rejected region when known. `MtkMdmSmemIndex` is the
zero-based planned span index for reason 4; unknown region/index is
`0xffffffff` on an SMEM failure. Missing or unmapped regions can have
no accessible address; the backing address is reported when known.
None of these diagnostics relax mapping validation or write SMEM on failure.

Since 0.1.5.14, any SMEM failure also stores `MtkMdmSmemLayoutDiag`
(REG_BINARY, at most 4 KiB): the parsed LK `nc_smem_layout` and
`c_smem_layout` entries, in the `MtkMdSmemDescribe` format of `MdSmem.h`.
The full device collector prints it as hex.

On 12-19, 0.1.5.14 recorded the T70 tables. LK flags RAW_DFD (0x8E000000,
8 MiB) `0x9`, which includes `SMEM_ATTR_NO_MAP`, so stock `map_phy_to_kernel`
never maps it either. In the stock 6.12 modules no code calls
`smem_md_state_notification`/`ccci_md_clear_smem`, and `md_cd_start` does
not clear SMEM. 0.1.5.13 and 0.1.5.14 ran that clear before power-on and
stopped at reason 3, plan 10 (unmapped), region 10. From 0.1.5.15 the
driver clears no SMEM, as in stock. Reasons 3 and 4 no longer occur.

## LTE amplifier temperature

The T70 device tree supplies a passive trip at 113500 m°C in ltepa_ntc
and a single MUTT cooler in md-cooler/pa1. It has no cooling map for
that zone. The Windows port binds MDM0 to LTPA in the modem SSDT. TPA1
uses MtkThermal 0.1.5.0 or later to sample AUXADC channel 1 via NTC0.
The 5 s control period and coefficients follow the existing board policy.

The passive callback records the Windows performance percentage. The
modem service worker applies it only after the modem is running, using
the existing queue and sequence numbers. At 100 percent, a prior limit
is released. At lower percentages the reduction is mapped to the first
seven throughput limits. The last two stock levels restrict IMS service
and are excluded. This mapping is a Windows policy choice.

The optional --test-cooling switch on build-mdm.py runs an ARM64 test
of the callbacks and memory-backed queues. Run the platform test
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
