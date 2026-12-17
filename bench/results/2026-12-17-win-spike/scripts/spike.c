/* SPDX-License-Identifier: Apache-2.0 */
/* ps-msgr Windows spike: probes for the behaviours the Win32 backend design depends on.
 * Build: cl /nologo /W4 /O2 /std:c11 spike.c
 * Run:   spike.exe <probe> [dir]   probes: map lock evcost (with clocks) ntopen r1 wcp;
 *        wb.ps1 runs the wb probe (spike.exe wb <dir> <seconds> <temporary>) between idle periods. */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <windows.h>

typedef LONG NTSTATUS_;
static LARGE_INTEGER qpf;
static WCHAR self[MAX_PATH];
static WCHAR dir[MAX_PATH];

static double now_us(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1e6 / (double)qpf.QuadPart;
}

static int cmpd(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static void stats(const char *what, double *v, int n)
{
    if (n == 0) {
        printf("  %-44s n=0\n", what);
        return;
    }
    qsort(v, (size_t)n, sizeof *v, cmpd);
    printf("  %-44s n=%d min=%.1f med=%.1f p99=%.1f max=%.1f us\n", what, n, v[0], v[n / 2],
           v[(int)(n * 0.99) < n ? (int)(n * 0.99) : n - 1], v[n - 1]);
}

static HANDLE inheritable_event(BOOL manual)
{
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    return CreateEventW(&sa, manual, FALSE, NULL);
}

static HANDLE spawn(const WCHAR *args)
{
    WCHAR cmd[1024];
    swprintf(cmd, 1024, L"\"%ls\" %ls", self, args);
    STARTUPINFOW si = { sizeof si };
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(self, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
        printf("CreateProcess failed %lu\n", GetLastError());
        exit(1);
    }
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

/* ---- map: rename / replace / delete of a file another process has mapped ---------------- */

typedef struct {
    DWORD Flags;
    HANDLE RootDirectory;
    DWORD FileNameLength;
    WCHAR FileName[MAX_PATH];
} RENAME_INFO_;
#define CLS_RENAME         3
#define CLS_DISPOSITION_EX 21
#define CLS_RENAME_EX      22
#define REN_REPLACE        0x1
#define REN_POSIX          0x2
#define DISP_DELETE        0x1
#define DISP_POSIX         0x2

static void make_file(const WCHAR *path, char fill, DWORD attrs)
{
    HANDLE h =
        CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, CREATE_ALWAYS, attrs ? attrs : FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        printf("make_file %ls: %lu\n", path, GetLastError());
        exit(1);
    }
    static char buf[65536];
    memset(buf, fill, sizeof buf);
    DWORD w;
    WriteFile(h, buf, sizeof buf, &w, NULL);
    CloseHandle(h);
}

static DWORD do_rename(const WCHAR *from, const WCHAR *to, int cls, DWORD flags)
{
    HANDLE h = CreateFileW(from, DELETE | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return GetLastError();
    RENAME_INFO_ ri = { 0 };
    ri.Flags = flags;
    ri.FileNameLength = (DWORD)(wcslen(to) * sizeof(WCHAR));
    wcscpy_s(ri.FileName, MAX_PATH, to);
    DWORD rc = SetFileInformationByHandle(h, (FILE_INFO_BY_HANDLE_CLASS)cls, &ri, sizeof ri)
                   ? 0
                   : GetLastError();
    CloseHandle(h);
    return rc;
}

static DWORD do_delete_posix(const WCHAR *path)
{
    HANDLE h = CreateFileW(path, DELETE | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return GetLastError();
    DWORD flags = DISP_DELETE | DISP_POSIX;
    DWORD rc = SetFileInformationByHandle(h, (FILE_INFO_BY_HANDLE_CLASS)CLS_DISPOSITION_EX, &flags,
                                          sizeof flags)
                   ? 0
                   : GetLastError();
    CloseHandle(h);
    return rc;
}

static DWORD do_truncate(const WCHAR *path)
{
    HANDLE h =
        CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return GetLastError();
    FILE_END_OF_FILE_INFO e = { 0 };
    DWORD rc = SetFileInformationByHandle(h, FileEndOfFileInfo, &e, sizeof e) ? 0 : GetLastError();
    CloseHandle(h);
    return rc;
}

static char first_byte(const WCHAR *path)
{
    HANDLE h =
        CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return '?';
    char c = '?';
    DWORD r;
    ReadFile(h, &c, 1, &r, NULL);
    CloseHandle(h);
    return c;
}

static int holder(const WCHAR *path, int rw, HANDLE ready, HANDLE done)
{
    HANDLE h = CreateFileW(path, GENERIC_READ | (rw ? GENERIC_WRITE : 0),
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        printf("    holder open %lu\n", GetLastError());
        return 1;
    }
    HANDLE m = CreateFileMappingW(h, NULL, rw ? PAGE_READWRITE : PAGE_READONLY, 0, 0, NULL);
    volatile char *v = m ? MapViewOfFile(m, rw ? FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, 0) : NULL;
    if (!v) {
        printf("    holder map %lu\n", GetLastError());
        return 1;
    }
    CloseHandle(m);
    CloseHandle(h);
    SetEvent(ready);
    WaitForSingleObject(done, INFINITE);
    char a = v[0], b = v[65535];
    if (rw)
        v[1] = 'Z'; /* still writable after the file moved? */
    printf("    holder(%s): view after ops: first='%c' last='%c'%s\n", rw ? "rw" : "ro", a, b,
           rw ? ", wrote ok" : "");
    return 0;
}

static void map_case(const char *label, int rw, int op)
{
    WCHAR f[MAX_PATH], t[MAX_PATH], o[MAX_PATH];
    swprintf(f, MAX_PATH, L"%ls\\chan.state", dir);
    swprintf(t, MAX_PATH, L"%ls\\chan.tmp", dir);
    swprintf(o, MAX_PATH, L"%ls\\chan.old", dir);
    DeleteFileW(f);
    DeleteFileW(t);
    DeleteFileW(o);
    make_file(f, 'A', 0);
    make_file(t, 'B', 0);
    HANDLE ready = inheritable_event(TRUE), done = inheritable_event(TRUE);
    WCHAR args[600];
    swprintf(args, 600, L"holder %d %llu %llu \"%ls\"", rw, (unsigned long long)(ULONG_PTR)ready,
             (unsigned long long)(ULONG_PTR)done, f);
    HANDLE p = spawn(args);
    WaitForSingleObject(ready, INFINITE);
    printf("[%s, holder maps %s]\n", label, rw ? "read-write" : "read-only");
    DWORD rc;
    switch (op) {
    case 0:
        rc = do_rename(f, o, CLS_RENAME_EX, REN_POSIX);
        printf("    rename mapped file aside (POSIX):           %lu\n", rc);
        if (!rc)
            printf("    rename back:                                 %lu\n",
                   do_rename(o, f, CLS_RENAME_EX, REN_POSIX));
        break;
    case 1:
        rc = do_rename(t, f, CLS_RENAME_EX, REN_POSIX | REN_REPLACE);
        printf("    rename tmp over mapped file (POSIX|REPLACE): %lu, path now reads '%c'\n", rc,
               first_byte(f));
        break;
    case 2:
        rc = do_rename(t, f, CLS_RENAME, REN_REPLACE);
        printf("    rename tmp over mapped file (legacy):        %lu\n", rc);
        rc = MoveFileExW(t, f, MOVEFILE_REPLACE_EXISTING) ? 0 : GetLastError();
        printf("    MoveFileEx(REPLACE_EXISTING):                %lu\n", rc);
        break;
    case 3:
        rc = do_rename(f, o, CLS_RENAME_EX, REN_POSIX);
        printf("    1 rename aside (POSIX):                      %lu\n", rc);
        rc = do_rename(t, f, CLS_RENAME_EX, REN_POSIX);
        printf("    2 rename tmp in (POSIX, no replace):         %lu, path now reads '%c'\n", rc,
               first_byte(f));
        rc = do_delete_posix(o);
        printf("    3 POSIX delete of the aside file:            %lu, aside still listed: %s\n", rc,
               GetFileAttributesW(o) != INVALID_FILE_ATTRIBUTES ? "yes" : "no");
        break;
    case 4:
        rc = do_delete_posix(f);
        printf("    POSIX delete of mapped file:                 %lu, still listed: %s\n", rc,
               GetFileAttributesW(f) != INVALID_FILE_ATTRIBUTES ? "yes" : "no");
        rc = DeleteFileW(f) ? 0 : GetLastError();
        printf("    DeleteFileW of mapped file:                  %lu\n", rc);
        break;
    case 5: printf("    truncate mapped file to 0:                   %lu\n", do_truncate(f)); break;
    }
    fflush(stdout);
    SetEvent(done);
    WaitForSingleObject(p, INFINITE);
    CloseHandle(p);
    /* after the holder is gone */
    if (op == 3 || op == 1)
        printf("    after holder exit: aside listed: %s\n",
               GetFileAttributesW(o) != INVALID_FILE_ATTRIBUTES ? "yes" : "no");
    if (op == 4)
        printf("    after holder exit: file listed: %s\n",
               GetFileAttributesW(f) != INVALID_FILE_ATTRIBUTES ? "yes" : "no");
    DeleteFileW(f);
    DeleteFileW(t);
    DeleteFileW(o);
}

static void probe_map(void)
{
    static const char *names[] = { "rename-aside",    "replace-posix", "replace-legacy",
                                   "aside+in+delete", "delete",        "truncate" };
    for (int op = 0; op < 6; op++)
        for (int rw = 1; rw >= 0; rw--)
            map_case(names[op], rw, op);
}

/* ---- lock: LockFileEx liveness probe and release latency after a kill --------------------- */

static int locker(const WCHAR *path, HANDLE ready, int crash)
{
    HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_ALWAYS, 0, NULL);
    OVERLAPPED o = { 0 };
    if (!LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &o)) {
        printf("    locker: lock failed %lu\n", GetLastError());
        return 1;
    }
    SetEvent(ready);
    if (crash) {
        Sleep(50);
        *(volatile int *)0 = 1;
    }
    Sleep(INFINITE);
    return 0;
}

static void read_probe(const char *label, HANDLE h)
{
    OVERLAPPED o = { 0 };
    o.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    char c;
    DWORD r = 0;
    BOOL ok = ReadFile(h, &c, 1, &r, &o);
    DWORD e = ok ? 0 : GetLastError();
    if (!ok && e == ERROR_IO_PENDING) {
        ok = GetOverlappedResult(h, &o, &r, TRUE);
        e = ok ? 0 : GetLastError();
    }
    CloseHandle(o.hEvent);
    OVERLAPPED l = { 0 };
    BOOL lk = LockFileEx(h, LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &l);
    DWORD le = lk ? 0 : GetLastError();
    if (lk)
        UnlockFileEx(h, 0, 1, 0, &l);
    printf("    %-40s ReadFile byte0: ok=%d err=%lu read=%lu | shared LockFileEx: ok=%d err=%lu\n",
           label, ok, e, r, lk, le);
}

static HANDLE open_lockfile(const WCHAR *path, DWORD access)
{
    return CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                       OPEN_ALWAYS, 0, NULL);
}

