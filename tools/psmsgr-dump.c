/* SPDX-License-Identifier: Apache-2.0 */
/*
 * psmsgr-dump: prints a state channel's header, slots, writer liveness and,
 * optionally, a hexdump of the latest value (spec/c-api.md, "Tools").
 *
 * The header and slot fields come from a raw, read-only view of the data
 * file, validated like a reader's attach (state-channel.md §6.1) before any
 * field is trusted. Everything consistent (the latest value, liveness) goes
 * through the public API.
 */
#include <psmsgr/psmsgr.h>

#include "layout.h"
#include "os.h"

#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define EXIT_INVALID 1 /* channel missing or invalid */
#define EXIT_USAGE   2

#define HEX_MAX          1024u /* payload bytes shown by --hex */
#define BUSY_RETRIES     16
#define WATCH_TIMEOUT_MS 1000 /* also bounds how late an unlink or a dead writer shows */
#define WATCH_POLL_MS    100  /* NO_NOTIFY channels */

static const char usage_text[] =
    "usage: psmsgr-dump <name> [--dir D] [--watch] [--hex]\n"
    "\n"
    "Prints a state channel's header, its slots, writer liveness and the latest\n"
    "value.\n"
    "\n"
#ifdef _WIN32
    "  --dir D   channel directory (default: %PSMSGR_DIR%; there is no other)\n"
#else
    "  --dir D   channel directory (default: $PSMSGR_DIR, else /dev/shm)\n"
#endif
    "  --watch   redraw whenever the channel changes; Ctrl-C to stop. A missing\n"
    "            or invalid channel is shown and watched, not an error.\n"
    "  --hex     hexdump the latest payload (at most 1024 bytes)\n"
    "  -h, --help\n"
    "\n"
    "The header and slot fields are a raw snapshot of the file and may be torn\n"
    "while a writer is active. Only the \"value\" line and the hexdump are\n"
    "consistent: they are read through the library, like any reader.\n"
    "\n"
    "Exit status: 0 ok, 1 channel missing or invalid, 2 usage error.\n";

typedef struct options {
    const char *name;
    const char *dir; /* as given; NULL: the library's default */
    bool watch;
    bool hex;
} options;

static volatile sig_atomic_t stop;

/* Output, in UTF-8. On Windows a console is written in UTF-16, so the text
 * shows whatever its code page, which is left as it is: the console may be
 * shared with other programs. */
__attribute__((format(printf, 2, 0))) static void vout(FILE *f, const char *fmt, va_list ap)
{
#ifdef _WIN32
    HANDLE h = GetStdHandle(f == stderr ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);
    DWORD mode;
    if (GetConsoleMode(h, &mode)) {
        char small[1024], *s = small;
        va_list again;
        va_copy(again, ap);
        int n = vsnprintf(small, sizeof small, fmt, ap);
        if (n >= (int)sizeof small && (s = malloc((size_t)n + 1)) != NULL)
            (void)vsnprintf(s, (size_t)n + 1, fmt, again);
        va_end(again);
        int wn = s != NULL && n > 0 ? MultiByteToWideChar(CP_UTF8, 0, s, n, NULL, 0) : 0;
        /* Room to write each LF as CRLF: a console may have been set (by
         * another program) to not return the carriage on LF. */
        wchar_t *w = wn > 0 ? malloc(2 * (size_t)wn * sizeof *w) : NULL;
        if (w != NULL && MultiByteToWideChar(CP_UTF8, 0, s, n, w + wn, wn) == wn) {
            size_t len = 0;
            for (int i = 0; i < wn; ++i) {
                if (w[wn + i] == L'\n' && (len == 0 || w[len - 1] != L'\r'))
                    w[len++] = L'\r';
                w[len++] = w[wn + i];
            }
            DWORD written;
            (void)WriteConsoleW(h, w, (DWORD)len, &written, NULL);
        }
        free(w);
        if (s != small)
            free(s);
        return;
    }
#endif
    (void)vfprintf(f, fmt, ap);
}

__attribute__((format(printf, 1, 2))) static void out(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vout(stdout, fmt, ap);
    va_end(ap);
}

