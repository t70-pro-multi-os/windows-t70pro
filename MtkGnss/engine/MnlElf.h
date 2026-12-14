// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MNL_ELF_H
#define MNL_ELF_H
/*
 * Loader for one AArch64 ET_DYN image built for bionic: bounds-checked
 * headers, one reservation for all PT_LOAD segments, BSS zeroing, RELA,
 * Android APS2 packed RELA, RELR and JUMP_SLOT relocation, import binding
 * through a resolver, RELRO and W^X protections, instruction cache flush.
 * Freestanding; memory comes from the MnlOs* functions in MnlPlatform.h.
 */
#include <stddef.h>
#include <stdint.h>

#define MNL_ELF_MAX_SPAN (64u << 20)
#define MNL_ELF_MISSING_TEXT 512

/* Returns the address an import binds to, or NULL when there is no shim. */
typedef const void *(*MNL_ELF_RESOLVE)(void *Context, const char *Name);

typedef struct {
    uint8_t *Base;
    size_t Span;            /* reserved bytes */
    uint64_t MinVaddr;
    const uint8_t *SymTab;
    const char *StrTab;
    uint64_t StrSize;
    uint32_t SymCount;
    uint64_t FiniArray, FiniArrayCount;   /* image addresses */
    uint64_t InitArray, InitArrayCount, Init, Fini;
    /* relocation counts, for diagnostics and tests */
    uint32_t RelaCount, PackedCount, RelrCount, JumpSlotCount, Abs64Count, ImportCount;
    uint32_t MissingImports;
    char Missing[MNL_ELF_MISSING_TEXT];   /* names of unresolved imports */
} MNL_IMAGE;

void MnlSha256(const void *Data, size_t Size, uint8_t Digest[32]);

/* Returns MNL_OK or MNL_E_IMAGE / MNL_E_MEMORY / MNL_E_EXEC / MNL_E_SYMBOL.
 * On failure nothing stays mapped, except that Image->Missing and
 * Image->MissingImports describe an MNL_E_SYMBOL failure. */
int MnlElfLoad(const void *File, size_t FileSize, MNL_ELF_RESOLVE Resolve, void *Context,
               MNL_IMAGE *Image);
/* Address of a defined dynamic symbol, or NULL. */
void *MnlElfSymbol(const MNL_IMAGE *Image, const char *Name);
void MnlElfUnload(MNL_IMAGE *Image);

#endif
