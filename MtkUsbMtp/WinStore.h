/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef T70_MTP_WIN_STORE_H
#define T70_MTP_WIN_STORE_H

#include <windows.h>
#include "FileName.h"
#include "MtpCore.h"

typedef struct WIN_MTP_STORE WIN_MTP_STORE;

typedef enum {
    WIN_MTP_STORE_OK = 0,
    WIN_MTP_STORE_INVALID,
    WIN_MTP_STORE_NOT_FOUND,
    WIN_MTP_STORE_DENIED,
    WIN_MTP_STORE_FULL,
    WIN_MTP_STORE_CANCELLED,
    WIN_MTP_STORE_IO
} WIN_MTP_STORE_RESULT;

typedef struct {
    uint32_t handle;
    uint32_t parent;
    uint64_t size;
    uint16_t format;
    bool directory;
    bool readOnly;
    uint16_t name[T70_MTP_NAME_UNITS + 1];
    uint16_t created[17];
    uint16_t modified[17];
} WIN_MTP_OBJECT;

WIN_MTP_STORE_RESULT WinMtpStoreOpen(const WCHAR *directory, bool writable, HANDLE cancel, WIN_MTP_STORE **out);
void WinMtpStoreClose(WIN_MTP_STORE *store);
WIN_MTP_STORE_RESULT WinMtpStoreScan(WIN_MTP_STORE *store);
size_t WinMtpStoreSlots(const WIN_MTP_STORE *store);
bool WinMtpStoreLookup(const WIN_MTP_STORE *store, uint32_t handle, WIN_MTP_OBJECT *object);
bool WinMtpStoreStorage(const WIN_MTP_STORE *store, uint64_t *capacity, uint64_t *available);
bool WinMtpStoreWritable(const WIN_MTP_STORE *store);

WIN_MTP_STORE_RESULT WinMtpStoreBeginRead(WIN_MTP_STORE *store, uint32_t handle, uint64_t *size);
bool WinMtpStoreRead(WIN_MTP_STORE *store, void *buffer, size_t length, uint64_t offset);
void WinMtpStoreEndRead(WIN_MTP_STORE *store);

WIN_MTP_STORE_RESULT WinMtpStoreBeginUpload(WIN_MTP_STORE *store, const WIN_MTP_OBJECT *object,
                                             uint32_t *handle);
WIN_MTP_STORE_RESULT WinMtpStoreWrite(WIN_MTP_STORE *store, const void *buffer, size_t length, uint64_t offset);
WIN_MTP_STORE_RESULT WinMtpStoreCommit(WIN_MTP_STORE *store);
void WinMtpStoreAbort(WIN_MTP_STORE *store);
WIN_MTP_STORE_RESULT WinMtpStoreDelete(WIN_MTP_STORE *store, uint32_t handle);
void WinMtpStoreCallbacks(WIN_MTP_STORE *store, MTK_MTP_STORE *callbacks);

#endif