__attribute__((format(printf, 1, 2))) static void err_out(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vout(stderr, fmt, ap);
    va_end(ap);
}

__attribute__((format(printf, 1, 2))) static void error(const char *fmt, ...)
{
    fflush(stdout);
    err_out("psmsgr-dump: ");
    va_list ap;
    va_start(ap, fmt);
    vout(stderr, fmt, ap);
    va_end(ap);
    err_out("\n");
}

#ifndef _WIN32
static void on_signal(int sig)
{
    (void)sig;
    stop = 1;
}
#endif

/* The data file: opened by `file`, shown as `shown` (UTF-8). */
typedef struct target {
    const psmi_char *file;
    const char *shown;
} target;

/* ---- formatting ------------------------------------------------------------ */

static void fmt_duration(char *buf, size_t n, uint64_t ns)
{
    if (ns < 1000u)
        snprintf(buf, n, "%" PRIu64 " ns", ns);
    else if (ns < 1000000u)
        snprintf(buf, n, "%.1f us", (double)ns / 1e3);
    else if (ns < 1000000000u)
        snprintf(buf, n, "%.1f ms", (double)ns / 1e6);
    else
        snprintf(buf, n, "%.3f s", (double)ns / 1e9);
}

/* Age of a CLOCK_MONOTONIC timestamp, or "?" for one in the future (torn). */
static void fmt_age(char *buf, size_t n, uint64_t timestamp_ns, uint64_t now)
{
    if (timestamp_ns > now)
        snprintf(buf, n, "?");
    else
        fmt_duration(buf, n, now - timestamp_ns);
}

