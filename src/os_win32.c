/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The OS layer on Windows (os.h): spec/state-channel.md §9.
 *
 * Errors: a failed call's Win32 error is mapped to an errno value, which is
 * stored both in errno and with SetLastError (c-api.md). Every error is
 * captured right after the call that failed, before any cleanup.
 */
#include "internal.h"
#include "os.h"

#include <psmsgr/psmsgr.h>

#include <bcrypt.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <winioctl.h>
#include <winternl.h>

/* ---- ntdll ---------------------------------------------------------------- */

#define STATUS_DELETE_PENDING_      ((NTSTATUS)0xC0000056L)
#define STATUS_FILE_IS_A_DIRECTORY_ ((NTSTATUS)0xC00000BAL)
#define DIRECTORY_TRAVERSE_         0x0002

NTSYSAPI NTSTATUS NTAPI RtlGetLastNtStatus(void);
NTSYSAPI NTSTATUS NTAPI NtOpenDirectoryObject(PHANDLE dir, ACCESS_MASK access,
                                              POBJECT_ATTRIBUTES attr);
NTSYSAPI NTSTATUS NTAPI NtOpenEvent(PHANDLE event, ACCESS_MASK access, POBJECT_ATTRIBUTES attr);

/* ---- errors --------------------------------------------------------------- */

/* The UCRT's _dosmaperr (ucrt/misc/errno.cpp), table and ranges; ELOOP,
 * which it lacks, callers pass directly. */
static int errno_of(DWORD w)
{
    switch (w) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_DRIVE:
    case ERROR_NO_MORE_FILES:
    case ERROR_BAD_NETPATH:
    case ERROR_BAD_NET_NAME:
    case ERROR_BAD_PATHNAME:
    case ERROR_FILENAME_EXCED_RANGE:   return ENOENT;
    case ERROR_TOO_MANY_OPEN_FILES:    return EMFILE;
    case ERROR_ACCESS_DENIED:
    case ERROR_CURRENT_DIRECTORY:
    case ERROR_LOCK_VIOLATION:
    case ERROR_NETWORK_ACCESS_DENIED:
    case ERROR_CANNOT_MAKE:
    case ERROR_FAIL_I24:
    case ERROR_DRIVE_LOCKED:
    case ERROR_SEEK_ON_DEVICE:
    case ERROR_NOT_LOCKED:
    case ERROR_LOCK_FAILED:            return EACCES;
    case ERROR_INVALID_HANDLE:
    case ERROR_INVALID_TARGET_HANDLE:
    case ERROR_DIRECT_ACCESS_HANDLE:   return EBADF;
    case ERROR_ARENA_TRASHED:
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_INVALID_BLOCK:
    case ERROR_NOT_ENOUGH_QUOTA:       return ENOMEM;
    case ERROR_BAD_ENVIRONMENT:        return E2BIG;
    case ERROR_BAD_FORMAT:             return ENOEXEC;
    case ERROR_NOT_SAME_DEVICE:        return EXDEV;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS:         return EEXIST;
    case ERROR_NO_PROC_SLOTS:
    case ERROR_MAX_THRDS_REACHED:
    case ERROR_NESTING_NOT_ALLOWED:    return EAGAIN;
    case ERROR_BROKEN_PIPE:            return EPIPE;
    case ERROR_DISK_FULL:              return ENOSPC;
    case ERROR_WAIT_NO_CHILDREN:
    case ERROR_CHILD_NOT_COMPLETE:     return ECHILD;
    case ERROR_DIR_NOT_EMPTY:          return ENOTEMPTY;
    case ERROR_NO_UNICODE_TRANSLATION: return EILSEQ;
    default:
        if (w >= ERROR_WRITE_PROTECT && w <= ERROR_SHARING_BUFFER_EXCEEDED)
            return EACCES;
        if (w >= ERROR_INVALID_STARTING_CODESEG && w <= ERROR_INFLOOP_IN_RELOC_CHAIN)
            return ENOEXEC;
        return EINVAL;
    }
}

static int fail_errno(int e)
{
    errno = e;
    SetLastError((DWORD)e);
    return PSMSGR_E_SYS;
}

/* Stores the mapped Win32 error w; returns PSMSGR_E_SYS. */
static int fail(DWORD w)
{
    return fail_errno(errno_of(w));
}

