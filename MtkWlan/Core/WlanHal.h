/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WLAN_HAL_H
#define MTK_WLAN_HAL_H

/*
 * Register map, WFDMA descriptors and the DMA region layout of the gen4m
 * SOC2_1X1 (CONNAC) Wi-Fi function. Offsets are CONN aperture "bus"
 * addresses from the stock bus2chip table (chips/soc2_1x1/soc2_1x1.c).
 */
#include "../WlanCore.h"

/* CONN_HIF_ON (chip 0x000e0000 -> bus 0x7000), stock connac_reg.h. */
#define WLAN_REG_LPCTL              0x7000U   /* CONN_HIF_ON_LPCTL */
#define WLAN_REG_HIF_ON_IRQ_ENA     0x7008U   /* CONN_HIF_ON_IRQ_ENA */
#define WLAN_LPCTL_SET_OWN          0x1U      /* PCIE_LPCR_HOST_SET_OWN */
#define WLAN_LPCTL_CLR_OWN          0x2U      /* PCIE_LPCR_HOST_CLR_OWN */

/* CONN_HIF PDMA (chip 0x50000000 -> bus 0x4000), stock mt66xx_reg.h. */
#define WLAN_REG_DUMMY_CR           0x40a8U
#define WLAN_REG_HIF_RST            0x4100U
#define WLAN_REG_SLP_PROT           0x4154U
#define WLAN_REG_APSRC_ACK          0x4160U
#define WLAN_REG_MCU2HOST_SW_STA    0x41f0U
#define WLAN_REG_MCU2HOST_SW_ENA    0x41f4U
#define WLAN_REG_INT_STA            0x4200U
#define WLAN_REG_INT_MSK            0x4204U
#define WLAN_REG_GLO_CFG            0x4208U
#define WLAN_REG_RST_PTR            0x420cU
#define WLAN_REG_PAUSE_TX_Q         0x4224U
#define WLAN_REG_PAUSE_RX_Q_TH10    0x4260U
#define WLAN_REG_PAUSE_RX_Q_TH32    0x4264U
#define WLAN_REG_TX_RING(N)         (0x4300U + 0x10U * (N))
#define WLAN_REG_RX_RING(N)         (0x4400U + 0x10U * (N))
#define WLAN_RING_BASE              0x0U
#define WLAN_RING_CNT               0x4U
#define WLAN_RING_CIDX              0x8U
#define WLAN_RING_DIDX              0xcU
#define WLAN_REG_TX_EXT(N)          (0x4500U + 4U * (N))
#define WLAN_REG_RX_EXT(N)          (0x4580U + 4U * (N))

/* CONN_HIF DMASHDL (chip 0x5000a000 -> bus 0x6000), connac_dmashdl.h. */
#define WLAN_REG_SHDL_REFILL        0x6010U
#define WLAN_REG_SHDL_PKT_MAX       0x601cU
#define WLAN_REG_SHDL_GROUP(N)      (0x6020U + 4U * (N))
#define WLAN_REG_SHDL_Q_MAP0        0x60d0U
#define WLAN_REG_SHDL_STATUS        0x6100U

/* CONN_CFG_ON_CONN_ON_MISC (chip 0x81021140 -> bus 0xc1140): firmware
 * state sync bits [3..1]; WIFI_FUNC_NO_CR4_READY_BITS << 1. */
#define WLAN_REG_SW_SYNC0           0xc1140U
#define WLAN_SW_SYNC0_READY         0x6U

/* WPDMA_GLO_CFG field_conn bits. */
#define WLAN_GLO_TX_DMA_EN          (1U << 0)
#define WLAN_GLO_TX_DMA_BUSY        (1U << 1)
#define WLAN_GLO_RX_DMA_EN          (1U << 2)
#define WLAN_GLO_RX_DMA_BUSY        (1U << 3)
#define WLAN_GLO_BT_SIZE_MASK       (3U << 4)
#define WLAN_GLO_BT_SIZE_3          (3U << 4)
#define WLAN_GLO_TX_WB_DDONE        (1U << 6)
#define WLAN_GLO_FWDL_BYPASS        (1U << 9)   /* bypass_dmashdl_txring3 */
#define WLAN_GLO_MULTI_DMA_MASK     (3U << 10)
#define WLAN_GLO_MULTI_DMA_2        (2U << 10)
#define WLAN_GLO_FIFO_LE            (1U << 12)
#define WLAN_GLO_ADDR_EXT_EN        (1U << 26)
#define WLAN_GLO_CLK_GATE_DIS       (1U << 30)

/* WPDMA_INT_STA / WPDMA_INT_MSK (CONNAC layout). */
#define WLAN_INT_RX_DONE(N)         (1U << (N))
#define WLAN_INT_TX_DONE(N)         (1U << (4U + (N)))
#define WLAN_INT_COHERENT_DLY       (0xfU << 20)
#define WLAN_INT_MCU2HOST_SW        (1U << 29)
/* ERROR_DETECT_MASK in MCU2HOST_SW_INT_STA. */
#define WLAN_SW_INT_ERROR_MASK      0x3cU

/* Hardware ring numbers (soc2_1x1_bus_info). */
#define WLAN_HW_TX_DATA0            0U
#define WLAN_HW_TX_DATA1            1U
#define WLAN_HW_TX_FWDL             3U
#define WLAN_HW_TX_CMD              15U
#define WLAN_HW_RX_DATA             0U
#define WLAN_HW_RX_EVENT            1U

/* TXD_STRUCT / RXD_STRUCT word 1 (hif_pdma.h). */
#define WLAN_DESC_LEN0_SHIFT        16U
#define WLAN_DESC_LEN_MASK          0x3fffU
#define WLAN_DESC_LAST0             (1U << 30)
#define WLAN_DESC_DMA_DONE          (1U << 31)
#define WLAN_DESC_BYTES             16U

/* Ring geometry inside the caller's DMA region. */
#define WLAN_TX_DATA_COUNT          128U
#define WLAN_TOKENS                 64U
#define WLAN_TOKEN_BYTES            2048U
#define WLAN_CMD_COUNT              16U
/* 64-byte WIFI_CMD header + the 2048-byte stock NVRAM settings payload.
 * 64-byte slot alignment leaves the existing data-command limit unchanged. */
#define WLAN_CMD_RING_BYTES         2112U
#define WLAN_CMD_BYTES              2048U
#define WLAN_FWDL_COUNT             8U
#define WLAN_FWDL_BYTES             2176U
#define WLAN_RX_DATA_COUNT          64U
#define WLAN_RX_EVENT_COUNT         16U
#define WLAN_RX_BYTES               4096U

typedef enum {
    WlanRingTxData = 0,
    WlanRingTxFwdl,
    WlanRingTxCmd,
    WlanRingRxData,
    WlanRingRxEvent,
    WlanRingCount
} WLAN_RING_ID;

typedef struct {
    uint32_t DescOffset;    /* in the DMA region */
    uint32_t BufOffset;     /* first slot buffer, 0 for the data TX ring */
    uint32_t BufBytes;
    uint32_t Count;
    uint32_t Cpu;           /* TX: next free slot; RX: last slot owned by the host */
    uint32_t Retire;        /* TX: oldest slot not yet consumed */
    uint32_t Register;      /* ring CSR block */
    uint32_t Extension;     /* BASE_PTR_EXT register the stock driver writes */
    uint64_t LateUs;        /* RX: since when the DONE bit of the next slot lags, 0: it does not */
    bool Tx;
} WLAN_RING;

#endif