static void fmt_realtime(char *buf, size_t n, uint64_t ns)
{
    time_t secs = (time_t)(ns / 1000000000u);
    struct tm tm;
    char date[64];
#ifdef _WIN32
    if (localtime_s(&tm, &secs) != 0 ||
#else
    if (localtime_r(&secs, &tm) == NULL ||
#endif
        strftime(date, sizeof date, "%Y-%m-%d %H:%M:%S", &tm) == 0) {
        snprintf(buf, n, "%" PRIu64 " ns", ns);
        return;
    }
    char zone[16] = "";
    (void)strftime(zone, sizeof zone, "%z", &tm);
    snprintf(buf, n, "%s.%03u %s", date, (unsigned)(ns % 1000000000u / 1000000u), zone);
}

static void hexdump(const unsigned char *p, uint32_t len)
{
    for (uint32_t off = 0; off < len; off += 16) {
        uint32_t row = len - off < 16 ? len - off : 16;
        out("  %08" PRIx32 " ", off);
        for (uint32_t i = 0; i < 16; ++i) {
            if (i == 8)
                out(" ");
            if (i < row)
                out(" %02x", p[off + i]);
            else
                out("   ");
        }
        out("  |");
        for (uint32_t i = 0; i < row; ++i) {
            unsigned char c = p[off + i];
            out("%c", c >= 0x20 && c < 0x7f ? c : '.');
        }
        out("|\n");
    }
}

/* ---- raw view ------------------------------------------------------------------ */

/* The checks of a reader's attach (§6.1). NULL if the header is valid. */
static const char *header_problem(const psmi_header *h, uint64_t file_bytes)
{
    if (h->magic != PSMI_MAGIC)
        return "bad magic";
    if (h->version_major != PSMI_VERSION_MAJOR)
        return "unsupported major version";
    if (h->header_size != PSMI_HEADER_SIZE)
        return "bad header_size";
    if (h->slot_header_size != PSMI_SLOT_HEADER_SIZE)
        return "bad slot_header_size";
    if (h->slot_count < PSMI_MIN_SLOTS || h->slot_count > PSMI_MAX_SLOTS)
        return "slot_count out of range";
    if (h->capacity > PSMSGR_STATE_MAX_CAPACITY)
        return "capacity out of range";
    if (h->slot_stride != psmi_slot_stride(h->capacity))
        return "slot_stride does not match capacity";
    if (psmi_file_size(h->slot_count, h->slot_stride) > file_bytes)
        return "file shorter than its slots";
    return NULL;
}

static void print_header(const psmi_header *h)
{
    char magic[5];
    memcpy(magic, &h->magic, 4);
    for (int i = 0; i < 4; ++i)
        if (magic[i] < 0x20 || magic[i] >= 0x7f)
            magic[i] = '.';
    magic[4] = '\0';
    char created[96];
    fmt_realtime(created, sizeof created, h->created_realtime_ns);

    out("magic         0x%08" PRIx32 " \"%s\"\n", h->magic, magic);
    out("version       %u.%u\n", (unsigned)h->version_major, (unsigned)h->version_minor);
    out("header_size   %" PRIu32 "\n", h->header_size);
    out("slot_header   %" PRIu32 "\n", h->slot_header_size);
    out("slots         %" PRIu32 " x %" PRIu32 " B stride\n", h->slot_count, h->slot_stride);
    out("capacity      %" PRIu32 "\n", h->capacity);
    out("payload_type  0x%08" PRIx32 " (%" PRIu32 ")\n", h->payload_type, h->payload_type);
    out("config_flags  0x%08" PRIx32 "%s\n", h->config_flags,
        (h->config_flags & PSMI_CONFIG_NO_NOTIFY) ? " NO_NOTIFY" : "");
    out("state         0x%08" PRIx32 "%s\n", h->state,
        (h->state & PSMI_STATE_RETIRED) ? " RETIRED" : "");
    out("writer_pid    %" PRIu32 "\n", h->writer_pid);
    out("created       %s\n", created);
}

/* Returns false if readers get FORMAT from this `latest`. */
static bool print_latest(uint32_t latest, const psmi_slot *slots, const psmi_header *h)
{
    if (latest == PSMI_LATEST_NONE) {
        out("latest        none (nothing published)\n");
        return true;
    }
    uint32_t i = psmi_latest_slot(latest);
    uint32_t tag = (latest >> 4) & PSMI_LATEST_TAG_MASK;
    out("latest        0x%08" PRIx32 ": slot %" PRIu32 ", tag %" PRIu32, latest, i, tag);
    if (!psmi_latest_valid(latest, h->slot_count)) {
        out("  INVALID: readers get FORMAT\n");
        return false;
    }
    bool ok = true;
    uint32_t seq = slots[i].seq;
    if ((seq & 1u) != 0 || psmi_latest(i, seq) != latest) {
        out("  STALE: slot seq %" PRIu32 " (tag %" PRIu32 "); readers get BUSY", seq,
            (seq >> 1) & PSMI_LATEST_TAG_MASK);
    } else if (slots[i].length > h->capacity) {
        out("  INVALID: length > capacity; readers get FORMAT");
        ok = false;
    }
    out("\n");
    return ok;
}

static void print_slots(const psmi_slot *slots, const psmi_header *h, uint32_t latest)
{
    uint64_t now = psmsgr_now_ns();
    out("slot  seq         generation  length      age\n");
    for (uint32_t i = 0; i < h->slot_count; ++i) {
        const psmi_slot *s = &slots[i];
        char age[32] = "-";
        if (s->seq != 0)
            fmt_age(age, sizeof age, s->timestamp_ns, now);
        char notes[96];
        snprintf(notes, sizeof notes, "%s%s%s",
                 (s->seq & 1u) ? "  odd: being written, or aborted/crashed" : "",
                 s->length > h->capacity ? "  length > capacity" : "",
                 latest != PSMI_LATEST_NONE && psmi_latest_slot(latest) == i ? "  <- latest" : "");
        out("%-4" PRIu32 "  %-10" PRIu32 "  %-10" PRIu32 "  %-10" PRIu32 "  %-*s%s\n", i, s->seq,
            s->generation, s->length, notes[0] != '\0' ? 10 : 0, age, notes);
    }
}

/* ---- raw file ---------------------------------------------------------------- */

/* The data file, opened read-only as a regular file, never through a
 * symbolic link. */
#ifdef _WIN32

/* Read through a view, as the library reads (a view is not guaranteed
 * coherent with ReadFile). The view is of the size at open. */
typedef struct raw_file {
    const unsigned char *view;
    uint64_t size;
} raw_file;

/* 0, or EXIT_INVALID after printing why. */
static int raw_open(const target *t, raw_file *f)
{
    *f = (raw_file){ NULL, 0 };
    HANDLE h = CreateFileW(
        t->file, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
            error("channel not found: %s", t->shown);
        else
            error("cannot open %s: Windows error %lu", t->shown, (unsigned long)e);
        return EXIT_INVALID;
    }
    int rc = EXIT_INVALID;
    FILE_ATTRIBUTE_TAG_INFO tag;
    LARGE_INTEGER size;
    if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof tag) ||
        !GetFileSizeEx(h, &size)) {
        error("cannot stat %s: Windows error %lu", t->shown, (unsigned long)GetLastError());
        goto out;
    }
    if (tag.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
        error("invalid channel file %s: not a regular file", t->shown);
        goto out;
    }
    rc = 0;
    if (size.QuadPart == 0) /* nothing to map: shorter than a header */
        goto out;
    HANDLE m = CreateFileMappingW(h, NULL, PAGE_READONLY, 0, 0, NULL);
    f->view = m != NULL ? MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0) : NULL;
    if (m != NULL)
        CloseHandle(m);
    if (f->view == NULL) {
        error("cannot map %s: Windows error %lu", t->shown, (unsigned long)GetLastError());
        rc = EXIT_INVALID;
        goto out;
    }
    f->size = (uint64_t)size.QuadPart;
