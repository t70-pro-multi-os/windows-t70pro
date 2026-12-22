/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Stock file-server semantics; see FsProtocol.h for the ccci_mdinit offsets. */
#include "FsServer.h"
#include <string.h>

static const char Drives[] = "OQSUVXYZ"; /* roots the stock system creates or mounts */
/* The stock vendor image has no directory for R and T, and no dsp_<s>.bin for W. */
static const char Unbacked[] = "RTW";

static uint32_t Word(const MDM_FS_ARG *Arg)
{
    uint8_t Bytes[4] = {0};
    memcpy(Bytes, Arg->Data, Arg->Bytes < 4 ? Arg->Bytes : 4);
    return MdmFsGet32(Bytes);
}

static bool Has(const char *Set, uint32_t Ch)
{
    return Ch && Ch < 0x80 && strchr(Set, (int)Ch) != NULL;
}

static uint32_t Length(const uint16_t *Text)
{
    uint32_t Count = 0;
    while (Text[Count])
        ++Count;
    return Count;
}

/* "Z:\a\b" to "MD-Z\a\b". FS_ConvWcsToCs keeps the low byte of each UTF-16
 * unit and stops at two successive dots. */
static int32_t PathName(const MDM_FS_ARG *Arg, uint16_t Path[MDM_FS_PATH_CHARS], bool Pattern)
{
    static const uint16_t Prefix[] = {'M', 'D', '-'};
    const uint8_t *In = Arg->Data;
    const uint32_t Units = Arg->Bytes / 2;
    if (Units < 2 || In[2] != ':')
        return MtkFsErrDrive;
    if (Has(Unbacked, In[0]))
        return MtkFsErrNotFound;
    if (!Has(Drives, In[0]))
        return MtkFsErrDrive;
    memcpy(Path, Prefix, sizeof(Prefix));
    Path[3] = In[0];
    uint32_t Out = 4, Last = 0;
    for (uint32_t Index = 2; Index < Units && In[Index * 2]; ++Index) {
        const uint16_t Ch = In[Index * 2] == '/' ? '\\' : In[Index * 2];
        if (Index == 2 && Ch != '\\')
            return MtkFsErrNotFound; /* stock appends it to the root's own name */
        if (Ch == '.' && Last == '.')
            return MtkFsErrAccess;
        if (Ch < 0x20 || (Ch != '\\' && Has(Pattern ? "\":<>|" : "\":<>|?*", Ch)))
            return MtkFsErrDevice; /* not representable on NTFS */
        Last = Ch;
        if (Ch == '\\' && Path[Out - 1] == '\\')
            continue;
        if (Out == MDM_FS_PATH_CHARS - 1)
            return MtkFsErrPathTooLong;
        Path[Out++] = Ch;
    }
    if (Path[Out - 1] == '\\')
        --Out;
    Path[Out] = 0;
    return 0;
}

static bool Match(const uint16_t *Pattern, const uint16_t *Name)
{
    const uint16_t *Star = NULL, *Retry = NULL;
    while (*Name) {
        if (*Pattern == '*') {
            Star = ++Pattern;
            Retry = Name;
        } else if (*Pattern == '?' || *Pattern == *Name) {
            ++Pattern;
            ++Name;
        } else if (Star) {
            Pattern = Star;
            Name = ++Retry;
        } else {
            return false;
        }
    }
    while (*Pattern == '*')
        ++Pattern;
    return !*Pattern;
}

static bool Dots(const MDM_FS_ENTRY *Entry)
{
    return Entry->Name[0] == '.' && (Entry->Length == 1 || (Entry->Length == 2 && Entry->Name[1] == '.'));
}

static MDM_FS_HANDLE *HandleAt(MDM_FS_SERVER *S, uint32_t Number)
{
    return Number - 1U < MTK_FS_MAX_HANDLES && S->Handles[Number - 1U].File ? &S->Handles[Number - 1U] : NULL;
}

static MDM_FS_HANDLE *FreeHandle(MDM_FS_SERVER *S)
{
    for (uint32_t Index = 0; Index < MTK_FS_MAX_HANDLES; ++Index)
        if (!S->Handles[Index].File) {
            memset(&S->Handles[Index], 0, sizeof(S->Handles[Index]));
            return &S->Handles[Index];
        }
    return NULL;
}

