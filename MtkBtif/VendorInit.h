// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_BT_VENDOR_INIT_H
#define MTK_BT_VENDOR_INIT_H

#include <ntddk.h>

/*
 * Vendor controller configuration that the stock CONNAC1x HAL
 * (libbluetooth_mtk.so) sends before the Bluetooth stack opens the HCI path.
 * For SoC 0x6789 GORM_FW_Init_Thread selects bt_init_preload_script_after_6893
 * with chip type 4. Each script entry waits in process_cmd_rsp for the event
 * accepted by GORMevt_HCE_Common_Complete and any failure aborts the init:
 *
 *   Opcode  Parameters (count)                      Builder+offset
 *   0xfc1a  BD address, NVRAM bytes reversed (6)    Set_Local_BD_Addr+0x24
 *   0xfc79  Radio[0..5] + RadioExt[0..1] (8)        Set_Radio+0x40, +0xb4
 *   0xfc2d  0x00 + RadioTotal[0..253] (255)         Set_Radio_Total+0x24
 *   0xfc93  TxPwrChComp main+aux antenna (96)       Set_TX_Power_Offset+0x40, +0x150
 *   0xfc7a  Sleep[0..6] (7)                         Set_Sleep_Timeout+0x24
 *   0x0c03  none (HCI_Reset)                        RESET+0x2c
 *
 * The script also lists Set_PIP and Set_SSP_Debug_Mode, which run only when
 * persist.vendor.bt.pip.enable or persist.vendor.bt.sspdebug.enable is "1",
 * and three coexistence commands that are skipped when which_platform()
 * reports 1 for 0x6789. DynamicAdjust_TxPower issues ioctl 0x4008b005 on
 * /dev/stpbt instead of an HCI command, which bt_drv_connac1x.ko does not
 * implement. VENDOR_CMD lines of BT_FW.cfg are sent last and a failed one only
 * stops parsing; the shipped file has none.
 *
 * Without the device's nvdata the values come from the stock default
 * ap_nvram_btradio_struct for 0x6789 (libcustom_nvram.so and the HAL fallback
 * agree), whose radio settings depend on the A-die. An unreported A-die omits
 * Set_Radio instead of choosing one of the two records.
 */

#define MTK_BT_ADIE_MT6631 0x6631U
#define MTK_BT_ADIE_MT6635 0x6635U
#define MTK_BT_ADDRESS_BYTES 6U
#define MTK_BT_NVRAM_RECORD_BYTES 0x17f8U
/* process_cmd_rsp: pthread_cond_timedwait on CLOCK_MONOTONIC + 5 s. */
#define MTK_BT_VENDOR_TIMEOUT_MS 5000U
/* Opcode, parameter length and the 255-byte Set_Radio_Total parameters. */
#define MTK_BT_VENDOR_COMMAND_MAX 258U
#define MTK_BT_VENDOR_STEPS 6U

typedef enum {
    MtkBtVendorStageNone,
    MtkBtVendorStageAddress,
    MtkBtVendorStageRadio,
    MtkBtVendorStageRadioTotal,
    MtkBtVendorStageTxPowerOffset,
    MtkBtVendorStageSleepTimeout,
    MtkBtVendorStageReset,
    MtkBtVendorStageDone
} MTK_BT_VENDOR_STAGE;

typedef enum {
    MtkBtVendorSend,       // the current command still has to be transmitted
    MtkBtVendorWait,       // its Command Complete/Status is outstanding
    MtkBtVendorDone,       // every command completed
    MtkBtVendorUnrelated,  // the event does not answer the current command
    MtkBtVendorTimeout,    // no matching event within MTK_BT_VENDOR_TIMEOUT_MS
    MtkBtVendorRejected,   // matching controller response with a nonzero status
    MtkBtVendorMalformed,  // matching Command Complete without a status byte
    MtkBtVendorInvalid
} MTK_BT_VENDOR_STATUS;

typedef enum {
    MtkBtAddressNone,
    MtkBtAddressStored,     // a valid REG_BINARY BdAddr from the device key
    MtkBtAddressGenerated,  // no value was stored; a new address was saved
    MtkBtAddressReplaced,   // an invalid stored value was replaced and saved
    MtkBtAddressUnsaved,    // generated, but the device key could not be written
    MtkBtAddressFactory     // this unit's verified BT_Addr record
} MTK_BT_ADDRESS_SOURCE;

#define MTK_BT_VENDOR_FLAG_RADIO_OMITTED 0x01U  // the A-die was not reported
#define MTK_BT_VENDOR_FLAG_ADIE_INVALID 0x04U  // AdieChipId held another value

