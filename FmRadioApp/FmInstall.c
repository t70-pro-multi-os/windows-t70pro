// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Installation for all users without an installer package:
 *   FmRadio.exe /install    copies itself to %ProgramFiles%\FmRadio and registers
 *   FmRadio.exe /register   Start menu shortcut and the "Installed apps" entry
 *                           for the copy it runs from (the setup kit runs this
 *                           once, as SYSTEM, after copying the file)
 *   FmRadio.exe /uninstall  closes the app, removes both and deletes the files
 * /quiet suppresses questions and messages. Per-user settings stay.
 */
#include "FmApp.h"

#define FM_ELEVATED_WAIT_MS 120000u
/* Each verb keeps its own frame under one page: no stack probes without a C runtime. */
#define FM_FRAME __declspec(noinline)
#define FM_CLOSE_APP_WAIT_MS 5000u

/* An elevated administrator, or SYSTEM (the setup kit registers the app
 * from SetupComplete.cmd, where nothing can be elevated further). */
static BOOL FmIsElevated(void)
{
    HANDLE token;
    TOKEN_ELEVATION e;
    union {
        TOKEN_USER User;
        BYTE Bytes[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    } user;
    SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    PSID system = NULL;
    DWORD size = 0;
    BOOL elevated = FALSE;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        if (GetTokenInformation(token, TokenElevation, &e, sizeof e, &size))
            elevated = e.TokenIsElevated != 0;
        if (!elevated && GetTokenInformation(token, TokenUser, &user, sizeof user, &size) &&
            AllocateAndInitializeSid(&nt, 1, SECURITY_LOCAL_SYSTEM_RID, 0, 0, 0, 0, 0, 0, 0, &system)) {
            elevated = EqualSid(user.User.User.Sid, system);
            FreeSid(system);
        }
        CloseHandle(token);
    }
    return elevated;
}

static void FmMessage(BOOL quiet, UINT id, UINT icon)
{
    WCHAR text[256], title[64];
    if (quiet)
        return;
    FmLoadString(id, text, 256);
    FmLoadString(IDS_APP_TITLE, title, 64);
    MessageBoxW(NULL, text, title, MB_OK | icon);
}

/* Runs this program elevated with the same verb and waits (bounded). */
static FM_FRAME int FmRunElevated(const WCHAR *verb, BOOL quiet)
{
    WCHAR self[MAX_PATH], args[64];
    SHELLEXECUTEINFOW sei;
    DWORD code = 1;
    if (!GetModuleFileNameW(NULL, self, MAX_PATH))
        return 1;
    lstrcpynW(args, L"/", 64);
    lstrcatW(args, verb);
    if (quiet)
        lstrcatW(args, L" /quiet");
    FmZero(&sei, sizeof sei);
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = self;
    sei.lpParameters = args;
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei) || !sei.hProcess)
        return 1;
    if (WaitForSingleObject(sei.hProcess, FM_ELEVATED_WAIT_MS) == WAIT_OBJECT_0)
        GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    return (int)code;
}

static BOOL FmKnownFolder(const GUID *id, const WCHAR *child, WCHAR *out, UINT capacity)
{
    PWSTR folder = NULL;
    BOOL ok = FALSE;
    if (FAILED(SHGetKnownFolderPath(id, 0, NULL, &folder)))
        return FALSE;
    if (FmStrLen(folder) + (child ? FmStrLen(child) : 0) + 2 < capacity) {
        FmStrCopy(out, capacity, folder);
        if (child) {
            lstrcatW(out, L"\\");
            lstrcatW(out, child);
        }
        ok = TRUE;
    }
    CoTaskMemFree(folder);
    return ok;
}

static BOOL FmShortcutPath(WCHAR *out, UINT capacity)
{
    WCHAR name[96];
    FmLoadString(IDS_SHORTCUT_NAME, name, 90);
    lstrcatW(name, L".lnk");
    return FmKnownFolder(&FmFOLDERID_CommonPrograms, name, out, capacity);
}

static void FmParentDirectory(WCHAR *path)
{
    size_t n = FmStrLen(path);
    while (n && path[n - 1] != L'\\')
        n--;
    if (n)
        path[n - 1] = 0;
}

