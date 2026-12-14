/* Test only (virtual PC): create a root-enumerated device with a given
   hardware ID, install a staged driver INF on it, and print the result.
       woadevnode.exe INF HWID
   Like devcon install. Prints CM status, problem code and problem NTSTATUS. */
#include <windows.h>
#include <setupapi.h>
#include <newdev.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>

void *memset(void *d, int c, size_t n) { unsigned char *p = d; while (n--) *p++ = (unsigned char)c; return d; }
#pragma function(memset)

static void out(const wchar_t *fmt, ...)
{
    static wchar_t buf[1024];
    static char a[2048];
    va_list ap;
    DWORD n;
    va_start(ap, fmt);
    wvsprintfW(buf, fmt, ap);
    va_end(ap);
    n = (DWORD)WideCharToMultiByte(CP_UTF8, 0, buf, -1, a, sizeof a, NULL, NULL);
    if (n) WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), a, n - 1, &n, NULL);
}

void entry(void)
{
    int argc;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    GUID cls;
    wchar_t clsname[64], hwid[256];
    HDEVINFO set;
    SP_DEVINFO_DATA dev;
    BOOL reboot = FALSE;
    ULONG status = 0, problem = 0, size;
    NTSTATUS pstatus = 0;
    DEVPROPTYPE type;
    int len;
    if (argc != 3) { out(L"usage: woadevnode INF HWID\r\n"); ExitProcess(2); }
    if (!SetupDiGetINFClassW(argv[1], &cls, clsname, 64, NULL)) { out(L"FAIL class %lu\r\n", GetLastError()); ExitProcess(1); }
    set = SetupDiCreateDeviceInfoList(&cls, NULL);
    if (set == INVALID_HANDLE_VALUE) { out(L"FAIL list %lu\r\n", GetLastError()); ExitProcess(1); }
    dev.cbSize = sizeof dev;
    if (!SetupDiCreateDeviceInfoW(set, clsname, &cls, NULL, NULL, DICD_GENERATE_ID, &dev)) { out(L"FAIL create %lu\r\n", GetLastError()); ExitProcess(1); }
    len = lstrlenW(argv[2]);
    memset(hwid, 0, sizeof hwid);
    lstrcpynW(hwid, argv[2], 250);
    if (!SetupDiSetDeviceRegistryPropertyW(set, &dev, SPDRP_HARDWAREID, (BYTE *)hwid, (DWORD)((len + 2) * sizeof(wchar_t)))) { out(L"FAIL hwid %lu\r\n", GetLastError()); ExitProcess(1); }
    if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &dev)) { out(L"FAIL register %lu\r\n", GetLastError()); ExitProcess(1); }
    if (!UpdateDriverForPlugAndPlayDevicesW(NULL, argv[2], argv[1], INSTALLFLAG_FORCE, &reboot))
        out(L"install error %lu (0x%08lx)\r\n", GetLastError(), GetLastError());
    else
        out(L"installed%s\r\n", reboot ? L" (reboot requested)" : L"");
    Sleep(3000);
    if (CM_Get_DevNode_Status(&status, &problem, dev.DevInst, 0) == CR_SUCCESS)
        out(L"status 0x%08lx problem %lu%s\r\n", status, problem, (status & DN_STARTED) ? L" STARTED" : L"");
    else
        out(L"status unavailable\r\n");
    size = sizeof pstatus;
    if (CM_Get_DevNode_PropertyW(dev.DevInst, &DEVPKEY_Device_ProblemStatus, &type, (PBYTE)&pstatus, &size, 0) == CR_SUCCESS)
        out(L"problem status 0x%08lx\r\n", (ULONG)pstatus);
    ExitProcess(0);
}
