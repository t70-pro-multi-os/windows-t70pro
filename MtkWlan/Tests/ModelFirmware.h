/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WLAN_MODEL_FIRMWARE_H
#define MTK_WLAN_MODEL_FIRMWARE_H

#include "ConnModel.h"

void ModelFirmwareInit(CONN_MODEL *Model);
/* A TX descriptor the WFDMA model consumed on hardware ring Ring. */
void ModelFirmwareTx(CONN_MODEL *Model, uint32_t Ring, const uint8_t *Frame, uint32_t Bytes,
                     uint64_t Bus);
void ModelDmaRead(CONN_MODEL *Model, uint64_t Bus, uint8_t *Out, uint32_t Bytes);
/* RAM firmware: normal command on TX ring 15, data on TX ring 0. */
void ModelRamCommand(CONN_MODEL *Model, const uint8_t *Frame, uint32_t Bytes);
void ModelRamData(CONN_MODEL *Model, const uint8_t *Frame, uint32_t Bytes, uint64_t Bus);
void ModelRamReset(CONN_MODEL *Model);

static inline uint16_t ModelGet16(const uint8_t *Bytes)
{
    return (uint16_t)(Bytes[0] | (Bytes[1] << 8));
}

static inline uint32_t ModelGet32(const uint8_t *Bytes)
{
    return (uint32_t)Bytes[0] | ((uint32_t)Bytes[1] << 8) | ((uint32_t)Bytes[2] << 16) |
           ((uint32_t)Bytes[3] << 24);
}

static inline void ModelPut16(uint8_t *Bytes, uint16_t Value)
{
    Bytes[0] = (uint8_t)Value;
    Bytes[1] = (uint8_t)(Value >> 8);
}

static inline void ModelPut32(uint8_t *Bytes, uint32_t Value)
{
    for (int Index = 0; Index < 4; ++Index)
        Bytes[Index] = (uint8_t)(Value >> (8 * Index));
}

#endif
