/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MD_POWER_INTERFACE_H
#define MTK_MD_POWER_INTERFACE_H
#include <wdm.h>

/* Leased modem (MD1) power-domain, clock-request and CCIF/DPMAIF clock-gate
 * access published by the SoC power owner (SPM0) for the modem driver.
 * Discover the provider by its device interface and query its kernel
 * interface on that stack. All calls, including reference management,
 * require PASSIVE_LEVEL and are serialized with the CONN and MFG leases by
 * the provider mutex.
 *
 * The client holds the exclusive lease only around one power sequence
 * (Acquire, the sequence, Release), never across a D-state of either device:
 * an active lease vetoes the provider's D3 fence. Acquire and Release do no
 * MMIO, and Release performs no restore check; the client owns the stock
 * modem power order (md_sys1_platform.c md_start_platform/md_cd_power_on/
 * md_cd_power_off, mtk-scpsys-common.c scpsys_md_power_on/off) and leaves the
 * fields in a stock state.
 *
 * Read returns the masked live value of a whitelisted field; an all-ones bus
 * value fails with STATUS_DEVICE_HARDWARE_ERROR. Write on a read-modify-write
 * field accepts only bits inside its writable mask and replaces exactly those
 * bits. Write on a set/clear alias accepts only the stock values. SPM offset
 * 0 is the shared keyed register-control enable: reads return the low half
 * and the stock key may only set bit 0 while preserving the low half. Any
 * other region, offset or value is refused with STATUS_ACCESS_DENIED and no
 * MMIO. Surprise removal revokes the token.
 *
 *   SPM      0x000 keyed enable      0x008 srclken_o1 (bit 21, RMW)
 *            0x300 MD1_PWR_CON (read 0x1f, RMW RST_B|ON)
 *            0x16c/0x170 MD1 power status (bit 0, read only)
 *            0x398 EXT_BUCK_ISO (bits 0..1, RMW)
 *   INFRA    0x220/0x228 MD bus protection (bit 7, read only),
 *            0x2a0/0x2a4 set/clear (value 0x80 only)
 *            0xb80/0xb90 MD and DPMAIF protection (0x8421, read only),
 *            0xb84/0xb88 set/clear (0x8401 MD or 0x20 DPMAIF)
 *            0x094 CG1 status (CCIF/CCIF1 AP+MD: 0x04803000, read only),
 *            0x088/0x08c set/clear (nonzero subset)
 *            0x0c8 CG3 status (CCIF5_MD, DPMAIF_MAIN, CCIF4_MD: 0x24000400,
 *            read only), 0x0c0/0x0c4 set/clear (nonzero subset)
 *            0xc00 INFRA_DPMAIF_CTRL (bits 12..13, RMW)
 *            0x150/0x154 RST0/RST1 PD set/clear (CCIF0 bit 8 or DPMAIF
 *            bit 2 only), 0x140/0x144 AO set/clear (DPMAIF bit 6 only)
 *   TOPCKGEN 0x000 modem top clock request (bits 8..9, RMW)
 *            0x0e0 CLK_CFG_13 dpmaif_main_sel (0x87000000, read only),
 *            0x0e4/0x0e8 set/clear (pdn bit 31 only), 0x008 update (bit 24) */
static const GUID GUID_DEVINTERFACE_MTK_MD_POWER =
    {0xf3aade73,0x543d,0x4aa5,{0xb9,0xef,0x55,0x31,0x9d,0x89,0xf9,0x4a}};
static const GUID GUID_MTK_MD_POWER_INTERFACE_V1 =
    {0xb3a38d5d,0x1a95,0x4c13,{0xa6,0x26,0x6c,0xa9,0xcc,0xf4,0x15,0x02}};
#define MTK_MD_POWER_INTERFACE_VERSION 1U
typedef enum {
    MtkMdPowerSpm=0,       /* 0x10006000 */
    MtkMdPowerInfra=1,     /* 0x10001000 */
    MtkMdPowerTopckgen=2   /* 0x10000000 */
} MTK_MD_POWER_REGION;
typedef struct {
    INTERFACE Header;
    NTSTATUS (NTAPI *Acquire)(PVOID Context,PULONGLONG Token);
    NTSTATUS (NTAPI *Read)(PVOID Context,ULONGLONG Token,MTK_MD_POWER_REGION Region,ULONG Offset,PULONG Value);
    NTSTATUS (NTAPI *Write)(PVOID Context,ULONGLONG Token,MTK_MD_POWER_REGION Region,ULONG Offset,ULONG Value);
    NTSTATUS (NTAPI *Release)(PVOID Context,ULONGLONG Token);
} MTK_MD_POWER_INTERFACE;
#endif