static void Fail(MDM_FS_SERVER *S, uint32_t Op, int32_t Status)
{
    ++S->Failures;
    S->FailedOp = Op;
    S->FailedStatus = Status;
}

/* A failed fsync is only logged (0x20b8c); the answer is that of close(). */
static void CloseHandle(MDM_FS_SERVER *S, MDM_FS_HANDLE *Handle)
{
    if (!Handle->Find && (Handle->Flags & MTK_FS_OPEN_FSYNC_ON_CLOSE)) {
        const int32_t Status = S->Io->Flush(S->Context, Handle->File);
        if (Status)
            Fail(S, MtkFsOpClose, Status);
    }
    S->Io->Close(S->Context, Handle->File);
    memset(Handle, 0, sizeof(*Handle));
}

void MdmFsCloseAll(MDM_FS_SERVER *S)
{
    for (uint32_t Index = 0; Index < MTK_FS_MAX_HANDLES; ++Index)
        if (S->Handles[Index].File)
            CloseHandle(S, &S->Handles[Index]);
}

static int32_t OpenPath(MDM_FS_SERVER *S, const MDM_FS_ARG *Name, uint32_t Flags)
{
    MDM_FS_HANDLE *Handle = FreeHandle(S);
    int32_t Status = PathName(Name, S->Path, false);
    if (Status)
        return Status;
    if (!Handle)
        return MtkFsErrTooManyFiles;
    Status = S->Io->Open(S->Context, S->Path, Flags, &Handle->File);
    if (Status) {
        Handle->File = NULL;
        return Status;
    }
    Handle->Flags = Flags;
    return 1 + (int32_t)(Handle - S->Handles);
}

static int32_t Seek(MDM_FS_SERVER *S, MDM_FS_HANDLE *Handle, int32_t Distance, uint32_t Whence)
{
    uint64_t Base = Whence == 1 ? Handle->Offset : 0;
    if (Whence > 2)
        return MtkFsErrParam;
    if (Whence == 2) {
        const int32_t Status = S->Io->Size(S->Context, Handle->File, &Base);
        if (Status)
            return Status;
    }
    if (Distance < 0 && (uint64_t)-(int64_t)Distance > Base)
        return MtkFsErrDevice;
    Handle->Offset = Base + (uint64_t)(int64_t)Distance;
    return (int32_t)Handle->Offset;
}

static int32_t ReadAt(MDM_FS_SERVER *S, MDM_FS_HANDLE *Handle, void *Data, uint32_t Bytes, uint32_t *Done)
{
    *Done = 0;
    const int32_t Status = Bytes ? S->Io->Read(S->Context, Handle->File, Handle->Offset, Data, Bytes, Done) : 0;
    Handle->Offset += *Done;
    return Status;
}

static int32_t WriteAt(MDM_FS_SERVER *S, MDM_FS_HANDLE *Handle, const MDM_FS_ARG *Data, uint32_t Bytes,
                       uint32_t *Done)
{
    *Done = 0;
    if (Bytes > Data->Bytes)
        return MtkFsErrParam;
    if (Handle->Flags & MTK_FS_OPEN_READ_ONLY && !(Handle->Flags & (MTK_FS_OPEN_CREATE | MTK_FS_OPEN_CREATE_ALWAYS)))
        return MtkFsErrDevice; /* EBADF */
    const int32_t Status = Bytes ? S->Io->Write(S->Context, Handle->File, Handle->Offset, Data->Data, Bytes, Done) : 0;
    Handle->Offset += *Done;
    return Status ? Status : *Done == Bytes && Bytes ? 0 : MtkFsErrDevice;
}

/* Reserve room for a read whose reply starts at the returned status word. */
static uint32_t ReadRoom(const MDM_FS_RESULT *Out, uint32_t Bytes, uint32_t Trailer)
{
    const uint32_t Used = Out->Bytes + 4U + Trailer;
    const uint32_t Room = Out->Capacity > Used ? (Out->Capacity - Used) & ~3U : 0;
    return Bytes < Room ? Bytes : Room;
}

