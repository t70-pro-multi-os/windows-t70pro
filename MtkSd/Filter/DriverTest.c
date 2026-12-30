/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntddk.h>

static SIZE_T
CompareMemory(const void *Left, const void *Right, SIZE_T Length)
{
    const UCHAR *a = Left;
    const UCHAR *b = Right;
    SIZE_T Count = 0;

    while (Count < Length && a[Count] == b[Count]) {
        ++Count;
    }
    return Count;
}

#undef RtlCompareMemory
#define RtlCompareMemory CompareMemory
#include "StoragePolicy.h"

__declspec(dllexport) ULONG MtkSdFilterAssertionCount;
#define CHECK(Condition) do { MtkSdFilterAssertionCount++; if (!(Condition)) return __LINE__; } while (0)

int
TestMain(void)
{
    UCHAR Table[FIRMWARE_HEADER_BYTES] = {0};
    const ULONG TableSize = sizeof(Table);
    STORAGE_ADAPTER_DESCRIPTOR Original = {0};
    STORAGE_ADAPTER_DESCRIPTOR Adapter;
    STORAGE_PROPERTY_QUERY Query = {0};

    RtlCopyMemory(Table, "DSDT", 4);
    RtlCopyMemory(Table + 4, &TableSize, sizeof(TableSize));
    RtlCopyMemory(Table + 10, "TECLSTT70PRO  ", 14);
    CHECK(IsT70Dsdt(Table, sizeof(Table)));
    CHECK(!IsT70Dsdt(Table, sizeof(Table) - 1));
    Table[10] = 'X';
    CHECK(!IsT70Dsdt(Table, sizeof(Table)));
    Table[10] = 'T';
    Table[4] += 1;
    CHECK(!IsT70Dsdt(Table, sizeof(Table)));

    Query.PropertyId = StorageAdapterProperty;
    Query.QueryType = PropertyStandardQuery;
    CHECK(IsAdapterQuery(IOCTL_STORAGE_QUERY_PROPERTY, &Query, sizeof(Query)));
    CHECK(!IsAdapterQuery(IOCTL_STORAGE_QUERY_PROPERTY, &Query, 4));
    CHECK(!IsAdapterQuery(IOCTL_STORAGE_QUERY_PROPERTY, NULL, sizeof(Query)));
    CHECK(!IsAdapterQuery(IOCTL_STORAGE_GET_HOTPLUG_INFO, &Query, sizeof(Query)));
    Query.QueryType = PropertyExistsQuery;
    CHECK(!IsAdapterQuery(IOCTL_STORAGE_QUERY_PROPERTY, &Query, sizeof(Query)));
    Query.QueryType = PropertyStandardQuery;
    Query.PropertyId = StorageDeviceProperty;
    CHECK(!IsAdapterQuery(IOCTL_STORAGE_QUERY_PROPERTY, &Query, sizeof(Query)));

    Original.Version = Original.Size = sizeof(Original);
    Original.MaximumTransferLength = 258048U;
    Original.MaximumPhysicalPages = 64;
    Original.AlignmentMask = 3;
    Original.CommandQueueing = TRUE;
    Original.BusType = BusTypeSd;

    for (size_t Bytes = 0; Bytes < sizeof(Adapter); ++Bytes) {
        Adapter = Original;
        LimitSdAdapter(&Adapter, Bytes);
        CHECK(RtlCompareMemory(&Adapter, &Original, sizeof(Adapter)) == sizeof(Adapter));
    }

    Adapter = Original;
    LimitSdAdapter(&Adapter, sizeof(Adapter));
    CHECK(Adapter.MaximumTransferLength == 65536U);
    Adapter.MaximumTransferLength = Original.MaximumTransferLength;
    CHECK(RtlCompareMemory(&Adapter, &Original, sizeof(Adapter)) == sizeof(Adapter));

    Adapter = Original;
    Adapter.MaximumTransferLength = 32000;
    LimitSdAdapter(&Adapter, sizeof(Adapter));
    CHECK(Adapter.MaximumTransferLength == 32000);

    Adapter = Original;
    Adapter.BusType = BusTypeUsb;
    LimitSdAdapter(&Adapter, sizeof(Adapter));
    CHECK(Adapter.MaximumTransferLength == Original.MaximumTransferLength);

    Adapter = Original;
    Adapter.Version = 8;
    LimitSdAdapter(&Adapter, sizeof(Adapter));
    CHECK(Adapter.MaximumTransferLength == Original.MaximumTransferLength);

    Adapter = Original;
    Adapter.Size = 8;
    LimitSdAdapter(&Adapter, sizeof(Adapter));
    CHECK(Adapter.MaximumTransferLength == Original.MaximumTransferLength);

    return 0;
}
