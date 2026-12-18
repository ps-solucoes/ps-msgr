/* SPDX-License-Identifier: Apache-2.0 */
/* Helpers for the state channel tests: a private channel directory per test,
 * raw access to channel files, threads and child processes, on Linux and on
 * Windows (spec/build-and-test.md, Windows: Tests). Paths are UTF-8; on
 * Windows the helpers convert them and call the wide API, never the ANSI
 * code page. */
#ifndef PSMSGR_STATE_UTIL_H
#define PSMSGR_STATE_UTIL_H

#include <psmsgr/state.h>

#include "layout.h"
#include "test.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <process.h>
#include <wchar.h>
#include <windows.h>
#include <winioctl.h>
#else
#include <fcntl.h>
#include <ftw.h>
#include <pthread.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

#define CHAN "chan"

static char test_dir[512];

#ifdef _WIN32

#define SHARE_ALL (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)

/* A file name outside every ANSI code page (UTF-8). */
#define NON_ASCII_NAME "d\xc3\xadr-\xe6\x97\xa5\xe6\x9c\xac"

/* A UTF-8 path as UTF-16, in one of a few rotating buffers. */
static inline const wchar_t *wpath(const char *path)
{
    static wchar_t bufs[4][1024];
    static unsigned next;
    wchar_t *b = bufs[next++ % 4];
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, b, 1024) <= 0)
        b[0] = L'\0';
    return b;
}

/* A file or directory itself, never what a reparse point names. */
static inline HANDLE open_raw(const char *path, DWORD access)
{
    return CreateFileW(wpath(path), access, SHARE_ALL, NULL, OPEN_EXISTING,
                       FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
}

/* POSIX deletion: the name goes at once, even while the file is open or
 * mapped, as unlink does on Linux. */
static inline bool delete_handle(HANDLE h)
{
    FILE_DISPOSITION_INFO_EX d = { FILE_DISPOSITION_FLAG_DELETE |
                                   FILE_DISPOSITION_FLAG_POSIX_SEMANTICS |
                                   FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE };
    return SetFileInformationByHandle(h, FileDispositionInfoEx, &d, sizeof d) != 0;
}

static inline int remove_tree(const wchar_t *path)
{
    size_t len = wcslen(path);
    wchar_t *pattern = malloc((len + 3) * sizeof *pattern);
    if (pattern == NULL)
        return -1;
    wmemcpy(pattern, path, len);
    wmemcpy(pattern + len, L"\\*", 3);
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileExW(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
                continue;
            size_t n = wcslen(fd.cFileName);
            wchar_t *child = malloc((len + 1 + n + 1) * sizeof *child);
            if (child == NULL)
                continue;
            wmemcpy(child, path, len);
            child[len] = L'\\';
            wmemcpy(child + len + 1, fd.cFileName, n + 1);
            bool dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (dir && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                (void)remove_tree(child);
            else if (dir)
                (void)RemoveDirectoryW(child); /* a junction or directory link: not its target */
            else {
                HANDLE h = CreateFileW(child, DELETE, SHARE_ALL, NULL, OPEN_EXISTING,
                                       FILE_FLAG_OPEN_REPARSE_POINT, NULL);
                if (h != INVALID_HANDLE_VALUE) {
                    (void)delete_handle(h);
                    CloseHandle(h);
                }
            }
            free(child);
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    free(pattern);
    return RemoveDirectoryW(path) ? 0 : -1;
}

/* Fixture: every test gets a fresh channel directory under %TEMP%. */
static inline int make_test_dir(void **state)
{
    (void)state;
    static unsigned counter;
    wchar_t base[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH + 1, base);
    if (n == 0 || n > MAX_PATH)
        return -1;
    char base8[3 * MAX_PATH + 1];
    if (WideCharToMultiByte(CP_UTF8, 0, base, -1, base8, sizeof base8, NULL, NULL) <= 0)
        return -1;
    for (int attempt = 0; attempt < 100; ++attempt) {
        snprintf(test_dir, sizeof test_dir, "%spsmsgr-test-%lu-%u-%lu", base8,
                 (unsigned long)GetCurrentProcessId(), counter++, (unsigned long)GetTickCount());
        if (CreateDirectoryW(wpath(test_dir), NULL))
            return 0;
        if (GetLastError() != ERROR_ALREADY_EXISTS)
            break;
    }
    fprintf(stderr, "make_test_dir: error %lu\n", (unsigned long)GetLastError());
    return -1;
}

static inline int remove_test_dir(void **state)
{
    (void)state;
    /* Verbatim, so that what is enumerated is removed by its exact name
     * (a "sub " would otherwise name "sub"). test_dir is absolute. */
    char root[sizeof test_dir + 4];
    snprintf(root, sizeof root, "\\\\?\\%s", test_dir);
    (void)remove_tree(wpath(root));
    (void)SetEnvironmentVariableW(L"PSMSGR_DIR", NULL); /* see the Linux version */
    return 0;
}

static inline void set_env(const char *name, const char *value)
{
    wchar_t w[64];
    if (MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 64) > 0)
        (void)SetEnvironmentVariableW(w, wpath(value));
}

static inline void unset_env(const char *name)
{
    wchar_t w[64];
    if (MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 64) > 0)
        (void)SetEnvironmentVariableW(w, NULL);
}

static inline uint32_t process_id(void)
{
    return (uint32_t)GetCurrentProcessId();
}

static inline bool path_exists(const char *path)
{
    return GetFileAttributesW(wpath(path)) != INVALID_FILE_ATTRIBUTES;
}

static inline int remove_file(const char *path)
{
    HANDLE h = open_raw(path, DELETE);
    if (h == INVALID_HANDLE_VALUE)
        return -1;
    bool ok = delete_handle(h);
    CloseHandle(h);
    return ok ? 0 : -1;
}

/* The file's identity (its NTFS file id, folded), or 0 when missing. */
static inline uint64_t file_id(const char *path)
{
    HANDLE h = open_raw(path, 0);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    FILE_ID_INFO info;
    uint64_t id = 0;
    if (GetFileInformationByHandleEx(h, FileIdInfo, &info, sizeof info)) {
        uint64_t half[2];
        memcpy(half, info.FileId.Identifier, sizeof half);
        id = half[0] ^ half[1] ^ info.VolumeSerialNumber;
    }
    CloseHandle(h);
    return id;
}

static inline int64_t file_size(const char *path)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(wpath(path), GetFileExInfoStandard, &a))
        return -1;
    return (int64_t)(((uint64_t)a.nFileSizeHigh << 32) | a.nFileSizeLow);
}

