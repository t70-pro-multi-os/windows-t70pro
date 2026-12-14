/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Signing WinPE helper: adds WOAROOT.cer (current folder) to the local
 * machine Root store and WOATEST.cer to TrustedPublisher, so signtool and
 * Inf2Cat accept the run's test CA. Exit code 0 when both are added, 2
 * otherwise. Same calls and arguments as the 2.5 KB tool of 2026-11-22
 * whose source was lost; build with build-import-test-cert.sh. */
/* Only these Win32 declarations are needed; spelled out so the SDK headers
 * (mixed-case names) are not required on a case-sensitive build host. */
typedef void *HANDLE, *HCERTSTORE;
typedef unsigned long DWORD;
typedef int BOOL;
typedef unsigned char BYTE;
typedef unsigned short WCHAR; /* L"" is 16-bit UTF-16 on the msvc target */
#define NULL ((void *)0)
#define FALSE 0
#define GENERIC_READ 0x80000000UL
#define FILE_SHARE_READ 1UL
#define OPEN_EXISTING 3UL
#define FILE_ATTRIBUTE_NORMAL 0x80UL
#define INVALID_HANDLE_VALUE ((HANDLE)(long long)-1)
#define CERT_STORE_PROV_SYSTEM_W ((const char *)10)
#define CERT_SYSTEM_STORE_LOCAL_MACHINE 0x20000UL
#define X509_ASN_ENCODING 1UL
#define CERT_STORE_ADD_ALWAYS 4UL
__declspec(dllimport) HANDLE CreateFileW(const WCHAR *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
__declspec(dllimport) BOOL ReadFile(HANDLE, void *, DWORD, DWORD *, void *);
__declspec(dllimport) BOOL CloseHandle(HANDLE);
__declspec(dllimport) __attribute__((noreturn)) void ExitProcess(unsigned);
__declspec(dllimport) HCERTSTORE CertOpenStore(const char *, DWORD, void *, DWORD, const void *);
__declspec(dllimport) BOOL CertAddEncodedCertificateToStore(HCERTSTORE, DWORD, const BYTE *, DWORD, DWORD, void **);
__declspec(dllimport) BOOL CertCloseStore(HCERTSTORE, DWORD);

static BOOL
Import(const WCHAR *File, const WCHAR *StoreName)
{
    BYTE Buffer[2048];
    DWORD Length = 0;
    HANDLE Handle;
    HCERTSTORE Store;
    BOOL Read, Added;

    Handle = CreateFileW(File, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, NULL);
    if (Handle == INVALID_HANDLE_VALUE) {
        return FALSE;
    }
    Read = ReadFile(Handle, Buffer, sizeof(Buffer), &Length, NULL);
    CloseHandle(Handle);
    if (!Read || Length == 0 || Length >= sizeof(Buffer)) {
        return FALSE;
    }
    Store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_LOCAL_MACHINE, StoreName);
    if (Store == NULL) {
        return FALSE;
    }
    Added = CertAddEncodedCertificateToStore(Store, X509_ASN_ENCODING, Buffer, Length,
                                             CERT_STORE_ADD_ALWAYS, NULL);
    CertCloseStore(Store, 0);
    return Added;
}

void
Start(void)
{
    ExitProcess(Import(L"WOAROOT.cer", L"Root") && Import(L"WOATEST.cer", L"TrustedPublisher") ? 0 : 2);
}