typedef struct {
    ULONG Adie;  // MTK_BT_ADIE_*, or zero when it was not reported
    UCHAR Address[MTK_BT_ADDRESS_BYTES];  // most significant byte first
} MTK_BT_VENDOR_CONFIG;

typedef struct {
    MTK_BT_VENDOR_CONFIG Config;
    UCHAR Plan[MTK_BT_VENDOR_STEPS];
    ULONG Steps, Index;
    ULONGLONG StepMs;
    MTK_BT_VENDOR_STATUS State;
    USHORT Opcode;
    UCHAR HciStatus, Flags;
    ULONG Ignored;
} MTK_BT_VENDOR_INIT;

/*
 * Start the sequence. NowMs is a monotonic millisecond clock; each command,
 * including its transmission, has MTK_BT_VENDOR_TIMEOUT_MS from the moment it
 * becomes current. Begin may be called again to repeat the sequence.
 */
MTK_BT_VENDOR_STATUS MtkBtVendorBegin(MTK_BT_VENDOR_INIT *Init,
                                      const MTK_BT_VENDOR_CONFIG *Config, ULONGLONG NowMs);
/* Send, Wait, Done or the terminal failure. A timeout becomes terminal. */
MTK_BT_VENDOR_STATUS MtkBtVendorPoll(MTK_BT_VENDOR_INIT *Init, ULONGLONG NowMs);
/* The current command as an HCI command packet without the H4 indicator. */
NTSTATUS MtkBtVendorCommand(const MTK_BT_VENDOR_INIT *Init, UCHAR *Packet,
                            ULONG Capacity, PULONG Length);
/* The transport accepted the whole command packet. */
MTK_BT_VENDOR_STATUS MtkBtVendorSent(MTK_BT_VENDOR_INIT *Init);
/*
 * One HCI event without the H4 indicator. A Command Complete or Command Status
 * must match the opcode on the wire. Both event types must carry status zero. The
 * result is then Send for the next command or Done. Every other event is
 * counted and dropped (Unrelated); stock delivers only matching events to it.
 */
MTK_BT_VENDOR_STATUS MtkBtVendorEvent(MTK_BT_VENDOR_INIT *Init, const UCHAR *Event, ULONG Length,
                                      ULONGLONG NowMs);

/* A unicast address other than zero, broadcast, the stock NVRAM default
 * 00:00:46:00:00:01 or a reserved inquiry access code LAP 0x9e8b00-0x9e8b3f. */
BOOLEAN MtkBtAddressValid(const UCHAR Address[MTK_BT_ADDRESS_BYTES]);
/* Format random bytes as a locally administered unicast address. FALSE means
 * the result is not valid and the caller draws new bytes. */
BOOLEAN MtkBtAddressFromRandom(const UCHAR Random[MTK_BT_ADDRESS_BYTES],
                               UCHAR Address[MTK_BT_ADDRESS_BYTES]);

/*
 * REG_BINARY MtkBtifVendorDiag under the BTI0 device key, written after
 * every vendor init. Little-endian:
 *   0x00 Magic 'MBVD' (0x4d425644)   0x04 Version (1)   0x06 Size (32)
 *   0x08 NTSTATUS of the attempt     0x0c Stage reached (MTK_BT_VENDOR_STAGE)
 *   0x0d Result (MTK_BT_VENDOR_STATUS of the last step)
 *   0x0e Opcode of that step         0x10 HCI status of a rejected command
 *   0x11 Address source (MTK_BT_ADDRESS_SOURCE)
 *   0x12 Flags (MTK_BT_VENDOR_FLAG_*) 0x13 Commands completed
 *   0x14 A-die used (zero if not reported)
 *   0x18 Unrelated events dropped    0x1c Vendor init attempts since start
 */
#define MTK_BT_VENDOR_DIAG_MAGIC 0x4d425644UL
#define MTK_BT_VENDOR_DIAG_VERSION 1U
typedef struct {
    ULONG Magic;
    USHORT Version, Size;
    LONG Status;
    UCHAR Stage, Result;
    USHORT Opcode;
    UCHAR HciStatus, AddressSource, Flags, Completed;
    ULONG Adie, Ignored, Attempts;
} MTK_BT_VENDOR_DIAG;

VOID MtkBtVendorDiag(const MTK_BT_VENDOR_INIT *Init, NTSTATUS Status, UCHAR AddressSource,
                     ULONG Attempts, MTK_BT_VENDOR_DIAG *Diag);

#endif
