/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The operating system, as the protocol code (state.c) sees it. One
 * implementation per OS: os_linux.c follows spec/state-channel.md §1–8,
 * os_win32.c §9.
 * state.c makes no OS call of its own.
 *
 * Functions returning int return PSMSGR_OK or a PSMSGR_E_* code, unless
 * documented otherwise. On PSMSGR_E_SYS the OS error is left as c-api.md
 * specifies, and nothing that cleans up (close, unmap, discard, free) changes
 * it; state.c saves and restores it around its own cleanup with
 * psmi_error_save and psmi_error_restore. The OS error is defined only when a
 * public call returns PSMSGR_E_SYS: after any other result it is whatever
 * the last call left.
 */
#ifndef PSMSGR_OS_H
#define PSMSGR_OS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The native types and the inline functions, from the platform's header:
 *   psmi_char      a path character in the OS's own encoding
 *   psmi_file      an open file
 *   psmi_identity  what identifies a file across processes and renames (§6.2)
 *   psmi_waker     what a writer keeps to wake the waiters of its data file
 *   psmi_mono_ns() the clock of timestamp_ns and psmsgr_now_ns (hot path)
 *   psmi_real_ns() the wall clock, for created_realtime_ns
 *   psmi_identity_equal(a, b)
 */
#ifdef _WIN32
#include "os_win32.h"
#else
#include "os_linux.h"
#endif

/* ---- types ---------------------------------------------------------------- */

/* A channel's paths (§2), resolved once when a handle opens. */
typedef struct {
    psmi_char *dir;
    psmi_char *data;            /* <dir>/psmsgr.<name>.state */
    psmi_char *lock;            /* <dir>/psmsgr.<name>.lock  */
    const psmi_char *data_base; /* psmsgr.<name>.state, inside data */
} psmi_paths;

/* A temporary data file being built (§5.2), open from its creation until it
 * is installed or discarded. */
typedef struct {
    psmi_file f;
    psmi_char *name;
    psmi_identity id;
} psmi_tmp;

enum { PSMI_RO, PSMI_RW };

/* ---- errors --------------------------------------------------------------- */

/* The current OS error (an errno value), to restore after cleanup that may
 * change it, and setting it: on Windows also as the last-error value. */
int psmi_error_save(void);
void psmi_error_restore(int e);

/* Sets the OS error of an allocation failure (ENOMEM) and returns
 * PSMSGR_E_SYS. */
int psmi_error_nomem(void);

/* ---- paths and options (§2) ----------------------------------------------- */

/* Resolves the directory (explicit_dir, else $PSMSGR_DIR, else the OS
 * default) and builds the paths of channel `name`, which is valid.
 * OK | INVAL (no directory setting) | SYS. */
int psmi_paths_init(psmi_paths *p, const char *explicit_dir, const char *name);
void psmi_paths_free(psmi_paths *p);

/* Whether `mode` is acceptable as psmsgr_state_options.mode. */
bool psmi_mode_valid(uint32_t mode);

/* ---- files ---------------------------------------------------------------- */

/* Opens an existing file, never following a symbolic link in its last
 * component. OK | NODATA (missing) | SYS. */
int psmi_file_open(const psmi_char *path, int how, psmi_file *f);
void psmi_file_close(psmi_file f);

/* Identity and size of an open file, and whether it is a regular file.
 * OK | SYS. */
int psmi_file_stat(psmi_file f, psmi_identity *id, uint64_t *size, bool *regular);

/* Copies up to n bytes from the start of f into buf, as a mapping of f
 * would see them; *got is how many. OK | SYS. */
int psmi_file_read_prefix(psmi_file f, void *buf, size_t n, size_t *got);

/* Identity of the file a path names now, without following a symbolic link.
 * OK | NODATA (missing) | SYS. */
int psmi_path_identity(const psmi_char *path, psmi_identity *id);

/* Maps the first `size` bytes of f, shared, read-only or read-write; populate
 * pre-faults the pages. OK | SYS. */
int psmi_map(psmi_file f, size_t size, int how, bool populate, void **out);
void psmi_unmap(void *addr, size_t size);

/* Removes a name; done when it returns, with no handle of its own left
 * open. OK | NODATA (missing) | SYS. */
int psmi_unlink(const psmi_char *path);

/* ---- creating the data file (§5.1, §5.2) ---------------------------------- */

/* Creates a new temporary file next to the data file, with `mode` and `size`
 * bytes allocated, so that a full volume fails here (ENOSPC) rather than at a
 * store into the mapping, and records its identity in t->id. On failure
 * nothing is left behind. OK | SYS. */
int psmi_tmp_create(const psmi_paths *p, uint32_t mode, uint64_t size, psmi_tmp *t);

/* Atomically replaces the data file with t, which stays open. OK | SYS. */
int psmi_tmp_install(psmi_tmp *t, const psmi_paths *p);

/* Closes t and frees its name; `discard` also removes the file (best effort,
 * for one that was not installed). */
void psmi_tmp_close(psmi_tmp *t, bool discard);

/* §5.1 step 3: removes <data>.tmp.XXXXXX, exactly six characters and no dot
 * after ".tmp.". Best effort. */
void psmi_tmp_sweep(const psmi_paths *p);

/* ---- writer lock (§4) ----------------------------------------------------- */

/* Opens the lock file, creating it with `mode` if it is missing. OK | SYS. */
int psmi_lock_open(const psmi_char *path, uint32_t mode, psmi_file *f);

/* Takes the writer lock on f without waiting. OK | WRITER_EXISTS | SYS. */
int psmi_lock_try(psmi_file f);

/* Removes the lock file's name while f holds the lock (§7). f stays open,
 * and the caller closes it last. OK | NODATA | SYS. */
int psmi_lock_remove(psmi_file f, const psmi_char *path);

/* Whether a writer holds the lock of `path`, without taking it.
 * Returns 1 | 0 (free or missing) | SYS. */
int psmi_lock_probe(const psmi_char *path);

/* ---- notify and wait (§5.4, §6.6) ----------------------------------------- */

/* A waker for the data file `id`. OK | SYS. */
int psmi_waker_init(psmi_waker *wk, const psmi_identity *id);
void psmi_waker_fini(psmi_waker *wk);

/* Increments *notify and wakes everyone waiting on the file. */
void psmi_notify(psmi_waker *wk, uint32_t *notify);

/* The same for a file the caller has no waker for (a retire, §5.2, §7). */
void psmi_notify_file(const psmi_identity *id, uint32_t *notify);

/* Sleeps while *notify == expected, for at most timeout_ns, on the file `id`.
 * OK (woken, changed or spurious) | TIMEOUT | INTR (not on Windows) | SYS. */
int psmi_wait(const psmi_identity *id, const uint32_t *notify, uint32_t expected,
              uint64_t timeout_ns);

/* Sleeps for ns. OK | INTR. */
int psmi_sleep_ns(uint64_t ns);

/* Lets another thread run. */
void psmi_yield(void);

/* ---- misc ----------------------------------------------------------------- */

/* Random bits for a first generation (§5.2): no cryptographic quality
 * needed. OK | SYS. */
int psmi_random_u32(uint32_t *out);

uint32_t psmi_pid(void);

#endif /* PSMSGR_OS_H */
