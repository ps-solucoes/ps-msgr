/* SPDX-License-Identifier: Apache-2.0 */
/* psmsgr-dump, run as a child process against channels in the test's
 * directory. The command to run it (argv[1..], possibly behind an emulator)
 * comes from CTest. */
#include "state_util.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#ifdef _WIN32
#include <shellapi.h>
#else
#include <poll.h>
#endif

static char **tool_argv;
static int tool_argc;

typedef struct proc {
#ifdef _WIN32
    HANDLE process;
    HANDLE out_pipe; /* read end of the child's stdout and stderr */
#else
    pid_t pid;
    int fd; /* read end of the child's stdout and stderr */
#endif
    size_t len;
    char out[65536];
} proc;

static proc run;    /* static: too large for the stack under the sanitizers */
static bool no_dir; /* leave --dir out: the tool takes PSMSGR_DIR */

/* The tool's argv: the command from CTest, the test's --dir and `ap`. */
static int tool_args(const char **argv, va_list ap)
{
    int n = 0;
    for (int i = 0; i < tool_argc; ++i)
        argv[n++] = tool_argv[i];
    if (!no_dir) {
        argv[n++] = "--dir";
        argv[n++] = test_dir;
    }
    for (const char *a; (a = va_arg(ap, const char *)) != NULL && n < 31;)
        argv[n++] = a;
    argv[n] = NULL;
    return n;
}

#ifdef _WIN32

/* Appends `arg` to a command line, quoted as the C runtime parses it. */
static void append_arg(wchar_t *cmd, size_t size, const char *arg)
{
    const wchar_t *w = wpath(arg); /* UTF-8 to UTF-16 */
    size_t n = wcslen(cmd);
    if (n != 0 && n + 1 < size)
        cmd[n++] = L' ';
    bool quote = *w == L'\0' || wcspbrk(w, L" \t\"") != NULL;
    if (quote && n + 1 < size)
        cmd[n++] = L'"';
    for (;; ++w) {
        size_t slashes = 0;
        while (*w == L'\\') {
            ++w;
            ++slashes;
        }
        /* Backslashes are literal unless they precede a quote. */
        size_t times = *w == L'"' || (*w == L'\0' && quote) ? 2 * slashes : slashes;
        for (size_t i = 0; i < times && n + 1 < size; ++i)
            cmd[n++] = L'\\';
        if (*w == L'\0')
            break;
        if (*w == L'"' && n + 1 < size)
            cmd[n++] = L'\\';
        if (n + 1 < size)
            cmd[n++] = *w;
    }
    if (quote && n + 1 < size)
        cmd[n++] = L'"';
    cmd[n] = L'\0';
}

/* Starts the tool with the test's --dir and the given NULL-terminated args. */
static void proc_start(proc *p, ...)
{
    const char *argv[32];
    va_list ap;
    va_start(ap, p);
    int argc = tool_args(argv, ap);
    va_end(ap);
    static wchar_t cmd[32768];
    cmd[0] = L'\0';
    for (int i = 0; i < argc; ++i)
        append_arg(cmd, sizeof cmd / sizeof *cmd, argv[i]);

    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE rd, wr;
    assert_true(CreatePipe(&rd, &wr, &sa, 0));
    assert_true(SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0));
    /* The pipe's write end is the only handle the tool inherits. */
    SIZE_T size = 0;
    (void)InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = malloc(size);
    assert_non_null(attrs);
    assert_true(InitializeProcThreadAttributeList(attrs, 1, 0, &size));
    assert_true(UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &wr,
                                          sizeof wr, NULL, NULL));
    STARTUPINFOEXW si = { 0 };
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = wr;
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi;
    HANDLE job = child_job(); /* kills the tool if the test dies first */
    assert_non_null(job);
    fflush(NULL);
    BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE,
                             CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW,
                             NULL, NULL, &si.StartupInfo, &pi);
    DWORD e = GetLastError();
    DeleteProcThreadAttributeList(attrs);
    free(attrs);
    CloseHandle(wr);
    if (!ok) {
        CloseHandle(rd);
        fail_msg("CreateProcessW %ls: error %lu", cmd, (unsigned long)e);
    }
    if (!AssignProcessToJobObject(job, pi.hProcess)) {
        e = GetLastError();
        TerminateProcess(pi.hProcess, 1);
        fail_msg("AssignProcessToJobObject: error %lu", (unsigned long)e);
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    p->process = pi.hProcess;
    p->out_pipe = rd;
    p->len = 0;
    p->out[0] = '\0';
}

