// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntifs.h>
#include "Firmware.h"

#include <bcrypt.h>
#include <string.h>
#include <Library/MtkConnPower.h>
#include "WlanFirmware.h"

#define CONN_FIRMWARE_TAG 'mFnC'

typedef struct {
    PCWSTR Name;
    ULONG Size;
    UCHAR Sha256[32];
} WLAN_IMAGE;

/* Stock T70 Pro V108 vendor firmware, in A-die order MT6631 / MT6635. */
static const WLAN_IMAGE WlanImages[2] = {
    {L"WIFI_RAM_CODE_soc2_2_1d_1.bin", 711972U,
     {0x26, 0x54, 0xc3, 0xc4, 0xff, 0xd7, 0xf3, 0x2f, 0xc4, 0x6a, 0x96, 0xa8, 0x5a, 0x22, 0x9d, 0x06,
      0xd4, 0xa1, 0x32, 0x10, 0xe8, 0x05, 0x69, 0x80, 0xba, 0x35, 0x76, 0xf3, 0xf6, 0x3f, 0xed, 0x7f}},
    {L"WIFI_RAM_CODE_soc2_2_1e_1.bin", 706916U,
     {0x2b, 0xd7, 0x3b, 0xd2, 0xc2, 0xbb, 0x33, 0x8c, 0x52, 0x38, 0x07, 0x4b, 0x84, 0x8f, 0x04, 0x56,
      0x44, 0xfa, 0x39, 0x29, 0x85, 0x9e, 0xcb, 0xde, 0x53, 0xb8, 0x06, 0x6f, 0xeb, 0xe5, 0x38, 0x48}}
};

static PCWSTR const RomFiles[2][MtkConnRomPartCount] = {
    {
        [MtkConnRomBluetooth] = L"soc2_2_ram_bt_1d_1_hdr.bin",
        [MtkConnRomWifi] = L"soc2_2_ram_wifi_1d_1_hdr.bin",
        [MtkConnRomMcu] = L"soc2_2_ram_mcu_1d_1_hdr.bin"
    },
    {
        [MtkConnRomBluetooth] = L"soc2_2_ram_bt_1e_1_hdr.bin",
        [MtkConnRomWifi] = L"soc2_2_ram_wifi_1e_1_hdr.bin",
        [MtkConnRomMcu] = L"soc2_2_ram_mcu_1e_1_hdr.bin"
    }
};