static void lock_latency(const WCHAR *path, int crash, int n)
{
    double *rel = calloc((size_t)n, sizeof *rel), *ex = calloc((size_t)n, sizeof *ex);
    int before_exit = 0, got = 0;
    for (int i = 0; i < n; i++) {
        HANDLE ready = inheritable_event(TRUE);
        WCHAR args[600];
        swprintf(args, 600, L"locker %llu %d \"%ls\"", (unsigned long long)(ULONG_PTR)ready, crash,
                 path);
        HANDLE p = spawn(args);
        WaitForSingleObject(ready, INFINITE);
        HANDLE h = open_lockfile(path, GENERIC_READ | GENERIC_WRITE);
        double t0 = now_us(), t_exit = -1, t_lock = -1;
        if (!crash)
            TerminateProcess(p, 9);
        while (now_us() - t0 < 30e6) {
            if (t_exit < 0 && WaitForSingleObject(p, 0) == WAIT_OBJECT_0)
                t_exit = now_us();
            OVERLAPPED o = { 0 };
            if (LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &o)) {
                t_lock = now_us();
                UnlockFileEx(h, 0, 1, 0, &o);
                break;
            }
        }
        if (t_exit < 0 && WaitForSingleObject(p, 10000) == WAIT_OBJECT_0)
            t_exit = now_us();
        if (t_lock >= 0) {
            rel[got] = t_lock - t0;
            ex[got] = t_exit - t0;
            if (t_lock < t_exit)
                before_exit++;
            got++;
        }
        CloseHandle(h);
        CloseHandle(p);
        CloseHandle(ready);
    }
    printf(
        "  %s: %d/%d kills released the lock within 30 s; lock free before process signaled: %d\n",
        crash ? "crash (access violation)" : "TerminateProcess", got, n, before_exit);
    stats(crash ? "crash -> lock acquirable" : "TerminateProcess -> lock acquirable", rel, got);
    stats(crash ? "crash -> process handle signaled"
                : "TerminateProcess -> process handle signaled",
          ex, got);
    free(rel);
    free(ex);
}