/* An open channel file, read as the library reads it: through a view (a view
 * is not guaranteed coherent with ReadFile and WriteFile). */
typedef HANDLE raw_file;
#define RAW_NONE INVALID_HANDLE_VALUE

static inline raw_file raw_open(const char *path, bool write)
{
    return open_raw(path, write ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ);
}

static inline void raw_close(raw_file f)
{
    if (f != RAW_NONE)
        CloseHandle(f);
}

static inline int raw_io(raw_file f, void *buf, size_t n, uint64_t off, bool write)
{
    LARGE_INTEGER size;
    if (f == RAW_NONE || !GetFileSizeEx(f, &size) || off + n > (uint64_t)size.QuadPart || n == 0)
        return -1;
    HANDLE m = CreateFileMappingW(f, NULL, write ? PAGE_READWRITE : PAGE_READONLY, 0, 0, NULL);
    if (m == NULL)
        return -1;
    unsigned char *v = MapViewOfFile(m, write ? FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, 0);
    CloseHandle(m);
    if (v == NULL)
        return -1;
    if (write)
        memcpy(v + off, buf, n);
    else
        memcpy(buf, v + off, n);
    UnmapViewOfFile(v);
    return 0;
}

/* Replaces `path` with a new file holding data (never in place: readers
 * still mapping the old one keep it). */