out:
    CloseHandle(h);
    return rc;
}

static bool raw_read(const raw_file *f, void *buf, size_t n, uint64_t off)
{
    if (off > f->size || n > f->size - off)
        return false;
    memcpy(buf, f->view + off, n);
    return true;
}

static void raw_close(raw_file *f)
{
    if (f->view != NULL)
        UnmapViewOfFile(f->view);
}

#else

typedef struct raw_file {
    int fd;
    uint64_t size;
} raw_file;

/* 0, or EXIT_INVALID after printing why. */
static int raw_open(const target *t, raw_file *f)
{
    f->fd = open(t->file, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (f->fd < 0) {
        if (errno == ENOENT)
            error("channel not found: %s", t->shown);
        else
            error("cannot open %s: %s", t->shown, strerror(errno));
        return EXIT_INVALID;
    }
    struct stat st;
    if (fstat(f->fd, &st) != 0) {
        error("cannot stat %s: %s", t->shown, strerror(errno));
    } else if (!S_ISREG(st.st_mode)) {
        error("invalid channel file %s: not a regular file", t->shown);
    } else {
        f->size = (uint64_t)st.st_size;
        return 0;
    }
    (void)close(f->fd);
    return EXIT_INVALID;
}

static bool raw_read(const raw_file *f, void *buf, size_t n, uint64_t off)
{
    return pread(f->fd, buf, n, (off_t)off) == (ssize_t)n;
}

static void raw_close(raw_file *f)
{
    (void)close(f->fd);
}

#endif

/* Prints the raw view of the data file. Returns 0 or EXIT_INVALID. `*read_ok`
 * is true iff the whole view was read, even if `latest` is invalid. */
static int dump_raw(const target *t, bool *read_ok)
{
    *read_ok = false;
    raw_file f;
    if (raw_open(t, &f) != 0)
        return EXIT_INVALID;
    int rc = EXIT_INVALID;
    psmi_header h;
    psmi_slot slots[PSMI_MAX_SLOTS];
    const char *problem = NULL;
    if (f.size < sizeof h || !raw_read(&f, &h, sizeof h, 0)) {
        error("invalid channel file %s: shorter than a header", t->shown);
        goto out;
    }
    print_header(&h);
    if ((problem = header_problem(&h, f.size)) != NULL) {
        error("invalid channel file %s: %s", t->shown, problem);
        goto out;
    }
    /* The header copy is older than the slots read below; reread `latest`
     * just before them to keep the snapshot's window small. */
    uint32_t latest = h.latest;
    if (!raw_read(&f, &latest, sizeof latest, offsetof(psmi_header, latest)))
        goto short_read;
    for (uint32_t i = 0; i < h.slot_count; ++i) {
        if (!raw_read(&f, &slots[i], sizeof slots[i],
                      PSMI_HEADER_SIZE + (uint64_t)i * h.slot_stride))
            goto short_read;
    }
    *read_ok = true;
    rc = print_latest(latest, slots, &h) ? 0 : EXIT_INVALID;
    print_slots(slots, &h, latest);
    goto out;
short_read:
    error("%s changed size while being read", t->shown);
out:
    raw_close(&f);
    return rc;
}

/* ---- API view -------------------------------------------------------------- */

static int peek(psmsgr_state_reader *r, psmsgr_state_info *info)
{
    int rc = PSMSGR_E_BUSY;
    for (int i = 0; i < BUSY_RETRIES && rc == PSMSGR_E_BUSY; ++i)
        rc = psmsgr_state_peek(r, info);
    return rc;
}

static void print_liveness(psmsgr_state_reader *r)
{
    int alive = psmsgr_state_writer_alive(r);
    if (alive == 1)
        out("writer        alive\n");
    else if (alive == 0)
        out("writer        not running\n");
    else if (alive == PSMSGR_E_SYS)
        out("writer        unknown: %s\n", strerror(errno));
    else
        out("writer        unknown: %s\n", psmsgr_strerror(alive));
}

static void print_value(psmsgr_state_reader *r)
{
    psmsgr_state_info info;
    int rc = peek(r, &info);
    if (rc != PSMSGR_OK) {
        out("value         %s\n", psmsgr_strerror(rc));
        return;
    }
    char age[32];
    fmt_age(age, sizeof age, info.timestamp_ns, psmsgr_now_ns());
    out("value         generation %" PRIu32 ", length %" PRIu32 ", age %s\n", info.generation,
        info.length, age);
}

static void print_hex(psmsgr_state_reader *r)
{
    psmsgr_state_desc desc;
    int rc = psmsgr_state_describe(r, &desc);
    if (rc != PSMSGR_OK) {
        out("payload       %s\n", psmsgr_strerror(rc));
        return;
    }
    /* capacity <= 16 MiB; the whole payload is copied so the read is atomic. */
    unsigned char *buf = desc.capacity != 0 ? malloc(desc.capacity) : NULL;
    if (desc.capacity != 0 && buf == NULL) {
        out("payload       out of memory\n");
        return;
    }
    psmsgr_state_info info;
    rc = PSMSGR_E_BUSY;
    for (int i = 0; i < BUSY_RETRIES && rc == PSMSGR_E_BUSY; ++i)
        rc = psmsgr_state_read(r, buf, desc.capacity, &info);
    if (rc != PSMSGR_OK) {
        out("payload       %s\n", psmsgr_strerror(rc));
    } else {
        out("payload       generation %" PRIu32 ", %" PRIu32 " bytes\n", info.generation,
            info.length);
        hexdump(buf, info.length < HEX_MAX ? info.length : HEX_MAX);
        if (info.length > HEX_MAX)
            out("  ... %" PRIu32 " more bytes\n", info.length - HEX_MAX);
    }
    free(buf);
}

static int dump(psmsgr_state_reader *r, const options *o, const target *t)
{
    out("channel       %s (%s)\n", o->name, t->shown);
    bool read_ok;
    int rc = dump_raw(t, &read_ok);
    print_liveness(r);
    if (read_ok) {
        print_value(r);
        if (o->hex)
            print_hex(r);
    }
    fflush(stdout);
    return rc;
}

/* ---- watch ----------------------------------------------------------------- */

/* What a redraw depends on, apart from the ages. */
typedef struct watch_key {
    uint64_t dev;   /* the data file's volume, or 0 */
    uint8_t id[16]; /* and its identity on it */
    int peek_rc;
    uint32_t generation;
    int alive;
} watch_key;

static watch_key watch_key_of(psmsgr_state_reader *r, const target *t)
{
    watch_key k = { 0 };
#ifdef _WIN32
    HANDLE h =
        CreateFileW(t->file, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                    OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    FILE_ID_INFO id;
    if (h != INVALID_HANDLE_VALUE) {
        if (GetFileInformationByHandleEx(h, FileIdInfo, &id, sizeof id)) {
            k.dev = id.VolumeSerialNumber;
            memcpy(k.id, id.FileId.Identifier, sizeof k.id);
        }
        CloseHandle(h);
    }
#else
    struct stat st;
    if (lstat(t->file, &st) == 0) {
        k.dev = (uint64_t)st.st_dev;
        memcpy(k.id, &st.st_ino, sizeof st.st_ino);
    }
#endif
    psmsgr_state_info info;
    k.peek_rc = peek(r, &info);
    k.generation = k.peek_rc == PSMSGR_OK ? info.generation : 0;
    k.alive = psmsgr_state_writer_alive(r);
    return k;
}

static bool watch_key_equal(const watch_key *a, const watch_key *b)
{
    return a->dev == b->dev && memcmp(a->id, b->id, sizeof a->id) == 0 &&
           a->peek_rc == b->peek_rc && a->generation == b->generation && a->alive == b->alive;
}

#ifdef _WIN32
static void sleep_ms(unsigned ms)
{
    Sleep(ms);
}

/* Ctrl+C and Ctrl+Break set `stop`, every time (a handler installed with
 * signal() is reset after the first); a wait sees it within
 * WATCH_TIMEOUT_MS. The others (closing the console) end the process. */
static BOOL WINAPI on_ctrl(DWORD event)
{
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT)
        return FALSE;
    stop = 1;
    return TRUE;
}

/* Returns whether stdout is a console. */
static bool watch_setup(void)
{
    (void)SetConsoleCtrlHandler(on_ctrl, TRUE);
    DWORD mode;
    return GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &mode) != 0;
}

