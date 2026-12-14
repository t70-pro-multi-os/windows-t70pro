// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * File descriptors, stdio streams, directories and paths for libmnl.
 *
 * Descriptors are host-owned numbers starting at MNL_FD_BASE. Two kinds
 * exist: DSP channels, which the mnld-equivalent driver creates and passes
 * to libmnl in its driver configuration, and files under the two mapped
 * directories. Paths are taken from root ("/" is mnld's working directory,
 * so relative paths resolve the same way):
 *   /data/vendor/gps/...  -> MNL_HOST_CONFIG.DataDirectory (read-write)
 *   /vendor/etc/...       -> MNL_HOST_CONFIG.ConfigDirectory (read-only)
 * Everything else does not exist. Components "." are dropped; "..",
 * empty names and characters that a Windows path would interpret are
 * refused.
 *
 * Sockets, epoll and serial ports are only used by libmnl's offload, debug
 * shell and serial NMEA paths, which the driver configuration leaves off;
 * they fail cleanly.
 */
#include "MnlEngine.h"

/* MTK_RADIO_INFO offsets (MtkConnRadioIo.h) */
#define INFO_FLAGS 16
#define INFO_IC_HW_VERSION 32
#define INFO_IC_FW_VERSION 36
#define INFO_CO_CLOCK 40
#define INFO_EFUSE_D1 44
#define INFO_LNA_PIN 48
#define INFO_RTC_LOW_POWER 0x2u

/* stpgps ioctl numbers (stock stp_chrdev_gps.c) */
#define IOC_IC_HW_VERSION 7
#define IOC_IC_FW_VERSION 8
#define IOC_D1_EFUSE_GET 9
#define IOC_RTC_FLAG 10
#define IOC_CO_CLOCK_FLAG 11
#define IOC_TRIGGER_WMT_ASSERT 12
#define IOC_WMT_STATUS 13
#define IOC_TAKE_WAKELOCK 14
#define IOC_GIVE_WAKELOCK 15
#define IOC_GET_LNA_PIN 16
#define IOC_HW_SUSPEND 18
#define IOC_HW_RESUME 19
#define IOC_CTRL_L5_LNA 22

struct MNL_FILE {
    uint64_t Magic;
    MNL_FILE *Next;
    MNL_OS_FILE *File;
    int Readable, Writable, Eof, Error;
    uint32_t Pos, Len;
    uint8_t Buffer[4096];
};

struct MNL_DIR {
    uint64_t Magic;
    MNL_DIR *Next;
    MNL_OS_DIR *Dir;
    uint8_t Entry[BN_DIRENT_SIZE];
};

#define FILE_MAGIC 0x4d4e4c46494c4521ull
#define DIR_MAGIC 0x4d4e4c4449522121ull

static MNL_THREAD *Self(void)
{
    return MnlCurrentThread();
}

static int Fail(int Error)
{
    Self()->Errno = Error;
    return -1;
}

/* ----------------------------------------------------------------- paths */

static int Prefix(const char *Path, const char *P, const char **Rest)
{
    size_t N = MnlStrLen(P);
    for (size_t I = 0; I < N; I++) {
        if (Path[I] != P[I]) return 0;
    }
    if (Path[N] != 0 && Path[N] != '/') return 0;
    *Rest = Path + N;
    return 1;
}

int MnlMapPath(MNL_HOST *Host, const char *GuestPath, char *Out, size_t OutSize, int *ReadOnly)
{
    char Clean[MNL_PATH_MAX];
    size_t L = 0;
    const char *P = GuestPath;
    if (!P) return -BN_EFAULT;
    if (!*P) return -BN_ENOENT;
    /* normalize: drop empty and "." components, refuse ".." */
    while (*P) {
        while (*P == '/') P++;
        if (!*P) break;
        const char *C = P;
        while (*P && *P != '/') P++;
        size_t N = (size_t)(P - C);
        if (N == 1 && C[0] == '.') continue;
        if (N == 2 && C[0] == '.' && C[1] == '.') return -BN_EACCES;
        for (size_t I = 0; I < N; I++) {
            char Ch = C[I];
            if ((uint8_t)Ch < 0x20 || Ch == '\\' || Ch == ':' || Ch == '*' || Ch == '?' || Ch == '"' || Ch == '<' ||
                Ch == '>' || Ch == '|') {
                return -BN_ENOENT;
            }
        }
        if (C[N - 1] == '.' || C[N - 1] == ' ') return -BN_ENOENT; /* Windows would strip them */
        if (L + N + 2 > sizeof(Clean)) return -BN_ENAMETOOLONG;
        if (L) Clean[L++] = '/';
        MnlCopy(Clean + L, C, N);
        L += N;
    }
    Clean[L] = 0;
    const char *Rest, *Base;
    if (Prefix(Clean, "data/vendor/gps", &Rest)) {
        Base = Host->DataDirectory;
        *ReadOnly = 0;
    } else if (Prefix(Clean, "vendor/etc", &Rest)) {
        Base = Host->ConfigDirectory;
        *ReadOnly = 1;
    } else {
        return -BN_ENOENT;
    }
    size_t B = MnlStrLen(Base), R = MnlStrLen(Rest);
    if (B + R + 1 > OutSize) return -BN_ENAMETOOLONG;
    MnlCopy(Out, Base, B);
    for (size_t I = 0; I < R; I++) Out[B + I] = Rest[I] == '/' ? MnlOsPathSeparator() : Rest[I];
    Out[B + R] = 0;
    return 0;
}