static void probe_lock(void)
{
    WCHAR path[MAX_PATH];
    swprintf(path, MAX_PATH, L"%ls\\chan.lock", dir);
    for (int size = 0; size <= 1; size++) {
        DeleteFileW(path);
        if (size)
            make_file(path, 'L', 0);
        else
            CloseHandle(open_lockfile(path, GENERIC_WRITE));
        printf("[liveness probe, lock file of %s]\n", size ? "64 KiB" : "0 bytes");
        HANDLE ready = inheritable_event(TRUE);
        WCHAR args[600];
        swprintf(args, 600, L"locker %llu 0 \"%ls\"", (unsigned long long)(ULONG_PTR)ready, path);
        HANDLE p = spawn(args);
        WaitForSingleObject(ready, INFINITE);
        HANDLE r = open_lockfile(path, GENERIC_READ);
        read_probe("other process holds lock, GENERIC_READ:", r);
        CloseHandle(r);
        TerminateProcess(p, 9);
        WaitForSingleObject(p, INFINITE);
        CloseHandle(p);
        Sleep(100);
        r = open_lockfile(path, GENERIC_READ);
        read_probe("no holder, GENERIC_READ:", r);
        CloseHandle(r);
        HANDLE h1 = open_lockfile(path, GENERIC_READ | GENERIC_WRITE);
        OVERLAPPED o = { 0 };
        LockFileEx(h1, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &o);
        HANDLE h2 = open_lockfile(path, GENERIC_READ | GENERIC_WRITE);
        read_probe("same process, other handle holds lock:", h2);
        OVERLAPPED o2 = { 0 };
        BOOL x = LockFileEx(h2, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &o2);
        printf("    same process, second exclusive lock: ok=%d err=%lu\n", x,
               x ? 0 : GetLastError());
        CloseHandle(h2);
        CloseHandle(h1);
    }
    printf("[lock release latency]\n");
    lock_latency(path, 0, 200);
    lock_latency(path, 1, 10);
    DeleteFileW(path);
}

