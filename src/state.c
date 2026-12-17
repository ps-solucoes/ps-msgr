/* SPDX-License-Identifier: Apache-2.0 */
/*
 * State channels. The protocol is spec/state-channel.md (section numbers
 * below refer to it); the interface is spec/c-api.md.
 */
#include <psmsgr/state.h>

#include "internal.h"
#include "layout.h"
#include "os.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#define READ_RETRIES   64
#define ATTACH_RETRIES 2

void (*psmi_test_lock_opened)(void);
bool psmi_test_skip_seq_recheck;

/* ---- small helpers ------------------------------------------------------- */

static uint32_t load_acquire(const uint32_t *p)
{
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

/* The seqlock fences (§5.4). ThreadSanitizer does not model standalone
 * fences, and GCC warns about that (-Wtsan). The only accesses they order are
 * the racy copies, which TSan cannot see anyway (each handle maps the file
 * separately); everything else synchronizes through the atomics themselves. */
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 11
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wtsan"
#endif
static inline void seq_fence_release(void)
{
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

static inline void seq_fence_acquire(void)
{
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
}
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 11
#pragma GCC diagnostic pop
#endif

/* 0 is never a valid generation (§6.5). */
static uint32_t next_generation(uint32_t gen)
{
    return gen == UINT32_MAX ? 1 : gen + 1;
}

/* §2: [A-Za-z0-9_-][A-Za-z0-9_.-]{0,63} */
static bool name_valid(const char *name)
{
    if (name == NULL || name[0] == '\0' || name[0] == '.')
        return false;
    for (size_t i = 0; name[i] != '\0'; ++i) {
        char c = name[i];
        if (i == PSMSGR_NAME_MAX)
            return false;
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-' || c == '.'))
            return false;
    }
    return true;
}

/* ---- header validation (§6.1) --------------------------------------------- */

/* `h` is a private copy, so the values checked are the values used. */
static bool header_valid(const psmi_header *h, uint64_t file_bytes)
{
    return h->magic == PSMI_MAGIC && h->version_major == PSMI_VERSION_MAJOR &&
           h->header_size == PSMI_HEADER_SIZE && h->slot_header_size == PSMI_SLOT_HEADER_SIZE &&
           h->slot_count >= PSMI_MIN_SLOTS && h->slot_count <= PSMI_MAX_SLOTS &&
           h->capacity <= PSMSGR_STATE_MAX_CAPACITY &&
           h->slot_stride == psmi_slot_stride(h->capacity) &&
           psmi_file_size(h->slot_count, h->slot_stride) <= file_bytes;
}

/* Reads the header of an open data file into `h`, with the file's identity
 * and size. Returns OK, FORMAT (not a regular file, too short) or SYS. */
static int read_header(psmi_file f, psmi_identity *id, uint64_t *size, psmi_header *h)
{
    bool regular;
    int rc = psmi_file_stat(f, id, size, &regular);
    if (rc != PSMSGR_OK)
        return rc;
    if (!regular || *size < sizeof *h)
        return PSMSGR_E_FORMAT;
    size_t n;
    if ((rc = psmi_file_read_prefix(f, h, sizeof *h, &n)) != PSMSGR_OK)
        return rc;
    return n == sizeof *h ? PSMSGR_OK : PSMSGR_E_FORMAT;
}

/* §5.2 step 4 / §7: tells attached readers and waiters of the file `id` to
 * reattach. */
static void retire(psmi_header *h, const psmi_identity *id)
{
    __atomic_fetch_or(&h->state, PSMI_STATE_RETIRED, __ATOMIC_RELEASE);
    psmi_notify_file(id, &h->notify);
}

/* ---- writer lock (§4) ----------------------------------------------------- */

/* True if `path` still names the file open as `f`. On error returns false
 * with *err set to PSMSGR_E_SYS; a missing path is not an error. */
static bool names_file(const psmi_char *path, psmi_file f, int *err)
{
    psmi_identity fid, pid;
    uint64_t size;
    bool regular;
    *err = psmi_file_stat(f, &fid, &size, &regular);
    if (*err != PSMSGR_OK)
        return false;
    int rc = psmi_path_identity(path, &pid);
    if (rc != PSMSGR_OK) {
        if (rc != PSMSGR_E_NODATA)
            *err = rc;
        return false;
    }
    return psmi_identity_equal(&fid, &pid);
}

/* Opens or creates the lock file, takes the writer lock and verifies that
 * the path still names the locked file, starting over if it does not. */
static int lock_channel(const psmi_char *path, uint32_t mode, psmi_file *out)
{
    for (;;) {
        psmi_file f;
        int rc = psmi_lock_open(path, mode, &f);
        if (rc != PSMSGR_OK)
            return rc;

        if (psmi_test_lock_opened != NULL)
            psmi_test_lock_opened();

        int err;
        rc = psmi_lock_try(f);
        if (rc == PSMSGR_E_WRITER_EXISTS) {
            /* Held by someone. If the path moved on (an unlink holding the
             * old file), the holder is not a writer of this channel. */
            bool current = names_file(path, f, &err);
            psmi_file_close(f);
            if (err != PSMSGR_OK)
                return err;
            if (current)
                return PSMSGR_E_WRITER_EXISTS;
            continue;
        }
        if (rc != PSMSGR_OK) {
            psmi_file_close(f);
            return rc;
        }
        if (names_file(path, f, &err)) {
            *out = f;
            return PSMSGR_OK;
        }
        psmi_file_close(f);
        if (err != PSMSGR_OK)
            return err;
    }
}

/* ---- options -------------------------------------------------------------- */

void psmsgr_state_options_init_sized(psmsgr_state_options *opt, uint32_t size)
{
    if (opt == NULL || size < sizeof opt->struct_size)
        return;
    const psmsgr_state_options d = {
        .struct_size = size,
        .capacity = 0,
        .slot_count = PSMSGR_STATE_DEFAULT_SLOTS,
        .mode = 0644,
    };
    if (size <= sizeof d) {
        memcpy(opt, &d, size);
    } else { /* a newer caller: fields this library doesn't know read as 0 */
        memcpy(opt, &d, sizeof d);
        memset((unsigned char *)opt + sizeof d, 0, size - sizeof d);
    }
}

#define OPT_HAS(opt, field) \
    ((opt)->struct_size >= offsetof(psmsgr_state_options, field) + sizeof(opt)->field)

/* Reads the fields the caller's struct_size covers; NULL means defaults. */
static int load_options(const psmsgr_state_options *opt, psmsgr_state_options *o)
{
    psmsgr_state_options_init(o);
    if (opt != NULL) {
        if (opt->struct_size == 0)
            return PSMSGR_E_INVAL; /* not initialized */
        if (OPT_HAS(opt, capacity))
            o->capacity = opt->capacity;
        if (OPT_HAS(opt, slot_count))
            o->slot_count = opt->slot_count;
        if (OPT_HAS(opt, payload_type))
            o->payload_type = opt->payload_type;
        if (OPT_HAS(opt, mode))
            o->mode = opt->mode;
        if (OPT_HAS(opt, flags))
            o->flags = opt->flags;
        if (OPT_HAS(opt, dir))
            o->dir = opt->dir;
    }
    if (o->capacity > PSMSGR_STATE_MAX_CAPACITY || o->slot_count < PSMI_MIN_SLOTS ||
        o->slot_count > PSMI_MAX_SLOTS || !psmi_mode_valid(o->mode) ||
        (o->flags & ~(uint32_t)(PSMSGR_STATE_RECREATE | PSMSGR_STATE_NO_NOTIFY)) != 0 ||
        (o->dir != NULL && o->dir[0] == '\0'))
        return PSMSGR_E_INVAL;
    return PSMSGR_OK;
}

/* ---- writer ---------------------------------------------------------------- */

struct psmsgr_state_writer {
    psmi_header *hdr;
    size_t map_size;
    uint32_t slot_count;
    uint32_t slot_stride;
    uint32_t capacity;
    bool notify;
    uint32_t latest;    /* W.latest: last committed slot, or NONE */
    uint32_t gen;       /* generation of the next publish */
    uint32_t open_slot; /* slot of an open begin, or NONE */
    uint32_t open_seq;  /* its (even) seq before the begin */
    psmi_waker waker;
    psmi_file lock;
};

static psmi_slot *writer_slot(const psmsgr_state_writer *w, uint32_t i)
{
    return (psmi_slot *)((unsigned char *)w->hdr + PSMI_HEADER_SIZE + (size_t)i * w->slot_stride);
}

static uint32_t config_flags_of(const psmsgr_state_options *o)
{
    return (o->flags & PSMSGR_STATE_NO_NOTIFY) ? PSMI_CONFIG_NO_NOTIFY : 0;
}

/* First generation of a file with no value yet (§5.2). Random, so that a
 * reader's last generation from a file this one replaced (or from before an
 * unlink) is unlikely to match it. Needs no cryptographic quality. */
static int random_generation(uint32_t *gen)
{
    uint32_t g;
    int rc = psmi_random_u32(&g);
    if (rc != PSMSGR_OK)
        return rc;
    *gen = g != 0 ? g : 1;
    return PSMSGR_OK;
}

/* Generation following the latest value of a mapped file; `stride` and
 * `latest` have been validated. */
static int carried_generation(const psmi_header *map, uint32_t stride, uint32_t latest,
                              uint32_t *gen)
{
    if (latest == PSMI_LATEST_NONE)
        return random_generation(gen);
    const psmi_slot *s = (const psmi_slot *)((const unsigned char *)map + PSMI_HEADER_SIZE +
                                             (size_t)latest * stride);
    *gen = next_generation(s->generation);
    return PSMSGR_OK;
}

/* `geom` is the validated (or just written) header copy; id is the data
 * file's identity. */
static int writer_attach(psmsgr_state_writer *w, const psmi_identity *id, psmi_header *map,
                         size_t map_size, const psmi_header *geom, uint32_t latest, uint32_t gen)
{
    bool notify = (geom->config_flags & PSMI_CONFIG_NO_NOTIFY) == 0;
    if (notify) {
        int rc = psmi_waker_init(&w->waker, id);
        if (rc != PSMSGR_OK)
            return rc;
    }
    w->hdr = map;
    w->map_size = map_size;
    w->slot_count = geom->slot_count;
    w->slot_stride = geom->slot_stride;
    w->capacity = geom->capacity;
    w->notify = notify;
    w->latest = latest;
    w->gen = gen;
    w->open_slot = PSMI_LATEST_NONE;
    return PSMSGR_OK;
}

/* §5.2: builds a complete file under a temporary name and renames it into
 * place, so readers only ever open initialized files. Retires `old` (a
 * mapping of the replaced file's header, may be NULL; old_id is its
 * identity) on success. */
static int create_file(psmsgr_state_writer *w, const psmsgr_state_options *o, const psmi_paths *p,
                       psmi_header *old, const psmi_identity *old_id, uint32_t gen)
{
    uint32_t stride = psmi_slot_stride(o->capacity);
    size_t size = (size_t)psmi_file_size(o->slot_count, stride);
    psmi_tmp t;
    int rc = psmi_tmp_create(p, o->mode, size, &t);
    if (rc != PSMSGR_OK)
        return rc;

    void *map = NULL;
    if ((rc = psmi_map(t.f, size, PSMI_RW, true, &map)) != PSMSGR_OK)
        goto fail;

    /* The file is fresh and therefore zero: slots, reserved bytes, state
     * and notify need no stores. */
    psmi_header *h = map;
    h->magic = PSMI_MAGIC;
    h->version_major = PSMI_VERSION_MAJOR;
    h->version_minor = PSMI_VERSION_MINOR;
    h->header_size = PSMI_HEADER_SIZE;
    h->slot_header_size = PSMI_SLOT_HEADER_SIZE;
    h->slot_count = o->slot_count;
    h->slot_stride = stride;
    h->capacity = o->capacity;
    h->payload_type = o->payload_type;
    h->config_flags = config_flags_of(o);
    h->latest = PSMI_LATEST_NONE;
    h->created_realtime_ns = psmi_real_ns();

    /* Everything that can fail happens before the install: once the file is
     * in place, the open must succeed. */
    if ((rc = writer_attach(w, &t.id, h, size, h, PSMI_LATEST_NONE, gen)) != PSMSGR_OK)
        goto fail;
    if ((rc = psmi_tmp_install(&t, p)) != PSMSGR_OK) {
        if (w->notify)
            psmi_waker_fini(&w->waker);
        goto fail;
    }
    psmi_tmp_close(&t, false);

    if (old != NULL)
        retire(old, old_id);
    return PSMSGR_OK;

fail:
    if (map != NULL)
        psmi_unmap(map, size);
    psmi_tmp_close(&t, true);
    return rc;
}

/* §5.1 step 4: create, reuse, recreate or refuse. */
static int open_data(psmsgr_state_writer *w, const psmsgr_state_options *o, const psmi_paths *p)
{
    psmi_file f;
    int rc = psmi_file_open(p->data, PSMI_RW, &f);
    if (rc == PSMSGR_E_NODATA) {
        uint32_t gen;
        rc = random_generation(&gen);
        return rc == PSMSGR_OK ? create_file(w, o, p, NULL, NULL, gen) : rc;
    }
    if (rc != PSMSGR_OK)
        return rc;

    psmi_identity id;
    uint64_t file_size;
    psmi_header h;
    rc = read_header(f, &id, &file_size, &h);
    if (rc == PSMSGR_E_SYS) {
        psmi_file_close(f);
        return rc;
    }
    bool valid = rc == PSMSGR_OK && header_valid(&h, file_size);

    /* Map the whole file if it is valid, else just the header if it has our
     * magic (so it can be retired), else nothing. */
    size_t map_size = valid ? (size_t)psmi_file_size(h.slot_count, h.slot_stride)
                      : (rc == PSMSGR_OK && h.magic == PSMI_MAGIC) ? sizeof h
                                                                   : 0;
    psmi_header *old = NULL;
    if (map_size != 0) {
        void *m;
        if ((rc = psmi_map(f, map_size, PSMI_RW, false, &m)) != PSMSGR_OK) {
            psmi_file_close(f);
            return rc;
        }
        old = m;
    }
    psmi_file_close(f); /* before a create needs a file of its own */

    uint32_t latest = valid ? load_acquire(&old->latest) : PSMI_LATEST_NONE;
    if (valid && !psmi_latest_valid(latest, h.slot_count))
        valid = false; /* corrupt dynamic state */
    if (latest != PSMI_LATEST_NONE)
        latest = psmi_latest_slot(latest);

    /* Only a create or a reuse needs the generation: a failure to get one
     * does not hide a refusal. */
    uint32_t gen = 0;
    int gen_rc =
        valid ? carried_generation(old, h.slot_stride, latest, &gen) : random_generation(&gen);
    bool recreate = (o->flags & PSMSGR_STATE_RECREATE) != 0;
    bool replace;
    if (!valid) {
        replace = recreate;
        rc = PSMSGR_E_FORMAT;
    } else if ((load_acquire(&old->state) & PSMI_STATE_RETIRED) != 0) {
        replace = true; /* left retired by an interrupted unlink: as good as absent */
    } else if (h.capacity != o->capacity || h.slot_count != o->slot_count ||
               h.payload_type != o->payload_type || h.config_flags != config_flags_of(o)) {
        replace = recreate;
        rc = PSMSGR_E_MISMATCH;
    } else if (h.version_minor != PSMI_VERSION_MINOR) {
        replace = true; /* replaced automatically; readers follow the retire */
    } else {
        /* §5.3 reuse. A slot left odd by a crashed publish stays odd: its
         * payload may be partial. It is the slot the next publish writes. */
        rc = gen_rc != PSMSGR_OK ? gen_rc : writer_attach(w, &id, old, map_size, &h, latest, gen);
        if (rc != PSMSGR_OK)
            psmi_unmap(old, map_size);
        return rc;
    }
    if (replace)
        rc = gen_rc != PSMSGR_OK ? gen_rc : create_file(w, o, p, old, &id, gen);
    if (old != NULL)
        psmi_unmap(old, map_size);
    return rc;
}

int psmsgr_state_writer_open(const char *name, const psmsgr_state_options *opt,
                             psmsgr_state_writer **out)
{
    if (out == NULL)
        return PSMSGR_E_INVAL;
    *out = NULL;
    psmsgr_state_options o;
    int rc = load_options(opt, &o);
    if (rc != PSMSGR_OK)
        return rc;
    if (!name_valid(name))
        return PSMSGR_E_INVAL;

    psmi_paths p;
    if ((rc = psmi_paths_init(&p, o.dir, name)) != PSMSGR_OK)
        return rc;
    psmsgr_state_writer *w = calloc(1, sizeof *w);
    if (w == NULL) {
        psmi_paths_free(&p);
        return psmi_error_nomem();
    }

    rc = lock_channel(p.lock, o.mode, &w->lock);
    if (rc == PSMSGR_OK) {
        psmi_tmp_sweep(&p);
        rc = open_data(w, &o, &p);
        if (rc != PSMSGR_OK)
            psmi_file_close(w->lock);
    }
    psmi_paths_free(&p);
    if (rc != PSMSGR_OK) {
        int e = psmi_error_save();
        free(w);
        psmi_error_restore(e);
        return rc;
    }
    w->hdr->writer_pid = psmi_pid();
    *out = w;
    return PSMSGR_OK;
}

void psmsgr_state_writer_close(psmsgr_state_writer *w)
{
    if (w == NULL)
        return;
    /* An open begin is aborted implicitly: its slot stays odd. */
    if (w->notify)
        psmi_waker_fini(&w->waker);
    psmi_unmap(w->hdr, w->map_size);
    psmi_file_close(w->lock); /* releases the writer lock */
    free(w);
}

uint32_t psmsgr_state_writer_capacity(const psmsgr_state_writer *w)
{
    return w != NULL ? w->capacity : 0;
}

void psmi_writer_set_generation(psmsgr_state_writer *w, uint32_t next)
{
    w->gen = next;
}

/* §5.4 up to and including the release fence. The target is never `latest`.
 * A slot that is already odd (an aborted or crashed publish) stays odd. */
static unsigned char *begin_slot(psmsgr_state_writer *w)
{
    uint32_t i = w->latest == PSMI_LATEST_NONE ? 0 : (w->latest + 1) % w->slot_count;
    psmi_slot *s = writer_slot(w, i);
    uint32_t q = __atomic_load_n(&s->seq, __ATOMIC_RELAXED) & ~1u;
    __atomic_store_n(&s->seq, q + 1, __ATOMIC_RELAXED);
    seq_fence_release();
    w->open_slot = i;
    w->open_seq = q;
    return (unsigned char *)s + PSMI_SLOT_HEADER_SIZE;
}

/* §5.4 from the slot header fields on. */
static uint32_t commit_slot(psmsgr_state_writer *w, uint32_t len)
{
    uint32_t i = w->open_slot;
    psmi_slot *s = writer_slot(w, i);
    uint32_t gen = w->gen;
    s->generation = gen;
    s->length = len;
    s->timestamp_ns = psmi_mono_ns();
    __atomic_store_n(&s->seq, w->open_seq + 2, __ATOMIC_RELEASE);
    __atomic_store_n(&w->hdr->latest, psmi_latest(i, w->open_seq + 2), __ATOMIC_RELEASE);
    w->latest = i;
    w->open_slot = PSMI_LATEST_NONE;
    if (w->notify)
        psmi_notify(&w->waker, &w->hdr->notify);
    w->gen = next_generation(gen);
    return gen;
}

int psmsgr_state_publish(psmsgr_state_writer *w, const void *data, uint32_t len,
                         uint32_t *generation)
{
    if (w == NULL || (data == NULL && len != 0))
        return PSMSGR_E_INVAL;
    if (w->open_slot != PSMI_LATEST_NONE)
        return PSMSGR_E_STATE;
    if (len > w->capacity)
        return PSMSGR_E_TOOBIG;
    psmi_seq_copy(begin_slot(w), data, len);
    uint32_t gen = commit_slot(w, len);
    if (generation != NULL)
        *generation = gen;
    return PSMSGR_OK;
}

int psmsgr_state_begin(psmsgr_state_writer *w, void **buf)
{
    if (w == NULL || buf == NULL)
        return PSMSGR_E_INVAL;
    if (w->open_slot != PSMI_LATEST_NONE)
        return PSMSGR_E_STATE;
    *buf = begin_slot(w);
    return PSMSGR_OK;
}

int psmsgr_state_commit(psmsgr_state_writer *w, uint32_t len, uint32_t *generation)
{
    if (w == NULL)
        return PSMSGR_E_INVAL;
    if (w->open_slot == PSMI_LATEST_NONE)
        return PSMSGR_E_STATE;
    if (len > w->capacity)
        return PSMSGR_E_TOOBIG; /* the begin stays open */
    uint32_t gen = commit_slot(w, len);
    if (generation != NULL)
        *generation = gen;
    return PSMSGR_OK;
}

int psmsgr_state_abort(psmsgr_state_writer *w)
{
    if (w == NULL)
        return PSMSGR_E_INVAL;
    if (w->open_slot == PSMI_LATEST_NONE)
        return PSMSGR_E_STATE;
    /* The slot stays odd: the caller may have overwritten part of its
     * payload, so it must not become readable with its old header. The next
     * begin picks the same slot. */
    w->open_slot = PSMI_LATEST_NONE;
    return PSMSGR_OK;
}

/* ---- reader ---------------------------------------------------------------- */

struct psmsgr_state_reader {
    const psmi_header *hdr; /* NULL while unattached */
    size_t map_size;
    uint32_t slot_count;
    uint32_t slot_stride;
    uint32_t capacity;
    uint32_t payload_type;
    uint32_t config_flags;
    bool announce;      /* next info carries PSMSGR_INFO_ATTACHED */
    uint64_t check_due; /* wait's next §6.2 orphan check, across calls */
    psmi_identity id;
    psmi_paths paths;
};

int psmsgr_state_reader_open(const char *name, const char *dir, psmsgr_state_reader **out)
{
    if (out == NULL)
        return PSMSGR_E_INVAL;
    *out = NULL;
    if (!name_valid(name) || (dir != NULL && dir[0] == '\0'))
        return PSMSGR_E_INVAL;
    psmsgr_state_reader *r = calloc(1, sizeof *r);
    if (r == NULL)
        return psmi_error_nomem();
    r->check_due = psmi_mono_ns() + WAIT_SLICE_NS;
    int rc = psmi_paths_init(&r->paths, dir, name);
    if (rc != PSMSGR_OK) {
        int e = psmi_error_save();
        free(r);
        psmi_error_restore(e);
        return rc;
    }
    *out = r;
    return PSMSGR_OK;
}

static void detach(psmsgr_state_reader *r)
{
    psmi_unmap((void *)(uintptr_t)r->hdr, r->map_size);
    r->hdr = NULL;
}

void psmsgr_state_reader_close(psmsgr_state_reader *r)
{
    if (r == NULL)
        return;
    if (r->hdr != NULL)
        detach(r);
    psmi_paths_free(&r->paths);
    free(r);
}

/* §6.1. An attached reader holds no file descriptor. */
static int attach(psmsgr_state_reader *r)
{
    psmi_file f;
    int rc = psmi_file_open(r->paths.data, PSMI_RO, &f);
    if (rc != PSMSGR_OK)
        return rc;

    psmi_identity id;
    uint64_t file_size;
    psmi_header h;
    rc = read_header(f, &id, &file_size, &h);
    if (rc == PSMSGR_OK && !header_valid(&h, file_size))
        rc = PSMSGR_E_FORMAT;
    if (rc == PSMSGR_OK) {
        size_t size = (size_t)psmi_file_size(h.slot_count, h.slot_stride);
        void *m;
        rc = psmi_map(f, size, PSMI_RO, true, &m);
        if (rc == PSMSGR_OK) {
            r->hdr = m;
            r->map_size = size;
            r->slot_count = h.slot_count;
            r->slot_stride = h.slot_stride;
            r->capacity = h.capacity;
            r->payload_type = h.payload_type;
            r->config_flags = h.config_flags;
            r->id = id;
            r->announce = true;
        }
    }
    psmi_file_close(f);
    return rc;
}

static bool retired(const psmsgr_state_reader *r)
{
    return (load_acquire(&r->hdr->state) & PSMI_STATE_RETIRED) != 0;
}

/* §6.2 retire check, plus a lazy attach while unattached. A retired file
 * still found at the path (a replacement or unlink in progress, or an
 * interrupted unlink) counts as absent. */
static int reader_sync(psmsgr_state_reader *r)
{
    if (r->hdr != NULL) {
        if (!retired(r))
            return PSMSGR_OK;
        detach(r);
    }
    for (int i = 0; i < ATTACH_RETRIES; ++i) {
        int rc = attach(r);
        if (rc != PSMSGR_OK)
            return rc;
        if (!retired(r))
            return PSMSGR_OK;
        detach(r);
    }
    return PSMSGR_E_NODATA;
}

int psmi_reader_identity_check(psmsgr_state_reader *r)
{
    r->check_due = psmi_mono_ns() + WAIT_SLICE_NS;
    if (r->hdr == NULL)
        return PSMSGR_OK;
    psmi_identity id;
    int rc = psmi_path_identity(r->paths.data, &id);
    if (rc == PSMSGR_OK) {
        if (psmi_identity_equal(&id, &r->id))
            return PSMSGR_OK;
    } else if (rc != PSMSGR_E_NODATA) {
        return rc;
    }
    detach(r);
    return PSMSGR_OK;
}

/* §6.3 / §6.4 on an attached reader. With copy == false this is peek. */
static int read_latest(const psmsgr_state_reader *r, void *buf, uint32_t size, bool copy,
                       psmsgr_state_info *info)
{
    const unsigned char *slots = (const unsigned char *)r->hdr + PSMI_HEADER_SIZE;
    for (int attempt = 0; attempt < READ_RETRIES; ++attempt) {
        uint32_t latest = load_acquire(&r->hdr->latest);
        if (latest == PSMI_LATEST_NONE)
            return PSMSGR_E_NODATA;
        if (!psmi_latest_valid(latest, r->slot_count))
            return PSMSGR_E_FORMAT;
        uint32_t i = psmi_latest_slot(latest);
        const psmi_slot *s = (const psmi_slot *)(slots + (size_t)i * r->slot_stride);

        /* Only the version `latest` published: a stale `latest` may name a
         * slot the writer has since committed again but not yet published,
         * and reading that would let the next read go back in time. */
        uint32_t q1 = load_acquire(&s->seq);
        if ((q1 & 1u) == 0 && psmi_latest(i, q1) == latest) {
            psmi_slot m;
            psmi_seq_copy(&m, s, offsetof(psmi_slot, reserved));
            bool fits = m.length <= size;
            if (copy && fits && m.length <= r->capacity)
                psmi_seq_copy(buf, (const unsigned char *)s + PSMI_SLOT_HEADER_SIZE, m.length);
            seq_fence_acquire();
            if (__atomic_load_n(&s->seq, __ATOMIC_RELAXED) == q1 || psmi_test_skip_seq_recheck) {
                if (m.length > r->capacity)
                    return PSMSGR_E_FORMAT;
                *info = (psmsgr_state_info){
                    .generation = m.generation,
                    .length = m.length,
                    .timestamp_ns = m.timestamp_ns,
                };
                return (!copy || fits) ? PSMSGR_OK : PSMSGR_E_TOOSMALL;
            }
        }
        if (attempt >= 3)
            psmi_yield(); /* single core: let a preempted writer finish */
    }
    return PSMSGR_E_BUSY;
}

/* PSMSGR_INFO_ATTACHED: once per attach, on the first result handed out. */
static void announce(psmsgr_state_reader *r, psmsgr_state_info *info)
{
    if (r->announce) {
        info->flags |= PSMSGR_INFO_ATTACHED;
        r->announce = false;
    }
}

int psmsgr_state_read(psmsgr_state_reader *r, void *buf, uint32_t size, psmsgr_state_info *info)
{
    if (r == NULL || info == NULL || (buf == NULL && size != 0))
        return PSMSGR_E_INVAL;
    int rc = reader_sync(r);
    if (rc != PSMSGR_OK)
        return rc;
    rc = read_latest(r, buf, size, true, info);
    if (rc == PSMSGR_OK || rc == PSMSGR_E_TOOSMALL)
        announce(r, info);
    return rc;
}

int psmsgr_state_peek(psmsgr_state_reader *r, psmsgr_state_info *info)
{
    if (r == NULL || info == NULL)
        return PSMSGR_E_INVAL;
    int rc = reader_sync(r);
    if (rc != PSMSGR_OK)
        return rc;
    rc = read_latest(r, NULL, 0, false, info);
    if (rc == PSMSGR_OK)
        announce(r, info);
    return rc;
}

int psmsgr_state_describe_sized(psmsgr_state_reader *r, psmsgr_state_desc *desc, uint32_t size)
{
    if (r == NULL || desc == NULL || size == 0)
        return PSMSGR_E_INVAL;
    int rc = reader_sync(r);
    if (rc != PSMSGR_OK)
        return rc;
    const psmsgr_state_desc d = {
        .capacity = r->capacity,
        .slot_count = r->slot_count,
        .payload_type = r->payload_type,
        .flags = (r->config_flags & PSMI_CONFIG_NO_NOTIFY) ? PSMSGR_STATE_NO_NOTIFY : 0,
    };
    if (size <= sizeof d) {
        memcpy(desc, &d, size);
    } else { /* a newer caller: fields this library doesn't know read as 0 */
        memcpy(desc, &d, sizeof d);
        memset((unsigned char *)desc + sizeof d, 0, size - sizeof d);
    }
    return PSMSGR_OK;
}

int psmi_reader_wait_step(psmsgr_state_reader *r, uint32_t last_generation, uint32_t *generation,
                          const uint32_t **addr, uint32_t *expected)
{
    for (;;) {
        int rc = reader_sync(r);
        if (rc == PSMSGR_E_NODATA)
            return PSMI_STEP_UNATTACHED;
        if (rc != PSMSGR_OK)
            return rc;
        if (r->config_flags & PSMI_CONFIG_NO_NOTIFY)
            return PSMSGR_E_NOTSUP;
        /* Load notify BEFORE the check: a publish in between changes it, and
         * the futex wait then returns at once instead of losing the wake-up. */
        uint32_t n = load_acquire(&r->hdr->notify);
        if (retired(r))
            continue;
        psmsgr_state_info info;
        rc = read_latest(r, NULL, 0, false, &info);
        if (rc == PSMSGR_OK && info.generation != last_generation) {
            *generation = info.generation;
            return PSMSGR_OK;
        }
        if (rc == PSMSGR_E_FORMAT)
            return rc;
        /* NODATA and BUSY count as unchanged. */
        *addr = &r->hdr->notify;
        *expected = n;
        return PSMI_STEP_ARMED;
    }
}

/* §6.6 */
int psmsgr_state_wait(psmsgr_state_reader *r, uint32_t last_generation, int32_t timeout_ms)
{
    if (r == NULL)
        return PSMSGR_E_INVAL;
    bool infinite = timeout_ms < 0;
    uint64_t deadline = infinite ? UINT64_MAX : psmi_mono_ns() + (uint64_t)timeout_ms * NS_PER_MS;
    for (;;) {
        /* §6.2 orphan check after every sleep that times out, and at least
         * once per second across calls, whatever the sleeps returned and
         * however short the timeouts: so a caller polling with short or zero
         * timeouts notices too, and on Windows anyone can set the events
         * (§9.5, §9.7). */
        int rc;
        if (psmi_mono_ns() >= r->check_due && (rc = psmi_reader_identity_check(r)) != PSMSGR_OK)
            return rc;

        uint32_t generation, n;
        const uint32_t *notify;
        rc = psmi_reader_wait_step(r, last_generation, &generation, &notify, &n);
        if (rc <= PSMSGR_OK) /* changed, or an error; the PSMI_STEP_* are > 0 */
            return rc;

        uint64_t now = psmi_mono_ns();
        if (now >= deadline)
            return PSMSGR_E_TIMEOUT;
        if (rc == PSMI_STEP_UNATTACHED) { /* poll the attach */
            uint64_t ns = deadline - now < UNATTACHED_POLL_NS ? deadline - now : UNATTACHED_POLL_NS;
            if (psmi_sleep_ns(ns) == PSMSGR_E_INTR)
                return PSMSGR_E_INTR;
            continue;
        }

        uint64_t until = deadline < r->check_due ? deadline : r->check_due;
        if (until <= now)
            continue; /* the check is due */
        rc = psmi_wait(&r->id, notify, n, until - now);
        if (rc == PSMSGR_E_TIMEOUT)
            rc = psmi_reader_identity_check(r);
        if (rc != PSMSGR_OK)
            return rc;
    }
}

int psmsgr_state_writer_alive(psmsgr_state_reader *r)
{
    if (r == NULL)
        return PSMSGR_E_INVAL;
    int rc = psmi_reader_identity_check(r);
    if (rc != PSMSGR_OK)
        return rc;
    (void)reader_sync(r); /* reattach if possible; liveness does not depend on it */

    return psmi_lock_probe(r->paths.lock);
}

/* ---- management ------------------------------------------------------------ */

/* §7 */
int psmsgr_state_unlink(const char *name, const char *dir)
{
    if (!name_valid(name) || (dir != NULL && dir[0] == '\0'))
        return PSMSGR_E_INVAL;
    psmi_paths p;
    int rc = psmi_paths_init(&p, dir, name);
    if (rc != PSMSGR_OK)
        return rc;
    psmi_file lock;
    if ((rc = lock_channel(p.lock, 0600, &lock)) != PSMSGR_OK) {
        psmi_paths_free(&p);
        return rc;
    }
    psmi_tmp_sweep(&p);

    psmi_file f;
    rc = psmi_file_open(p.data, PSMI_RW, &f);
    if (rc == PSMSGR_OK) {
        psmi_identity id;
        uint64_t file_size;
        psmi_header h;
        void *old = NULL;
        int hrc = read_header(f, &id, &file_size, &h);
        if (hrc == PSMSGR_OK && h.magic == PSMI_MAGIC)
            hrc = psmi_map(f, sizeof h, PSMI_RW, false, &old);
        psmi_file_close(f);
        if (hrc == PSMSGR_E_SYS) {
            /* A channel file that cannot be retired keeps its name: its
             * readers would go on reading the value. A short or foreign file
             * (FORMAT) is removed. */
            rc = hrc;
        } else {
            /* Unlink first, then retire: readers that wake up and reattach
             * find the path already gone. */
            rc = psmi_unlink(p.data);
            if (old != NULL) {
                if (rc == PSMSGR_OK)
                    retire(old, &id);
                psmi_unmap(old, sizeof h);
            }
        }
    }

    /* Remove the lock file while still holding it, so a writer that opened
     * it concurrently fails its identity check and starts over. */
    if (rc != PSMSGR_E_SYS) {
        int lrc = psmi_lock_remove(lock, p.lock);
        if (lrc == PSMSGR_E_SYS)
            rc = lrc;
    }
    psmi_file_close(lock);
    psmi_paths_free(&p);
    return rc;
}
