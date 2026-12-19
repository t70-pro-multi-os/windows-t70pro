// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef T70_SYSTEM_HIVE_H
#define T70_SYSTEM_HIVE_H

/*
 * TRUE once the SYSTEM hive is attached to its file. The configuration
 * manager lists a hive under hivelist once it has attached the hive to its
 * file; before that a flush cannot reach the disk (a boot-time ZwFlushKey
 * fails with STATUS_REGISTRY_IO_FAILED) and a marker written then would not
 * survive a hang or reset. Call at PASSIVE_LEVEL.
 */
static __inline BOOLEAN T70SystemHiveOnDisk(VOID)
{
    UNICODE_STRING Name, Value;
    OBJECT_ATTRIBUTES Attributes;
    HANDLE Key;
    UCHAR Buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION)];
    ULONG Length;
    NTSTATUS Status;
    RtlInitUnicodeString(&Name, L"\\Registry\\Machine\\System\\CurrentControlSet\\Control\\hivelist");
    RtlInitUnicodeString(&Value, L"\\REGISTRY\\MACHINE\\SYSTEM");
    InitializeObjectAttributes(&Attributes, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&Key, KEY_QUERY_VALUE, &Attributes))) return FALSE;
    Status = ZwQueryValueKey(Key, &Value, KeyValuePartialInformation, Buffer, sizeof(Buffer), &Length);
    ZwClose(Key);
    return NT_SUCCESS(Status) || Status == STATUS_BUFFER_OVERFLOW || Status == STATUS_BUFFER_TOO_SMALL;
}

#endif