/* Clears the visible rows, not the scrollback, and homes the cursor on the
 * first, as ESC[H ESC[2J does; with the console's own functions, since
 * escape sequences would need its mode changed. Whole rows, from column 0,
 * where every line starts, even in a window scrolled sideways. */
static void clear_screen(void)
{
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (!GetConsoleScreenBufferInfo(h, &info))
        return;
    SHORT top = info.srWindow.Top;
    DWORD rows = (DWORD)(info.srWindow.Bottom - top + 1), done;
    DWORD cells = rows * (DWORD)info.dwSize.X;
    COORD home = { 0, top };
    (void)FillConsoleOutputCharacterW(h, L' ', cells, home, &done);
    (void)FillConsoleOutputAttribute(h, info.wAttributes, cells, home, &done);
    (void)SetConsoleCursorPosition(h, home);
}
#else
static void sleep_ms(unsigned ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    (void)nanosleep(&ts, NULL); /* EINTR: the caller checks `stop` */
}

/* Returns whether stdout is a terminal. */
static bool watch_setup(void)
{
    /* No SA_RESTART: SIGINT must interrupt the wait. */
    struct sigaction sa = { .sa_handler = on_signal };
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);
    return isatty(STDOUT_FILENO) == 1;
}

static void clear_screen(void)
{
    out("\033[H\033[2J");
}
#endif

