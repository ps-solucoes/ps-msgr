/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The OS layer on Linux (os.h): spec/state-channel.md §1–8.
 */
#include "futex.h"
#include "os.h"

#include <psmsgr/psmsgr.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <linux/time_types.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define OPEN_FLAGS (O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)

/* ---- errors --------------------------------------------------------------- */

int psmi_error_save(void)
{
    return errno;
}

void psmi_error_restore(int e)
{
    errno = e;
}

int psmi_error_nomem(void)
{
    errno = ENOMEM;
    return PSMSGR_E_SYS;
}

/* ---- paths and options ---------------------------------------------------- */

int psmi_paths_init(psmi_paths *p, const char *explicit_dir, const char *name)
{
    const char *dir = explicit_dir;
    if (dir == NULL) {
        const char *env = getenv("PSMSGR_DIR");
        dir = (env != NULL && env[0] != '\0') ? env : "/dev/shm";
    }
    size_t dlen = strlen(dir), nlen = strlen(name);
    size_t data_len = dlen + sizeof "/psmsgr." - 1 + nlen + sizeof ".state" - 1;
    size_t lock_len = dlen + sizeof "/psmsgr." - 1 + nlen + sizeof ".lock" - 1;
    char *buf = malloc(dlen + 1 + data_len + 1 + lock_len + 1);
    if (buf == NULL)
        return PSMSGR_E_SYS;
    p->dir = buf;
    memcpy(p->dir, dir, dlen + 1);
    p->data = p->dir + dlen + 1;
    memcpy(p->data, dir, dlen);
    memcpy(p->data + dlen, "/psmsgr.", 8);
    memcpy(p->data + dlen + 8, name, nlen);
    memcpy(p->data + dlen + 8 + nlen, ".state", sizeof ".state");
    p->lock = p->data + data_len + 1;
    memcpy(p->lock, p->data, dlen + 8 + nlen);
    memcpy(p->lock + dlen + 8 + nlen, ".lock", sizeof ".lock");
    p->data_base = p->data + dlen + 1;
    return PSMSGR_OK;
}

void psmi_paths_free(psmi_paths *p)
{
    free(p->dir);
}

bool psmi_mode_valid(uint32_t mode)
{
    return (mode & ~07777u) == 0;
}

/* ---- files ---------------------------------------------------------------- */

int psmi_file_open(const char *path, int how, psmi_file *f)
{
    f->fd = open(path, (how == PSMI_RW ? O_RDWR : O_RDONLY) | OPEN_FLAGS);
    if (f->fd >= 0)
        return PSMSGR_OK;
    return errno == ENOENT ? PSMSGR_E_NODATA : PSMSGR_E_SYS;
}

void psmi_file_close(psmi_file f)
{
    int e = errno;
    (void)close(f.fd);
    errno = e;
}

int psmi_file_stat(psmi_file f, psmi_identity *id, uint64_t *size, bool *regular)
{
    struct stat st;
    if (fstat(f.fd, &st) != 0)
        return PSMSGR_E_SYS;
    *id = (psmi_identity){ .dev = (uint64_t)st.st_dev, .ino = (uint64_t)st.st_ino };
    *size = st.st_size > 0 ? (uint64_t)st.st_size : 0;
    *regular = S_ISREG(st.st_mode);
    return PSMSGR_OK;
}

int psmi_file_read_prefix(psmi_file f, void *buf, size_t n, size_t *got)
{
    ssize_t r = pread(f.fd, buf, n, 0);
    if (r < 0)
        return PSMSGR_E_SYS;
    *got = (size_t)r;
    return PSMSGR_OK;
}

int psmi_path_identity(const char *path, psmi_identity *id)
{
    struct stat st;
    if (lstat(path, &st) != 0)
        return errno == ENOENT ? PSMSGR_E_NODATA : PSMSGR_E_SYS;
    *id = (psmi_identity){ .dev = (uint64_t)st.st_dev, .ino = (uint64_t)st.st_ino };
    return PSMSGR_OK;
}