static inline int write_file(const char *path, const void *data, size_t n)
{
    char tmp[700];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    HANDLE h = CreateFileW(wpath(tmp), GENERIC_WRITE | DELETE, SHARE_ALL, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return -1;
    DWORD put = 0;
    bool ok = n == 0 || (WriteFile(h, data, (DWORD)n, &put, NULL) && put == n);
    const wchar_t *target = wpath(path);
    size_t len = wcslen(target);
    size_t size = offsetof(FILE_RENAME_INFO, FileName) + (len + 1) * sizeof(wchar_t);
    FILE_RENAME_INFO *ri = calloc(1, size);
    ok = ok && ri != NULL;
    if (ok) {
        ri->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
        ri->FileNameLength = (DWORD)(len * sizeof(wchar_t));
        wmemcpy(ri->FileName, target, len + 1);
        ok = SetFileInformationByHandle(h, FileRenameInfoEx, ri, (DWORD)size) != 0;
    }
    if (!ok)
        (void)delete_handle(h);
    free(ri);
    CloseHandle(h);
    return ok ? 0 : -1;
}

static inline int make_dir(const char *path)
{
    return CreateDirectoryW(wpath(path), NULL) ? 0 : -1;
}

static inline int remove_dir(const char *path)
{
    return RemoveDirectoryW(wpath(path)) ? 0 : -1;
}

static inline int create_file(const char *path)
{
    HANDLE h = CreateFileW(wpath(path), GENERIC_WRITE, SHARE_ALL, NULL, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return -1;
    CloseHandle(h);
    return 0;
}

/* 0, or -1 with the error in GetLastError (ERROR_PRIVILEGE_NOT_HELD where
 * the account cannot create symbolic links). */
static inline int make_symlink(const char *target, const char *link)
{
    wchar_t t[1024];
    wcscpy(t, wpath(target));
    return CreateSymbolicLinkW(wpath(link), t, SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) ? 0
                                                                                             : -1;
}

static inline void sleep_ms(unsigned ms)
{
    Sleep(ms);
}

/* ---- threads ---------------------------------------------------------------- */

typedef struct test_thread {
    HANDLE h;
    void (*fn)(void *);
    void *arg;
} test_thread;

static inline unsigned __stdcall thread_main(void *arg)
{
    test_thread *t = arg;
    t->fn(t->arg);
    return 0;
}

/* `t` must outlive the thread. */
static inline int thread_start(test_thread *t, void (*fn)(void *), void *arg)
{
    t->fn = fn;
    t->arg = arg;
    t->h = (HANDLE)_beginthreadex(NULL, 0, thread_main, t, 0, NULL);
    return t->h != NULL ? 0 : -1;
}

static inline void thread_join(test_thread *t)
{
    WaitForSingleObject(t->h, INFINITE);
    CloseHandle(t->h);
}

#else /* Linux */

static inline int remove_entry(const char *path, const struct stat *sb, int flag, struct FTW *ftw)
{
    (void)sb, (void)flag, (void)ftw;
    return remove(path);
}

/* Fixture: every test gets a fresh channel directory. Teardown also runs
 * after a failed assertion. */
static inline int make_test_dir(void **state)
{
    (void)state;
    const char *base = getenv("TMPDIR");
    if (base == NULL || base[0] == '\0')
        base = "/tmp";
    snprintf(test_dir, sizeof test_dir, "%s/psmsgr-test-XXXXXX", base);
    if (mkdtemp(test_dir) == NULL) {
        perror("mkdtemp");
        return -1;
    }
    return 0;
}

static inline int remove_test_dir(void **state)
{
    (void)state;
    (void)nftw(test_dir, remove_entry, 16, FTW_DEPTH | FTW_PHYS);
    unsetenv("PSMSGR_DIR"); /* set by some tests; a failed one skips its own unsetenv */
    return 0;
}

static inline void set_env(const char *name, const char *value)
{
    setenv(name, value, 1);
}

static inline void unset_env(const char *name)
{
    unsetenv(name);
}

static inline uint32_t process_id(void)
{
    return (uint32_t)getpid();
}

static inline bool path_exists(const char *path)
{
    return access(path, F_OK) == 0;
}

static inline int remove_file(const char *path)
{
    return unlink(path);
}

/* The file's identity (its inode), or 0 when missing. */
static inline uint64_t file_id(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0 ? (uint64_t)st.st_ino : 0;
}

static inline int64_t file_size(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (int64_t)st.st_size : -1;
}

typedef int raw_file;
#define RAW_NONE (-1)

static inline raw_file raw_open(const char *path, bool write)
{
    return open(path, (write ? O_RDWR : O_RDONLY) | O_CLOEXEC);
}

static inline void raw_close(raw_file f)
{
    if (f >= 0)
        close(f);
}

static inline int raw_io(raw_file f, void *buf, size_t n, uint64_t off, bool write)
{
    ssize_t done = write ? pwrite(f, buf, n, (off_t)off) : pread(f, buf, n, (off_t)off);
    return done == (ssize_t)n ? 0 : -1;
}

/* Replaces `path` with a new file (never truncates in place: that raises
 * SIGBUS in readers still mapping the old one). */
static inline int write_file(const char *path, const void *data, size_t n)
{
    char tmp[700];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    int fd = open(tmp, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
    int rc =
        fd >= 0 && (n == 0 || write(fd, data, n) == (ssize_t)n) && rename(tmp, path) == 0 ? 0 : -1;
    if (fd >= 0)
        close(fd);
    return rc;
}

static inline int make_dir(const char *path)
{
    return mkdir(path, 0700);
}

static inline int remove_dir(const char *path)
{
    return rmdir(path);
}

static inline int create_file(const char *path)
{
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    close(fd);
    return 0;
}

static inline int make_symlink(const char *target, const char *link)
{
    return symlink(target, link);
}

static inline void sleep_ms(unsigned ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

/* ---- threads ---------------------------------------------------------------- */

typedef struct test_thread {
    pthread_t t;
    void (*fn)(void *);
    void *arg;
} test_thread;

static inline void *thread_main(void *arg)
{
    test_thread *t = arg;
    t->fn(t->arg);
    return NULL;
}

/* `t` must outlive the thread. */
static inline int thread_start(test_thread *t, void (*fn)(void *), void *arg)
{
    t->fn = fn;
    t->arg = arg;
    return pthread_create(&t->t, NULL, thread_main, t) == 0 ? 0 : -1;
}

static inline void thread_join(test_thread *t)
{
    pthread_join(t->t, NULL);
}

#endif

#define TEST(test_fn) cmocka_unit_test_setup_teardown(test_fn, make_test_dir, remove_test_dir)

/* <test_dir>/psmsgr.<name><suffix>, in one of a few rotating buffers. */
static inline const char *chan_path(const char *name, const char *suffix)
{
    static char bufs[4][640];
    static unsigned next;
    char *b = bufs[next++ % 4];
    snprintf(b, sizeof bufs[0], "%s/psmsgr.%s%s", test_dir, name, suffix);
    return b;
}

static inline const char *data_path(const char *name)
{
    return chan_path(name, ".state");
}
static inline const char *lock_path(const char *name)
{
    return chan_path(name, ".lock");
}

static inline psmsgr_state_options make_opts(uint32_t capacity, uint32_t slots, uint32_t flags)
{
    psmsgr_state_options o;
    psmsgr_state_options_init(&o);
    o.capacity = capacity;
    o.slot_count = slots;
    o.flags = flags;
    o.dir = test_dir;
    return o;
}

static inline int open_writer(const char *name, uint32_t capacity, uint32_t slots, uint32_t flags,
                              psmsgr_state_writer **w)
{
    psmsgr_state_options o = make_opts(capacity, slots, flags);
    return psmsgr_state_writer_open(name, &o, w);
}

static inline psmsgr_state_reader *open_reader(const char *name)
{
    psmsgr_state_reader *r = NULL;
    if (psmsgr_state_reader_open(name, test_dir, &r) != PSMSGR_OK)
        return NULL;
    return r;
}

static inline int publish_str(psmsgr_state_writer *w, const char *s, uint32_t *gen)
{
    return psmsgr_state_publish(w, s, (uint32_t)strlen(s), gen);
}

/* The generation n publishes after `gen`. A new file starts at a random one,
 * so tests compare relative to the first; this wraps like the writer. */
static inline uint32_t gen_after(uint32_t gen, uint32_t n)
{
    while (n-- > 0)
        gen = gen == UINT32_MAX ? 1 : gen + 1;
    return gen;
}

/* Reads the latest value as a string; returns the read's result code. */
static inline int read_str(psmsgr_state_reader *r, char *buf, uint32_t size,
                           psmsgr_state_info *info)
{
    int rc = psmsgr_state_read(r, buf, size - 1, info);
    buf[rc == PSMSGR_OK ? info->length : 0] = '\0';
    return rc;
}

/* ---- raw file access ------------------------------------------------------ */

static inline int raw_read(const char *path, void *buf, size_t n, uint64_t off)
{
    raw_file f = raw_open(path, false);
    int rc = raw_io(f, buf, n, off, false);
    raw_close(f);
    return rc;
}

static inline int raw_write(const char *path, const void *buf, size_t n, uint64_t off)
{
    raw_file f = raw_open(path, true);
    int rc = raw_io(f, (void *)buf, n, off, true);
    raw_close(f);
    return rc;
}

static inline int raw_header(const char *name, psmi_header *h)
{
    return raw_read(data_path(name), h, sizeof *h, 0);
}

static inline uint32_t raw_slot_seq(const char *name, uint32_t slot)
{
    psmi_header h;
    uint32_t seq = 0xDEADBEEF;
    if (raw_header(name, &h) == 0)
        (void)raw_read(data_path(name), &seq, sizeof seq,
                       PSMI_HEADER_SIZE + (uint64_t)slot * h.slot_stride);
    return seq;
}

/* ---- time ------------------------------------------------------------------- */

static inline uint64_t elapsed_ms(uint64_t since_ns)
{
    return (psmsgr_now_ns() - since_ns) / 1000000u;
}

/* ---- child processes ---------------------------------------------------------- */

/* Another process running fn, which reports its result and then waits to be
 * killed. fn must not use cmocka assertions. A child that outlives a failed
 * test is killed when the test program exits, so it cannot keep ctest
 * waiting. On Linux the child is a fork; on Windows it is the test program
 * itself, started in child mode: main() passes its arguments and the
 * program's child functions to child_dispatch first. */
typedef int (*child_fn)(void);
typedef struct child_entry {
    const char *name;
    child_fn fn;
} child_entry;
#define CHILD_ENTRY(fn) { #fn, fn }
#define child_start(fn) child_start_(fn, #fn)

#ifdef _WIN32

typedef struct child {
    HANDLE process;
    HANDLE pipe; /* read end: the child's result */
} child;

/* Children are in a job that kills them when the test program exits. */
static inline HANDLE child_job(void)
{
    static HANDLE job;
    if (job == NULL) {
        job = CreateJobObjectW(NULL, NULL);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = { 0 };
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (job != NULL &&
            !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li)) {
            CloseHandle(job); /* without the limit it is no use: start no child */
            job = NULL;
        }
    }
    return job;
}

static inline child child_start_(child_fn fn, const char *name)
{
    (void)fn;
    child c = { NULL, NULL };
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0))
        return c;
    (void)SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    /* The pipe's write end is the only handle the child inherits. */
    SIZE_T size = 0;
    (void)InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = malloc(size);
    wchar_t exe[MAX_PATH + 1], cmd[MAX_PATH + 128];
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH + 1);
    bool ok = attrs != NULL && n > 0 && n <= MAX_PATH &&
              InitializeProcThreadAttributeList(attrs, 1, 0, &size) &&
              UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &wr, sizeof wr,
                                        NULL, NULL);
    PROCESS_INFORMATION pi = { 0 };
    if (ok) {
        swprintf(cmd, sizeof cmd / sizeof *cmd, L"\"%ls\" --psmsgr-child %hs %llu", exe, name,
                 (unsigned long long)(uintptr_t)wr);
        set_env("PSMSGR_TEST_DIR", test_dir);
        STARTUPINFOEXW si = { 0 };
        si.StartupInfo.cb = sizeof si;
        si.lpAttributeList = attrs;
        fflush(NULL);
        ok = CreateProcessW(exe, cmd, NULL, NULL, TRUE,
                            CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, NULL, NULL,
                            &si.StartupInfo, &pi) != 0;
        unset_env("PSMSGR_TEST_DIR");
    }
    if (attrs != NULL) {
        DeleteProcThreadAttributeList(attrs);
        free(attrs);
    }
    CloseHandle(wr);
    if (!ok) {
        CloseHandle(rd);
        return c;
    }
    HANDLE job = child_job();
    if (job == NULL || !AssignProcessToJobObject(job, pi.hProcess)) {
        TerminateProcess(pi.hProcess, 3);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CloseHandle(rd);
        return c;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    c.process = pi.hProcess;
    c.pipe = rd;
    return c;
}