static int watch(psmsgr_state_reader *r, const options *o, const target *t)
{
    bool tty = watch_setup();
    watch_key key = watch_key_of(r, t);
    for (bool first = true; !stop; first = false) {
        if (tty)
            clear_screen();
        else if (!first)
            out("\n");
        (void)dump(r, o, t);

        watch_key next = key;
        while (!stop && watch_key_equal(&next, &key)) {
            int rc = psmsgr_state_wait(r, key.generation, WATCH_TIMEOUT_MS);
            if (rc != PSMSGR_OK && rc != PSMSGR_E_TIMEOUT && rc != PSMSGR_E_INTR)
                sleep_ms(WATCH_POLL_MS); /* NOTSUP (NO_NOTIFY), FORMAT, SYS */
            if (!stop)
                next = watch_key_of(r, t);
        }
        key = next;
    }
    return 0;
}

/* ---- main ------------------------------------------------------------------ */

static int usage_error(const char *msg)
{
    if (msg != NULL)
        err_out("psmsgr-dump: %s\n", msg);
    err_out("%s", usage_text);
    return EXIT_USAGE;
}

#ifdef _WIN32
/* A UTF-16 string as a new UTF-8 one, or NULL. */
static char *utf8(const wchar_t *w)
{
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, -1, NULL, 0, NULL, NULL);
    char *s = n > 0 ? malloc((size_t)n) : NULL;
    if (s != NULL &&
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, -1, s, n, NULL, NULL) != n) {
        free(s);
        s = NULL;
    }
    return s;
}