static int Map(const char *GuestPath, char *Out, int *ReadOnly)
{
    int R = MnlMapPath(Self()->Host, GuestPath, Out, MNL_PATH_MAX, ReadOnly);
    if (R) Self()->Errno = -R;
    return R;
}

/* ---------------------------------------------------------- descriptors */

static int FdAllocate(MNL_HOST *Host, uint32_t Kind)
{
    int Fd = -BN_EMFILE;
    MnlOsLock(&Host->Lock);
    for (int I = 0; I < MNL_MAX_FDS; I++) {
        if (Host->Fds[I].Kind == MNL_FD_FREE) {
            MnlFill(&Host->Fds[I], 0, sizeof(Host->Fds[I]));
            Host->Fds[I].Kind = Kind;
            Fd = MNL_FD_BASE + I;
            break;
        }
    }
    MnlOsUnlock(&Host->Lock);
    return Fd;
}

static MNL_FD *FdGet(MNL_HOST *Host, int Fd)
{
    if (Fd < MNL_FD_BASE || Fd >= MNL_FD_BASE + MNL_MAX_FDS) return NULL;
    MNL_FD *F = &Host->Fds[Fd - MNL_FD_BASE];
    return F->Kind == MNL_FD_FREE ? NULL : F;
}

int MnlFdCreateDsp(MNL_HOST *Host, uint32_t Function, uint32_t Dsp)
{
    int Fd = FdAllocate(Host, MNL_FD_DSP);
    if (Fd < 0) return Fd;
    MNL_FD *F = &Host->Fds[Fd - MNL_FD_BASE];
    F->Function = Function;
    F->Dsp = Dsp;
    F->Flags = BN_O_RDWR;
    return Fd;
}

void MnlFdClose(MNL_HOST *Host, int Fd)
{
    MnlOsLock(&Host->Lock);
    MNL_FD *F = FdGet(Host, Fd);
    MNL_OS_FILE *File = NULL;
    if (F) {
        File = F->File;
        F->Kind = MNL_FD_FREE;
        F->File = NULL;
    }
    MnlOsUnlock(&Host->Lock);
    MnlOsFileClose(File);
}

int MnlShim___open_2(const char *Path, int Flags)
{
    char Host[MNL_PATH_MAX];
    int ReadOnly;
    if (Flags & (BN_O_CREAT | BN_O_TMPFILE)) {
        MnlEngineAbort(Self(), MNL_REASON_FORTIFY, "open: called with O_CREAT or O_TMPFILE, but missing mode");
    }
    if (Map(Path, Host, &ReadOnly)) return -1;
    int Access = Flags & BN_O_ACCMODE;
    int Mode = Access == BN_O_WRONLY ? MNL_OS_WRITE : Access == BN_O_RDWR ? MNL_OS_READ | MNL_OS_WRITE : MNL_OS_READ;
    if (Flags & BN_O_TRUNC) Mode |= MNL_OS_TRUNCATE;
    if (Flags & BN_O_APPEND) Mode |= MNL_OS_APPEND;
    if (ReadOnly && (Mode & (MNL_OS_WRITE | MNL_OS_TRUNCATE))) return Fail(BN_EROFS);
    MNL_OS_STAT St;
    int R = MnlOsStat(Host, &St);
    if (R) return Fail(-R);
    if (St.IsDirectory) return Fail(BN_EISDIR);
    MNL_OS_FILE *File;
    R = MnlOsFileOpen(Host, Mode, &File);
    if (R) return Fail(-R);
    int Fd = FdAllocate(Self()->Host, MNL_FD_FILE);
    if (Fd < 0) {
        MnlOsFileClose(File);
        return Fail(-Fd);
    }
    MNL_FD *F = FdGet(Self()->Host, Fd);
    F->File = File;
    F->Flags = Flags;
    return Fd;
}