/* Reads output until `needle` appears (true), EOF or the timeout (false).
 * NULL reads to EOF. */
static bool proc_read_until(proc *p, const char *needle, int timeout_ms)
{
    uint64_t start = psmsgr_now_ns();
    while (needle == NULL || strstr(p->out, needle) == NULL) {
        if ((int)elapsed_ms(start) >= timeout_ms)
            return false;
        DWORD avail = 0;
        if (!PeekNamedPipe(p->out_pipe, NULL, 0, NULL, &avail, NULL))
            return needle == NULL; /* EOF: the tool exited */
        if (avail == 0) {
            Sleep(5);
            continue;
        }
        if (p->len >= sizeof p->out - 1)
            return false;
        DWORD got = 0;
        if (!ReadFile(p->out_pipe, p->out + p->len, (DWORD)(sizeof p->out - 1 - p->len), &got,
                      NULL) ||
            got == 0)
            return needle == NULL;
        /* The tool's text-mode stdout ends lines with CRLF: keep the LF. */
        for (char *c = p->out + p->len, *end = c + got; c < end; ++c) {
            if (*c != '\r')
                p->out[p->len++] = *c;
        }
        p->out[p->len] = '\0';
    }
    return true;
}

/* Reads the rest of the output and reaps the tool: its exit code. */
static int proc_wait(proc *p)
{
    assert_true(proc_read_until(p, NULL, 60000));
    CloseHandle(p->out_pipe);
    WaitForSingleObject(p->process, INFINITE);
    DWORD code = 0;
    (void)GetExitCodeProcess(p->process, &code);
    CloseHandle(p->process);
    return (int)code;
}

/* Ends a --watch run. Windows has no SIGINT to send a process that shares no
 * console with the test, so the tool is terminated, and its exit code says
 * nothing: 0 is reported. */
static void proc_stop(proc *p)
{
    TerminateProcess(p->process, 0);
}

#else

/* Starts the tool with the test's --dir and the given NULL-terminated args. */
static void proc_start(proc *p, ...)
{
    const char *argv[32];
    va_list ap;
    va_start(ap, p);
    (void)tool_args(argv, ap);
    va_end(ap);

    int pipefd[2];
    assert_int_equal(pipe(pipefd), 0);
    fflush(NULL);
    p->pid = fork();
    assert_int_not_equal(p->pid, -1);
    if (p->pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        execvp(argv[0], (char *const *)(uintptr_t)argv);
        _exit(127);
    }
    close(pipefd[1]);
    p->fd = pipefd[0];
    p->len = 0;
    p->out[0] = '\0';
}

/* Reads output until `needle` appears (true), EOF or the timeout (false).
 * NULL reads to EOF. */
static bool proc_read_until(proc *p, const char *needle, int timeout_ms)
{
    uint64_t start = psmsgr_now_ns();
    while (needle == NULL || strstr(p->out, needle) == NULL) {
        int left = timeout_ms - (int)elapsed_ms(start);
        if (left <= 0)
            return false;
        struct pollfd pfd = { .fd = p->fd, .events = POLLIN };
        if (poll(&pfd, 1, left) <= 0)
            continue;
        if (p->len >= sizeof p->out - 1)
            return false;
        ssize_t got = read(p->fd, p->out + p->len, sizeof p->out - 1 - p->len);
        if (got <= 0)
            return needle == NULL;
        p->len += (size_t)got;
        p->out[p->len] = '\0';
    }
    return true;
}

/* Reads the rest of the output and reaps the child: its exit status, or
 * 128 + signal. */