int psmi_error_save(void)
{
    return (int)GetLastError();
}

void psmi_error_restore(int e)
{
    errno = e;
    SetLastError((DWORD)e);
}

int psmi_error_nomem(void)
{
    return fail_errno(ENOMEM);
}

/* Whether a failed open or create met a file whose deletion is pending
 * (§9.1): ERROR_ACCESS_DENIED with STATUS_DELETE_PENDING. */
static bool delete_pending(DWORD w)
{
    return w == ERROR_ACCESS_DENIED && RtlGetLastNtStatus() == STATUS_DELETE_PENDING_;
}

/* The result of a failed open of an existing file, from its Win32 error w
 * (§9.1, §9.4). NODATA | SYS. */
static int open_failed(DWORD w)
{
    if (w == ERROR_FILE_NOT_FOUND || w == ERROR_PATH_NOT_FOUND)
        return PSMSGR_E_NODATA;
    if (w == ERROR_ACCESS_DENIED) {
        NTSTATUS st = RtlGetLastNtStatus();
        if (st == STATUS_DELETE_PENDING_)
            return PSMSGR_E_NODATA;
        if (st == STATUS_FILE_IS_A_DIRECTORY_)
            return fail_errno(ELOOP);
    }
    return fail(w);
}

/* ---- paths and options ---------------------------------------------------- */

/* UTF-8 to a new UTF-16 string. OK | INVAL (invalid UTF-8) | SYS. */
static int widen(const char *s, wchar_t **out)
{
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    if (n <= 0)
        return GetLastError() == ERROR_NO_UNICODE_TRANSLATION ? PSMSGR_E_INVAL
                                                              : fail(GetLastError());
    wchar_t *w = malloc((size_t)n * sizeof *w);
    if (w == NULL)
        return psmi_error_nomem();
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n) != n) {
        DWORD e = GetLastError();
        free(w);
        return fail(e);
    }
    *out = w;
    return PSMSGR_OK;
}

/* $PSMSGR_DIR as a new UTF-16 string, or NULL when unset or empty. OK | SYS. */
static int env_dir(wchar_t **out)
{
    *out = NULL;
    for (;;) {
        SetLastError(ERROR_SUCCESS);
        DWORD n = GetEnvironmentVariableW(L"PSMSGR_DIR", NULL, 0);
        if (n == 0) {
            DWORD e = GetLastError();
            return e == ERROR_ENVVAR_NOT_FOUND || e == ERROR_SUCCESS ? PSMSGR_OK : fail(e);
        }
        wchar_t *w = malloc((size_t)n * sizeof *w);
        if (w == NULL)
            return psmi_error_nomem();
        DWORD got = GetEnvironmentVariableW(L"PSMSGR_DIR", w, n);
        if (got > 0 && got < n) {
            *out = w;
            return PSMSGR_OK;
        }
        free(w);
        if (got == 0) /* empty, or removed in between */
            return PSMSGR_OK;
        /* changed in between and grew: try again */
    }
}

/* dir as the path every channel file is opened by (§9.1): absolute, resolved
 * once against the working directory of the moment, so that a later change
 * of it moves no handle; and verbatim (\\?\), so that an open names exactly
 * the file given, as enumerated by the sweep (Win32 normalization would strip
 * trailing dots and spaces). A \\?\ dir is kept as given. Takes dir: returns
 * it or frees it. OK | SYS. */