/* In a child: the pipe its result goes to. */
static HANDLE child_out;

/* In a child: sends `n` bytes to the parent before the result. */
static inline bool child_send(const void *p, size_t n)
{
    DWORD put;
    return WriteFile(child_out, p, (DWORD)n, &put, NULL) && put == n;
}

/* Receives what the child sent with child_send, before child_result. */
static inline bool child_recv(const child *c, void *p, size_t n)
{
    for (size_t got = 0; got < n;) {
        DWORD k = 0;
        if (c->pipe == NULL || !ReadFile(c->pipe, (char *)p + got, (DWORD)(n - got), &k, NULL) ||
            k == 0)
            return false;
        got += k;
    }
    return true;
}

/* In child mode, runs the named function and never returns; otherwise
 * returns at once. */
static inline void child_dispatch(int argc, char **argv, const child_entry *entries, size_t n)
{
    if (argc != 4 || strcmp(argv[1], "--psmsgr-child") != 0)
        return;
    wchar_t dir[sizeof test_dir];
    DWORD len = GetEnvironmentVariableW(L"PSMSGR_TEST_DIR", dir, sizeof test_dir);
    if (len == 0 || len >= sizeof test_dir ||
        WideCharToMultiByte(CP_UTF8, 0, dir, -1, test_dir, sizeof test_dir, NULL, NULL) <= 0)
        ExitProcess(3);
    child_out = (HANDLE)(uintptr_t)strtoull(argv[3], NULL, 10);
    for (size_t i = 0; i < n; ++i) {
        if (strcmp(argv[2], entries[i].name) == 0) {
            int rc = entries[i].fn();
            if (!child_send(&rc, sizeof rc))
                ExitProcess(3);
            /* Nothing follows the result: a parent that expected more sees
             * the end of the pipe, not a child that never writes. */
            CloseHandle(child_out);
            for (;;)
                Sleep(INFINITE);
        }
    }
    ExitProcess(3);
}