/* ---- evcost / clocks: per-publish cost of the event protocol ------------------------------- */

#define ITER 200000
static void time_loop(const char *what, double per)
{
    printf("  %-52s %8.1f ns/op\n", what, per);
}

static void probe_evcost(void)
{
    WCHAR name[128];
    unsigned long long nonce = 0x5eed000000000000ull ^ GetCurrentProcessId();
    double t0;
    DWORD sid = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sid);
    printf("[event costs, session %lu]\n", sid);

    t0 = now_us();
    for (int i = 0; i < ITER; i++)
        swprintf(name, 128, L"Global\\psmsgr.%016llx.%08x", nonce, (unsigned)i);
    time_loop("format name only", (now_us() - t0) * 1e3 / ITER);

    const WCHAR *ns[] = { L"Global", L"Local" };
    for (int k = 0; k < 2; k++) {
        int found = 0;
        DWORD err = 0;
        t0 = now_us();
        for (int i = 0; i < ITER; i++) {
            swprintf(name, 128, L"%ls\\psmsgr.%016llx.%08x", ns[k], nonce, (unsigned)i);
            HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
            if (h) {
                found++;
                CloseHandle(h);
            } else
                err = GetLastError();
        }
        char what[96];
        sprintf_s(what, sizeof what, "OpenEventW miss (%ls\\), incl. format; err=%lu", ns[k], err);
        time_loop(what, (now_us() - t0) * 1e3 / ITER);
    }

    swprintf(name, 128, L"Global\\psmsgr.%016llx.%08x", nonce, 7u);
    HANDLE held = CreateEventW(NULL, TRUE, FALSE, name);
    printf("  CreateEventW in Global\\ from this session: %s (err %lu)\n", held ? "ok" : "FAILED",
           held ? 0 : GetLastError());
    t0 = now_us();
    for (int i = 0; i < ITER; i++) {
        HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
        SetEvent(h);
        CloseHandle(h);
    }
    time_loop("OpenEventW hit + SetEvent + CloseHandle (Global\\)", (now_us() - t0) * 1e3 / ITER);
    t0 = now_us();
    for (int i = 0; i < ITER; i++)
        SetEvent(held);
    time_loop("SetEvent on held handle (bare syscall baseline)", (now_us() - t0) * 1e3 / ITER);
    t0 = now_us();
    for (int i = 0; i < ITER; i++) {
        swprintf(name, 128, L"Global\\psmsgr.%016llx.%08x", nonce + 1, (unsigned)i);
        CloseHandle(CreateEventW(NULL, TRUE, FALSE, name));
    }
    time_loop("CreateEventW new name + CloseHandle (waiter side)", (now_us() - t0) * 1e3 / ITER);
    CloseHandle(held);

    printf("[clocks]\n");
    typedef void(WINAPI * qt_fn)(PULONGLONG);
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    qt_fn quitp = (qt_fn)(void *)GetProcAddress(kb, "QueryUnbiasedInterruptTimePrecise");
    qt_fn qitp = (qt_fn)(void *)GetProcAddress(kb, "QueryInterruptTimePrecise");
    volatile ULONGLONG sink = 0;
    LARGE_INTEGER c;
    t0 = now_us();
    for (int i = 0; i < ITER; i++) {
        QueryPerformanceCounter(&c);
        sink += (ULONGLONG)c.QuadPart;
    }
    time_loop("QueryPerformanceCounter", (now_us() - t0) * 1e3 / ITER);
    ULONGLONG u;
    if (quitp) {
        t0 = now_us();
        for (int i = 0; i < ITER; i++) {
            quitp(&u);
            sink += u;
        }
        time_loop("QueryUnbiasedInterruptTimePrecise", (now_us() - t0) * 1e3 / ITER);
    } else
        printf("  QueryUnbiasedInterruptTimePrecise missing\n");
    if (qitp) {
        t0 = now_us();
        for (int i = 0; i < ITER; i++) {
            qitp(&u);
            sink += u;
        }
        time_loop("QueryInterruptTimePrecise", (now_us() - t0) * 1e3 / ITER);
    }
    FILETIME ft;
    t0 = now_us();
    for (int i = 0; i < ITER; i++) {
        GetSystemTimePreciseAsFileTime(&ft);
        sink += ft.dwLowDateTime;
    }
    time_loop("GetSystemTimePreciseAsFileTime", (now_us() - t0) * 1e3 / ITER);
    printf("  QPC frequency %lld Hz\n", qpf.QuadPart);
}