static int32_t ReadFile(MDM_FS_SERVER *S, const MDM_FS_ARG *Args, MDM_FS_RESULT *Out)
{
    const uint32_t Base = Out->Bytes;
    MDM_FS_HANDLE *Handle = HandleAt(S, Word(&Args[0]));
    int32_t Status = MtkFsErrBadHandle;
    uint32_t Done = 0;
    (void)MdmFsAppendWord(Out, 0);
    (void)MdmFsAppendWord(Out, 0);
    const uint32_t Bytes = ReadRoom(Out, Word(&Args[1]), 0);
    if (Handle && !Handle->Find)
        Status = ReadAt(S, Handle, MdmFsReserve(Out, Bytes), Bytes, &Done);
    if (Status)
        Done = 0;
    MdmFsPut32(Out->Data + Base + 4, (uint32_t)Status);
    MdmFsPut32(Out->Data + Base + 12, Done);
    MdmFsCommit(Out, Done);
    return Status;
}

enum { StepOpen = 1, StepSize = 2, StepSeek = 4, StepRead = 8, StepClose = 0x10, StepWrite = 0x20 };

/* CMPT_READ (0x1d880) and CMPT_READ_EX (0x1df80). */
static int32_t CompoundRead(MDM_FS_SERVER *S, bool Extended, const MDM_FS_ARG *Args, MDM_FS_RESULT *Out)
{
    const uint8_t *P = Args[1].Data;
    const uint32_t Base = Out->Bytes, Steps = MdmFsGet32(P);
    uint8_t Head[8] = {0};
    int32_t Status = 0, Number = Extended ? (int32_t)MdmFsGet32(P + 40) : -1;
    uint32_t Map = 0, Done = 0;
    uint64_t Bytes = 0;
    (void)MdmFsAppend(Out, Head, sizeof(Head));
    (void)MdmFsAppendWord(Out, 0);
    (void)MdmFsAppendWord(Out, 0);
    uint8_t *Data = MdmFsReserve(Out, 0);
    MDM_FS_HANDLE *Handle = NULL;
    if (Steps & StepOpen) {
        Number = OpenPath(S, &Args[0], MdmFsGet32(P + 12));
        Status = Number < 0 ? Number : 0;
        Map = Status ? 0 : StepOpen;
    } else if (!Extended) {
        Status = MtkFsErrDevice;
    } else if (Number < 0) {
        Status = MtkFsErrBadHandle;
    }
    if (!Status) {
        Handle = HandleAt(S, (uint32_t)Number);
        if (!Handle || Handle->Find)
            Status = MtkFsErrBadHandle;
    }
    if (!Status && (Steps & StepSize)) {
        Status = S->Io->Size(S->Context, Handle->File, &Bytes);
        Map |= Status ? 0 : StepSize;
    }
    if (!Status && (Steps & StepSeek)) {
        const int32_t At = Seek(S, Handle, (int32_t)MdmFsGet32(P + 20), MdmFsGet32(P + 24));
        Status = At < 0 ? At : 0;
        Map |= Status ? 0 : StepSeek;
    }
    if (!Status && (Steps & StepRead)) {
        Status = ReadAt(S, Handle, Data, ReadRoom(Out, MdmFsGet32(P + 32), Extended ? 8 : 0), &Done);
        Map |= Status ? 0 : StepRead;
    }
    if (Handle && !Handle->Find && (Status || !Extended || (Steps & StepClose))) {
        CloseHandle(S, Handle);
        if (!Status && (Steps & StepClose))
            Map |= StepClose;
    }
    if (Status)
        Done = 0;
    MdmFsPut32(Out->Data + Base + 4, Map);
    MdmFsPut32(Out->Data + Base + 8, (uint32_t)Status);
    MdmFsPut32(Out->Data + Base + 16, (uint32_t)Bytes);
    MdmFsPut32(Out->Data + Base + 24, Done);
    MdmFsCommit(Out, Done);
    if (Extended)
        (void)MdmFsAppendWord(Out, Status ? UINT32_MAX : (uint32_t)Number);
    return Status;
}