static int proc_wait(proc *p)
{
    assert_true(proc_read_until(p, NULL, 60000));
    close(p->fd);
    int status;
    while (waitpid(p->pid, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

/* Ends a --watch run as Ctrl-C does: the tool exits 0. */
static void proc_stop(proc *p)
{
    kill(p->pid, SIGINT);
}

#endif

#define dump(...) (proc_start(&run, __VA_ARGS__, (const char *)NULL), proc_wait(&run))

#define assert_output(needle)                                                    \
    do {                                                                         \
        if (strstr(run.out, (needle)) == NULL) {                                 \
            cmocka_print_error("output lacks \"%s\":\n%s\n", (needle), run.out); \
            fail();                                                              \
        }                                                                        \
    } while (0)

/* ---- tests ------------------------------------------------------------------ */

static void usage_errors_exit_2(void **state)
{
    assert_int_equal(dump("--help"), 0);
    assert_output("usage: psmsgr-dump");
    assert_output("may be torn");
    assert_int_equal(dump("--bogus", CHAN), 2);
    assert_int_equal(dump(CHAN, "other"), 2);
    assert_int_equal(dump("a/b"), 2);
    assert_output("invalid channel name");
    assert_int_equal(dump(".hidden"), 2);
    /* No name at all: only the --dir the helper adds. */
    assert_int_equal(dump("--watch"), 2);
    assert_output("missing channel name");
}

static void missing_channel_exits_1(void **state)
{
    assert_int_equal(dump(CHAN), 1);
    assert_output("channel not found");
    assert_output("writer        not running");
}

static void never_published(void **state)
{
    psmsgr_state_writer *w = NULL;
    psmsgr_state_options o = make_opts(64, 3, 0);
    o.payload_type = 0x1234;
    assert_rc(psmsgr_state_writer_open(CHAN, &o, &w), PSMSGR_OK);

    assert_int_equal(dump(CHAN), 0);
    assert_output("magic         0x534d5350 \"PSMS\"");
    assert_output("version       1.0");
    assert_output("slots         3 x 128 B stride");
    assert_output("capacity      64");
    assert_output("payload_type  0x00001234 (4660)");
    assert_output("config_flags  0x00000000\n");
    assert_output("state         0x00000000\n");
    char pid[64];
    snprintf(pid, sizeof pid, "writer_pid    %" PRIu32 "\n", process_id());
    assert_output(pid);
    assert_output("latest        none (nothing published)");
    assert_output("writer        alive");
    assert_output("value         no data");
    assert_null(strstr(run.out, "<- latest"));
    psmsgr_state_writer_close(w);
}

static void published(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 64, 3, PSMSGR_STATE_NO_NOTIFY, &w), PSMSGR_OK);
    uint32_t gen;
    assert_rc(publish_str(w, "first", NULL), PSMSGR_OK);
    assert_rc(publish_str(w, "hello", &gen), PSMSGR_OK);
    psmsgr_state_writer_close(w);
    char value[64];
    snprintf(value, sizeof value, "value         generation %" PRIu32 ", length 5, age ", gen);

    assert_int_equal(dump(CHAN), 0);
    assert_output("config_flags  0x00000001 NO_NOTIFY");
    assert_output("latest        0x");
    assert_output("<- latest");
    assert_output(value);
    assert_output("writer        not running");
    assert_null(strstr(run.out, "STALE"));
    assert_null(strstr(run.out, "payload       "));
}

static void retired_channel(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 64, 2, 0, &w), PSMSGR_OK);
    assert_rc(publish_str(w, "hello", NULL), PSMSGR_OK);
    psmsgr_state_writer_close(w);
    uint32_t st = PSMI_STATE_RETIRED;
    assert_int_equal(
        raw_write(data_path(CHAN), &st, sizeof st, (uint64_t)offsetof(psmi_header, state)), 0);

    assert_int_equal(dump(CHAN), 0);
    assert_output("state         0x00000001 RETIRED");
    assert_output("<- latest");
    assert_output("value         no data"); /* readers treat a retired file as absent */
}

