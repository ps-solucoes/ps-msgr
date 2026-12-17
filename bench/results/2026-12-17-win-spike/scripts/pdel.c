/* SPDX-License-Identifier: Apache-2.0 */
/* When does a POSIX-semantics delete remove the name? Build: cl /W4 pdel.c */
#define WIN32_LEAN_AND_MEAN
#include <stdio.h>
#include <windows.h>

typedef LONG(NTAPI *last_status_fn)(void);
static last_status_fn last_status;

static const WCHAR *path = L"pdel-probe.state";

static void try_open(const char *when)
{
    HANDLE h =
        CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, 0, NULL);
    DWORD e = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    LONG st = h == INVALID_HANDLE_VALUE ? last_status() : 0;
    if (h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
    HANDLE c = CreateFileW(path, GENERIC_READ | DELETE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, CREATE_NEW,
                           0, NULL);
    DWORD ce = c == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    if (c != INVALID_HANDLE_VALUE) {
        FILE_DISPOSITION_INFO_EX d = { FILE_DISPOSITION_FLAG_DELETE |
                                       FILE_DISPOSITION_FLAG_POSIX_SEMANTICS };
        SetFileInformationByHandle(c, FileDispositionInfoEx, &d, sizeof d);
        CloseHandle(c);
    }
    DWORD attr = GetFileAttributesW(path);
    printf("%-34s OPEN_EXISTING err=%lu status=0x%08lx  CREATE_NEW err=%lu  attrs=%s\n", when, e,
           (unsigned long)st, ce, attr == INVALID_FILE_ATTRIBUTES ? "none" : "present");
}

int main(void)
{
    last_status = (last_status_fn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"),
                                                         "RtlGetLastNtStatus");
    HANDLE dir = CreateFileW(L"pdel-denied", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    CreateDirectoryW(L"pdel-denied", NULL);
    dir = CreateFileW(L"pdel-denied", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    printf("directory opened as a file:         err=%lu status=0x%08lx\n",
           dir == INVALID_HANDLE_VALUE ? GetLastError() : 0, (unsigned long)last_status());
    RemoveDirectoryW(L"pdel-denied");
    for (int mapped = 0; mapped < 2; ++mapped) {
        printf("-- %s\n",
               mapped ? "another handle maps the file" : "another handle open, not mapped");
        HANDLE keep = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                  CREATE_ALWAYS, 0, NULL);
        LARGE_INTEGER sz = { .QuadPart = 4096 };
        SetFileInformationByHandle(keep, FileEndOfFileInfo, &sz, sizeof sz);
        HANDLE m = NULL;
        void *v = NULL;
        if (mapped) {
            m = CreateFileMappingW(keep, NULL, PAGE_READWRITE, 0, 0, NULL);
            v = MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, 0);
        }
        HANDLE del =
            CreateFileW(path, DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                        OPEN_EXISTING, 0, NULL);
        FILE_DISPOSITION_INFO_EX d = { FILE_DISPOSITION_FLAG_DELETE |
                                       FILE_DISPOSITION_FLAG_POSIX_SEMANTICS };
        BOOL ok = SetFileInformationByHandle(del, FileDispositionInfoEx, &d, sizeof d);
        printf("set POSIX disposition: %d err=%lu\n", ok, ok ? 0 : GetLastError());
        try_open("after disposition, before close:");
        CloseHandle(del);
        try_open("after the deleting handle closed:");
        if (v)
            UnmapViewOfFile(v);
        if (m)
            CloseHandle(m);
        CloseHandle(keep);
        try_open("after every handle closed:");
    }
    return 0;
}