/* ---- r1: lost-wake-up stress of the per-notify-value event protocol, across processes ------ */

typedef struct {
    volatile LONG notify;
    volatile LONG stop;
    volatile LONG64 published;
    volatile LONG64 pub_us_x1000;
    unsigned long long nonce;
    volatile LONG64 wakes, sleeps, lost, idle, spurious, aborted_sleeps;
    volatile LONG64 lat_ns[8][4096]; /* per waiter, first samples */
    volatile LONG lat_n[8];
} R1;

static LONG ld(volatile LONG *p)
{
    return InterlockedOr(p, 0);
}
static LONG64 ld64(volatile LONG64 *p)
{
    return InterlockedOr64(p, 0);
}

static R1 *r1_map(const WCHAR *name, int create)
{
    HANDLE m =
        create ? CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(R1), name)
               : OpenFileMappingW(FILE_MAP_WRITE, FALSE, name);
    if (!m) {
        printf("r1 map %lu\n", GetLastError());
        exit(1);
    }
    return MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, 0);
}

static int r1_waiter(const WCHAR *mapname, int idx)
{
    R1 *s = r1_map(mapname, 0);
    WCHAR name[128];
    LONG64 last = ld64(&s->published);
    while (!ld(&s->stop)) {
        LONG n = ld(&s->notify);
        LONG64 p = ld64(&s->published);
        if (p != last) {
            last = p;
            InterlockedIncrement64(&s->wakes);
            continue;
        }
        swprintf(name, 128, L"Global\\psmsgr.%016llx.%08x", s->nonce, (unsigned)n);
        HANDLE h = CreateEventW(NULL, TRUE, FALSE, name);
        if (!h) {
            printf("waiter CreateEvent %lu\n", GetLastError());
            return 1;
        }
        MemoryBarrier();
        if (ld(&s->notify) != n) {
            CloseHandle(h);
            InterlockedIncrement64(&s->aborted_sleeps);
            continue;
        }
        InterlockedIncrement64(&s->sleeps);
        DWORD r = WaitForSingleObject(h, 1000);
        double t = now_us();
        CloseHandle(h);
        if (r == WAIT_TIMEOUT) {
            if (ld(&s->notify) != n)
                InterlockedIncrement64(&s->lost);
            else
                InterlockedIncrement64(&s->idle);
        } else if (r == WAIT_OBJECT_0) {
            if (ld(&s->notify) == n)
                InterlockedIncrement64(&s->spurious);
            else {
                LONG k = s->lat_n[idx];
                if (k < 4096) {
                    s->lat_ns[idx][k] = (LONG64)(t * 1000.0) - ld64(&s->pub_us_x1000);
                    s->lat_n[idx] = k + 1;
                }
            }
        }
    }
    return 0;
}

