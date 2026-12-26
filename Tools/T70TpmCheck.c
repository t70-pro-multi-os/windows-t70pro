// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build from an ARM64 Native Tools prompt in the output directory:
// cl /W4 /O2 /MT path\to\T70TpmCheck.c cfgmgr32.lib advapi32.lib tbs.lib
// Query only the T70 TPM, its NV helper's counters and the public manufacturer ID.
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>
#include <tbs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static FILE *report;

// Keep collecting after a failed check. A TBS reply by itself cannot prove
// that the SD helper started or that the firmware exposes the expected TPM.
enum {
    CHECK_TBS = 1, CHECK_REPORT = 2, CHECK_TPM2 = 4, CHECK_PRMT = 8,
    CHECK_TPM_DEVICE = 16, CHECK_NV_DEVICE = 32, CHECK_NV_SAVE = 64
};

static void resources(DEVINST device, ULONG kind, const char *name)
{
    LOG_CONF config;
    CONFIGRET err = CM_Get_First_Log_Conf(&config, device, kind);
    if (err != CR_SUCCESS) {
        fprintf(report, "%s resources CR=0x%lx\n", name, err);
        return;
    }
    RES_DES current = (RES_DES)config, next;
    RESOURCEID type;
    while ((err = CM_Get_Next_Res_Des(&next, current, ResType_All, &type, 0)) == CR_SUCCESS) {
        if (current != (RES_DES)config)
            CM_Free_Res_Des_Handle(current);
        current = next;
        if (type == ResType_Mem) {
            MEM_RESOURCE memory = {0};
            err = CM_Get_Res_Des_Data(current, &memory, sizeof(memory), 0);
            if (err == CR_SUCCESS)
                fprintf(report, "%s memory 0x%llx..0x%llx\n", name,
                        memory.MEM_Header.MD_Alloc_Base, memory.MEM_Header.MD_Alloc_End);
            else
                fprintf(report, "%s memory CR=0x%lx\n", name, err);
        }
    }
    if (err != CR_NO_MORE_RES_DES)
        fprintf(report, "%s resource lookup CR=0x%lx\n", name, err);
    if (current != (RES_DES)config)
        CM_Free_Res_Des_Handle(current);
    CM_Free_Log_Conf_Handle(config);
}

static BOOL nvCounters(DEVINST device)
{
    static const char *const names[] = {
        "Result", "Status", "RamSequence", "FileSequence", "WrittenFile",
        "Saves", "Refusals", "Errors", "Time"
    };
    HKEY key;
    CONFIGRET err = CM_Open_DevNode_Key(device, KEY_QUERY_VALUE, 0,
        RegDisposition_OpenExisting, &key, CM_REGISTRY_HARDWARE);
    if (err != CR_SUCCESS) {
        fprintf(report, "NV metadata CR=0x%lx\n", err);
        return FALSE;
    }
    BOOL current = FALSE, ok = FALSE;
    for (size_t i = 0; i < ARRAYSIZE(names); ++i) {
        ULONGLONG value = 0;
        DWORD length = sizeof(value);
        LSTATUS status = RegGetValueA(key, NULL, names[i], RRF_RT_REG_DWORD | RRF_RT_REG_QWORD,
                                      NULL, &value, &length);
        if (status == ERROR_SUCCESS) {
            fprintf(report, "%s=%llu (0x%llx)\n", names[i], value, value);
            if (i == 0) current = value == 1 || value == 2;
            if (i == 1) ok = value == 0;
        } else if (i < 2) {
            fprintf(report, "NV %s unavailable win32=%ld\n", names[i], status);
        }
    }
    RegCloseKey(key);
    return current && ok;
}

static int deviceInfo(WCHAR *id, BOOL helper)
{
    fprintf(report, "\n[%ls]\n", id);
    DEVINST device;
    int failure = helper ? CHECK_NV_DEVICE : CHECK_TPM_DEVICE;
    CONFIGRET err = CM_Locate_DevNodeW(&device, id, CM_LOCATE_DEVNODE_NORMAL);
    if (err != CR_SUCCESS) {
        fprintf(report, "Locate CR=0x%lx\n", err);
        return failure;
    }
    ULONG flags, problem;
    err = CM_Get_DevNode_Status(&flags, &problem, device, 0);
    if (err == CR_SUCCESS && !problem && (flags & DN_STARTED))
        failure = 0;
    if (err == CR_SUCCESS)
        fprintf(report, "ProblemCode=%lu flags=0x%08lx\n", problem, flags);
    else
        fprintf(report, "Device status CR=0x%lx\n", err);

    DEVPROPTYPE type;
    ULONG status, size = sizeof(status);
    err = CM_Get_DevNode_PropertyW(device, &DEVPKEY_Device_ProblemStatus, &type,
                                  (PBYTE)&status, &size, 0);
    if (err == CR_SUCCESS && type == DEVPROP_TYPE_NTSTATUS && size == sizeof(status))
        fprintf(report, "ProblemStatus=0x%08lx\n", status);
    else
        fprintf(report, "ProblemStatus unavailable CR=0x%lx\n", err);
    WCHAR service[128] = {0};
    size = sizeof(service) - sizeof(WCHAR);
    if (CM_Get_DevNode_PropertyW(device, &DEVPKEY_Device_Service, &type,
                                (PBYTE)service, &size, 0) == CR_SUCCESS && type == DEVPROP_TYPE_STRING)
        fprintf(report, "Service=%ls\n", service);
    resources(device, BOOT_LOG_CONF, "boot");
    resources(device, ALLOC_LOG_CONF, "allocated");
    if (helper && !nvCounters(device))
        failure |= CHECK_NV_SAVE;
    return failure;
}

