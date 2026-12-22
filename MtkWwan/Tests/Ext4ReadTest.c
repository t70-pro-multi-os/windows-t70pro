/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Ext4ReadTest IMAGE FOLDER|- TARGET: copies the tree as the driver does.
 * test-ext4.py makes the images with e2fsprogs and compares the result. */
#include "../Ext4Read.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static int ReadImage(void *C, uint64_t Offset, void *Data, uint32_t Bytes)
{
    return fseek(C, (long)Offset, SEEK_SET) || fread(Data, 1, Bytes, C) != Bytes;
}
static int Go(void *C) { (void)C; return 0; }
static const char *Name(const uint16_t *Path)
{
    static char Text[MDM_FS_PATH_CHARS];
    unsigned At = 0;
    for (; Path[At]; ++At)
        Text[At] = Path[At] == '\\' ? '/' : (char)Path[At];
    Text[At] = 0;
    return Text;
}
static int32_t Open(void *C, const uint16_t *Path, uint32_t Flags, void **File)
{
    (void)C;
    if (Flags != MTK_FS_OPEN_CREATE_ALWAYS)
        abort();
    *File = fopen(Name(Path), "wb");
    return *File ? 0 : -18;
}
static int32_t Write(void *C, void *F, uint64_t At, const void *Data, uint32_t Bytes, uint32_t *Done)
{
    (void)C;
    if ((uint64_t)ftell(F) != At)
        abort();
    *Done = (uint32_t)fwrite(Data, 1, Bytes, F);
    return 0;
}
static int32_t Flush(void *C, void *F) { (void)C; return fflush(F); }
static void Close(void *C, void *F) { (void)C; fclose(F); }
static int32_t Stat(void *C, const uint16_t *Path, MDM_FS_STAT *Out)
{
    struct stat St;
    (void)C; (void)Out;
    return stat(Name(Path), &St) ? -9 : 0;
}
static int32_t MakeDir(void *C, const uint16_t *Path) { (void)C; return mkdir(Name(Path), 0770) ? -18 : 0; }

int main(int Count, char **Args)
{
    static const MDM_FS_BACKEND Io = {.Open = Open, .Write = Write, .Flush = Flush, .Close = Close, .Stat = Stat,
                                      .MakeDir = MakeDir};
    MTK_EXT4 *Fs = calloc(1, sizeof(*Fs));
    uint16_t Target[MDM_FS_PATH_CHARS] = {0};
    uint32_t Files = 0;
    if (!Fs || Count != 4 || !(Fs->Context = fopen(Args[1], "rb")))
        return 100;
    for (unsigned At = 0; Args[3][At]; ++At)
        Target[At] = (uint8_t)Args[3][At];
    Fs->Read = ReadImage;
    Fs->Stopping = Go;
    MTK_EXT4_STATUS Status = MtkExt4Open(Fs);
    const uint32_t Journal = Fs->RemapCount;
    if (!Status)
        Status = MtkExt4Copy(Fs, strcmp(Args[2], "-") ? Args[2] : NULL, &Io, NULL, Target, &Files);
    printf("%u %u\n", (unsigned)Files, (unsigned)Journal);
    fclose(Fs->Context);
    free(Fs);
    return (int)Status;
}