/* CMPT_WRITE (0x1dc90). */
static int32_t CompoundWrite(MDM_FS_SERVER *S, const MDM_FS_ARG *Args, MDM_FS_RESULT *Out)
{
    const uint8_t *P = Args[1].Data;
    const uint32_t Steps = MdmFsGet32(P);
    int32_t Status = 0, Number = (int32_t)MdmFsGet32(P + 32);
    uint32_t Map = 0, Done = 0;
    MDM_FS_HANDLE *Handle = NULL;
    if (Number < 0) {
        Number = Steps & StepOpen ? OpenPath(S, &Args[0], MdmFsGet32(P + 12)) : MtkFsErrParam;
        Status = Number < 0 ? Number : 0;
        Map = Status ? 0 : StepOpen;
    }
    if (!Status) {
        Handle = HandleAt(S, (uint32_t)Number);
        if (!Handle || Handle->Find)
            Status = MtkFsErrBadHandle;
    }
    if (!Status && (Steps & StepSeek)) {
        const int32_t At = Seek(S, Handle, (int32_t)MdmFsGet32(P + 16), MdmFsGet32(P + 20));
        Status = At < 0 ? At : 0;
        Map |= Status ? 0 : StepSeek;
    }
    if (!Status && (Steps & StepWrite)) {
        Status = WriteAt(S, Handle, &Args[2], MdmFsGet32(P + 28), &Done);
        Map |= Status ? 0 : StepWrite;
    }
    if (Handle && !Handle->Find && (Status || (Steps & StepClose))) {
        CloseHandle(S, Handle);
        Map |= Status ? 0 : StepClose;
    }
    uint8_t Head[8];
    MdmFsPut32(Head, Map);
    MdmFsPut32(Head + 4, (uint32_t)Status);
    (void)MdmFsAppend(Out, Head, sizeof(Head));
    (void)MdmFsAppendWord(Out, (uint32_t)Number);
    (void)MdmFsAppendWord(Out, Done);
    return Status;
}

/* GETFOLDERSIZE, COUNT and XDELETE below Path, which has room for the names. */
static int32_t Tree(MDM_FS_SERVER *S, uint32_t Op, uint16_t *Path, uint32_t Flag, unsigned Depth,
                    uint32_t Cluster, uint32_t *Total)
{
    void *Directory;
    const uint32_t End = Length(Path);
    int32_t Status = S->Io->OpenDir(S->Context, Path, &Directory);
    if (Status)
        return Status;
    while (!Status && !(Status = S->Io->NextEntry(S->Context, Directory, &S->Entry))) {
        const MDM_FS_ENTRY *Entry = &S->Entry;
        if (Dots(Entry))
            continue;
        if (End + Entry->Length + 2U > MDM_FS_PATH_CHARS) {
            Status = MtkFsErrPathTooLong;
            break;
        }
        const uint64_t Bytes = Entry->Stat.Bytes;
        const bool Folder = (Entry->Stat.Attributes & MTK_FS_ATTR_DIR) != 0;
        Path[End] = '\\';
        memcpy(Path + End + 1, Entry->Name, (Entry->Length + 1U) * sizeof(*Path));
        if (Folder) {
            if (Op == MtkFsOpCount && (Flag & 8U))
                ++*Total;
            if (Op == MtkFsOpGetFolderSize || (Flag & 0x10U)) {
                Status = Depth ? Tree(S, Op, Path, Flag, Depth - 1, Cluster, Total) : MtkFsErrDevice;
            } else if (Op == MtkFsOpXDelete && (Flag & 8U)) {
                Status = S->Io->Remove(S->Context, Path, true);
                *Total += !Status;
            }
        } else if (Op == MtkFsOpGetFolderSize) {
            *Total += Bytes ? (uint32_t)(Bytes / Cluster) + 1U : 0;
        } else if (Flag & 4U) {
            if (Op == MtkFsOpXDelete)
                Status = S->Io->Remove(S->Context, Path, false);
            *Total += !Status;
        }
        Path[End] = 0;
    }
    S->Io->Close(S->Context, Directory);
    if (Status == MtkFsErrNoMoreFiles)
        Status = 0;
    if (!Status && Op == MtkFsOpXDelete && (Flag & 0x18U) == 0x18U) {
        Status = S->Io->Remove(S->Context, Path, true);
        *Total += !Status;
    }
    return Status;
}

int32_t MdmFsClear(MDM_FS_SERVER *S, const uint16_t *Path)
{
    uint32_t Count = 0;
    memcpy(S->Path, Path, (Length(Path) + 1U) * sizeof(*Path));
    const int32_t Status = Tree(S, MtkFsOpXDelete, S->Path, 0x1c, MDM_FS_DEPTH, 1, &Count);
    return Status && Status != MtkFsErrNotFound ? Status : S->Io->MakeDir(S->Context, S->Path);
}