static NTSTATUS ReadImage(HANDLE Directory, PCWSTR Filename, ULONG Size,
                          MTK_CONN_ROM_IMAGE *Image)
{
    UNICODE_STRING Name;
    RtlInitUnicodeString(&Name, Filename);
    OBJECT_ATTRIBUTES Attributes;
    InitializeObjectAttributes(&Attributes, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE |
                               OBJ_DONT_REPARSE, Directory, NULL);
    HANDLE File;
    IO_STATUS_BLOCK IoStatus;
    NTSTATUS Status = ZwOpenFile(&File, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                 &Attributes, &IoStatus, FILE_SHARE_READ,
                                 FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    PUCHAR Data = NULL;
    FILE_STANDARD_INFORMATION Information;
    Status = ZwQueryInformationFile(File, &IoStatus, &Information, sizeof(Information),
                                    FileStandardInformation);
    if (Status == STATUS_SUCCESS && (IoStatus.Information < sizeof(Information) ||
        Information.Directory || Information.EndOfFile.QuadPart != Size)) {
        Status = STATUS_INVALID_IMAGE_FORMAT;
    }
    if (Status == STATUS_SUCCESS) {
        Data = ExAllocatePool2(POOL_FLAG_PAGED, Size, CONN_FIRMWARE_TAG);
        if (!Data) {
            Status = STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    if (Status == STATUS_SUCCESS) {
        LARGE_INTEGER Offset = { .QuadPart = 0 };
        Status = ZwReadFile(File, NULL, NULL, NULL, &IoStatus, Data, Size, &Offset, NULL);
        if (Status == STATUS_SUCCESS && IoStatus.Information != Size) {
            Status = STATUS_END_OF_FILE;
        }
    }
    ZwClose(File);
    if (Status == STATUS_SUCCESS) {
        *Image = (MTK_CONN_ROM_IMAGE){Data, Size};
    } else if (Data) {
        ExFreePoolWithTag(Data, CONN_FIRMWARE_TAG);
    }
    return Status != STATUS_SUCCESS && NT_SUCCESS(Status) ? STATUS_IO_DEVICE_ERROR : Status;
}

/* The two EMI sections are AP-mapped Wi-Fi runtime RAM. The other regions
 * belong to the WLAN command-DMA download, with firmware-side decryption. */
VOID MtkConnFreeWlanFirmware(MTK_CONN_WLAN_FIRMWARE *Firmware)
{
    if (Firmware->Image.Data)
        ExFreePoolWithTag((PVOID)Firmware->Image.Data, CONN_FIRMWARE_TAG);
    RtlZeroMemory(Firmware, sizeof(*Firmware));
}

NTSTATUS MtkConnStageWlanEmi(PDRIVER_OBJECT Driver, ULONG Adie, PUCHAR Emi, SIZE_T EmiBytes,
                            MTK_CONN_WLAN_FIRMWARE *Firmware)
{
    if (!Driver || !Emi || !Firmware || EmiBytes != MTK_CONN_EMI_SIZE || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (Adie != 0x6631U && Adie != 0x6635U)
        return STATUS_NOT_SUPPORTED;

    if (!Firmware->Image.Data || Firmware->Adie != Adie) {
        MtkConnFreeWlanFirmware(Firmware);
        const WLAN_IMAGE *File = &WlanImages[Adie == 0x6635U];
        HANDLE Directory;
        NTSTATUS Status = IoGetDriverDirectory(Driver, DriverDirectoryImage, 0, &Directory);
        if (Status != STATUS_SUCCESS)
            return NT_SUCCESS(Status) ? STATUS_IO_DEVICE_ERROR : Status;
        Status = ReadImage(Directory, File->Name, File->Size, &Firmware->Image);
        ZwClose(Directory);
        if (Status != STATUS_SUCCESS)
            return Status;

        UCHAR Hash[32];
        Status = BCryptHash(BCRYPT_SHA256_ALG_HANDLE, NULL, 0, (PUCHAR)Firmware->Image.Data, File->Size,
                            Hash, sizeof(Hash));
        if (Status == STATUS_SUCCESS && (memcmp(Hash, File->Sha256, sizeof(Hash)) != 0 ||
            MtkWlanRamPlan(Firmware->Image.Data, File->Size, &Firmware->Plan) != MtkWlanRamOk))
            Status = STATUS_INVALID_IMAGE_FORMAT;
        if (Status != STATUS_SUCCESS) {
            MtkConnFreeWlanFirmware(Firmware);
            return NT_SUCCESS(Status) ? STATUS_IO_DEVICE_ERROR : Status;
        }
        Firmware->Adie = Adie;
    }

    for (unsigned Index = 0; Index < Firmware->Plan.RegionCount; ++Index) {
        const MTK_WLAN_RAM_REGION *Region = &Firmware->Plan.Regions[Index];
        if (Region->Route == MtkWlanRamEmiCopy)
            RtlCopyMemory(Emi + Region->Destination, Firmware->Image.Data + Region->ImageOffset, Region->Length);
    }
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

VOID MtkConnFreeFirmware(MTK_CONN_FIRMWARE *Firmware)
{
    for (unsigned Variant = 0; Variant < RTL_NUMBER_OF(Firmware->Images); ++Variant) {
        for (unsigned Part = 0; Part < MtkConnRomPartCount; ++Part) {
            MTK_CONN_ROM_IMAGE *Image = &Firmware->Images[Variant].Image[Part];
            if (Image->Data) {
                ExFreePoolWithTag((PVOID)Image->Data, CONN_FIRMWARE_TAG);
                *Image = (MTK_CONN_ROM_IMAGE){0};
            }
        }
    }
}

NTSTATUS MtkConnLoadFirmware(PDRIVER_OBJECT Driver, MTK_CONN_FIRMWARE *Firmware)
{
    if (!Driver || !Firmware || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Firmware->Images[0].Image[MtkConnRomBluetooth].Data) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    HANDLE Directory;
    NTSTATUS Status = IoGetDriverDirectory(Driver, DriverDirectoryImage, 0, &Directory);
    if (Status != STATUS_SUCCESS) {
        return NT_SUCCESS(Status) ? STATUS_IO_DEVICE_ERROR : Status;
    }

    MTK_CONN_FIRMWARE Pending = {0};
    for (unsigned Variant = 0; Variant < RTL_NUMBER_OF(RomFiles); ++Variant) {
        unsigned Adie = Variant ? 0x6635U : 0x6631U;
        for (unsigned Part = 0; Part < MtkConnRomPartCount; ++Part) {
            Status = ReadImage(Directory, RomFiles[Variant][Part], MtkConnRomImageBytes(Adie, Part),
                               &Pending.Images[Variant].Image[Part]);
            if (Status != STATUS_SUCCESS) {
                MtkConnFreeFirmware(&Pending);
                ZwClose(Directory);
                return Status;
            }
        }
    }
    ZwClose(Directory);
    *Firmware = Pending;
    return STATUS_SUCCESS;
}