static int verbatim_dir(wchar_t *dir, wchar_t **out)
{
    if (wcsncmp(dir, L"\\\\?\\", 4) == 0) {
        *out = dir;
        return PSMSGR_OK;
    }
    /* Room for the full path at buf + 6, to become \\?\UNC\server\... */
    wchar_t *buf = NULL;
    DWORD n = GetFullPathNameW(dir, 0, NULL, NULL), got;
    for (;;) {
        if (n == 0)
            goto failed;
        wchar_t *grown = realloc(buf, ((size_t)n + 6) * sizeof *buf);
        if (grown == NULL) {
            free(buf);
            free(dir);
            return psmi_error_nomem();
        }
        buf = grown;
        if ((got = GetFullPathNameW(dir, n, buf + 6, NULL)) == 0)
            goto failed;
        if (got < n)
            break;
        n = got; /* the working directory changed in between and grew */
    }
    free(dir);

    wchar_t *full = buf + 6;
    if (wcsncmp(full, L"\\\\.\\", 4) == 0 || wcsncmp(full, L"\\\\?\\", 4) == 0) {
        full[2] = L'?'; /* a device path, or //?/: the same one, verbatim */
        wmemmove(buf, full, (size_t)got + 1);
    } else if (wcsncmp(full, L"\\\\", 2) == 0) {
        wmemcpy(buf, L"\\\\?\\UNC\\", 8); /* \\server\share: over its two backslashes */
    } else {
        wmemcpy(buf + 2, L"\\\\?\\", 4); /* C:\... */
        wmemmove(buf, buf + 2, (size_t)got + 5);
    }
    *out = buf;
    return PSMSGR_OK;

failed:;
    DWORD e = GetLastError();
    free(buf);
    free(dir);
    return fail(e);
}

int psmi_paths_init(psmi_paths *p, const char *explicit_dir, const char *name)
{
    wchar_t *dir;
    int rc = explicit_dir != NULL ? widen(explicit_dir, &dir) : env_dir(&dir);
    if (rc != PSMSGR_OK)
        return rc;
    if (dir == NULL) /* no default directory on Windows (§9.1) */
        return PSMSGR_E_INVAL;
    if ((rc = verbatim_dir(dir, &dir)) != PSMSGR_OK)
        return rc;

    /* A verbatim path keeps a doubled separator: add one only if missing. */
    size_t dlen = wcslen(dir), nlen = strlen(name); /* the name is ASCII */
    size_t sep = dir[dlen - 1] != L'\\';
    size_t base_len = sizeof "psmsgr." - 1 + nlen;
    size_t data_len = dlen + sep + base_len + sizeof ".state" - 1;
    size_t lock_len = dlen + sep + base_len + sizeof ".lock" - 1;
    wchar_t *buf = malloc((dlen + 1 + data_len + 1 + lock_len + 1) * sizeof *buf);
    if (buf == NULL) {
        free(dir);
        return psmi_error_nomem();
    }
    p->dir = buf;
    memcpy(p->dir, dir, (dlen + 1) * sizeof *buf);
    free(dir);

    wchar_t *d = p->dir + dlen + 1;
    p->data = d;
    memcpy(d, p->dir, dlen * sizeof *buf);
    d += dlen;
    if (sep)
        *d++ = L'\\';
    p->data_base = d;
    for (const char *s = "psmsgr."; *s != '\0'; ++s)
        *d++ = (wchar_t)*s;
    for (size_t i = 0; i < nlen; ++i)
        *d++ = (wchar_t)(unsigned char)name[i];
    wmemcpy(d, L".state", sizeof ".state");

    p->lock = p->data + data_len + 1;
    wmemcpy(p->lock, p->data, dlen + sep + base_len);
    wmemcpy(p->lock + dlen + sep + base_len, L".lock", sizeof ".lock");
    return PSMSGR_OK;
}

void psmi_paths_free(psmi_paths *p)
{
    free(p->dir);
}

bool psmi_mode_valid(uint32_t mode)
{
    return (mode & ~07777u) == 0; /* then ignored (§9.1) */
}

/* ---- files ---------------------------------------------------------------- */

#define SHARE_ALL (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)

/* Rejects a reparse point opened in place of a channel file (§9.1). On
 * failure h is closed. OK | SYS. */
static int check_not_reparse(HANDLE h)
{
    FILE_ATTRIBUTE_TAG_INFO tag;
    if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof tag)) {
        DWORD e = GetLastError();
        CloseHandle(h);
        return fail(e);
    }
    if (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        CloseHandle(h);
        return fail_errno(ELOOP);
    }
    return PSMSGR_OK;
}

