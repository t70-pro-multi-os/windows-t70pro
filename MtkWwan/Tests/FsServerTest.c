/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The file server over a Linux directory, which is what stock serves. */
#define _DEFAULT_SOURCE
#include "../FsServer.h"
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

static char Root[] = "/tmp/mdm-fs-XXXXXX";

static int32_t Err(void) { return errno == ENOENT ? -9 : errno == EACCES ? -16 : errno == EMFILE ? -5 : -18; }
static char *Name(const uint16_t *Path)
{
    static char Text[2][600];
    static unsigned Turn;
    char *Out = Text[Turn ^= 1];
    int At = snprintf(Out, 600, "%s/", Root);
    for (; *Path; ++Path)
        Out[At++] = *Path == '\\' ? '/' : (char)*Path;
    Out[At] = 0;
    return Out;
}
typedef struct { int Fd; DIR *Dir; char Path[600]; } NODE;
static int32_t Open(void *C, const uint16_t *Path, uint32_t Flags, void **File)
{
    (void)C;
    int Mode = Flags & MTK_FS_OPEN_CREATE_ALWAYS ? O_RDWR | O_CREAT | O_TRUNC :
               Flags & MTK_FS_OPEN_CREATE ? O_RDWR | O_CREAT : Flags & MTK_FS_OPEN_READ_ONLY ? O_RDONLY : O_RDWR;
    int Fd = open(Name(Path), Mode, 0660);
    if (Fd < 0) return Err();
    NODE *N = calloc(1, sizeof(*N));
    N->Fd = Fd;
    *File = N;
    return 0;
}
static int32_t OpenDir(void *C, const uint16_t *Path, void **Out)
{
    (void)C;
    NODE *N = calloc(1, sizeof(*N));
    strcpy(N->Path, Name(Path));
    N->Dir = opendir(N->Path);
    if (!N->Dir) { int32_t E = Err(); free(N); return E; }
    *Out = N;
    return 0;
}
static void Fill(MDM_FS_STAT *Out, const struct stat *St)
{
    *Out = (MDM_FS_STAT){(S_ISDIR(St->st_mode) ? MTK_FS_ATTR_DIR : 0) |
        ((St->st_mode & 0444) && !(St->st_mode & 0333) ? MTK_FS_ATTR_READ_ONLY : 0),
        (uint64_t)St->st_size, St->st_mtime, St->st_atime, St->st_ctime};
}
static int32_t Next(void *C, void *D, MDM_FS_ENTRY *Entry)
{
    (void)C;
    NODE *N = D;
    struct dirent *E = readdir(N->Dir);
    if (!E) return -6;
    char Full[900];
    struct stat St;
    snprintf(Full, sizeof(Full), "%s/%s", N->Path, E->d_name);
    assert(!stat(Full, &St));
    Fill(&Entry->Stat, &St);
    Entry->Length = (uint32_t)strlen(E->d_name);
    for (uint32_t I = 0; I <= Entry->Length; ++I) Entry->Name[I] = (uint8_t)E->d_name[I];
    return 0;
}
static int32_t Read(void *C, void *F, uint64_t At, void *Data, uint32_t Bytes, uint32_t *Done)
{
    (void)C;
    ssize_t N = pread(((NODE *)F)->Fd, Data, Bytes, (off_t)At);
    *Done = N < 0 ? 0 : (uint32_t)N;
    return N < 0 ? Err() : 0;
}
static int32_t Write(void *C, void *F, uint64_t At, const void *Data, uint32_t Bytes, uint32_t *Done)
{
    (void)C;
    ssize_t N = pwrite(((NODE *)F)->Fd, Data, Bytes, (off_t)At);
    *Done = N < 0 ? 0 : (uint32_t)N;
    return N < 0 ? Err() : 0;
}
static int32_t Size(void *C, void *F, uint64_t *Bytes)
{
    (void)C;
    struct stat St;
    if (fstat(((NODE *)F)->Fd, &St)) return Err();
    *Bytes = (uint64_t)St.st_size;
    return 0;
}
static unsigned Flushes;
static int32_t FlushResult;
static int32_t Flush(void *C, void *F) { (void)C; (void)F; ++Flushes; return FlushResult; }
static void Close(void *C, void *F)
{
    (void)C;
    NODE *N = F;
    if (N->Dir) closedir(N->Dir); else close(N->Fd);
    free(N);
}
static int32_t Stat(void *C, const uint16_t *Path, MDM_FS_STAT *Out)
{
    (void)C;
    struct stat St;
    if (stat(Name(Path), &St)) return Err();
    Fill(Out, &St);
    return 0;
}
static int32_t MakeDir(void *C, const uint16_t *Path) { (void)C; return mkdir(Name(Path), 0770) ? Err() : 0; }
static int32_t Remove(void *C, const uint16_t *Path, bool Dir)
{
    (void)C;
    return (Dir ? rmdir(Name(Path)) : unlink(Name(Path))) ? Err() : 0;
}
static int32_t Rename(void *C, const uint16_t *A, const uint16_t *B)
{
    (void)C;
    return rename(Name(A), Name(B)) ? Err() : 0;
}
static int32_t Volume(void *C, uint32_t *Block, uint64_t *Blocks) { (void)C; *Block = 4096; *Blocks = 16384; return 0; }
static int32_t Offset(void *C) { (void)C; return 9 * 3600; }