int MnlShim_close(int Fd)
{
    MNL_HOST *Host = Self()->Host;
    if (!FdGet(Host, Fd)) return Fail(BN_EBADF);
    MnlFdClose(Host, Fd); /* a DSP channel stays open until the driver closes it */
    return 0;
}

static int64_t DspRead(MNL_THREAD *T, MNL_FD *F, void *Buffer, size_t Count)
{
    MNL_HOST *Host = T->Host;
    if (!Count) return 0;
    if (Count > MNL_DSP_READ_MAX) Count = MNL_DSP_READ_MAX;
    int NonBlocking = (F->Flags & BN_O_NONBLOCK) != 0;
    for (;;) {
        if (MnlSignalReady(T) && !MnlDeliverSignals(T)) return Fail(BN_EINTR);
        long N = MnlLowerRead(Host, F->Dsp, F->Function, Buffer, (uint32_t)Count, NonBlocking ? 0 : MNL_WAIT_SLICE_MS);
        if (N > 0) return N;
        if (N == 0) {
            if (NonBlocking) return Fail(BN_EAGAIN);
            continue;
        }
        return Fail(BN_EIO);
    }
}

static int64_t DspWrite(MNL_THREAD *T, MNL_FD *F, const void *Buffer, size_t Count)
{
    MNL_HOST *Host = T->Host;
    MnlCheckTerminate(T);
    if (!Count) return 0;
    /* A shorter write is what the stock driver does above its buffer size;
     * libmnl writes the rest itself. The DSP stream has no framing below
     * the boot and data frames, so the split is invisible to the DSP. */
    if (Count > Host->MaxWrite) Count = Host->MaxWrite;
    long N = MnlLowerWrite(Host, F->Dsp, F->Function, Buffer, (uint32_t)Count);
    if (N > 0) return N;
    if (N == MNL_E_TIMEOUT || N == 0) return Fail(BN_ENOSPC); /* stock: STP queue full */
    return Fail(BN_EIO);
}

int64_t MnlShim_read(int Fd, void *Buffer, size_t Count)
{
    MNL_THREAD *T = Self();
    MNL_FD *F = FdGet(T->Host, Fd);
    if (!F) return Fail(BN_EBADF);
    if (F->Kind == MNL_FD_DSP) return DspRead(T, F, Buffer, Count);
    if ((F->Flags & BN_O_ACCMODE) == BN_O_WRONLY) return Fail(BN_EBADF);
    int64_t R = MnlOsFileRead(F->File, Buffer, Count);
    return R < 0 ? Fail((int)-R) : R;
}

int64_t MnlShim_write(int Fd, const void *Buffer, size_t Count)
{
    MNL_THREAD *T = Self();
    MNL_FD *F = FdGet(T->Host, Fd);
    if (!F) return Fail(BN_EBADF);
    if (F->Kind == MNL_FD_DSP) return DspWrite(T, F, Buffer, Count);
    if ((F->Flags & BN_O_ACCMODE) == BN_O_RDONLY) return Fail(BN_EBADF);
    int64_t R = MnlOsFileWrite(F->File, Buffer, Count);
    return R < 0 ? Fail((int)-R) : R;
}

int64_t MnlShim___read_chk(int Fd, void *Buffer, size_t Count, size_t BufferSize)
{
    if (Count > BufferSize) MnlEngineAbort(Self(), MNL_REASON_FORTIFY, "read: prevented write past end of buffer");
    if (Count > INT64_MAX) MnlEngineAbort(Self(), MNL_REASON_FORTIFY, "read: count > SSIZE_MAX");
    return MnlShim_read(Fd, Buffer, Count);
}

int64_t MnlShim___write_chk(int Fd, const void *Buffer, size_t Count, size_t BufferSize)
{
    if (Count > BufferSize) MnlEngineAbort(Self(), MNL_REASON_FORTIFY, "write: prevented read past end of buffer");
    return MnlShim_write(Fd, Buffer, Count);
}