/* Opens an existing file with `access`. OK | NODATA | SYS. */
static int open_existing(const wchar_t *path, DWORD access, HANDLE *out)
{
    HANDLE h = CreateFileW(path, access, SHARE_ALL, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return open_failed(GetLastError());
    int rc = check_not_reparse(h);
    if (rc == PSMSGR_OK)
        *out = h;
    return rc;
}

int psmi_file_open(const wchar_t *path, int how, psmi_file *f)
{
    DWORD access = how == PSMI_RW ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ;
    return open_existing(path, access, &f->h);
}

void psmi_file_close(psmi_file f)
{
    DWORD e = GetLastError();
    int en = errno;
    CloseHandle(f.h);
    SetLastError(e);
    errno = en;
}

static int file_identity(HANDLE h, psmi_identity *id)
{
    FILE_ID_INFO info;
    if (!GetFileInformationByHandleEx(h, FileIdInfo, &info, sizeof info))
        return fail(GetLastError());
    id->volume = info.VolumeSerialNumber;
    memcpy(id->file, info.FileId.Identifier, sizeof id->file);
    return PSMSGR_OK;
}

int psmi_file_stat(psmi_file f, psmi_identity *id, uint64_t *size, bool *regular)
{
    FILE_STANDARD_INFO st;
    if (!GetFileInformationByHandleEx(f.h, FileStandardInfo, &st, sizeof st))
        return fail(GetLastError());
    int rc = file_identity(f.h, id);
    if (rc != PSMSGR_OK)
        return rc;
    *size = st.EndOfFile.QuadPart > 0 ? (uint64_t)st.EndOfFile.QuadPart : 0;
    *regular = !st.Directory;
    return PSMSGR_OK;
}

/* Reads up to n bytes at offset 0. The handles are synchronous: the
 * OVERLAPPED only carries the offset. */
static BOOL read_at0(HANDLE h, void *buf, DWORD n, DWORD *got)
{
    OVERLAPPED ov = { 0 };
    return ReadFile(h, buf, n, got, &ov);
}

int psmi_file_read_prefix(psmi_file f, void *buf, size_t n, size_t *got)
{
    /* Through a view: ReadFile is not guaranteed to see what views of the
     * file see (MapViewOfFile), and a byte-range lock can refuse it. */
    LARGE_INTEGER size;
    if (!GetFileSizeEx(f.h, &size))
        return fail(GetLastError());
    if ((uint64_t)size.QuadPart < n)
        n = (size_t)size.QuadPart;
    *got = 0;
    if (n == 0) /* an empty file cannot be mapped */
        return PSMSGR_OK;
    void *v;
    int rc = psmi_map(f, n, PSMI_RO, false, &v);
    if (rc != PSMSGR_OK)
        return rc;
    memcpy(buf, v, n);
    psmi_unmap(v, n);
    *got = n;
    return PSMSGR_OK;
}

int psmi_path_identity(const wchar_t *path, psmi_identity *id)
{
    /* No access needed for the ID; backup semantics opens a directory too,
     * which has an identity of its own, as with lstat. */
    HANDLE h = CreateFileW(path, 0, SHARE_ALL, NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || delete_pending(e))
            return PSMSGR_E_NODATA;
        return fail(e);
    }
    int rc = file_identity(h, id);
    psmi_file_close((psmi_file){ h });
    return rc;
}

int psmi_map(psmi_file f, size_t size, int how, bool populate, void **out)
{
    HANDLE m =
        CreateFileMappingW(f.h, NULL, how == PSMI_RW ? PAGE_READWRITE : PAGE_READONLY, 0, 0, NULL);
    if (m == NULL)
        return fail(GetLastError());
    void *v = MapViewOfFile(m, how == PSMI_RW ? FILE_MAP_READ | FILE_MAP_WRITE : FILE_MAP_READ, 0,
                            0, size);
    DWORD e = v == NULL ? GetLastError() : 0;
    CloseHandle(m); /* the view keeps the mapping */
    if (v == NULL)
        return fail(e);
    if (populate) { /* in place of MAP_POPULATE (§9.4); a hint */
        WIN32_MEMORY_RANGE_ENTRY r = { .VirtualAddress = v, .NumberOfBytes = size };
        (void)PrefetchVirtualMemory(GetCurrentProcess(), 1, &r, 0);
    }
    *out = v;
    return PSMSGR_OK;
}

void psmi_unmap(void *addr, size_t size)
{
    (void)size;
    DWORD e = GetLastError();
    int en = errno;
    UnmapViewOfFile(addr);
    SetLastError(e);
    errno = en;
}

void (*psmi_test_delete_set)(void);

