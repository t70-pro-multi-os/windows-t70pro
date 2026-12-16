// SPDX-License-Identifier: BSD-2-Clause-Patent
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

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

static BOOL RequestMatches(LPCWSTR path)
{
    BYTE expected[64], pending[64];
    DWORD expectedLength, pendingLength;
    if (!ReadTag(L"X:\\WOA\\repair.tag", expected, &expectedLength) ||
        !ReadTag(path, pending, &pendingLength) || expectedLength != pendingLength)
        return FALSE;
    for (DWORD i = 0; i < expectedLength; ++i) {
        if (expected[i] != pending[i])
            return FALSE;
    }
    return TRUE;
}

static BOOL VolumeIsReady(WCHAR letter)
{
    WCHAR root[] = L"X:\\";
    WCHAR directory[] = L"X:\\T70DriverRecovery";
    WCHAR pending[] = L"X:\\T70DriverRecovery\\pending.tag";
    WCHAR hiberfile[] = L"X:\\hiberfil.sys";
    WCHAR filesystem[16];
    root[0] = directory[0] = pending[0] = hiberfile[0] = letter;
    if (!GetVolumeInformationW(root, NULL, 0, NULL, NULL, NULL,
                               filesystem, ARRAYSIZE(filesystem)) ||
        lstrcmpiW(filesystem, L"NTFS") != 0)
        return FALSE;

    DWORD attributes = GetFileAttributesW(directory);
    if (attributes == INVALID_FILE_ATTRIBUTES ||
        !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        !RequestMatches(pending))
        return FALSE;

    HANDLE file = OpenForRead(hiberfile);
    if (file == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND;

    DWORD bytes;
    DWORD signature;
    BOOL read = ReadFile(file, &signature, sizeof(signature), &bytes, NULL);
    CloseHandle(file);
    return read && bytes == sizeof(signature) && signature == 0;
}

void WINAPI WoaCheckRepairTarget(void)
{
    WCHAR drive[4];
    DWORD length = GetEnvironmentVariableW(L"T70_REPAIR_TARGET", drive, ARRAYSIZE(drive));
    BOOL valid = length == 2 && drive[0] >= L'C' && drive[0] <= L'Z' && drive[1] == L':';
    ExitProcess(valid && VolumeIsReady(drive[0]) ? 0 : 1);
}
