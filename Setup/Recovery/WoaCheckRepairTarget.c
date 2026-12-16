// SPDX-License-Identifier: BSD-2-Clause-Patent
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>

static HANDLE OpenForRead(LPCWSTR path)
{
    return CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
}

static BOOL ReadTag(LPCWSTR path, BYTE data[64], DWORD *length)
{
    HANDLE file = OpenForRead(path);
    if (file == INVALID_HANDLE_VALUE)
        return FALSE;
    BOOL read = ReadFile(file, data, 64, length, NULL);
    CloseHandle(file);
    return read && *length != 0 && *length < 64;
}

static BOOL BytesMatch(const BYTE *a, const BYTE *b, DWORD length)
{
    for (DWORD i = 0; i < length; ++i) {
        if (a[i] != b[i])
            return FALSE;
    }
    return TRUE;
}

static BOOL RequestMatches(LPCWSTR tag, LPCWSTR path)
{
    BYTE expected[64], pending[64];
    DWORD expectedLength, pendingLength;
    return ReadTag(tag, expected, &expectedLength) && ReadTag(path, pending, &pendingLength) &&
        expectedLength == pendingLength && BytesMatch(expected, pending, expectedLength);
}

static BOOL FilesystemIs(WCHAR letter, LPCWSTR name)
{
    WCHAR root[] = L"X:\\";
    WCHAR filesystem[16];
    root[0] = letter;
    return GetVolumeInformationW(root, NULL, 0, NULL, NULL, NULL,
                                 filesystem, ARRAYSIZE(filesystem)) &&
        lstrcmpiW(filesystem, name) == 0;
}

static BOOL RepairDirectoryIsSafe(WCHAR letter, BOOL mustExist)
{
    WCHAR directory[] = L"X:\\T70DriverRecovery";
    directory[0] = letter;
    DWORD attributes = GetFileAttributesW(directory);
    if (attributes == INVALID_FILE_ATTRIBUTES)
        return !mustExist && GetLastError() == ERROR_FILE_NOT_FOUND;
    return (attributes & FILE_ATTRIBUTE_DIRECTORY) && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT);
}

static BOOL VolumeIsAwake(WCHAR letter)
{
    WCHAR hiberfile[] = L"X:\\hiberfil.sys";
    hiberfile[0] = letter;
    HANDLE file = OpenForRead(hiberfile);
    if (file == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND;

    DWORD bytes;
    DWORD signature;
    BOOL read = ReadFile(file, &signature, sizeof(signature), &bytes, NULL);
    CloseHandle(file);
    return read && bytes == sizeof(signature) && signature == 0;
}

static BOOL VolumeHasPendingRequest(WCHAR letter)
{
    WCHAR pending[] = L"X:\\T70DriverRecovery\\pending.tag";
    pending[0] = letter;
    return FilesystemIs(letter, L"NTFS") && RepairDirectoryIsSafe(letter, TRUE) &&
        RequestMatches(L"X:\\WOA\\repair.tag", pending) && VolumeIsAwake(letter);
}

static HANDLE OpenVolume(WCHAR letter)
{
    WCHAR volume[] = L"\\\\.\\X:";
    volume[4] = letter;
    return CreateFileW(volume, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       NULL, OPEN_EXISTING, 0, NULL);
}

static BOOL GetDiskNumber(HANDLE volume, DWORD *number)
{
    STORAGE_DEVICE_NUMBER info;
    DWORD bytes;
    if (!DeviceIoControl(volume, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0,
                         &info, sizeof(info), &bytes, NULL) ||
        bytes < sizeof(info) || info.DeviceType != FILE_DEVICE_DISK ||
        info.DeviceNumber == (DWORD)-1)
        return FALSE;
    *number = info.DeviceNumber;
    return TRUE;
}

static BOOL TargetDiskMatches(WCHAR letter, const BYTE identity[24], DWORD *disk)
{
    HANDLE volume = OpenVolume(letter);
    if (volume == INVALID_HANDLE_VALUE)
        return FALSE;

    PARTITION_INFORMATION_EX partition;
    NTFS_VOLUME_DATA_BUFFER ntfs;
    DWORD bytes;
    BOOL matches = GetDiskNumber(volume, disk) &&
        DeviceIoControl(volume, IOCTL_DISK_GET_PARTITION_INFO_EX, NULL, 0,
                        &partition, sizeof(partition), &bytes, NULL) &&
        bytes >= sizeof(partition) && partition.PartitionStyle == PARTITION_STYLE_GPT &&
        BytesMatch((const BYTE *)&partition.Gpt.PartitionId, identity, 16) &&
        DeviceIoControl(volume, FSCTL_GET_NTFS_VOLUME_DATA, NULL, 0,
                        &ntfs, sizeof(ntfs), &bytes, NULL) && bytes >= sizeof(ntfs) &&
        BytesMatch((const BYTE *)&ntfs.VolumeSerialNumber, identity + 16, 8);
    CloseHandle(volume);
    return matches;
}

static BOOL MediaMatches(WCHAR letter, DWORD targetDisk)
{
    WCHAR pending[] = L"X:\\T70DriverRecovery\\usb.pending";
    pending[0] = letter;
    if (!FilesystemIs(letter, L"FAT32") || !RepairDirectoryIsSafe(letter, TRUE) ||
        !RequestMatches(L"X:\\WOA\\usb-arm.tag", pending))
        return FALSE;
    HANDLE volume = OpenVolume(letter);
    if (volume == INVALID_HANDLE_VALUE)
        return FALSE;
    DWORD mediaDisk;
    BOOL separate = GetDiskNumber(volume, &mediaDisk) && mediaDisk != targetDisk;
    CloseHandle(volume);
    return separate;
}

// Exit status 2 identifies the intended Windows volume, but it cannot be serviced.
static DWORD CheckUsbRepair(WCHAR letter, WCHAR media)
{
    BYTE identity[64];
    DWORD length, disk;
    if (!ReadTag(L"X:\\WOA\\usb-target.bin", identity, &length) || length != 24 ||
        !FilesystemIs(letter, L"NTFS") || !TargetDiskMatches(letter, identity, &disk) ||
        !MediaMatches(media, disk))
        return 1;
    return RepairDirectoryIsSafe(letter, FALSE) && VolumeIsAwake(letter) ? 0 : 2;
}

static BOOL IsDriveLetter(const WCHAR drive[4], DWORD length)
{
    return length == 2 && drive[0] >= L'C' && drive[0] <= L'Z' &&
        drive[0] != L'X' && drive[1] == L':';
}

void WINAPI WoaCheckRepairTarget(void)
{
    WCHAR drive[4];
    DWORD length = GetEnvironmentVariableW(L"T70_REPAIR_TARGET", drive, ARRAYSIZE(drive));
    if (!IsDriveLetter(drive, length))
        ExitProcess(1);

    WCHAR media[4];
    length = GetEnvironmentVariableW(L"T70_REPAIR_MEDIA", media, ARRAYSIZE(media));
    if (length)
        ExitProcess(IsDriveLetter(media, length) ? CheckUsbRepair(drive[0], media[0]) : 1);

    ExitProcess(VolumeHasPendingRequest(drive[0]) ? 0 : 1);
}