static inline int child_result(const child *c)
{
    int rc;
    DWORD got = 0;
    if (c->pipe == NULL || !ReadFile(c->pipe, &rc, sizeof rc, &got, NULL) || got != sizeof rc)
        return INT32_MIN;
    return rc;
}

/* TerminateProcess: the system releases the child's locks, as after a
 * crash. It does so after the process has exited, at a time of its own
 * (LockFileEx), so this also waits, up to 5 s, until no writer holds CHAN.
 * 0, or -1 if one still does. */
static inline int child_kill(child *c)
{
    int rc = 0;
    if (c->process != NULL) {
        TerminateProcess(c->process, 1);
        WaitForSingleObject(c->process, INFINITE);
        CloseHandle(c->process);
        psmsgr_state_reader *r = NULL;
        rc = -1;
        if (psmsgr_state_reader_open(CHAN, test_dir, &r) == PSMSGR_OK) {
            uint64_t deadline = psmsgr_now_ns() + UINT64_C(5000000000);
            int alive;
            while ((alive = psmsgr_state_writer_alive(r)) == 1 && psmsgr_now_ns() < deadline)
                Sleep(10);
            rc = alive == 0 ? 0 : -1;
            psmsgr_state_reader_close(r);
        }
    }
    if (c->pipe != NULL)
        CloseHandle(c->pipe);
    c->process = NULL;
    c->pipe = NULL;
    return rc;
}

