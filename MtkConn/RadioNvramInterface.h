/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_CONN_RADIO_NVRAM_INTERFACE_H
#define MTK_CONN_RADIO_NVRAM_INTERFACE_H

static const GUID GUID_MTK_CONN_RADIO_NVRAM_INTERFACE =
    {0x79188bc3, 0xe7a5, 0x4fed, {0x91, 0x7d, 0xbf, 0x7c, 0x2c, 0xaf, 0xf0, 0xb1}};
#define MTK_CONN_RADIO_NVRAM_VERSION 1U

typedef enum { ConnNvramWlan, ConnNvramBtAddress } MTK_CONN_NV_RADIO;
typedef struct {
    INTERFACE Header;
    NTSTATUS (NTAPI *Read)(PVOID Context, MTK_CONN_NV_RADIO Radio, PVOID Buffer, ULONG Bytes);
} MTK_CONN_RADIO_NVRAM_INTERFACE;

static inline NTSTATUS ConnQueryRadioNvram(WDFIOTARGET Target, MTK_CONN_RADIO_NVRAM_INTERFACE *Nvram)
{
    RtlZeroMemory(Nvram, sizeof(*Nvram));
    NTSTATUS Status = WdfIoTargetQueryForInterface(Target, &GUID_MTK_CONN_RADIO_NVRAM_INTERFACE,
        &Nvram->Header, sizeof(*Nvram), MTK_CONN_RADIO_NVRAM_VERSION, NULL);
    if (Status != STATUS_SUCCESS)
        return Status;
    if (Nvram->Header.Size == sizeof(*Nvram) && Nvram->Header.Version == MTK_CONN_RADIO_NVRAM_VERSION &&
        Nvram->Header.Context && Nvram->Header.InterfaceDereference && Nvram->Read)
        return STATUS_SUCCESS;
    if (Nvram->Header.InterfaceDereference)
        Nvram->Header.InterfaceDereference(Nvram->Header.Context);
    return STATUS_DEVICE_CONFIGURATION_ERROR;
}
#endif