static void probe_r1(int waiters, int secs)
{
    WCHAR mapname[64];
    swprintf(mapname, 64, L"Local\\psmsgr-spike-r1-%lu", GetCurrentProcessId());
    R1 *s = r1_map(mapname, 1);
    s->nonce = 0xabc0000000000000ull ^ ((unsigned long long)GetCurrentProcessId() << 16);
    HANDLE ps[8];
    for (int i = 0; i < waiters; i++) {
        WCHAR args[200];
        swprintf(args, 200, L"r1waiter %ls %d", mapname, i);
        ps[i] = spawn(args);
    }
    Sleep(500);
    printf("[r1 stress: 1 writer, %d waiter processes, %d s]\n", waiters, secs);
    unsigned rng = 12345;
    LONG64 hits = 0, misses = 0, errs = 0;
    WCHAR name[128];
    double t0 = now_us();
    LONG64 i = 0;
    while (now_us() - t0 < secs * 1e6) {
        InterlockedExchange64(&s->pub_us_x1000, (LONG64)(now_us() * 1000.0));
        InterlockedIncrement64(&s->published);
        LONG m = InterlockedIncrement(&s->notify) - 1;
        swprintf(name, 128, L"Global\\psmsgr.%016llx.%08x", s->nonce, (unsigned)m);
        HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
        if (h) {
            SetEvent(h);
            CloseHandle(h);
            hits++;
        } else if (GetLastError() == ERROR_FILE_NOT_FOUND)
            misses++;
        else
            errs++;
        i++;
        rng = rng * 1103515245u + 12345u;
        unsigned r = (rng >> 16) % 100;
        if (r < 40) { /* back to back */
        } else if (r < 75) {
            double e = now_us() + (rng >> 8) % 50;
            while (now_us() < e) {
            }
        } else if (r < 95) {
            double e = now_us() + 200 + (rng >> 8) % 800;
            while (now_us() < e) {
            }
        } else
            Sleep(1);
    }
    InterlockedExchange(&s->stop, 1);
    for (int k = 0; k < 50; k++) {
        LONG m = InterlockedIncrement(&s->notify) - 1;
        swprintf(name, 128, L"Global\\psmsgr.%016llx.%08x", s->nonce, (unsigned)m);
        HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
        if (h) {
            SetEvent(h);
            CloseHandle(h);
        }
    }
    WaitForMultipleObjects((DWORD)waiters, ps, TRUE, 5000);
    printf("  publishes %lld (event found %lld, not found %lld, other errors %lld)\n", i, hits,
           misses, errs);
    printf("  waiter sleeps %lld, aborted before sleeping %lld, values seen %lld\n", s->sleeps,
           s->aborted_sleeps, s->wakes);
    printf("  LOST WAKE-UPS (1 s slice expired with notify moved) %lld, idle timeouts %lld, "
           "spurious %lld\n",
           s->lost, s->idle, s->spurious);
    int total = 0;
    for (int w = 0; w < waiters; w++)
        total += s->lat_n[w];
    double *v = calloc((size_t)total + 1, sizeof *v);
    int k = 0;
    for (int w = 0; w < waiters; w++)
        for (int j = 0; j < s->lat_n[w]; j++)
            v[k++] = (double)s->lat_ns[w][j] / 1000.0;
    stats("publish -> waiter returns from wait", v, k);
    free(v);
}

/* ---- wcp: NtAssociateWaitCompletionPacket semantics ---------------------------------------- */

typedef NTSTATUS_(NTAPI *create_wcp_fn)(PHANDLE, ACCESS_MASK, PVOID);
typedef NTSTATUS_(NTAPI *assoc_wcp_fn)(HANDLE, HANDLE, HANDLE, PVOID, PVOID, NTSTATUS_, ULONG_PTR,
                                       PBOOLEAN);
typedef NTSTATUS_(NTAPI *cancel_wcp_fn)(HANDLE, BOOLEAN);

static HANDLE g_ev;
static DWORD WINAPI set_later(LPVOID arg)
{
    Sleep((DWORD)(ULONG_PTR)arg);
    SetEvent(g_ev);
    return 0;
}

static void dequeue(const char *what, HANDLE port, DWORD ms)
{
    DWORD bytes;
    ULONG_PTR key = 0;
    OVERLAPPED *ov;
    double t0 = now_us();
    BOOL ok = GetQueuedCompletionStatus(port, &bytes, &key, &ov, ms);
    DWORD e = ok ? 0 : GetLastError();
    printf("    %-46s packet=%s key=%llu err=%lu (%.0f us)\n", what, (ok || ov) ? "yes" : "no",
           (unsigned long long)key, e, now_us() - t0);
}