static FM_FRAME HRESULT FmCreateShortcut(const WCHAR *exe)
{
    IShellLinkW *link = NULL;
    IPersistFile *file = NULL;
    IPropertyStore *store = NULL;
    WCHAR path[MAX_PATH], dir[MAX_PATH], comment[128];
    PROPVARIANT v;
    HRESULT hr;
    if (!FmShortcutPath(path, MAX_PATH))
        return E_FAIL;
    FmStrCopy(dir, MAX_PATH, exe);
    FmParentDirectory(dir);
    FmLoadString(IDS_SHORTCUT_COMMENT, comment, 128);
    hr = CoCreateInstance(&FmCLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &FmIID_IShellLinkW, (void **)&link);
    if (FAILED(hr))
        return hr;
    IShellLinkW_SetPath(link, exe);
    IShellLinkW_SetWorkingDirectory(link, dir);
    IShellLinkW_SetDescription(link, comment);
    IShellLinkW_SetIconLocation(link, exe, 0);
    /* The same app ID as the running window, so a pinned shortcut and the
     * taskbar button are one. */
    if (SUCCEEDED(IShellLinkW_QueryInterface(link, &FmIID_IPropertyStore, (void **)&store))) {
        PropVariantInit(&v);
        v.vt = VT_LPWSTR;
        v.pwszVal = (LPWSTR)FM_APP_AUMID;
        if (SUCCEEDED(IPropertyStore_SetValue(store, &FmPKEY_AppUserModel_ID, &v)))
            IPropertyStore_Commit(store);
        IPropertyStore_Release(store);
    }
    hr = IShellLinkW_QueryInterface(link, &FmIID_IPersistFile, (void **)&file);
    if (SUCCEEDED(hr)) {
        hr = IPersistFile_Save(file, path, TRUE);
        IPersistFile_Release(file);
    }
    IShellLinkW_Release(link);
    return hr;
}

static LONG FmSetString(HKEY key, const WCHAR *name, const WCHAR *value)
{
    return RegSetValueExW(key, name, 0, REG_SZ, (const BYTE *)value, (DWORD)((FmStrLen(value) + 1) * sizeof(WCHAR)));
}

static LONG FmSetDword(HKEY key, const WCHAR *name, DWORD value)
{
    return RegSetValueExW(key, name, 0, REG_DWORD, (const BYTE *)&value, sizeof value);
}

static FM_FRAME BOOL FmWriteUninstallEntry(const WCHAR *exe)
{
    HKEY key;
    WCHAR dir[MAX_PATH], command[MAX_PATH + 32], title[64];
    WIN32_FILE_ATTRIBUTE_DATA a;
    LONG r;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, FM_APP_UNINSTALL_KEY, 0, NULL, 0, KEY_WRITE | KEY_WOW64_64KEY, NULL, &key,
                        NULL) != ERROR_SUCCESS)
        return FALSE;
    FmStrCopy(dir, MAX_PATH, exe);
    FmParentDirectory(dir);
    FmLoadString(IDS_APP_TITLE, title, 64);
    r = FmSetString(key, L"DisplayName", title);
    if (r == ERROR_SUCCESS)
        r = FmSetString(key, L"DisplayIcon", exe);
    if (r == ERROR_SUCCESS)
        r = FmSetString(key, L"DisplayVersion", FM_APP_VERSION);
    if (r == ERROR_SUCCESS)
        r = FmSetString(key, L"InstallLocation", dir);
    lstrcpynW(command, L"\"", MAX_PATH + 32);
    lstrcatW(command, exe);
    lstrcatW(command, L"\" /uninstall");
    if (r == ERROR_SUCCESS)
        r = FmSetString(key, L"UninstallString", command);
    lstrcatW(command, L" /quiet");
    if (r == ERROR_SUCCESS)
        r = FmSetString(key, L"QuietUninstallString", command);
    if (r == ERROR_SUCCESS)
        r = FmSetDword(key, L"NoModify", 1);
    if (r == ERROR_SUCCESS)
        r = FmSetDword(key, L"NoRepair", 1);
    if (r == ERROR_SUCCESS && GetFileAttributesExW(exe, GetFileExInfoStandard, &a))
        r = FmSetDword(key, L"EstimatedSize", (a.nFileSizeLow + 1023) / 1024);
    RegCloseKey(key);
    return r == ERROR_SUCCESS;
}

static FM_FRAME int FmRegisterAt(const WCHAR *exe, BOOL quiet)
{
    HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    BOOL ok = SUCCEEDED(FmCreateShortcut(exe)) && FmWriteUninstallEntry(exe);
    if (SUCCEEDED(co))
        CoUninitialize();
    FmMessage(quiet, ok ? IDS_INSTALL_DONE : IDS_INSTALL_FAILED, ok ? MB_ICONINFORMATION : MB_ICONERROR);
    return ok ? 0 : 1;
}