static const MDM_FS_BACKEND Io = {Open, OpenDir, Next, Read, Write, Size, Flush, Close, Stat, MakeDir, Remove,
                                  Rename, Volume, Offset};
static MDM_FS_SERVER S;
static uint8_t In[6][256], Out[MTK_FS_ARGS_LIMIT];
static MDM_FS_ARG Args[6], Got[6];
static uint32_t Count, GotCount;

static void P(const char *Path)
{
    uint32_t I = 0;
    do { In[Count][I * 2] = (uint8_t)Path[I]; In[Count][I * 2 + 1] = 0; } while (Path[I++]);
    Args[Count] = (MDM_FS_ARG){In[Count], I * 2};
    ++Count;
}
static void B(const void *Data, uint32_t Bytes) { memcpy(In[Count], Data, Bytes); Args[Count] = (MDM_FS_ARG){In[Count], Bytes}; ++Count; }
static void W(uint32_t Value) { uint8_t Raw[4]; MdmFsPut32(Raw, Value); B(Raw, 4); }
static int32_t Run(uint32_t Op)
{
    MDM_FS_RESULT R = {Out, 4, MTK_FS_ARGS_LIMIT, 0};
    memset(Out, 0xa5, sizeof(Out));
    MdmFsServe(&S, Op, Args, Count, &R);
    Count = 0;
    uint32_t At = 4;
    for (GotCount = 0; At < R.Bytes; ++GotCount) {
        Got[GotCount] = (MDM_FS_ARG){Out + At + 4, MdmFsGet32(Out + At)};
        At += 4 + ((Got[GotCount].Bytes + 3) & ~3U);
    }
    assert(At == R.Bytes && GotCount == R.Count);
    return GotCount ? (int32_t)MdmFsGet32(Got[0].Data) : 0;
}
#define CALL(Op, ...) (__VA_ARGS__, Run(Op))
static uint32_t G(uint32_t I) { return MdmFsGet32(Got[I].Data); }