int psmi_map(psmi_file f, size_t size, int how, bool populate, void **out)
{
    int prot = how == PSMI_RW ? PROT_READ | PROT_WRITE : PROT_READ;
    void *m = mmap(NULL, size, prot, MAP_SHARED | (populate ? MAP_POPULATE : 0), f.fd, 0);
    if (m == MAP_FAILED)
        return PSMSGR_E_SYS;
    *out = m;
    return PSMSGR_OK;
}

void psmi_unmap(void *addr, size_t size)
{
    int e = errno;
    (void)munmap(addr, size);
    errno = e;
}

int psmi_unlink(const char *path)
{
    if (unlink(path) == 0)
        return PSMSGR_OK;
    return errno == ENOENT ? PSMSGR_E_NODATA : PSMSGR_E_SYS;
}

/* ---- creating the data file ----------------------------------------------- */

int psmi_tmp_create(const psmi_paths *p, uint32_t mode, uint64_t size, psmi_tmp *t)
{
    size_t dlen = strlen(p->data);
    char *tmp = malloc(dlen + sizeof ".tmp.XXXXXX");
    if (tmp == NULL)
        return PSMSGR_E_SYS;
    memcpy(tmp, p->data, dlen);
    memcpy(tmp + dlen, ".tmp.XXXXXX", sizeof ".tmp.XXXXXX");

    int fd = mkostemp(tmp, O_CLOEXEC);
    if (fd < 0) {
        free(tmp);
        return PSMSGR_E_SYS;
    }
    int e;
    if (fchmod(fd, (mode_t)mode) != 0)
        goto fail;
    /* Mandatory: a store to an unbacked tmpfs page on a full tmpfs raises
     * SIGBUS in every process mapping the file. */
    if ((e = posix_fallocate(fd, 0, (off_t)size)) != 0) {
        errno = e;
        goto fail;
    }
    struct stat st;
    if (fstat(fd, &st) != 0)
        goto fail;
    t->f.fd = fd;
    t->name = tmp;
    t->id = (psmi_identity){ .dev = (uint64_t)st.st_dev, .ino = (uint64_t)st.st_ino };
    return PSMSGR_OK;

fail:
    e = errno;
    (void)close(fd);
    (void)unlink(tmp);
    free(tmp);
    errno = e;
    return PSMSGR_E_SYS;
}

int psmi_tmp_install(psmi_tmp *t, const psmi_paths *p)
{
    return rename(t->name, p->data) == 0 ? PSMSGR_OK : PSMSGR_E_SYS;
}

void psmi_tmp_close(psmi_tmp *t, bool discard)
{
    int e = errno;
    (void)close(t->f.fd);
    if (discard)
        (void)unlink(t->name);
    free(t->name);
    errno = e;
}

void psmi_tmp_sweep(const psmi_paths *p)
{
    DIR *d = opendir(p->dir);
    if (d == NULL)
        return; /* best effort */
    size_t blen = strlen(p->data_base);
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *n = e->d_name;
        if (strncmp(n, p->data_base, blen) != 0 || strncmp(n + blen, ".tmp.", 5) != 0)
            continue;
        const char *suffix = n + blen + 5;
        if (strlen(suffix) == 6 && strchr(suffix, '.') == NULL)
            (void)unlinkat(dirfd(d), n, 0);
    }
    (void)closedir(d);
}

/* ---- writer lock ---------------------------------------------------------- */

int psmi_lock_open(const char *path, uint32_t mode, psmi_file *f)
{
    for (;;) {
        /* O_EXCL first so the mode can be set exactly; opening an existing
         * file without O_CREAT also sidesteps fs.protected_regular. */
        int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            if (fchmod(fd, (mode_t)mode) != 0) {
                psmi_file_close((psmi_file){ fd });
                return PSMSGR_E_SYS;
            }
        } else if (errno == EEXIST) {
            fd = open(path, O_RDWR | OPEN_FLAGS);
            if (fd < 0 && errno == ENOENT)
                continue; /* unlinked in between */
        }
        if (fd < 0)
            return PSMSGR_E_SYS;
        f->fd = fd;
        return PSMSGR_OK;
    }
}

