/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <initguid.h>
#include "MdmBattery.h"
#include <poclass.h>

static NTSTATUS QueryVoltage(HANDLE Battery, ULONG *MilliVolts)
{
    IO_STATUS_BLOCK Io;
    ULONG NoWait = 0;
    BATTERY_WAIT_STATUS Query = {0};
    BATTERY_STATUS Reply;
    NTSTATUS Status = ZwDeviceIoControlFile(Battery, NULL, NULL, NULL, &Io, IOCTL_BATTERY_QUERY_TAG,
                                            &NoWait, sizeof(NoWait), &Query.BatteryTag, sizeof(Query.BatteryTag));
    if (NT_SUCCESS(Status))
        Status = ZwDeviceIoControlFile(Battery, NULL, NULL, NULL, &Io, IOCTL_BATTERY_QUERY_STATUS,
                                       &Query, sizeof(Query), &Reply, sizeof(Reply));
    if (NT_SUCCESS(Status))
        *MilliVolts = Reply.Voltage;
    return Status;
}

uint32_t MdmBatteryMilliVolts(void)
{
    ULONG MilliVolts = BATTERY_UNKNOWN_VOLTAGE;
    PWSTR Links = NULL;
    if (!NT_SUCCESS(IoGetDeviceInterfaces(&GUID_DEVICE_BATTERY, NULL, 0, &Links)))
        return 0;
    for (PCWSTR Link = Links; *Link && MilliVolts == BATTERY_UNKNOWN_VOLTAGE; Link += wcslen(Link) + 1) {
        UNICODE_STRING Name;
        OBJECT_ATTRIBUTES Attributes;
        IO_STATUS_BLOCK Io;
        HANDLE Battery;
        RtlInitUnicodeString(&Name, Link);
        InitializeObjectAttributes(&Attributes, &Name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
        if (NT_SUCCESS(ZwOpenFile(&Battery, FILE_READ_DATA | SYNCHRONIZE, &Attributes, &Io,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_SYNCHRONOUS_IO_NONALERT))) {
            (void)QueryVoltage(Battery, &MilliVolts);
            ZwClose(Battery);
        }
    }
    ExFreePool(Links);
    return MilliVolts == BATTERY_UNKNOWN_VOLTAGE ? 0 : MilliVolts;
}