/* POSIX delete (§9.3): the name goes when h closes. */
static BOOL set_delete(HANDLE h)
{
    FILE_DISPOSITION_INFO_EX d = {
        .Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS,
    };
    return SetFileInformationByHandle(h, FileDispositionInfoEx, &d, sizeof d);
}

int psmi_unlink(const wchar_t *path)
{
    HANDLE h;
    int rc = open_existing(path, DELETE, &h);
    if (rc != PSMSGR_OK)
        return rc;
    if (!set_delete(h)) {
        DWORD e = GetLastError();
        CloseHandle(h);
        return fail(e);
    }
    if (psmi_test_delete_set != NULL)
        psmi_test_delete_set();
    CloseHandle(h); /* removes the name */
    return PSMSGR_OK;
}

/* ---- creating the data file ----------------------------------------------- */

/* How long a create that meets a delete-pending name retries (§9.1), every
 * millisecond or so: Sleep(1) can take a whole timer tick. */
#define PENDING_RETRY_NS UINT64_C(1000000000)

static int random_bytes(void *buf, ULONG n)
{
    NTSTATUS st = BCryptGenRandom(NULL, buf, n, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    return st == 0 ? PSMSGR_OK : fail(RtlNtStatusToDosError(st));
}

int psmi_tmp_create(const psmi_paths *p, uint32_t mode, uint64_t size, psmi_tmp *t)
{
    (void)mode;
    static const char alnum[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    size_t dlen = wcslen(p->data);
    wchar_t *tmp = malloc((dlen + sizeof ".tmp.XXXXXX") * sizeof *tmp);
    if (tmp == NULL)
        return psmi_error_nomem();
    wmemcpy(tmp, p->data, dlen);
    wmemcpy(tmp + dlen, L".tmp.", 5);
    tmp[dlen + 11] = L'\0';

    HANDLE h = INVALID_HANDLE_VALUE;
    int rc;
    for (int attempt = 0; attempt < 100; ++attempt) { /* a collision is rare */
        unsigned char r[6];
        if ((rc = random_bytes(r, sizeof r)) != PSMSGR_OK)
            goto fail;
        for (int i = 0; i < 6; ++i)
            tmp[dlen + 5 + (size_t)i] = (wchar_t)alnum[r[i] % (sizeof alnum - 1)];
        h = CreateFileW(tmp, GENERIC_READ | GENERIC_WRITE | DELETE, SHARE_ALL, NULL, CREATE_NEW,
                        FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE)
            break;
        DWORD e = GetLastError();
        if (e != ERROR_FILE_EXISTS && !delete_pending(e)) {
            rc = fail(e);
            goto fail;
        }
    }
    if (h == INVALID_HANDLE_VALUE) {
        rc = fail_errno(EEXIST);
        goto fail;
    }

    /* Uncompressed, whatever the directory would have it inherit (§9.3). A
     * file system without compression cannot compress it later either. */
    USHORT none = COMPRESSION_FORMAT_NONE;
    DWORD unused;
    if (!DeviceIoControl(h, FSCTL_SET_COMPRESSION, &none, sizeof none, NULL, 0, &unused, NULL)) {
        DWORD e = GetLastError();
        if (e != ERROR_INVALID_FUNCTION && e != ERROR_NOT_SUPPORTED) {
            rc = fail(e);
            goto discard;
        }
    }
    /* Allocates it: a full volume fails here (§9.3). */
    FILE_END_OF_FILE_INFO eof = { .EndOfFile.QuadPart = (LONGLONG)size };
    if (!SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof eof)) {
        rc = fail(GetLastError());
        goto discard;
    }
    if ((rc = file_identity(h, &t->id)) != PSMSGR_OK)
        goto discard;
    t->f.h = h;
    t->name = tmp;
    return PSMSGR_OK;

discard:;
    DWORD e = GetLastError();
    (void)set_delete(h);
    CloseHandle(h);
    SetLastError(e);
    errno = (int)e;
fail:
    free(tmp);
    return rc;
}

int psmi_tmp_install(psmi_tmp *t, const psmi_paths *p)
{
    size_t len = wcslen(p->data);
    size_t size = offsetof(FILE_RENAME_INFO, FileName) + (len + 1) * sizeof(wchar_t);
    FILE_RENAME_INFO *ri = calloc(1, size);
    if (ri == NULL)
        return psmi_error_nomem();
    ri->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
    ri->FileNameLength = (DWORD)(len * sizeof(wchar_t));
    wmemcpy(ri->FileName, p->data, len + 1);

    int rc = PSMSGR_OK;
    uint64_t give_up = psmi_mono_ns() + PENDING_RETRY_NS;
    for (;;) {
        if (SetFileInformationByHandle(t->f.h, FileRenameInfoEx, ri, (DWORD)size))
            break;
        DWORD e = GetLastError();
        if (!delete_pending(e) || psmi_mono_ns() >= give_up) {
            rc = fail(e);
            break;
        }
        Sleep(1);
    }
    free(ri);
    return rc;
}

void psmi_tmp_close(psmi_tmp *t, bool discard)
{
    DWORD e = GetLastError();
    int en = errno;
    if (discard)
        (void)set_delete(t->f.h);
    CloseHandle(t->f.h);
    free(t->name);
    SetLastError(e);
    errno = en;
}

void psmi_tmp_sweep(const psmi_paths *p)
{
    size_t dlen = wcslen(p->data);
    size_t blen = wcslen(p->data_base);
    wchar_t *pattern = malloc((dlen + sizeof ".tmp.XXXXXX") * sizeof *pattern);
    if (pattern == NULL)
        return; /* best effort */
    wmemcpy(pattern, p->data, dlen);
    wmemcpy(pattern + dlen, L".tmp.*", sizeof ".tmp.*");

    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileExW(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            const wchar_t *n = fd.cFileName;
            /* The pattern also matches short names: check the long one. */
            if (wcsncmp(n, p->data_base, blen) != 0 || wcsncmp(n + blen, L".tmp.", 5) != 0)
                continue;
            const wchar_t *suffix = n + blen + 5;
            if (wcslen(suffix) != 6 || wcschr(suffix, L'.') != NULL)
                continue;
            wmemcpy(pattern + dlen, suffix - 5, 12); /* .tmp.XXXXXX and NUL */
            (void)psmi_unlink(pattern);
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    free(pattern);
}

/* ---- writer lock ---------------------------------------------------------- */

int psmi_lock_open(const wchar_t *path, uint32_t mode, psmi_file *f)
{
    (void)mode;
    const DWORD access = GENERIC_READ | GENERIC_WRITE | DELETE; /* DELETE: §7 */
    uint64_t give_up = psmi_mono_ns() + PENDING_RETRY_NS;
    for (;;) {
        HANDLE h = CreateFileW(path, access, SHARE_ALL, NULL, CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            f->h = h;
            return PSMSGR_OK;
        }
        DWORD e = GetLastError();
        if (e == ERROR_FILE_EXISTS) {
            int rc = open_existing(path, access, &f->h);
            if (rc != PSMSGR_E_NODATA)
                return rc;
            continue; /* unlinked in between, or its deletion is pending */
        }
        if (!delete_pending(e)) {
            int rc = open_failed(e); /* a missing directory is an error here */
            return rc == PSMSGR_E_NODATA ? fail(e) : rc;
        }
        if (psmi_mono_ns() >= give_up)
            return fail_errno(EACCES);
        Sleep(1);
    }
}

/* Byte 0, length 1 (§9.2). */
int psmi_lock_try(psmi_file f)
{
    OVERLAPPED ov = { 0 };
    if (LockFileEx(f.h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov))
        return PSMSGR_OK;
    DWORD e = GetLastError();
    return e == ERROR_LOCK_VIOLATION ? PSMSGR_E_WRITER_EXISTS : fail(e);
}

int psmi_lock_remove(psmi_file f, const wchar_t *path)
{
    (void)path; /* through the handle that holds the lock (§9.3) */
    return set_delete(f.h) ? PSMSGR_OK : fail(GetLastError());
}

int psmi_lock_probe(const wchar_t *path)
{
    HANDLE h;
    int rc = open_existing(path, GENERIC_READ, &h);
    if (rc != PSMSGR_OK)
        return rc == PSMSGR_E_NODATA ? 0 : rc;
    /* Never acquires the lock (§9.2); the file may be empty. */
    unsigned char b;
    DWORD got;
    BOOL ok = read_at0(h, &b, 1, &got);
    DWORD e = ok ? ERROR_SUCCESS : GetLastError();
    CloseHandle(h);
    if (ok || e == ERROR_HANDLE_EOF)
        return 0;
    return e == ERROR_LOCK_VIOLATION ? 1 : fail(e);
}

/* ---- notify and wait (§9.5) ----------------------------------------------- */

static wchar_t *hex(wchar_t *out, uint64_t v, int digits)
{
    for (int i = digits - 1; i >= 0; --i, v >>= 4)
        out[i] = L"0123456789abcdef"[v & 0xf];
    return out + digits;
}

void (*psmi_test_wait_point)(int point, uint32_t n);
void (*psmi_test_notified)(uint32_t m);

/* psmsgr.<volume>.<file id>.<n>, without "Global\", not terminated. */
void psmi_event_name(wchar_t *out, const psmi_identity *id, uint32_t n)
{
    wmemcpy(out, L"psmsgr.", 7);
    wchar_t *d = hex(out + 7, id->volume, 16);
    *d++ = L'.';
    for (size_t i = 0; i < sizeof id->file; ++i)
        d = hex(d, id->file[i], 2);
    *d++ = L'.';
    hex(d, n, 8);
}

#define EVENT_N_AT (PSMI_EVENT_NAME_LEN - 8)

/* A self-relative security descriptor whose DACL grants Everyone (S-1-1-0)
 * SYNCHRONIZE | EVENT_MODIFY_STATE, and nothing else to anyone. */
static const struct {
    SECURITY_DESCRIPTOR_RELATIVE sd;
    ACL acl;
    ACCESS_ALLOWED_ACE ace; /* its SidStart is the SID's first 4 bytes */
    DWORD sid_rest[2];
} everyone_sd = {
    .sd = { .Revision = SECURITY_DESCRIPTOR_REVISION,
            .Control = SE_DACL_PRESENT | SE_SELF_RELATIVE,
            .Dacl = sizeof(SECURITY_DESCRIPTOR_RELATIVE) },
    .acl = { .AclRevision = ACL_REVISION,
             .AclSize = sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) + 2 * sizeof(DWORD),
             .AceCount = 1 },
    .ace = { .Header = { .AceType = ACCESS_ALLOWED_ACE_TYPE,
                         .AceSize = sizeof(ACCESS_ALLOWED_ACE) + 2 * sizeof(DWORD) },
             .Mask = SYNCHRONIZE | EVENT_MODIFY_STATE,
             .SidStart = 0x00000101 }, /* revision 1, 1 subauthority, authority 0.0.0.0.0. */
    .sid_rest = { 0x01000000, 0 },     /* ...1 (world), subauthority 0 */
};
_Static_assert(sizeof everyone_sd == 48, "security descriptor layout");

int psmi_waker_init(psmi_waker *wk, const psmi_identity *id)
{
    UNICODE_STRING dir = { .Length = sizeof L"\\BaseNamedObjects" - sizeof(wchar_t),
                           .MaximumLength = sizeof L"\\BaseNamedObjects",
                           .Buffer = (wchar_t *)L"\\BaseNamedObjects" };
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &dir, 0, NULL, NULL);
    NTSTATUS st = NtOpenDirectoryObject(&wk->dir, DIRECTORY_TRAVERSE_, &oa);
    if (!NT_SUCCESS(st))
        return fail(RtlNtStatusToDosError(st));
    psmi_event_name(wk->name, id, 0);
    return PSMSGR_OK;
}