static FM_FRAME int FmInstall(BOOL quiet)
{
    WCHAR self[MAX_PATH], dir[MAX_PATH], target[MAX_PATH];
    if (!FmIsElevated())
        return FmRunElevated(L"install", quiet);
    if (!GetModuleFileNameW(NULL, self, MAX_PATH) ||
        !FmKnownFolder(&FmFOLDERID_ProgramFiles, FM_APP_DIR, dir, MAX_PATH - 16) || !FmMakeDirectory(dir)) {
        FmMessage(quiet, IDS_INSTALL_FAILED, MB_ICONERROR);
        return 1;
    }
    FmStrCopy(target, MAX_PATH, dir);
    lstrcatW(target, L"\\" FM_APP_EXE);
    if (lstrcmpiW(self, target) != 0 && !CopyFileW(self, target, FALSE)) {
        FmMessage(quiet, IDS_INSTALL_FAILED, MB_ICONERROR);
        return 1;
    }
    return FmRegisterAt(target, quiet);
}

static FM_FRAME int FmRegister(BOOL quiet)
{
    WCHAR self[MAX_PATH];
    if (!FmIsElevated())
        return FmRunElevated(L"register", quiet);
    if (!GetModuleFileNameW(NULL, self, MAX_PATH))
        return 1;
    return FmRegisterAt(self, quiet);
}

/* Asks a running copy to close and waits for it, bounded. */
static void FmCloseRunningApp(void)
{
    HWND w = FindWindowW(FM_APP_CLASS, NULL);
    DWORD pid = 0;
    HANDLE process;
    if (!w)
        return;
    GetWindowThreadProcessId(w, &pid);
    if (!pid || pid == GetCurrentProcessId())
        return;
    process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    PostMessageW(w, WM_CLOSE, 0, 0);
    if (process) {
        WaitForSingleObject(process, FM_CLOSE_APP_WAIT_MS);
        CloseHandle(process);
    }
}

/* The running executable cannot delete itself: a short-lived hidden shell
 * removes the file and the folder once this process has exited, and the
 * same paths are queued for deletion at the next restart in case that
 * fails. */
static FM_FRAME void FmDeleteInstalledFiles(const WCHAR *exe)
{
    static WCHAR command[3 * MAX_PATH + 96];
    WCHAR dir[MAX_PATH], system[MAX_PATH], shell[MAX_PATH + 16];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    FmStrCopy(dir, MAX_PATH, exe);
    FmParentDirectory(dir);
    MoveFileExW(exe, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);
    MoveFileExW(dir, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);
    if (!GetSystemDirectoryW(system, MAX_PATH))
        return;
    FmStrCopy(shell, MAX_PATH + 16, system);
    lstrcatW(shell, L"\\cmd.exe");
    lstrcpynW(command, L"cmd.exe /d /c ping -n 3 127.0.0.1 >nul & del /f /q \"", 3 * MAX_PATH + 96);
    lstrcatW(command, exe);
    lstrcatW(command, L"\" & rmdir \"");
    lstrcatW(command, dir);
    lstrcatW(command, L"\"");
    FmZero(&si, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    if (CreateProcessW(shell, command, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, system, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

static FM_FRAME int FmUninstall(BOOL quiet)
{
    WCHAR self[MAX_PATH], installed[MAX_PATH], shortcut[MAX_PATH], text[256], title[64];
    HRESULT co;
    LONG r;
    if (!FmIsElevated())
        return FmRunElevated(L"uninstall", quiet);
    if (!quiet) {
        FmLoadString(IDS_UNINSTALL_ASK, text, 256);
        FmLoadString(IDS_APP_TITLE, title, 64);
        if (MessageBoxW(NULL, text, title, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
            return 1;
    }
    FmCloseRunningApp();
    co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FmShortcutPath(shortcut, MAX_PATH))
        DeleteFileW(shortcut);
    if (SUCCEEDED(co))
        CoUninitialize();
    r = RegDeleteKeyExW(HKEY_LOCAL_MACHINE, FM_APP_UNINSTALL_KEY, KEY_WOW64_64KEY, 0);
    if (r != ERROR_SUCCESS && r != ERROR_FILE_NOT_FOUND) {
        FmMessage(quiet, IDS_UNINSTALL_FAILED, MB_ICONERROR);
        return 1;
    }
    /* Only the installed copy is deleted, never a copy run from elsewhere,
     * and only after the last message, as the deletion waits a moment for
     * this process to exit. */
    FmMessage(quiet, IDS_UNINSTALL_DONE, MB_ICONINFORMATION);
    if (GetModuleFileNameW(NULL, self, MAX_PATH) &&
        FmKnownFolder(&FmFOLDERID_ProgramFiles, FM_APP_DIR L"\\" FM_APP_EXE, installed, MAX_PATH) &&
        lstrcmpiW(self, installed) == 0)
        FmDeleteInstalledFiles(self);
    return 0;
}

int FmInstallMain(const WCHAR *verb, BOOL quiet)
{
    if (FmStrEq(verb, L"install"))
        return FmInstall(quiet);
    if (FmStrEq(verb, L"register"))
        return FmRegister(quiet);
    if (FmStrEq(verb, L"uninstall"))
        return FmUninstall(quiet);
    return 1;
}