static int devices(void)
{
    static const WCHAR tpm[] = L"ACPI\\MSFT0101\\";
    static const WCHAR nv[] = L"ACPI\\HANA67C0\\";
    ULONG flags = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT;
    ULONG count;
    int failure = CHECK_TPM_DEVICE | CHECK_NV_DEVICE;
    CONFIGRET err = CM_Get_Device_ID_List_SizeW(&count, L"ACPI", flags);
    if (err != CR_SUCCESS || count < 2) {
        fprintf(report, "ACPI device count unavailable CR=0x%lx\n", err);
        return failure;
    }
    WCHAR *ids = calloc(count, sizeof(*ids));
    if (!ids) {
        fputs("ACPI list allocation failed\n", report);
        return failure;
    }
    err = CM_Get_Device_ID_ListW(L"ACPI", ids, count, flags);
    if (err == CR_SUCCESS) {
        unsigned tpmCount = 0, nvCount = 0;
        failure = 0;
        for (WCHAR *id = ids; *id; id += wcslen(id) + 1) {
            if (!_wcsnicmp(id, tpm, ARRAYSIZE(tpm) - 1)) {
                failure |= deviceInfo(id, FALSE);
                ++tpmCount;
            } else if (!_wcsnicmp(id, nv, ARRAYSIZE(nv) - 1)) {
                failure |= deviceInfo(id, TRUE);
                ++nvCount;
            }
        }
        fprintf(report, "Present: MSFT0101=%u HANA67C0=%u\n", tpmCount, nvCount);
        if (tpmCount != 1) failure |= CHECK_TPM_DEVICE;
        if (nvCount != 1) failure |= CHECK_NV_DEVICE;
    } else {
        fprintf(report, "ACPI device list failed CR=0x%lx\n", err);
    }
    free(ids);
    return failure;
}

// ACPI fields in PRMT are packed. Use copies for unaligned values.
static DWORD le32(const BYTE *p)
{
    DWORD value;
    memcpy(&value, p, sizeof(value));
    return value;
}

static WORD le16(const BYTE *p)
{
    WORD value;
    memcpy(&value, p, sizeof(value));
    return value;
}

// Matching definitions in PrmPkg/PrmLoaderDxe/PrmAcpiTable.h and EmuTpm/Layout.h.
static BOOL prmHandlers(const BYTE *table, DWORD size)
{
    static const GUID start = {0x1503a67c,0x19a3,0x4a57,{0xb3,0xc3,0xc5,0xda,0xa3,0xce,0x10,0x71}};
    static const GUID sync = {0x9488426a,0xddd2,0x4799,{0xa5,0x13,0xbf,0x7c,0xb1,0xf9,0x86,0x52}};
    if (size < 60)
        return FALSE;
    DWORD offset = le32(table + 52), modules = le32(table + 56);
    if (offset < 60 || offset > size)
        return FALSE;
    unsigned starts = 0, syncs = 0;
    for (DWORD i = 0; i < modules; ++i) {
        if (size - offset < 38)
            return FALSE;
        const BYTE *module = table + offset;
        DWORD length = le16(module + 2), handler = le32(module + 26);
        unsigned count = le16(module + 24);
        if (length < 38 || length > size - offset || handler < 38 || handler > length)
            return FALSE;
        for (unsigned j = 0; j < count; ++j) {
            if (length - handler < 44)
                return FALSE;
            const BYTE *entry = module + handler;
            DWORD bytes = le16(entry + 2);
            if (bytes < 44 || bytes > length - handler)
                return FALSE;
            if (memcmp(entry + 4, &start, sizeof(start)) == 0)
                ++starts;
            if (memcmp(entry + 4, &sync, sizeof(sync)) == 0)
                ++syncs;
            handler += bytes;
        }
        offset += length;
    }
    fprintf(report, "PRMT modules=%lu START=%u SYNC=%u\n", modules, starts, syncs);
    return starts == 1 && syncs == 1;
}