int64_t MnlShim_lseek(int Fd, int64_t Offset, int Whence)
{
    MNL_FD *F = FdGet(Self()->Host, Fd);
    if (!F) return Fail(BN_EBADF);
    if (F->Kind == MNL_FD_DSP) return Fail(BN_ESPIPE);
    if (Whence < 0 || Whence > 2) return Fail(BN_EINVAL);
    int64_t R = MnlOsFileSeek(F->File, Offset, Whence);
    return R < 0 ? Fail((int)-R) : R;
}

int MnlShim_fcntl(int Fd, int Command, uint64_t Argument)
{
    MNL_FD *F = FdGet(Self()->Host, Fd);
    if (!F) return Fail(BN_EBADF);
    switch (Command) {
    case 1: /* F_GETFD */
        return 1; /* FD_CLOEXEC */
    case 2: /* F_SETFD */
        return 0;
    case 3: /* F_GETFL */
        return F->Flags;
    case 4: /* F_SETFL: only O_NONBLOCK and O_APPEND change */
        F->Flags = (F->Flags & ~(BN_O_NONBLOCK | BN_O_APPEND)) | ((int)Argument & (BN_O_NONBLOCK | BN_O_APPEND));
        return 0;
    default:
        return Fail(BN_EINVAL);
    }
}

static uint32_t Info32(MNL_HOST *Host, uint32_t Offset)
{
    return *(const uint32_t *)(Host->RadioInfo + Offset);
}

int MnlShim_ioctl(int Fd, int Request, uint64_t Argument)
{
    MNL_THREAD *T = Self();
    MNL_HOST *Host = T->Host;
    MNL_FD *F = FdGet(Host, Fd);
    if (!F) return Fail(BN_EBADF);
    if (F->Kind != MNL_FD_DSP) return Fail(BN_ENOTTY);
    int32_t *Out = (int32_t *)(uintptr_t)Argument;
    switch ((uint32_t)Request) {
    case IOC_IC_HW_VERSION:
        if (!Out) return Fail(BN_EFAULT);
        *Out = (int32_t)Info32(Host, INFO_IC_HW_VERSION);
        return 0;
    case IOC_IC_FW_VERSION:
        if (!Out) return Fail(BN_EFAULT);
        *Out = (int32_t)Info32(Host, INFO_IC_FW_VERSION);
        return 0;
    case IOC_D1_EFUSE_GET:
        return (int)Info32(Host, INFO_EFUSE_D1);
    case IOC_RTC_FLAG:
        return (Info32(Host, INFO_FLAGS) & INFO_RTC_LOW_POWER) ? 1 : 0;
    case IOC_CO_CLOCK_FLAG:
        return (int)Info32(Host, INFO_CO_CLOCK);
    case IOC_TRIGGER_WMT_ASSERT:
        /* the provider performs the CONN assert and restarts the engine */
        MnlEmitEvent(Host, MNL_EVENT_RESET_NEEDED, MNL_RESET_ASSERT | ((uint32_t)Argument & 0xff));
        return 0;
    case IOC_WMT_STATUS: {
        uint32_t State = __atomic_load_n(&Host->ResetState, __ATOMIC_ACQUIRE);
        return State ? Fail((int)State) : 0;
    }
    case IOC_TAKE_WAKELOCK:
    case IOC_GIVE_WAKELOCK:
        return 0;
    case IOC_GET_LNA_PIN:
        if (!Out) return Fail(BN_EFAULT);
        *Out = (int32_t)Info32(Host, INFO_LNA_PIN);
        return 0;
    case IOC_HW_SUSPEND:
    case IOC_HW_RESUME:
        if (!Host->Lower.SetSuspend) return Fail(BN_EFAULT);
        return Host->Lower.SetSuspend(Host->Lower.Context, F->Function, Request == IOC_HW_SUSPEND) == MNL_OK
                   ? 0
                   : Fail(BN_EFAULT);
    case IOC_CTRL_L5_LNA:
        if (!Host->Lower.SetLna) return Fail(BN_EFAULT);
        return Host->Lower.SetLna(Host->Lower.Context, F->Function, Argument != 0) == MNL_OK ? 0 : Fail(BN_EFAULT);
    default:
        /* stock default: unknown commands (also the ATF and mode-flag
         * requests this driver build does not have) fail with EFAULT */
        return Fail(BN_EFAULT);
    }
}

/* -------------------------------------------------------------- termios */

static int Termios(int Fd)
{
    MNL_FD *F = FdGet(Self()->Host, Fd);
    if (!F) return Fail(BN_EBADF);
    /* stpgps implements no terminal ioctls: they reach its default case */
    return Fail(F->Kind == MNL_FD_DSP ? BN_EFAULT : BN_ENOTTY);
}

