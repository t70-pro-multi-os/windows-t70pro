/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_CAM_POWER_INTERFACE_H
#define MTK_CAM_POWER_INTERFACE_H
#include <wdm.h>

/* Leased CAM power-domain and camera clock access published by the SoC power
 * owner (SPM0) for the camera SoC block owner. Discover the provider by its
 * device interface and query its kernel interface on that stack. All calls,
 * including reference management, require PASSIVE_LEVEL.
 *
 * Acquire grants the one exclusive CAM lease; it performs no MMIO. Enter takes
 * the provider's hardware gate (shared with the CONN and MFG leases) and binds
 * it to the calling thread; every Read32/Write32 is valid only between a
 * successful Enter and the matching Leave, on that thread. Leave cannot fail;
 * Leave with Quarantine, or any out-of-policy access, poisons the CAM lease
 * (further Enter is refused) without disturbing the CONN or MFG lease.
 *
 * Unlike MFG, the provider enforces the camera register policy and performs
 * no MMIO for a refused access:
 *   Read32:  SPM 0x000, 0x16c, 0x170, 0x354, 0x35c, 0x360, 0x364;
 *            INFRACFG_AO 0x2d0, 0x2ec;
 *            TOPCKGEN 0x004, 0x008, 0x030, 0x050, 0x060, 0x0b0, 0x0c0.
 *   Write32: SPM 0x000 only in the stock register-control key form;
 *            SPM 0x35c (CAM PWR_CON) differing from the live value only in
 *            RST_B, ISO, ON, ON_2ND, CLK_DIS and SRAM_PDN (bits 0..4, 8);
 *            INFRACFG_AO 0x2d4/0x2d8 (bus protection set/clear), a nonzero
 *            subset of 0xf;
 *            TOPCKGEN CFG set/clear aliases, a nonzero subset of the camera
 *            mux and gate fields: 0x34/0x38 0x008f0000 (CAM), 0x54/0x58
 *            0x87000000 (CAMTG), 0x64/0x68 0x00878787 (CAMTG2..4),
 *            0xb4/0xb8 0x87870000 (SENINF, SENINF1), 0xc4/0xc8 0x00008787
 *            (SENINF2, SENINF3);
 *            TOPCKGEN UPDATE 0x004 a nonzero subset of bits 10, 19..22 and
 *            UPDATE1 0x008 a nonzero subset of bits 11..14.
 *   No APMIXED access.
 * Release requires the lease to not be entered; a poisoned lease keeps its
 * token until the provider restarts. Surprise removal revokes the token. */
static const GUID GUID_DEVINTERFACE_MTK_CAM_POWER =
    {0x24ec78de,0x0803,0x4ee1,{0xa9,0xc2,0x36,0x5f,0xe6,0x03,0x28,0xa0}};
static const GUID GUID_MTK_CAM_POWER_INTERFACE_V1 =
    {0x0247d7c4,0x0c08,0x4d6f,{0x93,0xca,0xe4,0x8b,0x33,0x60,0x11,0x19}};
#define MTK_CAM_POWER_INTERFACE_VERSION 1U
typedef enum {
    MtkCamPowerSpm=0,       /* 0x10006000 */
    MtkCamPowerInfra=1,     /* 0x10001000 */
    MtkCamPowerTopckgen=2,  /* 0x10000000 */
    MtkCamPowerApmixed=3    /* 0x1000c000, no access */
} MTK_CAM_POWER_REGION;
#define MTK_CAM_POWER_REGIONS 4U
typedef struct {
    INTERFACE Header;
    NTSTATUS (NTAPI *Acquire)(PVOID Context,PULONGLONG Token);
    NTSTATUS (NTAPI *Enter)(PVOID Context,ULONGLONG Token);
    NTSTATUS (NTAPI *Read32)(PVOID Context,ULONGLONG Token,MTK_CAM_POWER_REGION Region,ULONG Offset,PULONG Value);
    NTSTATUS (NTAPI *Write32)(PVOID Context,ULONGLONG Token,MTK_CAM_POWER_REGION Region,ULONG Offset,ULONG Value);
    VOID (NTAPI *Leave)(PVOID Context,ULONGLONG Token,BOOLEAN Quarantine);
    NTSTATUS (NTAPI *Release)(PVOID Context,ULONGLONG Token);
} MTK_CAM_POWER_INTERFACE;

/* V2 keeps the complete V1 prefix and uses the same exclusive CAM lease.
   Its typed operation updates only a selected RAW domain's PWR_CON bits;
   ClearMask and SetMask must be disjoint, and their union must be a nonzero
   subset of bits 0..4 and 8. The provider requires parent CAM status in both
   SPM status registers and preserves SRAM_ACK and all other live bits. */
static const GUID GUID_MTK_CAM_POWER_INTERFACE_V2 =
    {0x0247d7c5,0x0c08,0x4d6f,{0x93,0xca,0xe4,0x8b,0x33,0x60,0x11,0x19}};
#define MTK_CAM_POWER_INTERFACE_VERSION_2 2U
typedef enum {
    MtkCamRawA=0,
    MtkCamRawB=1
} MTK_CAM_RAW_DOMAIN;
typedef struct {
    INTERFACE Header;
    NTSTATUS (NTAPI *Acquire)(PVOID Context,PULONGLONG Token);
    NTSTATUS (NTAPI *Enter)(PVOID Context,ULONGLONG Token);
    NTSTATUS (NTAPI *Read32)(PVOID Context,ULONGLONG Token,MTK_CAM_POWER_REGION Region,ULONG Offset,PULONG Value);
    NTSTATUS (NTAPI *Write32)(PVOID Context,ULONGLONG Token,MTK_CAM_POWER_REGION Region,ULONG Offset,ULONG Value);
    VOID (NTAPI *Leave)(PVOID Context,ULONGLONG Token,BOOLEAN Quarantine);
    NTSTATUS (NTAPI *Release)(PVOID Context,ULONGLONG Token);
    NTSTATUS (NTAPI *UpdateRawPowerCon)(PVOID Context,ULONGLONG Token,MTK_CAM_RAW_DOMAIN Domain,
                                        ULONG ClearMask,ULONG SetMask);
} MTK_CAM_POWER_INTERFACE_V2;
#endif