static int32_t Folder(MDM_FS_SERVER *S, uint32_t Op, uint16_t *Path, uint32_t Flag)
{
    MDM_FS_STAT Stat;
    uint32_t Total = 0, Cluster = 1;
    uint64_t Blocks;
    if (Op == MtkFsOpXDelete && (!(Flag & 0x1cU) || (Flag & ~0x1cU)))
        return MtkFsErrParam;
    int32_t Status = S->Io->Stat(S->Context, Path, &Stat);
    if (Status || !(Stat.Attributes & MTK_FS_ATTR_DIR))
        return MtkFsErrParam;
    if (Op == MtkFsOpGetFolderSize && S->Io->Volume(S->Context, &Cluster, &Blocks))
        return MtkFsErrDevice;
    Status = Tree(S, Op, Path, Flag, MDM_FS_DEPTH, Cluster, &Total);
    if (Status)
        return Status;
    return (int32_t)(Op == MtkFsOpGetFolderSize && Flag != 2 ? Total * Cluster : Total);
}

/* MOVE copies (1) or renames nothing: KILL (2) only checks the attributes. */
static int32_t Move(MDM_FS_SERVER *S, uint32_t Flag, MDM_FS_RESULT *Out)
{
    MDM_FS_STAT From, To;
    int32_t Status;
    if (!(Flag & 3U) || (Flag & ~0x10003U) || !memcmp(S->Path, S->Target, (Length(S->Path) + 1U) * 2U))
        return MtkFsErrParam;
    const bool Exists = !S->Io->Stat(S->Context, S->Target, &To);
    if (Flag & 2U) {
        Status = S->Io->Stat(S->Context, S->Path, &From);
        if (Status)
            return Status;
        if (From.Attributes & MTK_FS_ATTR_READ_ONLY)
            return MtkFsErrReadOnly;
    }
    int32_t Result = MtkFsErrDevice;
    if ((Flag & 0x10000U) && Exists) {
        if (To.Attributes & MTK_FS_ATTR_READ_ONLY)
            return MtkFsErrReadOnly;
        Result = To.Attributes & MTK_FS_ATTR_DIR ? Folder(S, MtkFsOpXDelete, S->Target, 0x1c) :
                 S->Io->Remove(S->Context, S->Target, false);
        if (Result < 0)
            return Result;
    }
    if (!(Flag & 1U))
        return Result;
    void *Source, *Target;
    Status = S->Io->Open(S->Context, S->Path, MTK_FS_OPEN_READ_ONLY, &Source);
    if (Status)
        return Status;
    Status = S->Io->Open(S->Context, S->Target, MTK_FS_OPEN_CREATE_ALWAYS, &Target);
    if (!Status) {
        /* The reply area is free until the status word is appended. */
        uint8_t *Buffer = Out->Data + Out->Bytes;
        const uint32_t Chunk = Out->Capacity - Out->Bytes;
        uint32_t Got = 0, Put = 0;
        uint64_t Offset = 0;
        do {
            Status = S->Io->Read(S->Context, Source, Offset, Buffer, Chunk, &Got);
            if (!Status && Got)
                Status = S->Io->Write(S->Context, Target, Offset, Buffer, Got, &Put);
            if (!Status && Got && Put != Got)
                Status = MtkFsErrDevice;
            Offset += Got;
        } while (!Status && Got);
        S->Io->Close(S->Context, Target);
    }
    S->Io->Close(S->Context, Source);
    return Status;
}

/* 0x2b130: seconds not halved and the day of the month in the month field. */
static uint32_t DosTime(const MDM_FS_SERVER *S, int64_t Unix)
{
    const int64_t Local = Unix + S->Io->UtcOffset(S->Context);
    if (Local < 0)
        return 0;
    const uint32_t Seconds = (uint32_t)(Local % 86400);
    /* Days to civil date, era of 400 years starting 0000-03-01. */
    const uint64_t Days = (uint64_t)(Local / 86400) + 719468U;
    const uint32_t Era = (uint32_t)(Days / 146097U), Doe = (uint32_t)(Days % 146097U);
    const uint32_t Yoe = (Doe - Doe / 1460U + Doe / 36524U - Doe / 146096U) / 365U;
    const uint32_t Doy = Doe - (365U * Yoe + Yoe / 4U - Yoe / 100U), Mp = (5U * Doy + 2U) / 153U;
    const uint32_t Day = Doy - (153U * Mp + 2U) / 5U + 1U;
    const uint32_t Year = Era * 400U + Yoe + (Mp >= 10U ? 1U : 0U) - 1900U;
    return ((Seconds % 60U) & 0x1fU) | ((Seconds / 60U % 60U) << 5) | ((Seconds / 3600U) << 11) |
           ((Day & 0x1fU) << 16) | ((Day & 0xfU) << 21) | ((Year << 25) + 0x60000000U);
}