int MnlShim_tcgetattr(int Fd, void *Termios_)
{
    (void)Termios_;
    return Termios(Fd);
}

int MnlShim_tcsetattr(int Fd, int Action, const void *Termios_)
{
    (void)Action, (void)Termios_;
    return Termios(Fd);
}

int MnlShim_tcflush(int Fd, int Queue)
{
    (void)Queue;
    return Termios(Fd); /* queued DSP input is never discarded */
}

static int SetSpeed(uint8_t *Termios_, uint32_t Speed)
{
    if (Speed & ~0x100fu) return Fail(BN_EINVAL);
    uint32_t *Cflag = (uint32_t *)(Termios_ + 8);
    *Cflag = (*Cflag & ~0x100fu) | Speed;
    return 0;
}

int MnlShim_cfsetispeed(uint8_t *Termios_, uint32_t Speed)
{
    return SetSpeed(Termios_, Speed);
}

int MnlShim_cfsetospeed(uint8_t *Termios_, uint32_t Speed)
{
    return SetSpeed(Termios_, Speed);
}

/* ---------------------------------------------------- sockets and epoll */

int MnlShim_socket(int Domain, int Type, int Protocol)
{
    (void)Domain, (void)Type, (void)Protocol;
    return Fail(BN_EACCES); /* the debug server is not offered */
}

static int NotSocket(int Fd)
{
    return Fail(FdGet(Self()->Host, Fd) ? BN_ENOTSOCK : BN_EBADF);
}

int MnlShim_bind(int Fd, const void *Address, uint32_t Length)
{
    (void)Address, (void)Length;
    return NotSocket(Fd);
}

int MnlShim_listen(int Fd, int Backlog)
{
    (void)Backlog;
    return NotSocket(Fd);
}

int MnlShim_accept(int Fd, void *Address, uint32_t *Length)
{
    (void)Address, (void)Length;
    return NotSocket(Fd);
}

int MnlShim_setsockopt(int Fd, int Level, int Name, const void *Value, uint32_t Length)
{
    (void)Level, (void)Name, (void)Value, (void)Length;
    return NotSocket(Fd);
}

int MnlShim_epoll_create(int Size)
{
    (void)Size;
    return Fail(BN_ENOSYS); /* offload and shell only */
}

int MnlShim_epoll_ctl(int Epoll, int Op, int Fd, void *Event)
{
    (void)Epoll, (void)Op, (void)Fd, (void)Event;
    return Fail(BN_EBADF);
}

int MnlShim_epoll_wait(int Epoll, void *Events, int Max, int Timeout)
{
    (void)Epoll, (void)Events, (void)Max, (void)Timeout;
    return Fail(BN_EBADF);
}

int MnlShim_epoll_pwait(int Epoll, void *Events, int Max, int Timeout, const void *Mask)
{
    (void)Epoll, (void)Events, (void)Max, (void)Timeout, (void)Mask;
    return Fail(BN_EBADF);
}

/* ------------------------------------------------------- path functions */

int MnlShim_access(const char *Path, int Mode)
{
    char Host[MNL_PATH_MAX];
    int ReadOnly;
    MNL_OS_STAT St;
    if (Map(Path, Host, &ReadOnly)) return -1;
    int R = MnlOsStat(Host, &St);
    if (R) return Fail(-R);
    if ((Mode & 2) && ReadOnly) return Fail(BN_EROFS);
    return 0;
}

int MnlShim_stat(const char *Path, uint8_t *Out)
{
    char Host[MNL_PATH_MAX];
    int ReadOnly;
    MNL_OS_STAT St;
    if (Map(Path, Host, &ReadOnly)) return -1;
    int R = MnlOsStat(Host, &St);
    if (R) return Fail(-R);
    MnlFill(Out, 0, BN_STAT_SIZE);
    uint32_t Mode = St.IsDirectory ? 0040000u | (ReadOnly ? 0550u : 0770u) : 0100000u | (ReadOnly ? 0440u : 0660u);
    *(uint32_t *)(Out + 16) = Mode;
    *(uint32_t *)(Out + 20) = 1;            /* st_nlink */
    *(int64_t *)(Out + 48) = (int64_t)St.Size;
    *(int32_t *)(Out + 56) = 4096;          /* st_blksize */
    *(int64_t *)(Out + 64) = (int64_t)((St.Size + 511) / 512);
    for (int I = 0; I < 3; I++) {           /* st_atim, st_mtim, st_ctim */
        *(int64_t *)(Out + 72 + 16 * I) = St.ModifiedSec;
        *(int64_t *)(Out + 80 + 16 * I) = St.ModifiedNsec;
    }
    return 0;
}