static void probe_wcp(void)
{
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    create_wcp_fn create =
        (create_wcp_fn)(void *)GetProcAddress(nt, "NtCreateWaitCompletionPacket");
    assoc_wcp_fn assoc =
        (assoc_wcp_fn)(void *)GetProcAddress(nt, "NtAssociateWaitCompletionPacket");
    cancel_wcp_fn cancel =
        (cancel_wcp_fn)(void *)GetProcAddress(nt, "NtCancelWaitCompletionPacket");
    printf("[wait completion packets] exports: create=%p associate=%p cancel=%p\n", (void *)create,
           (void *)assoc, (void *)cancel);
    if (!create || !assoc || !cancel)
        return;
    HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
    g_ev = CreateEventW(NULL, TRUE, TRUE, NULL);
    HANDLE pkt;
    NTSTATUS_ st = create(&pkt, MAXIMUM_ALLOWED, NULL);
    printf("    NtCreateWaitCompletionPacket: 0x%08lx\n", st);
    BOOLEAN already = 0;
    st = assoc(pkt, port, g_ev, (PVOID)1, NULL, 0, 0, &already);
    printf("    associate with SIGNALED event: 0x%08lx AlreadySignaled=%d\n", st, already);
    dequeue("dequeue (0 ms):", port, 0);
    ResetEvent(g_ev);
    already = 0;
    st = assoc(pkt, port, g_ev, (PVOID)2, NULL, 0, 0, &already);
    printf("    re-associate same packet, unsignaled: 0x%08lx AlreadySignaled=%d\n", st, already);
    dequeue("dequeue (0 ms) before signal:", port, 0);
    CloseHandle(CreateThread(NULL, 0, set_later, (LPVOID)50, 0, NULL));
    dequeue("dequeue (2 s), event set after 50 ms:", port, 2000);
    ResetEvent(g_ev);
    st = assoc(pkt, port, g_ev, (PVOID)3, NULL, 0, 0, &already);
    printf("    associate again: 0x%08lx\n", st);
    st = assoc(pkt, port, g_ev, (PVOID)4, NULL, 0, 0, &already);
    printf("    associate while already associated: 0x%08lx\n", st);
    st = cancel(pkt, FALSE);
    printf("    cancel while waiting (RemoveSignaledPacket=FALSE): 0x%08lx\n", st);
    SetEvent(g_ev);
    dequeue("dequeue after cancel + signal:", port, 50);
    ResetEvent(g_ev);
    st = assoc(pkt, port, g_ev, (PVOID)5, NULL, 0, 0, &already);
    SetEvent(g_ev);
    Sleep(10);
    st = cancel(pkt, FALSE);
    printf("    cancel after signal, packet queued (FALSE): 0x%08lx\n", st);
    st = cancel(pkt, TRUE);
    printf("    cancel after signal, packet queued (TRUE):  0x%08lx\n", st);
    dequeue("dequeue after cancel(TRUE):", port, 50);
    ResetEvent(g_ev);
    st = assoc(pkt, port, g_ev, (PVOID)6, NULL, 0, 0, &already);
    printf("    associate after cancel: 0x%08lx\n", st);
    CloseHandle(g_ev);
    SetEvent(g_ev);
    dequeue("dequeue after closing the associated event:", port, 50);
    PostQueuedCompletionStatus(port, 0, 99, NULL);
    dequeue("kick via PostQueuedCompletionStatus:", port, 50);
}

/* ---- wb: do dirty pages of a mapped file get written to disk at the publish rate ----------- */

static void probe_wb(int secs, int temporary)
{
    WCHAR f[MAX_PATH];
    swprintf(f, MAX_PATH, L"%ls\\wb.state", dir);
    DeleteFileW(f);
    const LONGLONG size = 64ll << 20;
    DWORD attrs = temporary ? FILE_ATTRIBUTE_TEMPORARY : FILE_ATTRIBUTE_NORMAL;
    HANDLE h = CreateFileW(f, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           CREATE_ALWAYS, attrs, NULL);
    FILE_END_OF_FILE_INFO e;
    e.EndOfFile.QuadPart = size;
    SetFileInformationByHandle(h, FileEndOfFileInfo, &e, sizeof e);
    HANDLE m = CreateFileMappingW(h, NULL, PAGE_READWRITE, 0, 0, NULL);
    volatile LONG64 *v = MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, 0);
    CloseHandle(m);
    CloseHandle(h);
    double t0 = now_us();
    LONG64 round = 0;
    while (now_us() - t0 < secs * 1e6) {
        for (LONGLONG pg = 0; pg < size / 4096; pg++)
            v[pg * 512] = round;
        round++;
        Sleep(100);
    }
    printf("wb: %lld rounds over 64 MiB in %d s (temporary=%d)\n", round, secs, temporary);
    UnmapViewOfFile((void *)v);
    DeleteFileW(f);
}

/* ---- ntopen: cheaper miss path via NtOpenEvent with a preopened directory handle ----------- */

typedef struct {
    USHORT Length, MaximumLength;
    PWSTR Buffer;
} USTR_;
typedef struct {
    ULONG Length;
    HANDLE RootDirectory;
    USTR_ *ObjectName;
    ULONG Attributes;
    PVOID Sd, Qos;
} OA_;
typedef NTSTATUS_(NTAPI *open_dir_fn)(PHANDLE, ACCESS_MASK, OA_ *);
typedef NTSTATUS_(NTAPI *open_ev_fn)(PHANDLE, ACCESS_MASK, OA_ *);
typedef NTSTATUS_(NTAPI *close_fn)(HANDLE);

static void hex8(WCHAR *d, unsigned v)
{
    static const WCHAR x[] = L"0123456789abcdef";
    for (int i = 7; i >= 0; i--) {
        d[i] = x[v & 15];
        v >>= 4;
    }
}

