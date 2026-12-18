/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The errno / last-error convention of c-api.md, from the two kinds of
 * caller, both built from this file and linked with psmsgr-1.dll:
 *   - test_errno_win32 (llvm-mingw) shares the library's CRT, the UCRT DLL:
 *     errno and GetLastError() both hold the error;
 *   - test_errno_win32_mt (MSVC /MT, through psmsgr.lib, with
 *     PSMSGR_TEST_STATIC_CRT) has a static CRT and its own errno, which the
 *     library leaves alone: GetLastError() holds the error.
 * Each failure goes through the library's cleanup after the failing call
 * (closing the lock file, unmapping, freeing the handle), which must not
 * change it.
 * Plain C with no test framework: MSVC builds it too.
 */
#define _CRT_SECURE_NO_WARNINGS

#include <psmsgr/state.h>

#include <windows.h>

#include <errno.h>
#include <stdio.h>
#include <wchar.h>

#define CHAN "errno"

static int failures;

static void arm(void)
{
    errno = 0;
    SetLastError(ERROR_SUCCESS);
}

/* rc must be PSMSGR_E_SYS with the error e, read as this caller can. */
static void check(const char *what, int rc, int e)
{
    DWORD last = GetLastError(); /* first: nothing else may run before it */
    int err = errno;
    int before = failures;
    if (rc != PSMSGR_E_SYS) {
        fprintf(stderr, "FAIL %s: rc %d, expected PSMSGR_E_SYS\n", what, rc);
        failures++;
        return;
    }
    if (last != (DWORD)e) {
        fprintf(stderr, "FAIL %s: GetLastError() %lu, expected %d\n", what, (unsigned long)last, e);
        failures++;
    }
#ifdef PSMSGR_TEST_STATIC_CRT
    if (err != 0) {
        fprintf(stderr, "FAIL %s: errno %d: this caller shares the library's CRT\n", what, err);
        failures++;
    }
#else
    if (err != e) {
        fprintf(stderr, "FAIL %s: errno %d, expected %d\n", what, err, e);
        failures++;
    }
#endif
    if (failures == before)
        printf("ok: %s\n", what);
}

/* Removes dir and what is in it, one level deep. */
static void remove_tree(const wchar_t *dir)
{
    wchar_t pat[MAX_PATH], p[MAX_PATH];
    swprintf(pat, MAX_PATH, L"%ls\\*", dir);
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW(pat, &f);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(f.cFileName, L".") == 0 || wcscmp(f.cFileName, L"..") == 0)
                continue;
            swprintf(p, MAX_PATH, L"%ls\\%ls", dir, f.cFileName);
            if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                RemoveDirectoryW(p);
            else
                DeleteFileW(p);
        } while (FindNextFileW(h, &f));
        FindClose(h);
    }
    RemoveDirectoryW(dir);
}

int main(void)
{
    wchar_t tmp[MAX_PATH], wdir[MAX_PATH], data[MAX_PATH];
    char dir[MAX_PATH * 3], missing[MAX_PATH * 3 + 16];
    if (GetTempPathW(MAX_PATH, tmp) == 0)
        return fprintf(stderr, "GetTempPathW: %lu\n", (unsigned long)GetLastError()), 1;
    swprintf(wdir, MAX_PATH, L"%lspsmsgr-errno-%lu", tmp, (unsigned long)GetCurrentProcessId());
    swprintf(data, MAX_PATH, L"%ls\\psmsgr." CHAN ".state", wdir);
    if (!CreateDirectoryW(wdir, NULL) ||
        WideCharToMultiByte(CP_UTF8, 0, wdir, -1, dir, (int)sizeof dir, NULL, NULL) == 0)
        return fprintf(stderr, "test dir: %lu\n", (unsigned long)GetLastError()), 1;
    snprintf(missing, sizeof missing, "%s\\missing", dir);

    psmsgr_state_options o;
    psmsgr_state_options_init(&o);
    o.capacity = 8;
    psmsgr_state_writer *w = NULL;

    /* Fails taking the lock; state.c frees the handle. */
    o.dir = missing;
    arm();
    check("writer_open in a missing dir", psmsgr_state_writer_open(CHAN, &o, &w), ENOENT);
    arm();
    check("unlink in a missing dir", psmsgr_state_unlink(CHAN, missing), ENOENT);

    /* A sharing violation, mapped from a range of _dosmaperr's: the unlink
     * fails after mapping the old header, and unmaps it. */
    o.dir = dir;
    if (psmsgr_state_writer_open(CHAN, &o, &w) != PSMSGR_OK)
        return fprintf(stderr, "writer_open failed\n"), 1;
    psmsgr_state_writer_close(w);
    HANDLE h = CreateFileW(data, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return fprintf(stderr, "CreateFileW: %lu\n", (unsigned long)GetLastError()), 1;
    arm();
    check("unlink while deletion is not shared", psmsgr_state_unlink(CHAN, dir), EACCES);
    CloseHandle(h);
    if (psmsgr_state_unlink(CHAN, dir) != PSMSGR_OK)
        return fprintf(stderr, "unlink failed\n"), 1;

    /* ELOOP is the library's own mapping, not _dosmaperr's. The writer fails
     * after taking the lock, and closes the lock file. */
    if (!CreateDirectoryW(data, NULL))
        return fprintf(stderr, "CreateDirectoryW: %lu\n", (unsigned long)GetLastError()), 1;
    arm();
    check("writer_open over a directory", psmsgr_state_writer_open(CHAN, &o, &w), ELOOP);
    psmsgr_state_reader *r = NULL;
    if (psmsgr_state_reader_open(CHAN, dir, &r) != PSMSGR_OK)
        return fprintf(stderr, "reader_open failed\n"), 1;
    psmsgr_state_info info;
    arm();
    check("peek of a directory", psmsgr_state_peek(r, &info), ELOOP);
    psmsgr_state_reader_close(r);

    remove_tree(wdir);
    if (failures)
        fprintf(stderr, "%d failure(s)\n", failures);
    return failures != 0;
}