static int Mutable(const char *Path, char *Host)
{
    int ReadOnly;
    if (Map(Path, Host, &ReadOnly)) return -1;
    if (ReadOnly) return Fail(BN_EROFS);
    return 0;
}

int MnlShim_mkdir(const char *Path, uint32_t Mode)
{
    char Host[MNL_PATH_MAX];
    (void)Mode;
    if (Mutable(Path, Host)) return -1;
    int R = MnlOsMkdir(Host);
    return R ? Fail(-R) : 0;
}

int MnlShim_chmod(const char *Path, uint32_t Mode)
{
    char Host[MNL_PATH_MAX];
    MNL_OS_STAT St;
    (void)Mode; /* access is the host directory's */
    if (Mutable(Path, Host)) return -1;
    int R = MnlOsStat(Host, &St);
    return R ? Fail(-R) : 0;
}

int MnlShim_remove(const char *Path)
{
    char Host[MNL_PATH_MAX];
    if (Mutable(Path, Host)) return -1;
    int R = MnlOsRemove(Host);
    return R ? Fail(-R) : 0;
}

int MnlShim_unlink(const char *Path)
{
    char Host[MNL_PATH_MAX];
    MNL_OS_STAT St;
    if (Mutable(Path, Host)) return -1;
    int R = MnlOsStat(Host, &St);
    if (R) return Fail(-R);
    if (St.IsDirectory) return Fail(BN_EISDIR);
    R = MnlOsRemove(Host);
    return R ? Fail(-R) : 0;
}

int MnlShim_rename(const char *From, const char *To)
{
    char A[MNL_PATH_MAX], B[MNL_PATH_MAX];
    if (Mutable(From, A) || Mutable(To, B)) return -1;
    int R = MnlOsRename(A, B);
    return R ? Fail(-R) : 0;
}

/* ----------------------------------------------------------- directories */

void *MnlShim_opendir(const char *Path)
{
    char Host[MNL_PATH_MAX];
    int ReadOnly;
    if (Map(Path, Host, &ReadOnly)) return NULL;
    MNL_DIR *D = MnlOsAlloc(sizeof(*D));
    if (!D) {
        Fail(BN_ENOMEM);
        return NULL;
    }
    int R = MnlOsDirOpen(Host, &D->Dir);
    if (R) {
        MnlOsFree(D);
        Fail(-R);
        return NULL;
    }
    MNL_HOST *H = Self()->Host;
    D->Magic = DIR_MAGIC;
    MnlOsLock(&H->Lock);
    D->Next = H->Dirs;
    H->Dirs = D;
    MnlOsUnlock(&H->Lock);
    return D;
}

static MNL_DIR *DirGet(void *Pointer)
{
    MNL_HOST *H = Self()->Host;
    MNL_DIR *Found = NULL;
    MnlOsLock(&H->Lock);
    for (MNL_DIR *D = H->Dirs; D; D = D->Next) {
        if (D == Pointer) Found = D;
    }
    MnlOsUnlock(&H->Lock);
    return Found;
}

void *MnlShim_readdir(void *Pointer)
{
    MNL_DIR *D = DirGet(Pointer);
    char Name[256];
    int IsDirectory;
    if (!D) {
        Fail(BN_EBADF);
        return NULL;
    }
    int R = MnlOsDirNext(D->Dir, Name, sizeof(Name), &IsDirectory);
    if (R <= 0) {
        if (R < 0) Fail(-R);
        return NULL;
    }
    MnlFill(D->Entry, 0, sizeof(D->Entry));
    *(uint64_t *)D->Entry = 1;                       /* d_ino */
    *(uint16_t *)(D->Entry + 16) = BN_DIRENT_SIZE;   /* d_reclen */
    D->Entry[18] = IsDirectory ? 4 : 8;              /* DT_DIR, DT_REG */
    MnlStrCopy((char *)D->Entry + 19, 256, Name);
    return D->Entry;
}