int psmi_lock_try(psmi_file f)
{
    struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
    if (fcntl(f.fd, F_OFD_SETLK, &fl) == 0)
        return PSMSGR_OK;
    return (errno == EAGAIN || errno == EACCES) ? PSMSGR_E_WRITER_EXISTS : PSMSGR_E_SYS;
}

int psmi_lock_remove(psmi_file f, const char *path)
{
    (void)f; /* the lock stays held until f is closed */
    return psmi_unlink(path);
}

int psmi_lock_probe(const char *path)
{
    psmi_file f;
    int rc = psmi_file_open(path, PSMI_RO, &f);
    if (rc != PSMSGR_OK)
        return rc == PSMSGR_E_NODATA ? 0 : rc;
    /* Reports a conflicting lock without taking one (§4). */
    struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
    rc = fcntl(f.fd, F_OFD_GETLK, &fl);
    psmi_file_close(f);
    if (rc != 0)
        return PSMSGR_E_SYS;
    return fl.l_type != F_UNLCK;
}

/* ---- notify and wait ------------------------------------------------------ */

int psmi_waker_init(psmi_waker *wk, const psmi_identity *id)
{
    (void)wk;
    (void)id;
    return PSMSGR_OK;
}

void psmi_waker_fini(psmi_waker *wk)
{
    (void)wk;
}

/* Shared (not _PRIVATE) futex: waiters and the writer map the same file. */
static void futex_wake_all(uint32_t *addr)
{
    (void)syscall(PSMI_SYS_FUTEX, addr, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);
}

void psmi_notify(psmi_waker *wk, uint32_t *notify)
{
    (void)wk;
    __atomic_fetch_add(notify, 1, __ATOMIC_RELEASE);
    futex_wake_all(notify);
}

void psmi_notify_file(const psmi_identity *id, uint32_t *notify)
{
    (void)id;
    __atomic_fetch_add(notify, 1, __ATOMIC_RELEASE);
    futex_wake_all(notify);
}

/* Relative timeout, measured on CLOCK_MONOTONIC. Works on read-only mappings. */
int psmi_wait(const psmi_identity *id, const uint32_t *notify, uint32_t expected,
              uint64_t timeout_ns)
{
    (void)id;
    struct __kernel_timespec ts = {
        .tv_sec = (__kernel_time64_t)(timeout_ns / 1000000000u),
        .tv_nsec = (long long)(timeout_ns % 1000000000u),
    };
    if (syscall(PSMI_SYS_FUTEX, notify, FUTEX_WAIT, expected, &ts, NULL, 0) == 0)
        return PSMSGR_OK;
    switch (errno) {
    case EAGAIN:    return PSMSGR_OK; /* the value had already changed */
    case EINTR:     return PSMSGR_E_INTR;
    case ETIMEDOUT: return PSMSGR_E_TIMEOUT;
    default:        return PSMSGR_E_SYS; /* e.g. ENOSYS under seccomp: never spin */
    }
}

int psmi_sleep_ns(uint64_t ns)
{
    struct timespec ts = {
        .tv_sec = (time_t)(ns / 1000000000u),
        .tv_nsec = (long)(ns % 1000000000u),
    };
    return clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL) == EINTR ? PSMSGR_E_INTR : PSMSGR_OK;
}

void psmi_yield(void)
{
    (void)sched_yield();
}

/* ---- misc ----------------------------------------------------------------- */

int psmi_random_u32(uint32_t *out)
{
    uint32_t g;
    if (getrandom(&g, sizeof g, GRND_INSECURE) != (ssize_t)sizeof g) {
        /* Kernels before 5.6 lack GRND_INSECURE: mix the clocks and the pid. */
        uint64_t x = psmi_mono_ns() ^ (psmi_real_ns() << 17) ^ (uint64_t)getpid();
        x ^= x >> 33;
        x *= UINT64_C(0xff51afd7ed558ccd);
        x ^= x >> 33;
        g = (uint32_t)x;
    }
    *out = g;
    return PSMSGR_OK;
}

uint32_t psmi_pid(void)
{
    return (uint32_t)getpid();
}
