/* SPDX-License-Identifier: GPL-2.0-only */
/* Control blocks and user sizes of the CCB (cross-core buffer) area of a
 * gen 6295 modem, for the 2 MiB layout.
 *
 * Runtime record 15 announces the control area. The modem's own CCB init
 * (md1rom 0xe8440, ccci_shm_bm.c:594-607 and :678-690) checks every block
 * before it sends handshake 2 and asserts on a zero page size, a page size
 * that is no multiple of 32, a buffer size that is no multiple of the page
 * size, or a wrong end guard. The stock ccci_mdinit writes the blocks before
 * every modem start (libccci_util.so ccci_ccb_init_users 0x9ad0, loop
 * 0x9bb0-0x9c70), because the running modem changes them.
 *
 * The sizes are ccb_configs_table_2M (eccci/port/port_smem.c:25-47). The 1M
 * table applies only when the mddriver node has md1_ccb_gear_ver = 1
 * (eccci/fsm/ap_md_mem.c:258-275); the T70 has 0. */
#ifndef MTK_MD_CCB_H
#define MTK_MD_CCB_H
#include <stdint.h>

#define MTK_MD_CCB_BUFFERS 20U
#define MTK_MD_CCB_BLOCK_BYTES 64U /* struct buffer_header, port_smem.h:38-55 */
#define MTK_MD_CCB_CONTROL_BYTES (MTK_MD_CCB_BUFFERS * MTK_MD_CCB_BLOCK_BYTES)

/* Bytes of one CCB user (MTK_SMEM_USER_CCB_*): the sum of its buffers,
 * 4 KiB aligned, as collect_ccb_info computes it. 0 for any other id. */
uint32_t MtkMdCcbUserBytes(uint32_t UserId);

/* Writes all blocks to the mapped RAW_CCB_CTRL region. The caller orders the
 * writes against the modem power-on. 0, or -1 when the region is unmapped or
 * too small. */
int MtkMdCcbWriteControl(void *Control, uint32_t Bytes);

#endif