static void corrupt_header_exits_1(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 64, 2, 0, &w), PSMSGR_OK);
    assert_rc(publish_str(w, "hello", NULL), PSMSGR_OK);
    psmsgr_state_writer_close(w);
    psmi_header good;
    assert_int_equal(raw_header(CHAN, &good), 0);

    static const struct {
        size_t off;
        uint32_t value;
        const char *message;
    } cases[] = {
        { offsetof(psmi_header, magic), 0x12345678, "bad magic" },
        { offsetof(psmi_header, version_major), 2, "unsupported major version" },
        { offsetof(psmi_header, header_size), 64, "bad header_size" },
        { offsetof(psmi_header, slot_count), 99, "slot_count out of range" },
        { offsetof(psmi_header, slot_count), 1, "slot_count out of range" },
        { offsetof(psmi_header, capacity), UINT32_MAX, "capacity out of range" },
        { offsetof(psmi_header, slot_stride), 65, "slot_stride does not match capacity" },
        { offsetof(psmi_header, slot_count), 16, "file shorter than its slots" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        assert_int_equal(raw_write(data_path(CHAN), &good, sizeof good, 0), 0);
        size_t n = cases[i].off == offsetof(psmi_header, version_major) ? 2 : 4;
        assert_int_equal(raw_write(data_path(CHAN), &cases[i].value, n, (uint64_t)cases[i].off), 0);
        assert_int_equal(dump(CHAN), 1);
        assert_output("invalid channel file");
        assert_output(cases[i].message);
    }

    /* Too short for a header; and not a regular file. */
    assert_int_equal(write_file(data_path(CHAN), &good, 100), 0);
    assert_int_equal(dump(CHAN), 1);
    assert_output("shorter than a header");
    assert_int_equal(remove_file(data_path(CHAN)), 0);
    assert_int_equal(make_dir(data_path(CHAN)), 0);
    assert_int_equal(dump(CHAN), 1);
    assert_output("not a regular file");
    assert_int_equal(remove_dir(data_path(CHAN)), 0);

    /* Random bytes. */
    unsigned char junk[4096];
    srand(1);
    for (int round = 0; round < 8; ++round) {
        for (size_t i = 0; i < sizeof junk; ++i)
            junk[i] = (unsigned char)rand();
        assert_int_equal(write_file(data_path(CHAN), junk, sizeof junk), 0);
        assert_int_equal(dump(CHAN), 1);
        assert_output("invalid channel file");
    }
}

static void stale_latest_and_odd_seq_are_flagged(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 64, 3, 0, &w), PSMSGR_OK);
    assert_rc(publish_str(w, "hello", NULL), PSMSGR_OK);
    psmsgr_state_writer_close(w);

    psmi_header h;
    assert_int_equal(raw_header(CHAN, &h), 0);
    uint32_t slot = psmi_latest_slot(h.latest);
    uint32_t stale = h.latest + (1u << 4); /* next tag, same slot */
    uint32_t odd = 3;
    uint32_t other = (slot + 1) % h.slot_count;
    assert_int_equal(
        raw_write(data_path(CHAN), &stale, sizeof stale, (uint64_t)offsetof(psmi_header, latest)),
        0);
    assert_int_equal(raw_write(data_path(CHAN), &odd, sizeof odd,
                               (uint64_t)(PSMI_HEADER_SIZE + (uint64_t)other * h.slot_stride)),
                     0);

    assert_int_equal(dump(CHAN), 0);
    assert_output("STALE: slot seq 2 (tag 1); readers get BUSY");
    assert_output("odd: being written, or aborted/crashed");
    assert_output("value         channel busy");
}

static void out_of_range_latest_is_invalid(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 64, 3, 0, &w), PSMSGR_OK);
    assert_rc(publish_str(w, "hello", NULL), PSMSGR_OK);
    psmsgr_state_writer_close(w);

    uint32_t bad = 5; /* slot 5 of 3 */
    assert_int_equal(
        raw_write(data_path(CHAN), &bad, sizeof bad, (uint64_t)offsetof(psmi_header, latest)), 0);
    assert_int_equal(dump(CHAN), 1);
    assert_output("INVALID: readers get FORMAT");
    assert_output("value         invalid channel format");
}

static void oversized_latest_length_is_invalid(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 64, 3, 0, &w), PSMSGR_OK);
    assert_rc(publish_str(w, "hello", NULL), PSMSGR_OK);
    psmsgr_state_writer_close(w);

    psmi_header h;
    assert_int_equal(raw_header(CHAN, &h), 0);
    uint32_t length = h.capacity + 1;
    uint64_t slot = PSMI_HEADER_SIZE + (uint64_t)psmi_latest_slot(h.latest) * h.slot_stride;
    assert_int_equal(raw_write(data_path(CHAN), &length, sizeof length,
                               slot + (uint64_t)offsetof(psmi_slot, length)),
                     0);

    assert_int_equal(dump(CHAN), 1);
    assert_output("INVALID: length > capacity; readers get FORMAT");
    assert_output("length > capacity  <- latest");
    assert_output("value         invalid channel format");
}