int MnlShim_closedir(void *Pointer)
{
    MNL_HOST *H = Self()->Host;
    MNL_DIR *Found = NULL;
    MnlOsLock(&H->Lock);
    for (MNL_DIR **L = &H->Dirs; *L; L = &(*L)->Next) {
        if (*L == Pointer) {
            Found = *L;
            *L = Found->Next;
            break;
        }
    }
    MnlOsUnlock(&H->Lock);
    if (!Found) return Fail(BN_EBADF);
    MnlOsDirClose(Found->Dir);
    MnlOsFree(Found);
    return 0;
}

/* ---------------------------------------------------------------- stdio */

static MNL_FILE *FileGet(void *Pointer)
{
    MNL_HOST *H = Self()->Host;
    MNL_FILE *Found = NULL;
    MnlOsLock(&H->Lock);
    for (MNL_FILE *F = H->Files; F; F = F->Next) {
        if (F == Pointer) Found = F;
    }
    MnlOsUnlock(&H->Lock);
    if (!Found) Fail(BN_EBADF);
    return Found;
}

/* Gives back read-ahead so that the OS position is the stream position. */
static void Sync(MNL_FILE *F)
{
    if (F->Len > F->Pos) MnlOsFileSeek(F->File, -(int64_t)(F->Len - F->Pos), 1);
    F->Pos = F->Len = 0;
}

void *MnlShim_fopen(const char *Path, const char *ModeText)
{
    char Host[MNL_PATH_MAX];
    int ReadOnly, Mode;
    switch (ModeText[0]) {
    case 'r':
        Mode = MNL_OS_READ;
        break;
    case 'w':
        Mode = MNL_OS_WRITE | MNL_OS_CREATE | MNL_OS_TRUNCATE;
        break;
    case 'a':
        Mode = MNL_OS_WRITE | MNL_OS_CREATE | MNL_OS_APPEND;
        break;
    default:
        Fail(BN_EINVAL);
        return NULL;
    }
    for (const char *M = ModeText + 1; *M; M++) {
        if (*M == '+') Mode |= MNL_OS_READ | MNL_OS_WRITE;
        if (*M == 'x') Mode |= MNL_OS_EXCLUSIVE;
    }
    if (Map(Path, Host, &ReadOnly)) return NULL;
    if (ReadOnly && (Mode & MNL_OS_WRITE)) {
        Fail(BN_EROFS);
        return NULL;
    }
    MNL_FILE *F = MnlOsAlloc(sizeof(*F));
    if (!F) {
        Fail(BN_ENOMEM);
        return NULL;
    }
    MnlFill(F, 0, sizeof(*F) - sizeof(F->Buffer));
    int R = MnlOsFileOpen(Host, Mode, &F->File);
    if (R) {
        MnlOsFree(F);
        Fail(-R);
        return NULL;
    }
    MNL_HOST *H = Self()->Host;
    F->Magic = FILE_MAGIC;
    F->Readable = (Mode & MNL_OS_READ) != 0;
    F->Writable = (Mode & MNL_OS_WRITE) != 0;
    MnlOsLock(&H->Lock);
    F->Next = H->Files;
    H->Files = F;
    MnlOsUnlock(&H->Lock);
    return F;
}

int MnlShim_fclose(void *Pointer)
{
    MNL_HOST *H = Self()->Host;
    MNL_FILE *Found = NULL;
    MnlOsLock(&H->Lock);
    for (MNL_FILE **L = &H->Files; *L; L = &(*L)->Next) {
        if (*L == Pointer) {
            Found = *L;
            *L = Found->Next;
            break;
        }
    }
    MnlOsUnlock(&H->Lock);
    if (!Found) return Fail(BN_EBADF);
    MnlOsFileClose(Found->File);
    Found->Magic = 0;
    MnlOsFree(Found);
    return 0;
}

static int Fill(MNL_FILE *F)
{
    int64_t R = MnlOsFileRead(F->File, F->Buffer, sizeof(F->Buffer));
    if (R < 0) {
        F->Error = 1;
        Self()->Errno = (int)-R;
        return 0;
    }
    if (R == 0) {
        F->Eof = 1;
        return 0;
    }
    F->Pos = 0;
    F->Len = (uint32_t)R;
    return 1;
}