void psmi_waker_fini(psmi_waker *wk)
{
    DWORD e = GetLastError();
    int en = errno;
    NtClose(wk->dir);
    SetLastError(e);
    errno = en;
}

/* Sets the event of value m if a waiter made it; anything else is ignored
 * (§9.5): the waiters then see the change at the end of their slice. */
void psmi_notify(psmi_waker *wk, uint32_t *notify)
{
    uint32_t m = __atomic_fetch_add(notify, 1, __ATOMIC_SEQ_CST); /* waiters sleep on m */
    if (psmi_test_notified != NULL)
        psmi_test_notified(m);
    hex(wk->name + EVENT_N_AT, m, 8);
    UNICODE_STRING name = { .Length = sizeof wk->name,
                            .MaximumLength = sizeof wk->name,
                            .Buffer = wk->name };
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &name, 0, wk->dir, NULL);
    HANDLE h;
    if (NT_SUCCESS(NtOpenEvent(&h, EVENT_MODIFY_STATE, &oa))) {
        SetEvent(h);
        NtClose(h);
    }
}

void psmi_notify_file(const psmi_identity *id, uint32_t *notify)
{
    DWORD e = GetLastError();
    int en = errno;
    uint32_t m = __atomic_fetch_add(notify, 1, __ATOMIC_SEQ_CST);
    wchar_t name[7 + PSMI_EVENT_NAME_LEN + 1];
    wmemcpy(name, L"Global\\", 7);
    psmi_event_name(name + 7, id, m);
    name[7 + PSMI_EVENT_NAME_LEN] = L'\0';
    HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
    if (h != NULL) {
        SetEvent(h);
        CloseHandle(h);
    }
    SetLastError(e);
    errno = en;
}

