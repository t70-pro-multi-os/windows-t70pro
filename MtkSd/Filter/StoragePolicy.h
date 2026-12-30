/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_SD_FILTER_STORAGE_POLICY_H
#define MTK_SD_FILTER_STORAGE_POLICY_H

#include <ntddk.h>
#include <ntddstor.h>

#define SD_TRANSFER_LIMIT (64U * 1024U)
#define FIRMWARE_HEADER_BYTES 36U

static BOOLEAN
IsT70Dsdt(const UCHAR *Table, ULONG Bytes)
{
    ULONG Length;

    if (Bytes < FIRMWARE_HEADER_BYTES ||
        RtlCompareMemory(Table, "DSDT", 4) != 4 ||
        RtlCompareMemory(Table + 10, "TECLSTT70PRO  ", 14) != 14) {
        return FALSE;
    }
    RtlCopyMemory(&Length, Table + 4, sizeof(Length));
    return Length >= FIRMWARE_HEADER_BYTES && Length <= Bytes;
}

static BOOLEAN
IsAdapterQuery(ULONG ControlCode, const STORAGE_PROPERTY_QUERY *Query, size_t Bytes)
{
    return ControlCode == IOCTL_STORAGE_QUERY_PROPERTY &&
           Query != NULL && Bytes >= FIELD_OFFSET(STORAGE_PROPERTY_QUERY, AdditionalParameters) &&
           Query->PropertyId == StorageAdapterProperty && Query->QueryType == PropertyStandardQuery;
}

/* Preserve short/header-only replies and all other adapter properties.
 * The Disk class driver uses this field when creating the partial MDLs
 * for read and write requests. No SRB or data transfer is filtered here. */
static void
LimitSdAdapter(STORAGE_ADAPTER_DESCRIPTOR *Adapter, size_t Bytes)
{
    const ULONG Required = FIELD_OFFSET(STORAGE_ADAPTER_DESCRIPTOR, BusMajorVersion);

    if (Adapter == NULL || Bytes < Required || Adapter->Version < Required ||
        Adapter->Size < Required || Adapter->Size > Bytes || Adapter->BusType != BusTypeSd) {
        return;
    }
    if (Adapter->MaximumTransferLength > SD_TRANSFER_LIMIT) {
        Adapter->MaximumTransferLength = SD_TRANSFER_LIMIT;
    }
}

#endif