static void Compound(void)
{
    uint8_t Blob[44] = {0};
    MdmFsPut32(Blob, 1 | 4 | 0x20 | 0x10);
    MdmFsPut32(Blob + 12, MTK_FS_OPEN_CREATE_ALWAYS);
    MdmFsPut32(Blob + 28, 5);
    MdmFsPut32(Blob + 32, UINT32_MAX);
    P("Z:\\A\\LID"); B(Blob, 36); B("hello", 5);
    Run(MtkFsOpCmptWrite);
    assert(GotCount == 3 && Got[0].Bytes == 8 && G(0) == 0x35 && MdmFsGet32(Got[0].Data + 4) == 0 && G(1) == 1 && G(2) == 5);
    assert(Flushes == 1 && !S.Handles[0].File);
    /* A failed fsync is recorded and does not change the answer. */
    FlushResult = -16;
    P("Z:\\A\\LID"); B(Blob, 36); B("hello", 5);
    Run(MtkFsOpCmptWrite);
    FlushResult = 0;
    assert(G(0) == 0x35 && !MdmFsGet32(Got[0].Data + 4) && S.FailedOp == MtkFsOpClose && S.FailedStatus == -16);
    /* Without a handle and without OPEN: -2; open failure leaves an empty map. */
    MdmFsPut32(Blob, 0x20);
    P("Z:\\A\\LID"); B(Blob, 36); B("hello", 5);
    Run(MtkFsOpCmptWrite);
    assert(G(0) == 0 && (int32_t)MdmFsGet32(Got[0].Data + 4) == -2);

    memset(Blob, 0, sizeof(Blob));
    MdmFsPut32(Blob, 1 | 2 | 4 | 8 | 0x10);
    MdmFsPut32(Blob + 12, MTK_FS_OPEN_READ_ONLY);
    MdmFsPut32(Blob + 20, 1);
    MdmFsPut32(Blob + 32, 100);
    P("Z:\\A\\LID"); B(Blob, 40);
    Run(MtkFsOpCmptRead);
    assert(GotCount == 4 && G(0) == 0x1f && !MdmFsGet32(Got[0].Data + 4) && G(1) == 5 && G(2) == 4);
    assert(Got[3].Bytes == 4 && !memcmp(Got[3].Data, "ello", 4) && !S.Handles[0].File);
    P("Z:\\A\\MISSING"); B(Blob, 40);
    Run(MtkFsOpCmptRead);
    assert(GotCount == 4 && G(0) == 0 && (int32_t)MdmFsGet32(Got[0].Data + 4) == -9 && G(2) == 0 && Got[3].Bytes == 0);

    MdmFsPut32(Blob, 1 | 8);
    MdmFsPut32(Blob + 32, 2);
    P("Z:\\A\\LID"); B(Blob, 44);
    Run(MtkFsOpCmptReadEx);
    assert(GotCount == 5 && G(0) == 9 && G(2) == 2 && !memcmp(Got[3].Data, "he", 2) && G(4) == 1 && S.Handles[0].File);
    MdmFsPut32(Blob, 8 | 0x10);
    MdmFsPut32(Blob + 40, 1);
    P("Z:\\A\\LID"); B(Blob, 44);
    Run(MtkFsOpCmptReadEx);
    assert(G(0) == 0x18 && !memcmp(Got[3].Data, "ll", 2) && !S.Handles[0].File);
}

