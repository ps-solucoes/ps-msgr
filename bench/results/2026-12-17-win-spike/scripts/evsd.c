/* SPDX-License-Identifier: Apache-2.0 */
/* Can a second waiter open an event created with the spec's descriptor? Build: cl /W4 evsd.c advapi32.lib */
#define WIN32_LEAN_AND_MEAN
#include <sddl.h>
#include <stdio.h>
#include <windows.h>
int main(void)
{
    PSECURITY_DESCRIPTOR sd;
    /* Everyone: SYNCHRONIZE (0x100000) | EVENT_MODIFY_STATE (0x2) */
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;0x100002;;;WD)",
                                                              SDDL_REVISION_1, &sd, NULL))
        return printf("sd %lu\n", GetLastError());
    SECURITY_ATTRIBUTES sa = { sizeof sa, sd, FALSE };
    const WCHAR *n = L"Global\\psmsgr-evsd-probe";
    HANDLE a = CreateEventW(&sa, TRUE, FALSE, n);
    printf("first CreateEventW (creates):            %s err=%lu\n", a ? "ok" : "FAIL",
           a ? 0 : GetLastError());
    HANDLE b = CreateEventW(&sa, TRUE, FALSE, n);
    printf("second CreateEventW (opens existing):    %s err=%lu\n", b ? "ok" : "FAIL",
           b ? 0 : GetLastError());
    HANDLE c = CreateEventExW(&sa, n, CREATE_EVENT_MANUAL_RESET, SYNCHRONIZE);
    printf("CreateEventExW(SYNCHRONIZE) opens:       %s err=%lu\n", c ? "ok" : "FAIL",
           c ? 0 : GetLastError());
    HANDLE d = OpenEventW(EVENT_MODIFY_STATE, FALSE, n);
    printf("OpenEventW(EVENT_MODIFY_STATE):          %s err=%lu\n", d ? "ok" : "FAIL",
           d ? 0 : GetLastError());
    BOOL s = d && SetEvent(d);
    DWORD w = c ? WaitForSingleObject(c, 0) : 0;
    printf("SetEvent via d: %d, wait on c: %lu (0 = signaled)\n", s, w);
    return 0;
}