static void hex_dumps_the_latest_payload(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 2000, 2, 0, &w), PSMSGR_OK);
    uint32_t gen;
    assert_rc(publish_str(w, "hello, psmsgr!", &gen), PSMSGR_OK);

    char payload[64];
    snprintf(payload, sizeof payload, "payload       generation %" PRIu32 ", 14 bytes", gen);
    assert_int_equal(dump(CHAN, "--hex"), 0);
    assert_output(payload);
    assert_output("  00000000  68 65 6c 6c 6f 2c 20 70  73 6d 73 67 72 21        |hello, psmsgr!|");
    assert_null(strstr(run.out, "more bytes"));

    /* Capped at 1 KiB. */
    static unsigned char big[2000];
    memset(big, 'x', sizeof big);
    assert_rc(psmsgr_state_publish(w, big, sizeof big, &gen), PSMSGR_OK);
    snprintf(payload, sizeof payload, "payload       generation %" PRIu32 ", 2000 bytes", gen);
    assert_int_equal(dump(CHAN, "--hex"), 0);
    assert_output(payload);
    assert_output("  000003f0  78 78");
    assert_null(strstr(run.out, "  00000400  "));
    assert_output("  ... 976 more bytes");

    /* Nothing published on a zero-capacity channel. */
    psmsgr_state_writer_close(w);
    assert_rc(open_writer("empty", 0, 2, 0, &w), PSMSGR_OK);
    assert_int_equal(dump("empty", "--hex"), 0);
    assert_output("payload       no data");
    assert_rc(psmsgr_state_publish(w, NULL, 0, &gen), PSMSGR_OK);
    snprintf(payload, sizeof payload, "payload       generation %" PRIu32 ", 0 bytes", gen);
    assert_int_equal(dump("empty", "--hex"), 0);
    assert_output(payload);
    psmsgr_state_writer_close(w);
}

static void watch_redraws_on_change(uint32_t flags)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 64, 3, flags, &w), PSMSGR_OK);
    uint32_t gen;
    assert_rc(publish_str(w, "one", &gen), PSMSGR_OK);

    char want[2][64];
    snprintf(want[0], sizeof want[0], "value         generation %" PRIu32 ",", gen);
    snprintf(want[1], sizeof want[1], "value         generation %" PRIu32 ",", gen_after(gen, 1));
    proc_start(&run, CHAN, "--watch", (const char *)NULL);
    bool first = proc_read_until(&run, want[0], 30000);
    int published = first ? publish_str(w, "two", NULL) : PSMSGR_OK;
    bool second = first && published == PSMSGR_OK && proc_read_until(&run, want[1], 30000);
    /* The tool is stopped and reaped before anything is asserted. */
    proc_stop(&run);
    int status = proc_wait(&run);
    psmsgr_state_writer_close(w);
    assert_rc(published, PSMSGR_OK);
    if (!second)
        cmocka_print_error("output:\n%s\n", run.out);
    assert_true(second);
    assert_int_equal(status, 0);
}

static void watch_with_notify(void **state)
{
    watch_redraws_on_change(0);
}

static void watch_polls_without_notify(void **state)
{
    watch_redraws_on_change(PSMSGR_STATE_NO_NOTIFY);
}

#ifdef _WIN32
/* The tool reads the file the library opens: the directory resolved as
 * state-channel.md §9.1 says, not used as given. "sub " names "sub" (Win32
 * normalization drops the trailing space), while a verbatim path can create
 * a "sub " too; and a verbatim --dir is used as is. */