static BOOL firmware(const char *name)
{
    static BYTE table[65536];
    DWORD length = GetSystemFirmwareTable('ACPI', le32((const BYTE *)name), table, sizeof(table));
    if (!length) {
        fprintf(report, "%s unavailable win32=%lu\n", name, GetLastError());
        return FALSE;
    }
    if (length < 36 || length > sizeof(table) || memcmp(table, name, 4) || le32(table + 4) != length) {
        fprintf(report, "%s unexpected header or length (%lu)\n", name, length);
        return FALSE;
    }
    BYTE checksum = 0;
    for (DWORD i = 0; i < length; ++i)
        checksum += table[i];
    fprintf(report, "%s revision=%u bytes=%lu checksum=%u\n", name, table[8], length, checksum);
    if (checksum)
        return FALSE;
    if (strcmp(name, "PRMT") == 0) {
        return prmHandlers(table, length);
    } else if (length >= 52) {
        fprintf(report, "StartMethod=%lu T70ControlAreaMatch=%d\n", le32(table + 48),
                le32(table + 40) == 0x43f5f000 && le32(table + 44) == 0);
        return le32(table + 48) == 2 && le32(table + 40) == 0x43f5f000 && le32(table + 44) == 0;
    }
    return FALSE;
}

static DWORD be32(const BYTE *p)
{
    return _byteswap_ulong(le32(p));
}

static int readManufacturer(void)
{
    // TPM2_GetCapability(TPM_CAP_TPM_PROPERTIES, TPM_PT_MANUFACTURER, 1)
    static const BYTE request[] = {
        0x80,1, 0,0,0,22, 0,0,1,0x7a, 0,0,0,6, 0,0,1,5, 0,0,0,1
    };
    BYTE reply[1024];
    UINT32 size = sizeof(reply);
    TPM_DEVICE_INFO info = {0};
    TBS_CONTEXT_PARAMS2 params = {0};
    TBS_HCONTEXT context = NULL;
    fprintf(report, "\n[TBS]\n");
    fflush(report);
    TBS_RESULT rc = Tbsi_GetDeviceInfo(sizeof(info), &info);
    fprintf(report, "GetDeviceInfo=0x%08x\n", rc);
    if (rc == TBS_SUCCESS)
        fprintf(report, "Version=%u Interface=%u\n", info.tpmVersion, info.tpmInterfaceType);
    params.version = TBS_CONTEXT_VERSION_TWO;
    params.includeTpm20 = 1;
    rc = Tbsi_Context_Create((PCTBS_CONTEXT_PARAMS)&params, &context);
    fprintf(report, "ContextCreate=0x%08x\n", rc);
    if (rc != TBS_SUCCESS)
        return 1;
    fflush(report);
    rc = Tbsip_Submit_Command(context, TBS_COMMAND_LOCALITY_ZERO, TBS_COMMAND_PRIORITY_NORMAL,
                             request, sizeof(request), reply, &size);
    Tbsip_Context_Close(context);
    fprintf(report, "GetCapability=0x%08x bytes=%u\n", rc, size);
    if (rc != TBS_SUCCESS || size < 10 || size > sizeof(reply))
        return 1;
    fprintf(report, "TPM_RC=0x%08lx\n", be32(reply + 6));
    if (be32(reply + 6) != 0 || size != 27 || reply[0] != 0x80 || reply[1] != 1 ||
        be32(reply + 2) != size || be32(reply + 11) != 6 ||
        be32(reply + 15) != 1 || be32(reply + 19) != 0x105)
        return 1;
    fprintf(report, "Manufacturer=0x%08lx\n", be32(reply + 23));
    return info.tpmVersion == 2 && be32(reply + 23) == 0x454d5520 ? 0 : CHECK_TBS;
}

int wmain(void)
{
    WCHAR path[MAX_PATH];
    DWORD length = GetModuleFileNameW(NULL, path, ARRAYSIZE(path));
    WCHAR *file = length && length < ARRAYSIZE(path) ? wcsrchr(path, L'\\') : NULL;
    if (!file || wcscpy_s(file + 1, ARRAYSIZE(path) - (file + 1 - path), L"T70TpmCheck.txt") ||
        _wfopen_s(&report, path, L"w") != 0) {
        fputs("Cannot create T70TpmCheck.txt beside the executable.\n", stderr);
        return CHECK_REPORT;
    }
    int result = 0;
    if (!firmware("TPM2")) result |= CHECK_TPM2;
    if (!firmware("PRMT")) result |= CHECK_PRMT;
    result |= devices();
    result |= readManufacturer();
    fprintf(report, "T70CheckMask=%d\n", result);
    int writeFailed = ferror(report);
    if (fclose(report) != 0 || writeFailed)
        return CHECK_REPORT;
    wprintf(L"Saved %ls\n", path);
    return result;
}