static void probe_ntopen(void)
{
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    open_dir_fn odir = (open_dir_fn)(void *)GetProcAddress(nt, "NtOpenDirectoryObject");
    open_ev_fn oev = (open_ev_fn)(void *)GetProcAddress(nt, "NtOpenEvent");
    close_fn ncl = (close_fn)(void *)GetProcAddress(nt, "NtClose");
    WCHAR dn[] = L"\\BaseNamedObjects";
    USTR_ du = { (USHORT)(wcslen(dn) * 2), (USHORT)(wcslen(dn) * 2 + 2), dn };
    OA_ doa = { sizeof(OA_), NULL, &du, 0x40 /* OBJ_CASE_INSENSITIVE */, NULL, NULL };
    HANDLE d;
    NTSTATUS_ st = odir(&d, 0x3, &doa);
    printf("[ntopen] NtOpenDirectoryObject(\\BaseNamedObjects): 0x%08lx\n", st);
    if (st)
        return;
    unsigned long long nonce = 0x7e57000000000000ull ^ GetCurrentProcessId();
    WCHAR name[64];
    int pre = swprintf(name, 64, L"psmsgr.%016llx.", nonce);
    name[pre + 8] = 0;
    USTR_ u = { (USHORT)((pre + 8) * 2), (USHORT)((pre + 9) * 2), name };
    OA_ oa = { sizeof(OA_), d, &u, 0, NULL, NULL };
    double t0 = now_us();
    NTSTATUS_ last = 0;
    for (int i = 0; i < ITER; i++)
        hex8(name + pre, (unsigned)i);
    time_loop("hand-rolled hex formatting", (now_us() - t0) * 1e3 / ITER);
    t0 = now_us();
    for (int i = 0; i < ITER; i++) {
        hex8(name + pre, (unsigned)i);
        HANDLE h;
        last = oev(&h, EVENT_MODIFY_STATE, &oa);
        if (!last)
            ncl(h);
    }
    char what[96];
    sprintf_s(what, sizeof what, "NtOpenEvent miss, dir handle, incl. format; st=0x%08lx", last);
    time_loop(what, (now_us() - t0) * 1e3 / ITER);
    hex8(name + pre, 7u);
    WCHAR full[96];
    swprintf(full, 96, L"Global\\%ls", name);
    HANDLE held = CreateEventW(NULL, TRUE, FALSE, full);
    t0 = now_us();
    for (int i = 0; i < ITER; i++) {
        HANDLE h;
        if (!oev(&h, EVENT_MODIFY_STATE, &oa)) {
            SetEvent(h);
            ncl(h);
        }
    }
    time_loop("NtOpenEvent hit + SetEvent + NtClose", (now_us() - t0) * 1e3 / ITER);
    CloseHandle(held);
    t0 = now_us();
    for (int i = 0; i < ITER; i++) {
        HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Global\\nonexistent.x");
        if (h)
            CloseHandle(h);
    }
    time_loop("OpenEventW miss, constant name (no formatting)", (now_us() - t0) * 1e3 / ITER);
    t0 = now_us();
    for (int i = 0; i < ITER; i++) {
        HANDLE h;
        if (!ncl((HANDLE)(ULONG_PTR)0x123454))
            (void)h;
    }
    time_loop("NtClose(invalid) (cheapest failing syscall)", (now_us() - t0) * 1e3 / ITER);
}

int wmain(int argc, WCHAR **argv)
{
    QueryPerformanceFrequency(&qpf);
    GetModuleFileNameW(NULL, self, MAX_PATH);
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc >= 6 && !wcscmp(argv[1], L"holder"))
        return holder(argv[5], _wtoi(argv[2]), (HANDLE)(ULONG_PTR)_wcstoui64(argv[3], NULL, 10),
                      (HANDLE)(ULONG_PTR)_wcstoui64(argv[4], NULL, 10));
    if (argc >= 5 && !wcscmp(argv[1], L"locker"))
        return locker(argv[4], (HANDLE)(ULONG_PTR)_wcstoui64(argv[2], NULL, 10), _wtoi(argv[3]));
    if (argc >= 4 && !wcscmp(argv[1], L"r1waiter"))
        return r1_waiter(argv[2], _wtoi(argv[3]));
    if (argc < 2) {
        printf("usage: spike map|lock|evcost|r1|wcp|wb [dir]\n");
        return 2;
    }
    if (argc >= 3)
        wcscpy_s(dir, MAX_PATH, argv[2]);
    else
        GetCurrentDirectoryW(MAX_PATH, dir);
    if (!wcscmp(argv[1], L"map"))
        probe_map();
    else if (!wcscmp(argv[1], L"lock"))
        probe_lock();
    else if (!wcscmp(argv[1], L"evcost"))
        probe_evcost();
    else if (!wcscmp(argv[1], L"r1"))
        probe_r1(8, 20);
    else if (!wcscmp(argv[1], L"wcp"))
        probe_wcp();
    else if (!wcscmp(argv[1], L"ntopen"))
        probe_ntopen();
    else if (!wcscmp(argv[1], L"wb"))
        probe_wb(argc >= 4 ? _wtoi(argv[3]) : 20, argc >= 5 ? _wtoi(argv[4]) : 0);
    return 0;
}