static void dir_is_resolved_like_the_library(void **state)
{
    char sub[600], sub_space[600], verbatim[600], verbatim_space[600];
    snprintf(sub, sizeof sub, "%s\\sub", test_dir);
    snprintf(sub_space, sizeof sub_space, "%s ", sub);
    snprintf(verbatim, sizeof verbatim, "\\\\?\\%s", sub);
    snprintf(verbatim_space, sizeof verbatim_space, "%s ", verbatim);
    assert_int_equal(make_dir(sub), 0);
    assert_int_equal(make_dir(verbatim_space), 0);

    psmsgr_state_writer *w = NULL, *other = NULL;
    psmsgr_state_options o = make_opts(64, 2, 0);
    o.dir = sub;
    assert_rc(psmsgr_state_writer_open(CHAN, &o, &w), PSMSGR_OK);
    o = make_opts(320, 2, 0);
    o.dir = verbatim_space;
    assert_rc(psmsgr_state_writer_open(CHAN, &o, &other), PSMSGR_OK);

    assert_int_equal(dump("--dir", sub_space, CHAN), 0);
    assert_output("capacity      64\n");
    assert_null(strstr(run.out, "capacity      320"));
    assert_int_equal(dump("--dir", verbatim, CHAN), 0);
    assert_output("capacity      64\n");
    assert_int_equal(dump("--dir", verbatim_space, CHAN), 0);
    assert_output("capacity      320\n");

    psmsgr_state_writer_close(other);
    psmsgr_state_writer_close(w);
}

/* PSMSGR_DIR is read as UTF-16, as the library reads it (state-channel.md
 * §9.1): a directory outside the ANSI code page names the same file as
 * --dir. */
static void env_dir_outside_the_code_page(void **state)
{
    char dir[600];
    snprintf(dir, sizeof dir, "%s\\%s", test_dir, NON_ASCII_NAME);
    assert_int_equal(make_dir(dir), 0);
    psmsgr_state_writer *w = NULL;
    psmsgr_state_options o = make_opts(64, 2, 0);
    o.dir = dir;
    assert_rc(psmsgr_state_writer_open(CHAN, &o, &w), PSMSGR_OK);

    assert_int_equal(dump("--dir", dir, CHAN), 0);
    assert_output("capacity      64\n");
    set_env("PSMSGR_DIR", dir);
    no_dir = true;
    int rc = dump(CHAN);
    no_dir = false;
    unset_env("PSMSGR_DIR");
    assert_int_equal(rc, 0);
    assert_output("capacity      64\n");
    assert_output(NON_ASCII_NAME); /* the path shown, as UTF-8 */
    psmsgr_state_writer_close(w);
}

/* The arguments as UTF-8: the C runtime passes main() the ANSI code page's. */
static char **utf8_argv(int *argc)
{
    wchar_t **w = CommandLineToArgvW(GetCommandLineW(), argc);
    char **argv = w != NULL ? calloc((size_t)*argc + 1, sizeof *argv) : NULL;
    if (argv == NULL) {
        fprintf(stderr, "cannot read the command line\n");
        exit(2);
    }
    for (int i = 0; i < *argc; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w[i], -1, NULL, 0, NULL, NULL);
        if (n <= 0 || (argv[i] = malloc((size_t)n)) == NULL ||
            WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w[i], -1, argv[i], n, NULL, NULL) !=
                n) {
            fprintf(stderr, "argument %d is not valid UTF-16\n", i);
            exit(2);
        }
    }
    LocalFree(w);
    return argv;
}
#endif

int main(int argc, char **argv)
{
#ifdef _WIN32
    argv = utf8_argv(&argc);
#endif
    if (argc < 2) {
        fprintf(stderr, "usage: %s <command to run psmsgr-dump>...\n", argv[0]);
        return 2;
    }
    tool_argv = argv + 1;
    tool_argc = argc - 1;

    const struct CMUnitTest tests[] = {
        TEST(usage_errors_exit_2),
        TEST(missing_channel_exits_1),
        TEST(never_published),
        TEST(published),
        TEST(retired_channel),
        TEST(corrupt_header_exits_1),
        TEST(stale_latest_and_odd_seq_are_flagged),
        TEST(out_of_range_latest_is_invalid),
        TEST(oversized_latest_length_is_invalid),
        TEST(hex_dumps_the_latest_payload),
        TEST(watch_with_notify),
        TEST(watch_polls_without_notify),
#ifdef _WIN32
        TEST(dir_is_resolved_like_the_library),
        TEST(env_dir_outside_the_code_page),
#endif
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