size_t MnlShim_fread(void *Buffer, size_t Size, size_t Count, void *Pointer)
{
    MNL_FILE *F = FileGet(Pointer);
    if (!F || !Size || !Count) return 0;
    if (!F->Readable) {
        F->Error = 1;
        Fail(BN_EBADF);
        return 0;
    }
    if (Count > ((size_t)1 << 40) / Size) return 0;
    size_t Want = Size * Count, Done = 0;
    uint8_t *Out = Buffer;
    while (Done < Want) {
        if (F->Pos < F->Len) {
            size_t N = F->Len - F->Pos;
            if (N > Want - Done) N = Want - Done;
            MnlCopy(Out + Done, F->Buffer + F->Pos, N);
            F->Pos += (uint32_t)N;
            Done += N;
        } else if (Want - Done >= sizeof(F->Buffer)) {
            int64_t R = MnlOsFileRead(F->File, Out + Done, Want - Done);
            if (R <= 0) {
                if (R < 0) F->Error = 1;
                else F->Eof = 1;
                break;
            }
            Done += (size_t)R;
        } else if (!Fill(F)) {
            break;
        }
    }
    return Done / Size;
}

size_t MnlShim_fwrite(const void *Buffer, size_t Size, size_t Count, void *Pointer)
{
    MNL_FILE *F = FileGet(Pointer);
    if (!F || !Size || !Count) return 0;
    if (!F->Writable) {
        F->Error = 1;
        Fail(BN_EBADF);
        return 0;
    }
    if (Count > ((size_t)1 << 40) / Size) return 0;
    Sync(F);
    size_t Want = Size * Count, Done = 0;
    while (Done < Want) {
        int64_t R = MnlOsFileWrite(F->File, (const uint8_t *)Buffer + Done, Want - Done);
        if (R <= 0) {
            F->Error = 1;
            if (R < 0) Self()->Errno = (int)-R;
            break;
        }
        Done += (size_t)R;
    }
    return Done / Size;
}

char *MnlShim_fgets(char *Out, int Size, void *Pointer)
{
    MNL_FILE *F = FileGet(Pointer);
    if (!F || Size <= 0) return NULL;
    int N = 0;
    while (N + 1 < Size) {
        if (F->Pos >= F->Len && !Fill(F)) break;
        char C = (char)F->Buffer[F->Pos++];
        Out[N++] = C;
        if (C == '\n') break;
    }
    if (N == 0) return NULL;
    Out[N] = 0;
    return Out;
}

int MnlShim_fputs(const char *S, void *Pointer)
{
    size_t N = MnlStrLen(S);
    if (!N) return FileGet(Pointer) ? 0 : -1;
    return MnlShim_fwrite(S, 1, N, Pointer) == N ? 1 : -1;
}

int MnlShim_fseek(void *Pointer, int64_t Offset, int Whence)
{
    MNL_FILE *F = FileGet(Pointer);
    if (!F) return -1;
    if (Whence < 0 || Whence > 2) return Fail(BN_EINVAL);
    Sync(F);
    int64_t R = MnlOsFileSeek(F->File, Offset, Whence);
    if (R < 0) return Fail((int)-R);
    F->Eof = 0;
    return 0;
}

int64_t MnlShim_ftell(void *Pointer)
{
    MNL_FILE *F = FileGet(Pointer);
    if (!F) return -1;
    int64_t R = MnlOsFileSeek(F->File, 0, 1);
    if (R < 0) return Fail((int)-R);
    return R - (int64_t)(F->Len - F->Pos);
}

int MnlShim_fflush(void *Pointer)
{
    MNL_HOST *H = Self()->Host;
    if (!Pointer) {
        MnlOsLock(&H->Lock);
        for (MNL_FILE *F = H->Files; F; F = F->Next) Sync(F);
        MnlOsUnlock(&H->Lock);
        return 0;
    }
    MNL_FILE *F = FileGet(Pointer);
    if (!F) return -1;
    Sync(F); /* writes are never buffered */
    return 0;
}

void MnlShim_setbuf(void *Pointer, char *Buffer)
{
    (void)Pointer, (void)Buffer; /* the stream keeps its own buffer */
}

/* ------------------------------------------------------------- teardown */

void MnlIoRelease(MNL_HOST *Host)
{
    while (Host->Files) {
        MNL_FILE *F = Host->Files;
        Host->Files = F->Next;
        MnlOsFileClose(F->File);
        MnlOsFree(F);
    }
    while (Host->Dirs) {
        MNL_DIR *D = Host->Dirs;
        Host->Dirs = D->Next;
        MnlOsDirClose(D->Dir);
        MnlOsFree(D);
    }
    for (int I = 0; I < MNL_MAX_FDS; I++) {
        if (Host->Fds[I].Kind == MNL_FD_FILE) MnlOsFileClose(Host->Fds[I].File);
        Host->Fds[I].Kind = MNL_FD_FREE;
        Host->Fds[I].File = NULL;
    }
}