#endif

static int run(int argc, char **argv)
{
    static const struct option longopts[] = {
        { "dir", required_argument, NULL, 'd' },
        { "watch", no_argument, NULL, 'w' },
        { "hex", no_argument, NULL, 'x' },
        { "help", no_argument, NULL, 'h' },
        { NULL, 0, NULL, 0 },
    };
    options o = { 0 };
    int c;
    while ((c = getopt_long(argc, argv, "h", longopts, NULL)) != -1) {
        switch (c) {
        case 'd': o.dir = optarg; break;
        case 'w': o.watch = true; break;
        case 'x': o.hex = true; break;
        case 'h': out("%s", usage_text); return 0;
        default:  return usage_error(NULL);
        }
    }
    if (optind != argc - 1)
        return usage_error(optind == argc ? "missing channel name" : "too many arguments");
    o.name = argv[optind];

    /* Validates the name (and dir) before it goes into a path. */
    psmsgr_state_reader *r = NULL;
#ifdef _WIN32
    const wchar_t *env = _wgetenv(L"PSMSGR_DIR");
    if (o.dir == NULL && (env == NULL || env[0] == L'\0'))
        return usage_error("no channel directory: give --dir or set PSMSGR_DIR");
#endif
    int rc = psmsgr_state_reader_open(o.name, o.dir, &r);
    if (rc == PSMSGR_E_INVAL)
        return usage_error("invalid channel name or directory");
    if (rc != PSMSGR_OK) {
        error("%s", strerror(errno));
        return EXIT_INVALID;
    }

    /* The data file's path as the library builds it (state-channel.md §2,
     * §9.1). On Windows that resolves it to an absolute verbatim path, so
     * the tool links the static library for it. */
#ifdef _WIN32
    psmi_paths paths;
    if (psmi_paths_init(&paths, o.dir, o.name) != PSMSGR_OK) {
        psmsgr_state_reader_close(r);
        error("%s", strerror(errno));
        return EXIT_INVALID;
    }
    target t = { paths.data, utf8(paths.data) };
#else
    const char *dir = o.dir;
    if (dir == NULL) {
        dir = getenv("PSMSGR_DIR");
        if (dir == NULL || dir[0] == '\0')
            dir = "/dev/shm";
    }
    size_t len = strlen(dir) + strlen(o.name) + sizeof "/psmsgr..state";
    char *path = malloc(len);
    if (path != NULL)
        snprintf(path, len, "%s/psmsgr.%s.state", dir, o.name);
    target t = { path, path };
#endif
    if (t.shown == NULL) {
        error("out of memory");
        rc = EXIT_INVALID;
    } else {
        rc = o.watch ? watch(r, &o, &t) : dump(r, &o, &t);
    }
#ifdef _WIN32
    free((char *)(uintptr_t)t.shown);
    psmi_paths_free(&paths);
#else
    free(path);
#endif
    psmsgr_state_reader_close(r);
    return rc;
}

#ifdef _WIN32
/* The arguments as UTF-16, passed on as UTF-8 (c-api.md, Tools). */
int wmain(int argc, wchar_t **wargv)
{
    char **argv = calloc((size_t)argc + 1, sizeof *argv);
    if (argv == NULL) {
        error("out of memory");
        return EXIT_INVALID;
    }
    for (int i = 0; i < argc; ++i) {
        if ((argv[i] = utf8(wargv[i])) == NULL)
            return usage_error("an argument is not valid UTF-16");
    }
    return run(argc, argv);
}
#else
int main(int argc, char **argv)
{
    return run(argc, argv);
}
#endif