/* Reply {status, 0x34-byte entry, name}: the shape does not depend on success. */
static int32_t FindEntry(MDM_FS_SERVER *S, MDM_FS_HANDLE *Handle, int32_t Status, uint32_t MaxName, bool First,
                         MDM_FS_RESULT *Out)
{
    uint8_t Entry[0x34] = {0};
    const MDM_FS_ENTRY *Found = &S->Entry;
    uint32_t Units = 0;
    while (!Status) {
        Status = S->Io->NextEntry(S->Context, Handle->File, &S->Entry);
        const uint32_t A = Found->Stat.Attributes;
        if (!Status && !(First && Dots(Found)) && !(Handle->Attributes & ~A) && !(Handle->Mask & A) &&
            Match(Handle->Pattern, Found->Name))
            break;
    }
    if (!Status) {
        Entry[0x0b] = (uint8_t)Found->Stat.Attributes;
        Entry[0x0c] = Found->Length < MaxName;
        MdmFsPut32(Entry + 0x0e, DosTime(S, Found->Stat.Accessed));
        MdmFsPut32(Entry + 0x16, DosTime(S, Found->Stat.Modified));
        MdmFsPut32(Entry + 0x1c, (uint32_t)Found->Stat.Bytes);
        Units = !MaxName ? 0 : Found->Length < MaxName ? Found->Length : MaxName - 1U;
        S->Entry.Name[Units] = 0;
    } else if (First && Handle && Handle->File) {
        CloseHandle(S, Handle);
    }
    (void)MdmFsAppendWord(Out, (uint32_t)(Status || !First ? Status : 1 + (int32_t)(Handle - S->Handles)));
    (void)MdmFsAppend(Out, Entry, sizeof(Entry));
    (void)MdmFsAppend(Out, S->Entry.Name, Units ? Units * 2U + 2U : 0);
    return Status;
}

static int32_t FindFirst(MDM_FS_SERVER *S, const MDM_FS_ARG *Args, MDM_FS_RESULT *Out)
{
    MDM_FS_HANDLE *Handle = FreeHandle(S);
    int32_t Status = PathName(&Args[0], S->Path, true);
    if (!Status && !Handle)
        Status = MtkFsErrTooManyFiles;
    if (!Status) {
        uint32_t Last = Length(S->Path);
        while (Last && S->Path[Last] != '\\')
            --Last;
        const uint32_t Name = Length(S->Path + Last + 1);
        if (!Last)
            Status = MtkFsErrNotFound;
        else if (Name >= MDM_FS_NAME_CHARS)
            Status = MtkFsErrPathTooLong;
        else {
            memcpy(Handle->Pattern, S->Path + Last + 1, (Name + 1U) * 2U);
            S->Path[Last] = 0;
            Status = S->Io->OpenDir(S->Context, S->Path, &Handle->File);
            if (Status)
                Handle->File = NULL;
            Handle->Find = true;
            Handle->Attributes = Args[1].Data[0];
            Handle->Mask = Args[2].Data[0];
        }
    }
    return FindEntry(S, Handle, Status, Word(&Args[3]), true, Out);
}

static int32_t DiskInfo(MDM_FS_SERVER *S, MDM_FS_RESULT *Out)
{
    uint8_t Info[0x54] = {0};
    uint32_t Block;
    uint64_t Blocks;
    const int32_t Status = S->Io->Volume(S->Context, &Block, &Blocks) ? MtkFsErrGeneric : 0;
    if (!Status) {
        MdmFsPut32(Info + 48, 512);
        MdmFsPut32(Info + 52, Block >> 9);
        MdmFsPut32(Info + 56, Blocks > UINT32_MAX ? UINT32_MAX : (uint32_t)Blocks);
        MdmFsPut32(Info + 64, 512);
    }
    (void)MdmFsAppendWord(Out, (uint32_t)Status);
    (void)MdmFsAppend(Out, Info, sizeof(Info));
    return Status;
}

/* GETDRIVE (0x28f00): only a fixed disk (type bit 4) has a letter, 'Z'. */
static int32_t GetDrive(uint32_t Type, uint32_t Serial, uint32_t Alternate)
{
    const bool Valid = Type && !(Type & ~0x1cU) && Serial && Serial <= (Type == 0x10U ? 1U : 2U) &&
                       (Alternate <= 2U || !(Alternate & 3U));
    return Valid && Type == 4U ? 'Z' : MtkFsErrParam;
}

