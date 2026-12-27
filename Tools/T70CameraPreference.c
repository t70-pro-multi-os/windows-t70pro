/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <stdio.h>
#include <wchar.h>

/* KSCATEGORY_VIDEO_CAMERA. The other KS classes also include devices that
 * are not cameras, so leave their class defaults alone. */
static const GUID CameraClass = {
    0xe5323777, 0xf976, 0x4f5b, {0x9b, 0x55, 0xb9, 0x46, 0x99, 0xc4, 0x6e, 0x44}
};

typedef enum {
    CameraNone,
    CameraRear,
    CameraFront,
    CameraAuxiliary,
    CameraOther,
    CameraCount
} CAMERA;

static const WCHAR *const Names[CameraCount] = {
    L"none", L"Rear Camera", L"Front Camera", L"Rear Auxiliary Camera", L"other camera"
};

typedef struct {
    SP_DEVICE_INTERFACE_DATA Interface[CameraCount];
    unsigned Count[CameraCount];
    CAMERA Default;
} CAMERAS;

static CAMERA Identify(HDEVINFO Set, SP_DEVICE_INTERFACE_DATA *Interface)
{
    SP_DEVINFO_DATA Device = {0};
    WCHAR Id[MAX_DEVICE_ID_LEN], Service[64];
    Device.cbSize = sizeof(Device);
    /* With a null detail buffer, SetupAPI reports the buffer size error
     * and still fills the device information for the interface. */
    if (SetupDiGetDeviceInterfaceDetailW(Set, Interface, NULL, 0, NULL, &Device) ||
        GetLastError() != ERROR_INSUFFICIENT_BUFFER ||
        CM_Get_Device_IDW(Device.DevInst, Id, ARRAYSIZE(Id), 0) != CR_SUCCESS ||
        !SetupDiGetDeviceRegistryPropertyW(Set, &Device, SPDRP_SERVICE, NULL,
                                           (BYTE *)Service, sizeof(Service), NULL) ||
        _wcsicmp(Service, L"MtkCamera") != 0) return CameraOther;

    static const WCHAR *const Prefix[] = {
        L"ACPI\\HANA67A9\\", L"ACPI\\HANA67AA\\", L"ACPI\\HANA67B1\\"
    };
    for (unsigned Index = 0; Index < ARRAYSIZE(Prefix); ++Index) {
        if (_wcsnicmp(Id, Prefix[Index], wcslen(Prefix[Index])) == 0)
            return (CAMERA)(CameraRear + Index);
    }
    return CameraOther;
}

static DWORD Enumerate(HDEVINFO Set, CAMERAS *Cameras)
{
    ZeroMemory(Cameras, sizeof(*Cameras));
    for (DWORD Index = 0; ; ++Index) {
        SP_DEVICE_INTERFACE_DATA Interface = {0};
        Interface.cbSize = sizeof(Interface);
        if (!SetupDiEnumDeviceInterfaces(Set, NULL, &CameraClass, Index, &Interface)) {
            DWORD Error = GetLastError();
            return Error == ERROR_NO_MORE_ITEMS ? ERROR_SUCCESS : Error;
        }
        if (!(Interface.Flags & SPINT_ACTIVE)) continue;
        CAMERA Camera = Identify(Set, &Interface);
        if (Cameras->Count[Camera]++ == 0) Cameras->Interface[Camera] = Interface;
        if (Interface.Flags & SPINT_DEFAULT) Cameras->Default = Camera;
    }
}

static DWORD GetCameras(CAMERAS *Cameras, CAMERA Selection)
{
    HDEVINFO Set = SetupDiGetClassDevsW(&CameraClass, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (Set == INVALID_HANDLE_VALUE) return GetLastError();

    DWORD Error = Enumerate(Set, Cameras);
    if (Error == ERROR_SUCCESS && Selection != CameraNone) {
        if (Cameras->Count[Selection] != 1) Error = ERROR_NOT_FOUND;
        else if (!SetupDiSetDeviceInterfaceDefault(Set, &Cameras->Interface[Selection], 0, NULL))
            Error = GetLastError();
    }
    SetupDiDestroyDeviceInfoList(Set);
    return Error;
}

int wmain(int Argc, wchar_t **Argv)
{
    CAMERA Selection = CameraNone;
    if (Argc == 2 && wcscmp(Argv[1], L"--rear") == 0) Selection = CameraRear;
    else if (Argc == 2 && wcscmp(Argv[1], L"--front") == 0) Selection = CameraFront;
    else if (Argc != 1 && !(Argc == 2 && wcscmp(Argv[1], L"--status") == 0)) {
        fwprintf(stderr, L"Usage: T70CameraPreference.exe [--status | --rear | --front]\n");
        return ERROR_INVALID_PARAMETER;
    }

    CAMERAS Cameras;
    DWORD Error = GetCameras(&Cameras, Selection);
    if (Error == ERROR_SUCCESS && Selection != CameraNone) {
        /* Verify from a fresh handle after Windows has stored the choice. */
        Error = GetCameras(&Cameras, CameraNone);
        if (Error == ERROR_SUCCESS && Cameras.Default != Selection) Error = ERROR_INVALID_STATE;
    }
    if (Error != ERROR_SUCCESS) {
        if (Error == ERROR_NOT_FOUND)
            fwprintf(stderr, L"Expected one active T70 %ls interface. Check that its driver is running.\n", Names[Selection]);
        else if (Error == ERROR_ACCESS_DENIED && Selection != CameraNone)
            fwprintf(stderr, L"Open the command as administrator to change the camera preference.\n");
        else
            fwprintf(stderr, L"Camera interface query or update failed (%lu).\n", Error);
        return (int)Error;
    }
    wprintf(L"T70 rear=%u front=%u auxiliary=%u\n", Cameras.Count[CameraRear], Cameras.Count[CameraFront],
            Cameras.Count[CameraAuxiliary]);
    wprintf(L"Windows default video camera interface: %ls\n", Names[Cameras.Default]);
    return ERROR_SUCCESS;
}