#define QUIET_NS UINT64_C(10000000) /* after a wake by someone else (§9.7) */

static DWORD ceil_ms(uint64_t ns)
{
    uint64_t ms = (ns + 999999u) / 1000000u;
    return ms >= INFINITE ? INFINITE - 1 : (DWORD)ms;
}

int psmi_wait(const psmi_identity *id, const uint32_t *notify, uint32_t expected,
              uint64_t timeout_ns)
{
    uint64_t start = psmi_mono_ns();
    wchar_t name[7 + PSMI_EVENT_NAME_LEN + 1];
    wmemcpy(name, L"Global\\", 7);
    psmi_event_name(name + 7, id, expected);
    name[7 + PSMI_EVENT_NAME_LEN] = L'\0';
    SECURITY_ATTRIBUTES sa = { .nLength = sizeof sa, .lpSecurityDescriptor = (void *)&everyone_sd };
    if (psmi_test_wait_point != NULL)
        psmi_test_wait_point(PSMI_TEST_BEFORE_CREATE, expected);
    HANDLE h = CreateEventExW(&sa, name, CREATE_EVENT_MANUAL_RESET, SYNCHRONIZE);
    if (h == NULL)
        return fail(GetLastError());
    if (psmi_test_wait_point != NULL)
        psmi_test_wait_point(PSMI_TEST_BEFORE_RECHECK, expected);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint64_t spent = psmi_mono_ns() - start; /* the sleep ends on time */
    if (__atomic_load_n(notify, __ATOMIC_RELAXED) != expected || spent >= timeout_ns) {
        CloseHandle(h);
        return PSMSGR_OK; /* the caller checks again */
    }
    if (psmi_test_wait_point != NULL)
        psmi_test_wait_point(PSMI_TEST_BEFORE_SLEEP, expected);
    DWORD r = WaitForSingleObject(h, ceil_ms(timeout_ns - spent));
    DWORD err = r == WAIT_FAILED ? GetLastError() : 0; /* before CloseHandle can change it */
    CloseHandle(h);
    if (r == WAIT_FAILED)
        return fail(err);
    if (r == WAIT_TIMEOUT) {
        if (psmi_test_wait_point != NULL)
            psmi_test_wait_point(PSMI_TEST_TIMED_OUT, expected);
        return PSMSGR_E_TIMEOUT;
    }
    if (__atomic_load_n(notify, __ATOMIC_ACQUIRE) == expected) { /* set by someone else */
        spent = psmi_mono_ns() - start;
        if (spent < timeout_ns)
            (void)psmi_sleep_ns(timeout_ns - spent < QUIET_NS ? timeout_ns - spent : QUIET_NS);
    }
    return PSMSGR_OK;
}

int psmi_sleep_ns(uint64_t ns)
{
    Sleep(ceil_ms(ns)); /* not alertable: never interrupted (§9.5) */
    return PSMSGR_OK;
}

void psmi_yield(void)
{
    (void)SwitchToThread();
}

/* ---- misc ----------------------------------------------------------------- */

int psmi_random_u32(uint32_t *out)
{
    return random_bytes(out, sizeof *out);
}

uint32_t psmi_pid(void)
{
    return (uint32_t)GetCurrentProcessId();
}