int main(void)
{
    assert(mkdtemp(Root));
    char Path[64];
    for (const char *D = "OQSUVXYZ"; *D; ++D) { snprintf(Path, sizeof(Path), "%s/MD-%c", Root, *D); assert(!mkdir(Path, 0700)); }
    S.Io = &Io;

    assert(CALL(MtkFsOpOpen, P("Z:\\NVRAM\\A"), W(MTK_FS_OPEN_READ_ONLY)) == -9);
    assert(CALL(MtkFsOpOpen, P("P:\\A"), W(0)) == -19 && CALL(MtkFsOpOpen, P("R:\\A"), W(0)) == -9);
    assert(CALL(MtkFsOpOpen, P("Z:\\A\\..\\B"), W(0)) == -16 && CALL(MtkFsOpOpen, P("Z:A"), W(MTK_FS_OPEN_CREATE)) == -9);
    assert(CALL(MtkFsOpCreateDir, P("Z:\\A")) == 0 && CALL(MtkFsOpCreateDir, P("Z:\\A")) == -18);
    assert(CALL(MtkFsOpOpen, P("Z:\\A"), W(0)) == -18);
    assert(CALL(MtkFsOpGetAttributes, P("Z:\\A")) == 0x10 && GotCount == 1);
    /* CREATE overrides the read-only flag. */
    assert(CALL(MtkFsOpOpen, P("Z:/A/F1"), W(MTK_FS_OPEN_CREATE | MTK_FS_OPEN_READ_ONLY)) == 1);
    assert(CALL(MtkFsOpWrite, W(1), B("0123456789", 10), W(10)) == 0 && GotCount == 2 && G(1) == 10);
    assert(CALL(MtkFsOpSeek, W(1), W((uint32_t)-4), W(2)) == 6 && CALL(MtkFsOpSeek, W(1), W((uint32_t)-40), W(1)) == -18);
    assert(CALL(MtkFsOpSeek, W(1), W(0), W(3)) == -2);
    assert(CALL(MtkFsOpRead, W(1), W(100)) == 0 && GotCount == 3 && G(1) == 4 && !memcmp(Got[2].Data, "6789", 4));
    assert(CALL(MtkFsOpRead, W(1), W(100)) == 0 && G(1) == 0 && Got[2].Bytes == 0);
    assert(CALL(MtkFsOpGetFileSize, W(1)) == 0 && G(1) == 10);
    assert(CALL(MtkFsOpWrite, W(1), B("x", 1), W(0)) == -18 && G(1) == 0);
    assert(CALL(MtkFsOpClose, W(1)) == 0 && Flushes == 1 && CALL(MtkFsOpClose, W(1)) == -10);
    assert(CALL(MtkFsOpRead, W(1), W(4)) == -10 && GotCount == 3 && CALL(MtkFsOpGetFileSize, W(200)) == -10 && GotCount == 2);
    Flushes = 0;
    Compound();

    assert(CALL(MtkFsOpOpenHint, P("Z:\\A\\F2"), W(MTK_FS_OPEN_CREATE_ALWAYS), B("hinthint", 8)) == 1 &&
           GotCount == 2 && Got[1].Bytes == 8 && !memcmp(Got[1].Data, "hinthint", 8));
    assert(Run(MtkFsOpCloseAll) == 0 && !S.Handles[0].File);
    /* Attribute mask 0x10 excludes folders; the short name buffer cuts the name. */
    assert(CALL(MtkFsOpCreateDir, P("Z:\\A\\FDIR")) == 0);
    assert(CALL(MtkFsOpFindFirst, P("Z:\\A\\F?"), B("\0", 1), B("\x10", 1), W(64)) == 1 && GotCount == 3);
    assert(Got[1].Bytes == 0x34 && Got[1].Data[0x0c] == 1 && Got[2].Bytes == 6 && Got[2].Data[0] == 'F');
    assert(CALL(MtkFsOpFindNext, W(1), W(2)) == 0 && Got[1].Data[0x0c] == 0 && Got[2].Bytes == 4);
    assert(CALL(MtkFsOpFindNext, W(1), W(2)) == -6 && GotCount == 3 && Got[2].Bytes == 0 && S.Handles[0].File);
    assert(CALL(MtkFsOpRead, W(1), W(4)) == -10 && CALL(MtkFsOpFindClose, W(1)) == 0);
    assert(CALL(MtkFsOpFindFirst, P("Z:\\A\\Q*"), B("\0", 1), B("\0", 1), W(64)) == -6 && !S.Handles[0].File);
    /* A freed find slot opens as a file again. */
    assert(CALL(MtkFsOpOpen, P("Z:\\A\\F1"), W(MTK_FS_OPEN_READ_ONLY)) == 1);
    assert(CALL(MtkFsOpRead, W(1), W(1)) == 0 && CALL(MtkFsOpWrite, W(1), B("x", 1), W(1)) == -18);
    assert(CALL(MtkFsOpClose, W(1)) == 0);

    assert(CALL(MtkFsOpCount, P("Z:\\A"), W(0x4)) == 3 && CALL(MtkFsOpCount, P("Z:\\A"), W(0x1c)) == 4);
    assert(CALL(MtkFsOpGetFolderSize, P("Z:\\A"), W(2)) == 2 && CALL(MtkFsOpGetFolderSize, P("Z:\\A"), W(0)) == 8192);
    assert(CALL(MtkFsOpGetFolderSize, P("Z:\\A\\F1"), W(0)) == -2);
    assert(CALL(MtkFsOpRename, P("Z:\\A\\F1"), P("Y:\\F1")) == 0 && CALL(MtkFsOpRename, P("Z:\\A\\F1"), P("Y:\\F1")) == -9);
    assert(CALL(MtkFsOpMove, P("Y:\\F1"), P("Z:\\A\\F3"), W(1)) == 0 && CALL(MtkFsOpMove, P("Y:\\F1"), P("Y:\\F1"), W(1)) == -2);
    assert(CALL(MtkFsOpOpen, P("Z:\\A\\F3"), W(MTK_FS_OPEN_READ_ONLY)) == 1 && CALL(MtkFsOpRead, W(1), W(64)) == 0 && G(1) == 10);
    assert(Run(MtkFsOpCloseAll) == 0);
    assert(CALL(MtkFsOpGetFileDetail, P("Z:\\A\\F3")) == 0 && GotCount == 2 && Got[1].Bytes == 0x18);
    assert(CALL(MtkFsOpDelete, P("Z:\\A\\F3")) == 0 && CALL(MtkFsOpDelete, P("Z:\\A")) == -18);
    assert(CALL(MtkFsOpRemoveDir, P("Z:\\A")) == -18);
    assert(CALL(MtkFsOpXDelete, P("Z:\\A"), W(0)) == -2 && CALL(MtkFsOpXDelete, P("Z:\\A"), W(0x1c)) == 4);
    assert(CALL(MtkFsOpGetAttributes, P("Z:\\A")) == -9);

    assert(Run(MtkFsOpGetDiskInfo) == 0 && Got[1].Bytes == 0x54 && MdmFsGet32(Got[1].Data + 48) == 512 &&
           MdmFsGet32(Got[1].Data + 52) == 8 && MdmFsGet32(Got[1].Data + 56) == 16384);
    assert(CALL(MtkFsOpGetDrive, W(4), W(1), W(1)) == 'Z' && CALL(MtkFsOpGetDrive, W(8), W(1), W(1)) == -2 &&
           CALL(MtkFsOpGetDrive, W(4), W(0), W(0)) == -2 && CALL(MtkFsOpGetDrive, W(4), W(1), W(3)) == -2);
    assert(CALL(MtkFsOpGetDrive, W(4), W(2), W(4)) == 'Z' && CALL(MtkFsOpGetDrive, W(4), W(2), W(6)) == -2);
    assert(CALL(MtkFsOpGetClusterSize, W('Z')) == 4096 && CALL(MtkFsOpGetClusterSize, W('P')) == -4);
    /* /vendor/firmware is there, /vendor/etc/md is not. */
    assert(CALL(MtkFsOpGetClusterSize, W('W')) == 4096 && CALL(MtkFsOpGetClusterSize, W('R')) == -18);
    assert(Run(MtkFsOpUnlockAll) == 1 && Run(MtkFsOpLockFat) == 0 && Run(MtkFsOpBinRegionAccess) == -2);
    assert(CALL(MtkFsOpOtpRead, W(0), W(0), W(16)) == -12 && GotCount == 2 && Got[1].Bytes == 16);
    assert(Run(MtkFsOpShutdown) == 0 && GotCount == 0);
    assert(Run(0x1027) == -2 && GotCount == 1 && CALL(MtkFsOpOpen, P("Z:\\A")) == -2);
    /* The 129th open fails. */
    for (int I = 1; I <= 128; ++I) assert(CALL(MtkFsOpOpen, P("Y:\\F1"), W(MTK_FS_OPEN_READ_ONLY)) == I);
    assert(CALL(MtkFsOpOpen, P("Y:\\F1"), W(MTK_FS_OPEN_READ_ONLY)) == -5);
    assert(CALL(MtkFsOpDelete, P("Y:\\F1")) == 0);
    MdmFsCloseAll(&S);
    assert(S.Failures && S.FailedOp == MtkFsOpOpen && S.FailedStatus == -5 && S.LastOp == MtkFsOpDelete);
    /* The NVRAM copy starts from an empty folder, whatever an interrupted one left. */
    static const uint16_t Drive[] = {'M', 'D', '-', 'Y', 0};
    assert(CALL(MtkFsOpCreateDir, P("Y:\\B")) == 0 && CALL(MtkFsOpCreateDir, P("Y:\\B\\C")) == 0);
    assert(CALL(MtkFsOpOpen, P("Y:\\B\\C\\F"), W(MTK_FS_OPEN_CREATE)) == 1 && Run(MtkFsOpCloseAll) == 0);
    assert(!MdmFsClear(&S, Drive) && CALL(MtkFsOpCount, P("Y:\\"), W(0x1c)) == 0);
    snprintf(Path, sizeof(Path), "%s/MD-Y", Root);
    assert(!rmdir(Path) && !MdmFsClear(&S, Drive));
    for (const char *D = "OQSUVXYZ"; *D; ++D) { snprintf(Path, sizeof(Path), "%s/MD-%c", Root, *D); assert(!rmdir(Path)); }
    assert(!rmdir(Root));
    puts("Modem FS: stock operation results and reply shapes passed");
    return 0;
}