static int32_t ClusterSize(MDM_FS_SERVER *S, uint32_t Letter)
{
    uint32_t Block;
    uint64_t Blocks;
    if (Letter < 'O' || Letter > 'Z' || Letter == 'P')
        return MtkFsErrClusterDrive;
    if ((Letter != 'W' && Has(Unbacked, Letter)) || S->Io->Volume(S->Context, &Block, &Blocks))
        return MtkFsErrDevice;
    return (int32_t)Block;
}

/* Arguments each operation reads, from OPEN (0x1001). */
static const uint8_t Needs[] = {
    2, 3, 2, 3, 1, 0, 1, 1, 1, 2, 2, 3, 2, 0, 1, 1, 3, 4, 2, 1, 0, 0, 0, 2, 0, 3, 1, 0,
    0, 3, 0, 0, 1, 2, 0, 3, 1, 2
};

void MdmFsServe(void *Context, uint32_t Op, const MDM_FS_ARG *Args, uint32_t Count, MDM_FS_RESULT *Out)
{
    MDM_FS_SERVER *S = Context;
    const uint32_t Index = Op - MtkFsOpOpen;
    int32_t Status = 0, Value = 0;
    MDM_FS_HANDLE *Handle = Count && Args[0].Bytes >= 4 ? HandleAt(S, MdmFsGet32(Args[0].Data)) : NULL;
    S->LastOp = Op;
    if (Index < sizeof(Needs))
        S->Operations |= UINT64_C(1) << Index;
    if (Index >= sizeof(Needs) || Count < Needs[Index] ||
        (Op == MtkFsOpCmptRead && Args[1].Bytes < 40) || (Op == MtkFsOpCmptWrite && Args[1].Bytes < 36) ||
        (Op == MtkFsOpCmptReadEx && Args[1].Bytes < 44)) {
        Value = MtkFsErrParam;
        goto Single;
    }
    switch (Op) {
    case MtkFsOpOpen:
        Value = OpenPath(S, &Args[0], Word(&Args[1]));
        goto Single;
    case MtkFsOpOpenHint:
        Status = OpenPath(S, &Args[0], Word(&Args[1]));
        (void)MdmFsAppendWord(Out, (uint32_t)Status);
        (void)MdmFsAppend(Out, Args[2].Data, Args[2].Bytes < 8 ? Args[2].Bytes : 8);
        break;
    case MtkFsOpSeek:
        Value = Handle && !Handle->Find ? Seek(S, Handle, (int32_t)Word(&Args[1]), Word(&Args[2])) :
                MtkFsErrBadHandle;
        goto Single;
    case MtkFsOpRead:
        Status = ReadFile(S, Args, Out);
        break;
    case MtkFsOpWrite: {
        uint32_t Done = 0;
        Status = Handle && !Handle->Find ? WriteAt(S, Handle, &Args[1], Word(&Args[2]), &Done) : MtkFsErrBadHandle;
        (void)MdmFsAppendWord(Out, (uint32_t)Status);
        (void)MdmFsAppendWord(Out, Done);
        break;
    }
    case MtkFsOpClose:
    case MtkFsOpFindClose:
        if (Handle)
            CloseHandle(S, Handle);
        else
            Value = MtkFsErrBadHandle;
        goto Single;
    case MtkFsOpCloseAll:
        MdmFsCloseAll(S);
        goto Single;
    case MtkFsOpShutdown: /* reply without arguments */
        MdmFsCloseAll(S);
        break;
    case MtkFsOpGetFileSize: {
        uint64_t Bytes = 0;
        Status = Handle && !Handle->Find ? S->Io->Size(S->Context, Handle->File, &Bytes) : MtkFsErrBadHandle;
        (void)MdmFsAppendWord(Out, (uint32_t)Status);
        (void)MdmFsAppendWord(Out, (uint32_t)Bytes);
        break;
    }
    case MtkFsOpCreateDir:
    case MtkFsOpRemoveDir:
    case MtkFsOpDelete:
        Value = PathName(&Args[0], S->Path, false);
        if (!Value)
            Value = Op == MtkFsOpCreateDir ? S->Io->MakeDir(S->Context, S->Path) :
                    S->Io->Remove(S->Context, S->Path, Op == MtkFsOpRemoveDir);
        goto Single;
    case MtkFsOpGetAttributes: {
        MDM_FS_STAT Stat;
        Value = PathName(&Args[0], S->Path, false);
        if (!Value)
            Value = S->Io->Stat(S->Context, S->Path, &Stat);
        if (!Value)
            Value = (int32_t)Stat.Attributes;
        goto Single;
    }
    case MtkFsOpGetFileDetail: {
        MDM_FS_STAT Stat;
        uint8_t Times[0x18] = {0};
        Status = PathName(&Args[0], S->Path, false);
        if (!Status)
            Status = S->Io->Stat(S->Context, S->Path, &Stat);
        if (!Status) {
            memcpy(Times, &Stat.Modified, 8);
            memcpy(Times + 8, &Stat.Accessed, 8);
            memcpy(Times + 16, &Stat.Changed, 8);
        }
        (void)MdmFsAppendWord(Out, (uint32_t)Status);
        (void)MdmFsAppend(Out, Times, sizeof(Times));
        break;
    }
    case MtkFsOpGetFolderSize:
    case MtkFsOpCount:
    case MtkFsOpXDelete:
        Value = PathName(&Args[0], S->Path, false);
        if (!Value)
            Value = Folder(S, Op, S->Path, Word(&Args[1]));
        goto Single;
    case MtkFsOpRename:
    case MtkFsOpMove:
        Value = PathName(&Args[0], S->Path, false);
        if (!Value)
            Value = PathName(&Args[1], S->Target, false);
        if (!Value)
            Value = Op == MtkFsOpRename ? S->Io->Rename(S->Context, S->Path, S->Target) :
                    Move(S, Word(&Args[2]), Out);
        goto Single;
    case MtkFsOpFindFirst:
        Status = FindFirst(S, Args, Out);
        break;
    case MtkFsOpFindNext:
        Status = FindEntry(S, Handle, Handle && Handle->Find ? 0 : MtkFsErrBadHandle, Word(&Args[1]), false, Out);
        break;
    case MtkFsOpGetDiskInfo:
        Status = DiskInfo(S, Out);
        break;
    case MtkFsOpGetDrive:
        Value = GetDrive(Word(&Args[0]), Word(&Args[1]), Word(&Args[2]));
        goto Single;
    case MtkFsOpGetClusterSize:
        Value = ClusterSize(S, Args[0].Data[0]);
        goto Single;
    case MtkFsOpLockFat:
    case MtkFsOpClearDiskFlag:
    case MtkFsOpSetDiskFlag:
        goto Single;
    case MtkFsOpUnlockAll:
        Value = 1;
        goto Single;
    /* libstorage_otp and NVM_RestoreFromBinRegion_OneFile without a device. */
    case MtkFsOpOtpWrite:
    case MtkFsOpOtpLock:
        Value = MtkFsErrUnsupported;
        goto Single;
    case MtkFsOpOtpRead: {
        const uint32_t Bytes = ReadRoom(Out, Word(&Args[2]), 8);
        Status = MtkFsErrUnsupported;
        (void)MdmFsAppendWord(Out, (uint32_t)Status);
        memset(MdmFsReserve(Out, Bytes), 0, Bytes);
        MdmFsCommit(Out, Bytes);
        break;
    }
    case MtkFsOpOtpQueryLength:
        Status = MtkFsErrUnsupported;
        (void)MdmFsAppendWord(Out, (uint32_t)Status);
        (void)MdmFsAppendWord(Out, 0);
        break;
    case MtkFsOpRestore:
        Value = PathName(&Args[0], S->Path, false);
        Value = Value ? Value : MtkFsErrDevice;
        goto Single;
    case MtkFsOpCmptRead:
    case MtkFsOpCmptReadEx:
        Status = CompoundRead(S, Op == MtkFsOpCmptReadEx, Args, Out);
        break;
    case MtkFsOpCmptWrite:
        Status = CompoundWrite(S, Args, Out);
        break;
    default: /* BIN_REGION_ACCESS */
        Value = MtkFsErrParam;
        goto Single;
    }
    goto Record;
Single:
    (void)MdmFsAppendWord(Out, (uint32_t)Value);
    Status = Value;
Record:
    if (Status < 0 && Status != MtkFsErrNotFound && Status != MtkFsErrNoMoreFiles)
        Fail(S, Op, Status);
}