#else /* Linux */

typedef struct child {
    pid_t pid;
    int fd; /* read end: the child's result */
} child;

static inline child child_start_(child_fn fn, const char *name)
{
    (void)name;
    int p[2];
    child c = { -1, -1 };
    if (pipe(p) != 0)
        return c;
    fflush(NULL);
    pid_t parent = getpid();
    c.pid = fork();
    if (c.pid == 0) {
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != parent)
            _exit(3);
        close(p[0]);
        int rc = fn();
        if (write(p[1], &rc, sizeof rc) != (ssize_t)sizeof rc)
            _exit(3);
        for (;;)
            pause();
    }
    close(p[1]);
    c.fd = p[0];
    return c;
}

/* Children are forks: nothing to dispatch. */
static inline void child_dispatch(int argc, char **argv, const child_entry *entries, size_t n)
{
    (void)argc, (void)argv, (void)entries, (void)n;
}

static inline int child_result(const child *c)
{
    int rc;
    ssize_t n;
    while ((n = read(c->fd, &rc, sizeof rc)) < 0 && errno == EINTR) {
    }
    return n == (ssize_t)sizeof rc ? rc : INT32_MIN;
}

/* SIGKILL: the kernel releases the child's locks, as after a crash.
 * Returns 0. */
static inline int child_kill(child *c)
{
    if (c->pid > 0) {
        kill(c->pid, SIGKILL);
        while (waitpid(c->pid, NULL, 0) < 0 && errno == EINTR) {
        }
    }
    if (c->fd >= 0)
        close(c->fd);
    c->pid = -1;
    c->fd = -1;
    return 0;
}

#endif

#endif /* PSMSGR_STATE_UTIL_H */
