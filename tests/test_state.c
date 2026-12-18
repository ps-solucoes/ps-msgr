/* SPDX-License-Identifier: Apache-2.0 */
/* State channel unit tests (spec/build-and-test.md, "Unit"), through the
 * public API of the shared library. layout.h is used only to inspect and
 * corrupt channel files from the outside. */
#include "state_util.h"

#ifndef _WIN32
#include <sched.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#endif

/* A test that does not apply on this system, with the reason. */
#define NOT_HERE(test_fn, reason)      \
    static void test_fn(void **state)  \
    {                                  \
        print_message("%s\n", reason); \
        skip();                        \
    }

/* ---- names and options ------------------------------------------------------ */

static void names_are_validated(void **state)
{
    char longest[PSMSGR_NAME_MAX + 2];
    memset(longest, 'n', sizeof longest);
    longest[PSMSGR_NAME_MAX] = '\0';

    const char *good[] = { "a", "A-b_c.d", "_x", "-x", "0", "x.", "a..b", longest };
    for (size_t i = 0; i < sizeof good / sizeof *good; ++i) {
        psmsgr_state_reader *r = NULL;
        assert_rc(psmsgr_state_reader_open(good[i], test_dir, &r), PSMSGR_OK);
        psmsgr_state_reader_close(r);
        assert_rc(psmsgr_state_unlink(good[i], test_dir), PSMSGR_E_NODATA);
    }

    longest[PSMSGR_NAME_MAX] = 'n';
    longest[PSMSGR_NAME_MAX + 1] = '\0';
    const char *bad[] = { "", ".x", "..", "a/b", "a b", "a\n", "\xc3\xa4", "a*", longest, NULL };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; ++i) {
        psmsgr_state_reader *r = (psmsgr_state_reader *)1;
        psmsgr_state_writer *w = (psmsgr_state_writer *)1;
        assert_rc(psmsgr_state_reader_open(bad[i], test_dir, &r), PSMSGR_E_INVAL);
        assert_null(r);
        assert_rc(open_writer(bad[i], 8, 2, 0, &w), PSMSGR_E_INVAL);
        assert_null(w);
        assert_rc(psmsgr_state_unlink(bad[i], test_dir), PSMSGR_E_INVAL);
    }
}

static void options_defaults_and_limits(void **state)
{
    psmsgr_state_options o;
    memset(&o, 0xA5, sizeof o);
    psmsgr_state_options_init(&o);
    assert_uint_equal(o.struct_size, sizeof o);
    assert_uint_equal(o.capacity, 0);
    assert_uint_equal(o.slot_count, PSMSGR_STATE_DEFAULT_SLOTS);
    assert_uint_equal(o.payload_type, 0);
    assert_uint_equal(o.mode, 0644);
    assert_uint_equal(o.flags, 0);
    assert_null(o.dir);

    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 1, 0, &w), PSMSGR_E_INVAL);
    assert_rc(open_writer(CHAN, 8, 17, 0, &w), PSMSGR_E_INVAL);
    assert_rc(open_writer(CHAN, PSMSGR_STATE_MAX_CAPACITY + 1, 2, 0, &w), PSMSGR_E_INVAL);
    assert_rc(open_writer(CHAN, 8, 2, 1u << 7, &w), PSMSGR_E_INVAL);
    o = make_opts(8, 2, 0);
    o.mode = 010644;
    assert_rc(psmsgr_state_writer_open(CHAN, &o, &w), PSMSGR_E_INVAL);
    o = make_opts(8, 2, 0);
    o.struct_size = 0;
    assert_rc(psmsgr_state_writer_open(CHAN, &o, &w), PSMSGR_E_INVAL);
    o = make_opts(8, 2, 0);
    o.dir = "";
    assert_rc(psmsgr_state_writer_open(CHAN, &o, &w), PSMSGR_E_INVAL);
    assert_rc(psmsgr_state_writer_open(CHAN, &o, NULL), PSMSGR_E_INVAL);
    assert_false(path_exists(lock_path(CHAN))); /* nothing created */

    /* Limits are inclusive. */
    assert_rc(open_writer(CHAN, PSMSGR_STATE_MAX_CAPACITY, 2, 0, &w), PSMSGR_OK);
    assert_uint_equal(psmsgr_state_writer_capacity(w), PSMSGR_STATE_MAX_CAPACITY);
    psmsgr_state_writer_close(w);
    assert_rc(open_writer("sixteen", 0, 16, 0, &w), PSMSGR_OK);
    psmsgr_state_writer_close(w);
    assert_uint_equal(psmsgr_state_writer_capacity(NULL), 0);

    /* Only the fields covered by struct_size are read. */
    o = make_opts(8, 2, 0);
    o.payload_type = 77;
    o.struct_size = (uint32_t)offsetof(psmsgr_state_options, payload_type);
    o.dir = NULL; /* not covered either: the default applies */
    set_env("PSMSGR_DIR", test_dir);
    assert_rc(psmsgr_state_writer_open("short", &o, &w), PSMSGR_OK);
    unset_env("PSMSGR_DIR");
    psmsgr_state_writer_close(w);
    psmi_header h;
    assert_int_equal(raw_header("short", &h), 0);
    assert_uint_equal(h.capacity, 8);
    assert_uint_equal(h.slot_count, 2);
    assert_uint_equal(h.payload_type, 0);
}

/* The sized init writes only the caller's bytes: an older caller's struct is
 * never overrun, and a newer caller's unknown fields read as 0. */
static void options_init_sized(void **state)
{
    size_t short_size = offsetof(psmsgr_state_options, mode);
    unsigned char buf[sizeof(psmsgr_state_options) + 16];
    memset(buf, 0xA5, sizeof buf);
    psmsgr_state_options *o = (psmsgr_state_options *)(void *)buf;
    psmsgr_state_options_init_sized(o, (uint32_t)short_size);
    assert_uint_equal(o->struct_size, short_size);
    assert_uint_equal(o->capacity, 0);
    assert_uint_equal(o->slot_count, PSMSGR_STATE_DEFAULT_SLOTS);
    assert_uint_equal(o->payload_type, 0);
    for (size_t i = short_size; i < sizeof buf; ++i)
        assert_uint_equal(buf[i], 0xA5);

    memset(buf, 0xA5, sizeof buf);
    psmsgr_state_options_init_sized(o, (uint32_t)sizeof buf);
    assert_uint_equal(o->struct_size, sizeof buf);
    assert_uint_equal(o->mode, 0644);
    assert_null(o->dir);
    for (size_t i = sizeof *o; i < sizeof buf; ++i)
        assert_uint_equal(buf[i], 0);
    o->capacity = 8;
    o->dir = test_dir;
    psmsgr_state_writer *w = NULL;
    assert_rc(psmsgr_state_writer_open(CHAN, o, &w), PSMSGR_OK);
    psmsgr_state_writer_close(w);

    memset(buf, 0xA5, sizeof buf);
    psmsgr_state_options_init_sized(o, 3); /* too small for struct_size */
    assert_uint_equal(buf[0], 0xA5);
    psmsgr_state_options_init_sized(NULL, sizeof *o);
}

static void dir_comes_from_env_once(void **state)
{
    set_env("PSMSGR_DIR", test_dir);
    psmsgr_state_writer *w = NULL;
    psmsgr_state_reader *r = NULL;
    assert_rc(psmsgr_state_writer_open(CHAN, NULL, &w), PSMSGR_OK); /* NULL: all defaults */
    assert_rc(psmsgr_state_reader_open(CHAN, NULL, &r), PSMSGR_OK);
    set_env("PSMSGR_DIR", "/nonexistent"); /* too late for both handles */
    assert_non_null(w);
    assert_non_null(r);
    assert_true(path_exists(data_path(CHAN)));
    assert_rc(psmsgr_state_publish(w, NULL, 0, NULL), PSMSGR_OK);
    psmsgr_state_info info;
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_OK);
    unset_env("PSMSGR_DIR");
    psmsgr_state_reader_close(r);
    psmsgr_state_writer_close(w);
}

/* ---- create and reuse ---------------------------------------------------------- */

static void create_then_reuse(void **state)
{
    psmsgr_state_writer *w = NULL;
    psmsgr_state_options o = make_opts(16, 3, 0);
    o.payload_type = 0x1234;
    o.mode = 0640;
    assert_rc(psmsgr_state_writer_open(CHAN, &o, &w), PSMSGR_OK);

    assert_int_equal(file_size(data_path(CHAN)), 128 + 3 * 64);
#ifndef _WIN32 /* the mode is ignored on Windows (§9.1) */
    struct stat st;
    assert_int_equal(stat(data_path(CHAN), &st), 0);
    assert_uint_equal(st.st_mode & 07777, 0640); /* fchmod: independent of the umask */
    assert_int_equal(stat(lock_path(CHAN), &st), 0);
    assert_uint_equal(st.st_mode & 07777, 0640);
#endif

    psmi_header h;
    assert_int_equal(raw_header(CHAN, &h), 0);
    assert_uint_equal(h.magic, 0x534D5350u);
    assert_memory_equal(&h.magic, "PSMS", 4);
    assert_uint_equal(h.version_major, 1);
    assert_uint_equal(h.version_minor, 0);
    assert_uint_equal(h.header_size, 128);
    assert_uint_equal(h.slot_header_size, 32);
    assert_uint_equal(h.slot_count, 3);
    assert_uint_equal(h.slot_stride, 64);
    assert_uint_equal(h.capacity, 16);
    assert_uint_equal(h.payload_type, 0x1234);
    assert_uint_equal(h.config_flags, 0);
    assert_uint_equal(h.state, 0);
    assert_uint_equal(h.latest, PSMI_LATEST_NONE);
    assert_uint_equal(h.notify, 0);
    assert_uint_equal(h.writer_pid, process_id());
    assert_true(h.created_realtime_ns > 0);

    uint32_t gen = 0, first;
    assert_rc(publish_str(w, "one", &first), PSMSGR_OK);
    assert_uint_not_equal(first, 0);
    assert_rc(publish_str(w, "two", &gen), PSMSGR_OK);
    assert_uint_equal(gen, gen_after(first, 1));
    assert_rc(publish_str(w, "three", NULL), PSMSGR_OK);
    assert_int_equal(raw_header(CHAN, &h), 0);
    assert_uint_equal(h.latest, psmi_latest(2, 2)); /* slot 2, committed once */
    assert_uint_equal(h.notify, 3);
    uint64_t ino = file_id(data_path(CHAN));
    psmsgr_state_writer_close(w);

    /* Reuse: same file, generation carried across the restart. */
    assert_rc(psmsgr_state_writer_open(CHAN, &o, &w), PSMSGR_OK);
    assert_uint_equal(file_id(data_path(CHAN)), ino);
    assert_rc(publish_str(w, "four", &gen), PSMSGR_OK);
    assert_uint_equal(gen, gen_after(first, 3));
    assert_int_equal(raw_header(CHAN, &h), 0);
    assert_uint_equal(h.latest, psmi_latest(0, 4)); /* rotation continues after the last slot */

    psmsgr_state_reader *r = open_reader(CHAN);
    char buf[32];
    psmsgr_state_info info;
    assert_rc(read_str(r, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "four");
    assert_uint_equal(info.generation, gen_after(first, 3));
    assert_uint_equal(info.length, 4);
    assert_uint_equal(info.reserved, 0);
    psmsgr_state_desc d;
    assert_rc(psmsgr_state_describe(r, &d), PSMSGR_OK);
    assert_uint_equal(d.capacity, 16);
    assert_uint_equal(d.slot_count, 3);
    assert_uint_equal(d.payload_type, 0x1234);
    assert_uint_equal(d.flags, 0);
    psmsgr_state_reader_close(r);
    psmsgr_state_writer_close(w);
}

static void mismatch_and_recreate(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 16, 3, 0, &w), PSMSGR_OK);
    uint32_t gen, old_gen;
    assert_rc(publish_str(w, "old", &old_gen), PSMSGR_OK);
    psmsgr_state_writer_close(w);

    psmsgr_state_reader *r = open_reader(CHAN);
    char buf[64];
    psmsgr_state_info info;
    assert_rc(read_str(r, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "old");
    assert_true(info.flags & PSMSGR_INFO_ATTACHED);

    assert_rc(open_writer(CHAN, 32, 3, 0, &w), PSMSGR_E_MISMATCH);
    assert_rc(open_writer(CHAN, 16, 4, 0, &w), PSMSGR_E_MISMATCH);
    assert_rc(open_writer(CHAN, 16, 3, PSMSGR_STATE_NO_NOTIFY, &w), PSMSGR_E_MISMATCH);
    psmsgr_state_options o = make_opts(16, 3, 0);
    o.payload_type = 9;
    assert_rc(psmsgr_state_writer_open(CHAN, &o, &w), PSMSGR_E_MISMATCH);
    assert_null(w);
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_OK);
    assert_uint_equal(info.generation, old_gen);

    uint64_t ino = file_id(data_path(CHAN));
    assert_rc(open_writer(CHAN, 32, 3, PSMSGR_STATE_RECREATE, &w), PSMSGR_OK);
    assert_uint_not_equal(file_id(data_path(CHAN)), ino);
    assert_uint_equal(psmsgr_state_writer_capacity(w), 32);

    /* The reader follows the retire to the new, still empty file. */
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_E_NODATA);
    psmsgr_state_desc d;
    assert_rc(psmsgr_state_describe(r, &d), PSMSGR_OK);
    assert_uint_equal(d.capacity, 32);
    assert_rc(publish_str(w, "new", &gen), PSMSGR_OK);
    assert_uint_equal(gen, gen_after(old_gen, 1)); /* carried */
    assert_rc(read_str(r, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "new");
    assert_uint_equal(info.generation, gen);
    assert_true(info.flags & PSMSGR_INFO_ATTACHED);

    /* RECREATE on a compatible file is a plain reuse. */
    psmsgr_state_writer_close(w);
    ino = file_id(data_path(CHAN));
    assert_rc(open_writer(CHAN, 32, 3, PSMSGR_STATE_RECREATE, &w), PSMSGR_OK);
    assert_uint_equal(file_id(data_path(CHAN)), ino);
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

/* ---- writer exclusivity ------------------------------------------------------------ */

static void second_writer_same_process(void **state)
{
    psmsgr_state_writer *a = NULL, *b = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &a), PSMSGR_OK);
    assert_rc(open_writer(CHAN, 8, 2, 0, &b), PSMSGR_E_WRITER_EXISTS);
    assert_rc(open_writer(CHAN, 8, 2, PSMSGR_STATE_RECREATE, &b), PSMSGR_E_WRITER_EXISTS);
    assert_rc(psmsgr_state_unlink(CHAN, test_dir), PSMSGR_E_WRITER_EXISTS);
    assert_null(b);
    psmsgr_state_writer_close(a);
    assert_rc(open_writer(CHAN, 8, 2, 0, &b), PSMSGR_OK);
    psmsgr_state_writer_close(b);
}

static int child_open_writer(void)
{
    psmsgr_state_writer *w = NULL;
    int rc = open_writer(CHAN, 8, 2, 0, &w);
    if (rc == PSMSGR_OK)
        rc = psmsgr_state_publish(w, "child", 5, NULL);
    return rc; /* the handle stays open until the child is killed */
}

static void second_writer_other_process(void **state)
{
    psmsgr_state_reader *r = open_reader(CHAN);
    assert_int_equal(psmsgr_state_writer_alive(r), 0); /* no lock file yet */

    child c = child_start(child_open_writer);
    assert_rc(child_result(&c), PSMSGR_OK);
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_E_WRITER_EXISTS);
    assert_int_equal(psmsgr_state_writer_alive(r), 1);

    assert_int_equal(child_kill(&c), 0);
    assert_int_equal(psmsgr_state_writer_alive(r), 0);
    char buf[16];
    psmsgr_state_info info;
    assert_rc(read_str(r, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "child");

    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    assert_int_equal(psmsgr_state_writer_alive(r), 1);
    psmsgr_state_writer_close(w);
    assert_int_equal(psmsgr_state_writer_alive(r), 0);
    psmsgr_state_reader_close(r);
}

/* ---- crash recovery ------------------------------------------------------------ */

static int child_crash_mid_publish(void)
{
    psmsgr_state_writer *w = NULL;
    int rc = open_writer(CHAN, 16, 3, 0, &w);
    if (rc != PSMSGR_OK)
        return rc;
    if ((rc = psmsgr_state_publish(w, "one", 3, NULL)) != PSMSGR_OK)
        return rc;
    void *buf;
    if ((rc = psmsgr_state_begin(w, &buf)) != PSMSGR_OK)
        return rc;
    memcpy(buf, "PARTIAL", 7); /* then "crash": killed with the begin open */
    return PSMSGR_OK;
}

static void crash_mid_publish(void **state)
{
    child c = child_start(child_crash_mid_publish);
    assert_rc(child_result(&c), PSMSGR_OK);
    assert_int_equal(child_kill(&c), 0);

    psmi_header h;
    assert_int_equal(raw_header(CHAN, &h), 0);
    assert_uint_equal(psmi_latest_slot(h.latest), 0);
    uint32_t seq = raw_slot_seq(CHAN, 1);
    assert_true(seq & 1u); /* the interrupted slot */

    psmsgr_state_reader *r = open_reader(CHAN);
    char buf[32];
    psmsgr_state_info info;
    assert_rc(read_str(r, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "one");
    uint32_t first = info.generation;

    /* Leftovers of an interrupted create. Only exact tmp names are ours:
     * the longer ones belong to a channel named "chan.state.tmp.AbC123". */
    const char *tmp = chan_path(CHAN, ".state.tmp.AbC123");
    const char *other = chan_path(CHAN, ".state.tmp.AbC123.state");
    const char *short_ = chan_path(CHAN, ".state.tmp.abc");
    const char *dotted = chan_path(CHAN, ".state.tmp.a.lock"); /* six, with a dot */
    const char *files[] = { tmp, other, short_, dotted };
    for (int i = 0; i < 4; ++i)
        assert_int_equal(create_file(files[i]), 0);

    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 16, 3, 0, &w), PSMSGR_OK);
    assert_false(path_exists(tmp));
    assert_true(path_exists(other));
    assert_true(path_exists(short_));
    assert_true(path_exists(dotted));
    assert_uint_equal(raw_slot_seq(CHAN, 1), seq); /* still unreadable until rewritten */

    uint32_t gen;
    assert_rc(publish_str(w, "two", &gen), PSMSGR_OK);
    assert_uint_equal(gen, gen_after(first, 1));
    assert_uint_equal(raw_slot_seq(CHAN, 1), seq + 1); /* rewritten and committed */
    assert_rc(read_str(r, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "two");
    assert_uint_equal(info.generation, gen);
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

/* The sized describe writes only the caller's bytes: an older caller's struct
 * is never overrun, and a newer caller's unknown fields read as 0. */
static void describe_sized(void **state)
{
    psmsgr_state_options o = make_opts(8, 2, PSMSGR_STATE_NO_NOTIFY);
    o.payload_type = 0x1234;
    psmsgr_state_writer *w = NULL;
    assert_rc(psmsgr_state_writer_open(CHAN, &o, &w), PSMSGR_OK);
    psmsgr_state_reader *r = open_reader(CHAN);
    assert_non_null(r);

    size_t short_size = offsetof(psmsgr_state_desc, payload_type);
    unsigned char buf[sizeof(psmsgr_state_desc) + 16];
    psmsgr_state_desc *d = (psmsgr_state_desc *)(void *)buf;
    memset(buf, 0xA5, sizeof buf);
    assert_rc(psmsgr_state_describe_sized(r, d, (uint32_t)short_size), PSMSGR_OK);
    assert_uint_equal(d->capacity, 8);
    assert_uint_equal(d->slot_count, 2);
    for (size_t i = short_size; i < sizeof buf; ++i)
        assert_uint_equal(buf[i], 0xA5);

    memset(buf, 0xA5, sizeof buf);
    assert_rc(psmsgr_state_describe_sized(r, d, (uint32_t)sizeof buf), PSMSGR_OK);
    assert_uint_equal(d->payload_type, 0x1234);
    assert_uint_equal(d->flags, PSMSGR_STATE_NO_NOTIFY);
    for (size_t i = sizeof *d; i < sizeof buf; ++i)
        assert_uint_equal(buf[i], 0);

    memset(buf, 0xA5, sizeof buf);
    assert_rc(psmsgr_state_describe_sized(r, d, 0), PSMSGR_E_INVAL);
    assert_uint_equal(buf[0], 0xA5);
    assert_rc(psmsgr_state_describe_sized(r, NULL, sizeof *d), PSMSGR_E_INVAL);
    assert_rc(psmsgr_state_describe_sized(NULL, d, sizeof *d), PSMSGR_E_INVAL);

    psmsgr_state_reader_close(r);
    psmsgr_state_writer_close(w);
}

/* ---- lazy reader ------------------------------------------------------------------- */

static void lazy_reader_attaches_later(void **state)
{
    psmsgr_state_reader *r = open_reader(CHAN);
    assert_non_null(r);
    psmsgr_state_info info;
    psmsgr_state_desc d;
    char buf[16];
    assert_rc(psmsgr_state_read(r, buf, sizeof buf, &info), PSMSGR_E_NODATA);
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_E_NODATA);
    assert_rc(psmsgr_state_describe(r, &d), PSMSGR_E_NODATA);
    assert_rc(psmsgr_state_wait(r, 0, 0), PSMSGR_E_TIMEOUT);
    assert_int_equal(psmsgr_state_writer_alive(r), 0);

    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_E_NODATA); /* attached, nothing published */
    assert_rc(psmsgr_state_describe(r, &d), PSMSGR_OK);
    assert_uint_equal(d.capacity, 8);
    assert_int_equal(psmsgr_state_writer_alive(r), 1);

    uint32_t gen;
    assert_rc(publish_str(w, "hi", &gen), PSMSGR_OK);
    assert_rc(read_str(r, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "hi");
    assert_uint_equal(info.generation, gen);
    assert_true(info.flags & PSMSGR_INFO_ATTACHED);
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
    psmsgr_state_reader_close(NULL);
    psmsgr_state_writer_close(NULL);
}

/* ---- read results ---------------------------------------------------------------- */

static void read_results_and_sizes(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    psmsgr_state_reader *r = open_reader(CHAN);
    unsigned char buf[16];
    psmsgr_state_info info;
    assert_rc(psmsgr_state_read(r, buf, sizeof buf, &info), PSMSGR_E_NODATA);

    assert_rc(psmsgr_state_publish(w, "123456789", 9, NULL), PSMSGR_E_TOOBIG);
    assert_rc(psmsgr_state_publish(w, NULL, 1, NULL), PSMSGR_E_INVAL);
    assert_rc(psmsgr_state_publish(NULL, "x", 1, NULL), PSMSGR_E_INVAL);
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_E_NODATA); /* failures publish nothing */
    uint32_t gen;
    assert_rc(psmsgr_state_publish(w, "12345678", 8, &gen), PSMSGR_OK);

    memset(buf, 0xAA, sizeof buf);
    assert_rc(psmsgr_state_read(r, buf, 7, &info), PSMSGR_E_TOOSMALL);
    assert_uint_equal(info.length, 8);
    assert_uint_equal(info.generation, gen);
    assert_true(info.flags & PSMSGR_INFO_ATTACHED); /* TOOSMALL is a result too */
    assert_uint_equal(buf[0], 0xAA);                /* nothing copied */
    assert_rc(psmsgr_state_read(r, buf, 8, &info), PSMSGR_OK);
    assert_uint_equal(info.length, 8);
    assert_memory_equal(buf, "12345678", 8);
    assert_uint_equal(info.flags, 0);

    assert_rc(psmsgr_state_publish(w, NULL, 0, NULL), PSMSGR_OK);
    assert_rc(psmsgr_state_read(r, NULL, 0, &info), PSMSGR_OK);
    assert_uint_equal(info.length, 0);
    assert_rc(psmsgr_state_read(r, NULL, 1, &info), PSMSGR_E_INVAL);
    assert_rc(psmsgr_state_read(r, buf, sizeof buf, NULL), PSMSGR_E_INVAL);
    assert_rc(psmsgr_state_peek(r, NULL), PSMSGR_E_INVAL);
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

static void heartbeat_channel(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 0, 2, 0, &w), PSMSGR_OK);
    assert_uint_equal(psmsgr_state_writer_capacity(w), 0);
    assert_int_equal(file_size(data_path(CHAN)), 128 + 2 * 64);
    assert_rc(psmsgr_state_publish(w, "x", 1, NULL), PSMSGR_E_TOOBIG);
    uint32_t gen, first;
    assert_rc(psmsgr_state_publish(w, NULL, 0, &first), PSMSGR_OK);
    void *buf;
    assert_rc(psmsgr_state_begin(w, &buf), PSMSGR_OK);
    assert_rc(psmsgr_state_commit(w, 1, NULL), PSMSGR_E_TOOBIG);
    assert_rc(psmsgr_state_commit(w, 0, &gen), PSMSGR_OK);
    assert_uint_equal(gen, gen_after(first, 1));

    psmsgr_state_reader *r = open_reader(CHAN);
    psmsgr_state_info info;
    assert_rc(psmsgr_state_read(r, NULL, 0, &info), PSMSGR_OK);
    assert_uint_equal(info.generation, gen);
    assert_uint_equal(info.length, 0);
    psmsgr_state_desc d;
    assert_rc(psmsgr_state_describe(r, &d), PSMSGR_OK);
    assert_uint_equal(d.capacity, 0);
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

/* ---- zero-copy publish ---------------------------------------------------------- */

static void begin_commit_abort(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 16, 2, 0, &w), PSMSGR_OK);
    psmsgr_state_reader *r = open_reader(CHAN);
    char str[32];
    psmsgr_state_info info;
    uint32_t gen, first;

    assert_rc(psmsgr_state_commit(w, 0, NULL), PSMSGR_E_STATE);
    assert_rc(psmsgr_state_abort(w), PSMSGR_E_STATE);
    assert_rc(psmsgr_state_begin(w, NULL), PSMSGR_E_INVAL);
    assert_rc(publish_str(w, "A", &first), PSMSGR_OK); /* slot 0 */

    void *buf = NULL, *again = NULL;
    assert_rc(psmsgr_state_begin(w, &buf), PSMSGR_OK);
    assert_uint_equal((uintptr_t)buf % 32, 0);
    memcpy(buf, "XXXXXXXX", 8);
    assert_rc(psmsgr_state_begin(w, &again), PSMSGR_E_STATE);
    assert_rc(publish_str(w, "B", NULL), PSMSGR_E_STATE);
    assert_rc(read_str(r, str, sizeof str, &info), PSMSGR_OK);
    assert_string_equal(str, "A");

    /* Abort leaves the partly written slot unreadable (odd). */
    assert_rc(psmsgr_state_abort(w), PSMSGR_OK);
    assert_rc(psmsgr_state_abort(w), PSMSGR_E_STATE);
    assert_true(raw_slot_seq(CHAN, 1) & 1u);
    assert_rc(read_str(r, str, sizeof str, &info), PSMSGR_OK);
    assert_string_equal(str, "A");
    assert_uint_equal(info.generation, first);

    /* The next begin reuses that slot and commits it. */
    assert_rc(psmsgr_state_begin(w, &again), PSMSGR_OK);
    assert_ptr_equal(again, buf);
    memcpy(again, "B", 1);
    assert_rc(psmsgr_state_commit(w, 17, NULL), PSMSGR_E_TOOBIG); /* begin stays open */
    assert_rc(psmsgr_state_commit(w, 1, &gen), PSMSGR_OK);
    assert_uint_equal(gen, gen_after(first, 1));
    assert_uint_equal(raw_slot_seq(CHAN, 1) & 1u, 0);
    assert_rc(read_str(r, str, sizeof str, &info), PSMSGR_OK);
    assert_string_equal(str, "B");
    assert_uint_equal(info.generation, gen_after(first, 1));

    /* Close with an open begin aborts it. */
    assert_rc(psmsgr_state_begin(w, &buf), PSMSGR_OK);
    psmsgr_state_writer_close(w);
    assert_rc(open_writer(CHAN, 16, 2, 0, &w), PSMSGR_OK);
    assert_rc(read_str(r, str, sizeof str, &info), PSMSGR_OK);
    assert_string_equal(str, "B");
    assert_rc(publish_str(w, "C", &gen), PSMSGR_OK);
    assert_uint_equal(gen, gen_after(first, 2));
    assert_rc(read_str(r, str, sizeof str, &info), PSMSGR_OK);
    assert_string_equal(str, "C");
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

/* A reader preempted after loading `latest` can find that slot committed
 * again but not yet published: the writer stores `latest` after the slot's
 * seq. Reading it would let the next read return an older generation, so
 * readers accept only the version `latest` names (state-channel.md §6.3). */
static void stale_latest_is_not_read(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 16, 2, 0, &w), PSMSGR_OK);
    psmsgr_state_reader *r = open_reader(CHAN);
    psmi_header h;
    assert_rc(publish_str(w, "one", NULL), PSMSGR_OK); /* slot 0 */
    assert_int_equal(raw_header(CHAN, &h), 0);
    uint32_t stale = h.latest;
    assert_rc(publish_str(w, "two", NULL), PSMSGR_OK);   /* slot 1 */
    assert_rc(publish_str(w, "three", NULL), PSMSGR_OK); /* slot 0 again */
    psmsgr_state_writer_close(w);

    assert_int_equal(raw_write(data_path(CHAN), &stale, sizeof stale, 40), 0);
    char str[32];
    psmsgr_state_info info;
    assert_rc(read_str(r, str, sizeof str, &info), PSMSGR_E_BUSY);
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_E_BUSY);
    psmsgr_state_reader_close(r);
}

/* ---- peek ------------------------------------------------------------------------ */

static void peek_timestamps(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 3, 0, &w), PSMSGR_OK);
    psmsgr_state_reader *r = open_reader(CHAN);
    uint64_t prev = 0;
    uint32_t first = 0;
    for (uint32_t i = 1; i <= 20; ++i) {
        uint64_t before = psmsgr_now_ns();
        uint32_t gen;
        assert_rc(psmsgr_state_publish(w, &i, sizeof i, &gen), PSMSGR_OK);
        if (i == 1)
            first = gen;
        assert_uint_equal(gen, gen_after(first, i - 1));
        uint64_t after = psmsgr_now_ns();
        psmsgr_state_info info;
        assert_rc(psmsgr_state_peek(r, &info), PSMSGR_OK);
        assert_uint_equal(info.generation, gen);
        assert_uint_equal(info.length, sizeof i);
        /* Not assert_uint_in_range: in cmocka 2.0.2 it converts through
         * intmax_t and trips gcc's -Wsign-conversion. CLOCK_MONOTONIC
         * nanoseconds fit in intmax_t. */
        assert_int_in_range(info.timestamp_ns, before, after);
        assert_true(info.timestamp_ns >= prev);
        assert_int_equal((info.flags & PSMSGR_INFO_ATTACHED) != 0, i == 1);
        prev = info.timestamp_ns;
    }
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

/* ---- wait -------------------------------------------------------------------------- */

/* A thread blocked in psmsgr_state_wait. Tests assert nothing between
 * waiter_start and waiter_join: a failed assertion leaves the test function,
 * and the thread would go on writing to `wt` in its dead stack frame. */
typedef struct waiter {
    test_thread thread;
    psmsgr_state_reader *r;
    uint32_t last;
    int32_t timeout_ms;
    int rc;
    int done; /* atomic */
} waiter;

static void waiter_main(void *arg)
{
    waiter *wt = arg;
    wt->rc = psmsgr_state_wait(wt->r, wt->last, wt->timeout_ms);
    __atomic_store_n(&wt->done, 1, __ATOMIC_RELEASE);
}

static int waiter_start(waiter *wt, psmsgr_state_reader *r, uint32_t last, int32_t timeout_ms)
{
    *wt = (waiter){ .r = r, .last = last, .timeout_ms = timeout_ms };
    return thread_start(&wt->thread, waiter_main, wt);
}

static int waiter_join(waiter *wt)
{
    thread_join(&wt->thread);
    return wt->rc;
}

static void wait_wakes_on_publish(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    psmsgr_state_reader *r = open_reader(CHAN);
    uint32_t gen;
    assert_rc(publish_str(w, "a", &gen), PSMSGR_OK);

    /* A value that differs from last_generation returns at once. */
    assert_rc(psmsgr_state_wait(r, 0, 0), PSMSGR_OK);
    assert_rc(psmsgr_state_wait(r, gen + 1, -1), PSMSGR_OK);

    psmi_header h;
    assert_int_equal(raw_header(CHAN, &h), 0);
    uint32_t notify = h.notify;

    waiter wt;
    assert_int_equal(waiter_start(&wt, r, gen, 10000), 0);
    sleep_ms(50); /* likely blocked by now; the test holds either way */
    int rc_pub = publish_str(w, "b", NULL);
    int rc_wait = waiter_join(&wt);
    assert_rc(rc_pub, PSMSGR_OK);
    assert_rc(rc_wait, PSMSGR_OK);
    assert_int_equal(raw_header(CHAN, &h), 0);
    assert_uint_equal(h.notify, notify + 1); /* the futex word the waiter sleeps on */

    psmsgr_state_info info;
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_OK);
    assert_uint_equal(info.generation, gen + 1);
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

static void wait_timeouts(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    psmsgr_state_reader *r = open_reader(CHAN);

    /* Nothing published: NODATA counts as unchanged, also for 0. */
    assert_rc(psmsgr_state_wait(r, 0, 0), PSMSGR_E_TIMEOUT);
    uint32_t gen;
    assert_rc(publish_str(w, "a", &gen), PSMSGR_OK);

    assert_rc(psmsgr_state_wait(r, gen, 0), PSMSGR_E_TIMEOUT);

    /* Lower bounds only: the deadline is on CLOCK_MONOTONIC, so these are
     * exact. How promptly wait returns is for bench/ on the target. */
    uint64_t t0 = psmsgr_now_ns();
    assert_rc(psmsgr_state_wait(r, gen, 120), PSMSGR_E_TIMEOUT);
    assert_true(elapsed_ms(t0) >= 120);

    /* Unattached readers time out as well. */
    psmsgr_state_reader *none = open_reader("absent");
    t0 = psmsgr_now_ns();
    assert_rc(psmsgr_state_wait(none, 0, 50), PSMSGR_E_TIMEOUT);
    assert_true(elapsed_ms(t0) >= 50);
    assert_rc(psmsgr_state_wait(NULL, 0, 0), PSMSGR_E_INVAL);
    psmsgr_state_reader_close(none);
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

/* Waiters on a file must be woken when it is retired, not left to notice at
 * their next identity check. Checked through the protocol state instead of
 * timing: the old file is RETIRED and its futex word was bumped once. */
static bool retired_and_notified(raw_file old, uint32_t notify_before)
{
    psmi_header h;
    return raw_io(old, &h, sizeof h, 0, false) == 0 && (h.state & PSMI_STATE_RETIRED) != 0 &&
           h.notify == notify_before + 1;
}

static void wait_follows_retire(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    psmsgr_state_reader *r = open_reader(CHAN);
    uint32_t gen;
    assert_rc(publish_str(w, "a", &gen), PSMSGR_OK);
    assert_rc(psmsgr_state_wait(r, 0, 0), PSMSGR_OK); /* attach */
    psmsgr_state_writer_close(w);
    raw_file old = raw_open(data_path(CHAN), false);
    assert_true(old != RAW_NONE);

    waiter wt;
    assert_int_equal(waiter_start(&wt, r, gen, 10000), 0);
    sleep_ms(50); /* likely blocked by now; the test holds either way */
    int rc_open = open_writer(CHAN, 16, 2, PSMSGR_STATE_RECREATE, &w);
    bool notified = retired_and_notified(old, 1);
    raw_close(old);
    sleep_ms(50);
    int early = __atomic_load_n(&wt.done, __ATOMIC_ACQUIRE); /* the retire alone: no return */
    int rc_pub = rc_open == PSMSGR_OK ? publish_str(w, "b", NULL) : rc_open;
    int rc_wait = waiter_join(&wt);
    assert_rc(rc_open, PSMSGR_OK);
    assert_true(notified);
    assert_int_equal(early, 0);
    assert_rc(rc_pub, PSMSGR_OK);
    assert_rc(rc_wait, PSMSGR_OK);

    psmsgr_state_desc d;
    assert_rc(psmsgr_state_describe(r, &d), PSMSGR_OK);
    assert_uint_equal(d.capacity, 16);
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

static void wait_follows_unlink(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    psmsgr_state_reader *r = open_reader(CHAN);
    uint32_t gen;
    assert_rc(publish_str(w, "a", &gen), PSMSGR_OK); /* a new file's first value */
    assert_rc(psmsgr_state_wait(r, 0, 0), PSMSGR_OK);
    psmsgr_state_writer_close(w);
    raw_file old = raw_open(data_path(CHAN), false);
    assert_true(old != RAW_NONE);

    waiter wt;
    assert_int_equal(waiter_start(&wt, r, gen, 10000), 0);
    sleep_ms(50); /* likely blocked by now; the test holds either way */
    int rc_unlink = psmsgr_state_unlink(CHAN, test_dir);
    bool gone = !path_exists(data_path(CHAN)) && !path_exists(lock_path(CHAN));
    bool notified = retired_and_notified(old, 1);
    raw_close(old);
    sleep_ms(50);
    int early = __atomic_load_n(&wt.done, __ATOMIC_ACQUIRE);
    int rc_open = open_writer(CHAN, 8, 2, 0, &w);
    uint32_t new_gen = 0;
    int rc_pub = rc_open == PSMSGR_OK ? publish_str(w, "c", &new_gen) : rc_open;
    int rc_wait = waiter_join(&wt); /* waits for last = gen: the new file must not reuse it */
    assert_rc(rc_unlink, PSMSGR_OK);
    assert_true(gone);
    assert_true(notified);
    assert_int_equal(early, 0);
    assert_rc(rc_open, PSMSGR_OK);
    assert_rc(rc_pub, PSMSGR_OK);
    assert_rc(rc_wait, PSMSGR_OK);

    psmsgr_state_info info;
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_OK);
    assert_uint_equal(info.generation, new_gen);
    psmsgr_state_writer_close(w);
    assert_rc(psmsgr_state_unlink(CHAN, test_dir), PSMSGR_OK);
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_E_NODATA); /* retire check */
    assert_rc(psmsgr_state_unlink(CHAN, test_dir), PSMSGR_E_NODATA);
    assert_false(path_exists(lock_path(CHAN)));
    psmsgr_state_reader_close(r);
}

/* Two publishes during one wait: it is woken, and the latest value is read. */
static void wait_returns_once_for_two_publishes(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    psmsgr_state_reader *r = open_reader(CHAN);
    uint32_t gen;
    assert_rc(publish_str(w, "a", &gen), PSMSGR_OK);
    assert_rc(psmsgr_state_wait(r, 0, 0), PSMSGR_OK); /* attach */

    waiter wt;
    assert_int_equal(waiter_start(&wt, r, gen, 10000), 0);
    sleep_ms(50); /* likely blocked by now; the test holds either way */
    int early = __atomic_load_n(&wt.done, __ATOMIC_ACQUIRE);
    uint64_t start = psmsgr_now_ns();
    int rc_b = publish_str(w, "b", NULL);
    int rc_c = publish_str(w, "c", NULL);
    int rc_wait = waiter_join(&wt);
    uint64_t ms = elapsed_ms(start);
    assert_int_equal(early, 0);
    assert_rc(rc_b, PSMSGR_OK);
    assert_rc(rc_c, PSMSGR_OK);
    assert_rc(rc_wait, PSMSGR_OK);
    assert_true(ms < 500); /* woken, not found at a slice's end */
    char buf[8];
    psmsgr_state_info info;
    assert_rc(read_str(r, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "c");
    assert_uint_equal(info.generation, gen_after(gen, 2));
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

/* A recreate into NO_NOTIFY during a wait: the retire wakes the waiter, which
 * attaches to the new file and cannot wait on it. */
static void wait_follows_recreate_into_no_notify(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    psmsgr_state_reader *r = open_reader(CHAN);
    uint32_t gen;
    assert_rc(publish_str(w, "a", &gen), PSMSGR_OK);
    assert_rc(psmsgr_state_wait(r, 0, 0), PSMSGR_OK); /* attach */
    psmsgr_state_writer_close(w);

    waiter wt;
    assert_int_equal(waiter_start(&wt, r, gen, 10000), 0);
    sleep_ms(50); /* likely blocked by now; the test holds either way */
    uint64_t start = psmsgr_now_ns();
    int rc_open = open_writer(CHAN, 8, 2, PSMSGR_STATE_RECREATE | PSMSGR_STATE_NO_NOTIFY, &w);
    int rc_wait = waiter_join(&wt);
    assert_rc(rc_open, PSMSGR_OK);
    assert_rc(rc_wait, PSMSGR_E_NOTSUP);
    assert_true(elapsed_ms(start) < 500); /* woken, not found at a slice's end */
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

static void wait_not_supported_without_notify(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, PSMSGR_STATE_NO_NOTIFY, &w), PSMSGR_OK);
    psmsgr_state_reader *r = open_reader(CHAN);
    assert_rc(publish_str(w, "a", NULL), PSMSGR_OK);
    assert_rc(psmsgr_state_wait(r, 0, 100), PSMSGR_E_NOTSUP);
    psmsgr_state_desc d;
    assert_rc(psmsgr_state_describe(r, &d), PSMSGR_OK);
    assert_uint_equal(d.flags, PSMSGR_STATE_NO_NOTIFY);
    psmi_header h;
    assert_int_equal(raw_header(CHAN, &h), 0);
    assert_uint_equal(h.config_flags, 1);
    assert_uint_equal(h.notify, 0); /* no wakes */
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

#ifdef _WIN32
NOT_HERE(wait_interrupted_by_signal, "no signals on Windows")
#else
static void on_signal(int sig)
{
    (void)sig;
}

static void wait_interrupted_by_signal(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    psmsgr_state_reader *r = open_reader(CHAN);
    uint32_t gen;
    assert_rc(publish_str(w, "a", &gen), PSMSGR_OK);

    struct sigaction sa = { .sa_handler = on_signal }, old; /* no SA_RESTART */
    sigemptyset(&sa.sa_mask);
    assert_int_equal(sigaction(SIGUSR1, &sa, &old), 0);

    waiter wt;
    assert_int_equal(waiter_start(&wt, r, gen, -1), 0);
    /* Repeat: a signal that lands before the thread blocks is not an error. */
    for (int i = 0; i < 500 && !__atomic_load_n(&wt.done, __ATOMIC_ACQUIRE); ++i) {
        sleep_ms(10);
        pthread_kill(wt.thread.t, SIGUSR1);
    }
    int rc_pub = PSMSGR_OK;
    if (!__atomic_load_n(&wt.done, __ATOMIC_ACQUIRE))
        rc_pub = publish_str(w, "unblock", NULL);
    int rc_wait = waiter_join(&wt);
    sigaction(SIGUSR1, &old, NULL);
    assert_rc(rc_pub, PSMSGR_OK);
    assert_rc(rc_wait, PSMSGR_E_INTR);
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}
#endif

/* ---- orphaned files ---------------------------------------------------------------- */

static void orphaned_file(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    psmsgr_state_reader *r = open_reader(CHAN);
    char buf[16];
    psmsgr_state_info info;
    uint32_t old_gen, gen;
    assert_rc(publish_str(w, "old", &old_gen), PSMSGR_OK);
    assert_rc(read_str(r, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "old");
    psmsgr_state_writer_close(w);

    /* Deleted behind the library's back (rm, systemd RemoveIPC). */
    assert_int_equal(remove_file(data_path(CHAN)), 0);
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    assert_rc(publish_str(w, "new", NULL), PSMSGR_OK);
    assert_rc(publish_str(w, "newer", &gen), PSMSGR_OK);

    /* read and peek make no syscalls: they keep the old value. */
    assert_rc(read_str(r, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "old");
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_OK);
    assert_uint_equal(info.generation, old_gen);

    assert_int_equal(psmsgr_state_writer_alive(r), 1); /* identity check: reattaches */
    assert_rc(read_str(r, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "newer");
    assert_uint_equal(info.generation, gen);
    assert_true(info.flags & PSMSGR_INFO_ATTACHED);
    psmsgr_state_writer_close(w);

    /* wait notices within its one-second identity check. */
    assert_int_equal(remove_file(data_path(CHAN)), 0);
    assert_int_equal(psmsgr_state_writer_alive(r), 0); /* path gone: unattached */
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_E_NODATA);
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    assert_rc(publish_str(w, "one", NULL), PSMSGR_OK);
    assert_rc(publish_str(w, "two", &gen), PSMSGR_OK);
    assert_rc(read_str(r, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "two");
    psmsgr_state_writer_close(w);
    assert_int_equal(remove_file(data_path(CHAN)), 0);
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    assert_rc(publish_str(w, "three", NULL), PSMSGR_OK);
    assert_rc(psmsgr_state_wait(r, gen, 5000), PSMSGR_OK); /* at its 1 s identity check */
    assert_rc(read_str(r, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "three");
    psmsgr_state_writer_close(w);

    /* So does a shorter wait: a sleep that times out checks too. */
    gen = info.generation;
    assert_int_equal(remove_file(data_path(CHAN)), 0);
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    assert_rc(publish_str(w, "four", NULL), PSMSGR_OK);
    assert_rc(psmsgr_state_wait(r, gen, 100), PSMSGR_OK);
    assert_rc(read_str(r, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "four");
    psmsgr_state_writer_close(w);

    /* And a caller that only polls, never sleeping: once per second. */
    gen = info.generation;
    assert_int_equal(remove_file(data_path(CHAN)), 0);
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    assert_rc(publish_str(w, "five", NULL), PSMSGR_OK);
    uint64_t t0 = psmsgr_now_ns();
    int rc;
    while ((rc = psmsgr_state_wait(r, gen, 0)) == PSMSGR_E_TIMEOUT &&
           psmsgr_now_ns() - t0 < UINT64_C(3000000000))
        sleep_ms(10);
    assert_rc(rc, PSMSGR_OK);
    assert_rc(read_str(r, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "five");
    psmsgr_state_writer_close(w);

    /* Even one that asks for any value (0), which the old file still has. */
    assert_int_equal(remove_file(data_path(CHAN)), 0);
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    assert_rc(publish_str(w, "six", NULL), PSMSGR_OK);
    t0 = psmsgr_now_ns();
    do {
        sleep_ms(10);
        assert_rc(psmsgr_state_wait(r, 0, 0), PSMSGR_OK);
        assert_rc(read_str(r, buf, sizeof buf, &info), PSMSGR_OK);
    } while (strcmp(buf, "six") != 0 && psmsgr_now_ns() - t0 < UINT64_C(3000000000));
    assert_string_equal(buf, "six");
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

/* ---- format handling --------------------------------------------------------------- */

static void minor_version_recreates(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    uint32_t gen;
    for (int i = 0; i < 3; ++i)
        assert_rc(psmsgr_state_publish(w, NULL, 0, &gen), PSMSGR_OK);
    uint32_t old_gen = gen;
    psmsgr_state_writer_close(w);

    uint16_t minor = 1;
    assert_int_equal(raw_write(data_path(CHAN), &minor, sizeof minor, 6), 0);
    psmsgr_state_reader *r = open_reader(CHAN);
    psmsgr_state_info info;
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_OK); /* readers accept any minor */
    assert_uint_equal(info.generation, old_gen);
    assert_true(info.flags & PSMSGR_INFO_ATTACHED);

    /* The upgrade is automatic, a geometry change still needs RECREATE. */
    uint64_t ino = file_id(data_path(CHAN));
    assert_rc(open_writer(CHAN, 16, 2, 0, &w), PSMSGR_E_MISMATCH);
    assert_rc(open_writer(CHAN, 8, 3, 0, &w), PSMSGR_E_MISMATCH);
    assert_uint_equal(file_id(data_path(CHAN)), ino);
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK); /* no RECREATE needed */
    assert_uint_not_equal(file_id(data_path(CHAN)), ino);
    psmi_header h;
    assert_int_equal(raw_header(CHAN, &h), 0);
    assert_uint_equal(h.version_minor, 0);
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_E_NODATA); /* followed the retire */
    assert_rc(psmsgr_state_publish(w, NULL, 0, &gen), PSMSGR_OK);
    assert_uint_equal(gen, gen_after(old_gen, 1));
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_OK);
    assert_uint_equal(info.generation, gen);
    assert_true(info.flags & PSMSGR_INFO_ATTACHED);
    psmsgr_state_writer_close(w);

    /* With RECREATE, both at once. */
    assert_int_equal(raw_write(data_path(CHAN), &minor, sizeof minor, 6), 0);
    ino = file_id(data_path(CHAN));
    assert_rc(open_writer(CHAN, 16, 2, PSMSGR_STATE_RECREATE, &w), PSMSGR_OK);
    assert_uint_not_equal(file_id(data_path(CHAN)), ino);
    assert_uint_equal(psmsgr_state_writer_capacity(w), 16);
    assert_int_equal(raw_header(CHAN, &h), 0);
    assert_uint_equal(h.version_minor, 0);
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

static void invalid_file_needs_recreate(void **state)
{
    unsigned char junk[300];
    memset(junk, 0x5A, sizeof junk);
    assert_int_equal(write_file(data_path(CHAN), junk, sizeof junk), 0);

    psmsgr_state_reader *r = open_reader(CHAN);
    psmsgr_state_info info;
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_E_FORMAT);
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_E_FORMAT);
    assert_true(path_exists(lock_path(CHAN))); /* lock file stays; it is harmless */
    assert_rc(psmsgr_state_wait(r, 0, 0), PSMSGR_E_FORMAT);

    assert_rc(open_writer(CHAN, 8, 2, PSMSGR_STATE_RECREATE, &w), PSMSGR_OK);
    uint32_t gen;
    assert_rc(psmsgr_state_publish(w, NULL, 0, &gen), PSMSGR_OK);
    assert_uint_not_equal(gen, 0);
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_OK);
    assert_uint_equal(info.generation, gen);
    psmsgr_state_writer_close(w);

    /* An empty file and a corrupt `latest` are invalid too. */
    assert_int_equal(write_file(data_path(CHAN), NULL, 0), 0);
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_E_FORMAT);
    assert_rc(open_writer(CHAN, 8, 2, PSMSGR_STATE_RECREATE, &w), PSMSGR_OK);
    psmsgr_state_writer_close(w);
    uint32_t latest = 2;
    assert_int_equal(raw_write(data_path(CHAN), &latest, sizeof latest, 40), 0);
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_E_FORMAT);
    psmsgr_state_reader_close(r); /* still mapping a file write_file() orphaned */
    r = open_reader(CHAN);
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_E_FORMAT);
    psmsgr_state_reader_close(r);
}

/* A file left RETIRED by an interrupted unlink is replaced, not reused, and
 * like a missing file with any geometry. */
static void retired_file_is_replaced(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    uint32_t gen, old_gen;
    assert_rc(psmsgr_state_publish(w, NULL, 0, &old_gen), PSMSGR_OK);
    psmsgr_state_writer_close(w);
    uint32_t retired = PSMI_STATE_RETIRED;
    assert_int_equal(raw_write(data_path(CHAN), &retired, sizeof retired, 36), 0);

    psmsgr_state_reader *r = open_reader(CHAN);
    psmsgr_state_info info;
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_E_NODATA); /* counts as absent */
    uint64_t ino = file_id(data_path(CHAN));
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    assert_uint_not_equal(file_id(data_path(CHAN)), ino);
    assert_rc(psmsgr_state_publish(w, NULL, 0, &gen), PSMSGR_OK);
    assert_uint_equal(gen, gen_after(old_gen, 1));
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_OK);
    assert_uint_equal(info.generation, gen);
    psmsgr_state_writer_close(w);

    assert_int_equal(raw_write(data_path(CHAN), &retired, sizeof retired, 36), 0);
    assert_rc(open_writer(CHAN, 16, 3, 0, &w), PSMSGR_OK); /* no RECREATE needed */
    assert_uint_equal(psmsgr_state_writer_capacity(w), 16);
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

static void attached_flag_once_per_attach(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    psmsgr_state_reader *r = open_reader(CHAN);
    assert_rc(psmsgr_state_publish(w, NULL, 0, NULL), PSMSGR_OK);

    psmsgr_state_info info;
    psmsgr_state_desc d;
    assert_rc(psmsgr_state_describe(r, &d), PSMSGR_OK); /* attaches, does not consume */
    assert_rc(psmsgr_state_wait(r, 0, 0), PSMSGR_OK);   /* neither does wait */
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_OK);
    assert_uint_equal(info.flags, PSMSGR_INFO_ATTACHED);
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_OK);
    assert_uint_equal(info.flags, 0);
    assert_rc(psmsgr_state_read(r, NULL, 0, &info), PSMSGR_OK);
    assert_uint_equal(info.flags, 0);
    psmsgr_state_writer_close(w);

    assert_rc(open_writer(CHAN, 8, 3, PSMSGR_STATE_RECREATE, &w), PSMSGR_OK);
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_E_NODATA);
    assert_rc(psmsgr_state_publish(w, NULL, 0, NULL), PSMSGR_OK);
    assert_rc(psmsgr_state_read(r, NULL, 0, &info), PSMSGR_OK);
    assert_uint_equal(info.flags, PSMSGR_INFO_ATTACHED);
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_OK);
    assert_uint_equal(info.flags, 0);
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

/* ---- file system edge cases -------------------------------------------------------- */

static void symlinks_are_rejected(void **state)
{
    char target[600];
    snprintf(target, sizeof target, "%s/target", test_dir);
    assert_int_equal(write_file(target, "x", 1), 0);

#ifdef _WIN32
    if (make_symlink(target, data_path(CHAN)) != 0) {
        DWORD e = GetLastError();
        if (e == ERROR_PRIVILEGE_NOT_HELD) {
            print_message("this account cannot create symbolic links\n");
            skip();
        }
        fail_msg("CreateSymbolicLinkW: error %lu", (unsigned long)e);
    }
#else
    assert_int_equal(make_symlink(target, data_path(CHAN)), 0);
#endif
    psmsgr_state_writer *w = NULL;
    errno = 0;
    assert_rc(open_writer(CHAN, 8, 2, PSMSGR_STATE_RECREATE, &w), PSMSGR_E_SYS);
    assert_int_equal(errno, ELOOP);
    psmsgr_state_reader *r = open_reader(CHAN);
    psmsgr_state_info info;
    errno = 0;
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_E_SYS);
    assert_int_equal(errno, ELOOP);
    psmsgr_state_reader_close(r);
    assert_int_equal(remove_file(data_path(CHAN)), 0);

    assert_int_equal(remove_file(lock_path(CHAN)), 0);
    assert_int_equal(make_symlink(target, lock_path(CHAN)), 0);
    errno = 0;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_E_SYS);
    assert_int_equal(errno, ELOOP);
    errno = 0;
    assert_rc(psmsgr_state_unlink(CHAN, test_dir), PSMSGR_E_SYS);
    assert_int_equal(errno, ELOOP);
    assert_false(path_exists(data_path(CHAN)));
}

static void missing_dir(void **state)
{
    char dir[600];
    snprintf(dir, sizeof dir, "%s/missing", test_dir);
    psmsgr_state_options o = make_opts(8, 2, 0);
    o.dir = dir;
    psmsgr_state_writer *w = NULL;
    errno = 0;
    assert_rc(psmsgr_state_writer_open(CHAN, &o, &w), PSMSGR_E_SYS);
    assert_int_equal(errno, ENOENT);
    assert_rc(psmsgr_state_unlink(CHAN, dir), PSMSGR_E_SYS);
    assert_int_equal(errno, ENOENT);

    psmsgr_state_reader *r = NULL;
    assert_rc(psmsgr_state_reader_open(CHAN, dir, &r), PSMSGR_OK); /* stays unattached */
    psmsgr_state_info info;
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_E_NODATA);
    assert_int_equal(psmsgr_state_writer_alive(r), 0);
    psmsgr_state_reader_close(r);
}

/* ---- reader validation fuzzing ------------------------------------------------------ */

static uint32_t rng_state = 0x9E3779B9u;

static uint32_t rnd(void)
{
    uint32_t x = rng_state; /* xorshift32: deterministic, reproducible */
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return rng_state = x;
}

/* What a reader must report for this file: §6.1 attach checks, then the
 * §6.3 checks on `latest` and the payload length. */
static int expected_result(const unsigned char *f, size_t len)
{
    psmi_header h;
    if (len < sizeof h)
        return PSMSGR_E_FORMAT;
    memcpy(&h, f, sizeof h);
    if (h.magic != PSMI_MAGIC || h.version_major != 1 || h.header_size != 128 ||
        h.slot_header_size != 32 || h.slot_count < 2 || h.slot_count > 16 ||
        h.capacity > PSMSGR_STATE_MAX_CAPACITY || h.slot_stride != psmi_slot_stride(h.capacity) ||
        psmi_file_size(h.slot_count, h.slot_stride) > len)
        return PSMSGR_E_FORMAT;
    if (h.latest == PSMI_LATEST_NONE)
        return PSMSGR_E_NODATA;
    if (!psmi_latest_valid(h.latest, h.slot_count))
        return PSMSGR_E_FORMAT;
    uint32_t i = psmi_latest_slot(h.latest);
    psmi_slot s;
    memcpy(&s, f + 128 + (size_t)i * h.slot_stride, sizeof s);
    if ((s.seq & 1u) || psmi_latest(i, s.seq) != h.latest)
        return PSMSGR_E_BUSY;
    return s.length > h.capacity ? PSMSGR_E_FORMAT : PSMSGR_OK;
}

static void fuzz_header(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 40, 3, 0, &w), PSMSGR_OK);
    for (uint32_t i = 0; i < 5; ++i)
        assert_rc(psmsgr_state_publish(w, &i, sizeof i, NULL), PSMSGR_OK);
    psmsgr_state_writer_close(w);
    unsigned char valid[128 + 3 * 128];
    assert_int_equal(raw_read(data_path(CHAN), valid, sizeof valid, 0), 0);
    assert_rc(expected_result(valid, sizeof valid), PSMSGR_OK);

    static const uint32_t extremes[] = {
        0,
        1,
        2,
        3,
        15,
        16,
        17,
        31,
        32,
        33,
        63,
        64,
        127,
        128,
        129,
        PSMSGR_STATE_MAX_CAPACITY,
        PSMSGR_STATE_MAX_CAPACITY + 1,
        0x7FFFFFFFu,
        0x80000000u,
        0xFFFFFFFEu,
        0xFFFFFFFFu,
    };
    static const size_t fields[] = { 0, 8, 12, 16, 20, 24, 40 };
    unsigned char file[sizeof valid];
    int formats = 0;
    for (int iter = 0; iter < 600; ++iter) {
        memcpy(file, valid, sizeof file);
        size_t len = sizeof file;
        switch (rnd() % 5) {
        case 0: /* random header */
            for (size_t b = 0; b < 128; ++b)
                file[b] = (unsigned char)rnd();
            break;
        case 1: { /* one field set to an extreme value */
            uint32_t v = extremes[rnd() % (sizeof extremes / sizeof *extremes)];
            memcpy(file + fields[rnd() % (sizeof fields / sizeof *fields)], &v, sizeof v);
            break;
        }
        case 2: { /* versions */
            uint16_t v = (uint16_t)rnd();
            memcpy(file + 4 + 2 * (rnd() % 2), &v, sizeof v);
            break;
        }
        case 3:  len = rnd() % sizeof file; break; /* truncated */
        default: { /* payload length of the latest slot beyond capacity */
            uint32_t latest, v = 41 + rnd() % 1000;
            memcpy(&latest, file + 40, sizeof latest);
            memcpy(file + 128 + psmi_latest_slot(latest) * 128 + 16, &v, sizeof v);
            break;
        }
        }
        assert_int_equal(write_file(data_path(CHAN), file, len), 0);
        int expect = expected_result(file, len);
        formats += expect == PSMSGR_E_FORMAT;

        psmsgr_state_reader *r = open_reader(CHAN);
        unsigned char buf[64];
        psmsgr_state_info info;
        psmsgr_state_desc d;
        int rc_read = psmsgr_state_read(r, buf, sizeof buf, &info);
        int rc_peek = psmsgr_state_peek(r, &info);
        int rc_desc = psmsgr_state_describe(r, &d);
        int rc_wait = psmsgr_state_wait(r, 0, 0);
        (void)psmsgr_state_writer_alive(r);
        psmsgr_state_reader_close(r);
        assert_rc(rc_peek, expect);
        if (!(expect == PSMSGR_OK && rc_read == PSMSGR_E_TOOSMALL))
            assert_rc(rc_read, expect);
        if (rc_desc != PSMSGR_OK)
            assert_rc(rc_desc, PSMSGR_E_FORMAT);
        assert_rc(rc_wait, expect == PSMSGR_OK         ? PSMSGR_OK
                           : expect == PSMSGR_E_FORMAT ? PSMSGR_E_FORMAT
                                                       : PSMSGR_E_TIMEOUT);

        /* The writer must cope as well (the result depends on the damage). */
        int rc = open_writer(CHAN, 40, 3, 0, &w);
        if (rc != PSMSGR_OK && rc != PSMSGR_E_FORMAT)
            assert_rc(rc, PSMSGR_E_MISMATCH);
        if (rc == PSMSGR_OK) {
            assert_rc(psmsgr_state_publish(w, "x", 1, NULL), PSMSGR_OK);
            psmsgr_state_writer_close(w);
        }
    }
    assert_true(formats > 300); /* the fuzzing mostly produced invalid files */
}

#ifdef _WIN32
NOT_HERE(enospc_on_full_tmpfs, "no tmpfs to fill on Windows")
NOT_HERE(recreate_with_two_fds, "no descriptor limit to lower on Windows")
NOT_HERE(unlink_keeps_unretirable, "no RLIMIT_AS on Windows")
#else
/* ---- ENOSPC ------------------------------------------------------------------------- */

static int write_proc(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = write(fd, text, strlen(text));
    close(fd);
    return n == (ssize_t)strlen(text) ? 0 : -1;
}

/* A recreate holds the lock and one other file at a time: it closes the old
 * data file before it creates the new one. Runs with exactly two free file
 * descriptors. */
static int two_fds_child(void)
{
    psmsgr_state_writer *w = NULL;
    if (open_writer(CHAN, 16, 3, 0, &w) != PSMSGR_OK)
        return 2;
    psmsgr_state_writer_close(w);

    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
        return 2;
    if (rl.rlim_cur > 256) {
        rl.rlim_cur = 256;
        if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
            return 2;
    }
    int fds[2] = { -1, -1 }; /* the last two duplicates */
    for (int fd; (fd = dup(STDERR_FILENO)) >= 0;) {
        fds[0] = fds[1];
        fds[1] = fd;
    }
    if (errno != EMFILE || fds[0] < 0)
        return 2;
    (void)close(fds[0]);
    (void)close(fds[1]);

    int rc = open_writer(CHAN, 32, 3, PSMSGR_STATE_RECREATE, &w);
    return rc == PSMSGR_OK && psmsgr_state_writer_capacity(w) == 32 ? 0 : 1;
}

/* unlink keeps a channel it cannot retire (§7): out of address space, the
 * header mapping fails. Exit code 77: the limit does not hold (qemu-user
 * ignores RLIMIT_AS). */
static int unretirable_child(void)
{
    psmsgr_state_writer *w = NULL;
    if (open_writer(CHAN, 8, 2, 0, &w) != PSMSGR_OK || publish_str(w, "x", NULL) != PSMSGR_OK)
        return 2;
    psmsgr_state_writer_close(w);
    psmsgr_state_reader *r = open_reader(CHAN);
    psmsgr_state_info info;
    if (r == NULL || psmsgr_state_peek(r, &info) != PSMSGR_OK)
        return 2;

    unsigned long pages;
    FILE *f = fopen("/proc/self/statm", "r");
    if (f == NULL || fscanf(f, "%lu", &pages) != 1)
        return 2;
    (void)fclose(f);
    struct rlimit old, lim;
    if (getrlimit(RLIMIT_AS, &old) != 0)
        return 2;
    lim = (struct rlimit){ (rlim_t)pages * (rlim_t)sysconf(_SC_PAGESIZE), old.rlim_max };
    if (setrlimit(RLIMIT_AS, &lim) != 0)
        return 77;
    void *probe = mmap(NULL, 1u << 20, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (probe != MAP_FAILED) {
        (void)munmap(probe, 1u << 20);
        (void)setrlimit(RLIMIT_AS, &old);
        return 77;
    }
    errno = 0;
    int rc = psmsgr_state_unlink(CHAN, test_dir);
    int e = errno;
    (void)setrlimit(RLIMIT_AS, &old);

    bool ok = rc == PSMSGR_E_SYS && e == ENOMEM;
    ok = ok && access(data_path(CHAN), F_OK) == 0 && access(lock_path(CHAN), F_OK) == 0;
    ok = ok && psmsgr_state_unlink(CHAN, test_dir) == PSMSGR_OK; /* with memory: retired */
    ok = ok && psmsgr_state_peek(r, &info) == PSMSGR_E_NODATA;
    return ok ? 0 : 1;
}

static void unlink_keeps_unretirable(void **state)
{
    fflush(NULL);
    pid_t pid = fork();
    assert_true(pid >= 0);
    if (pid == 0)
        _exit(unretirable_child());
    int status = 0;
    assert_int_equal(waitpid(pid, &status, 0), pid);
    assert_true(WIFEXITED(status));
    if (WEXITSTATUS(status) == 77)
        skip();
    assert_int_equal(WEXITSTATUS(status), 0);
}

static void recreate_with_two_fds(void **state)
{
    fflush(NULL);
    pid_t pid = fork();
    assert_true(pid >= 0);
    if (pid == 0)
        _exit(two_fds_child());
    int status = 0;
    assert_int_equal(waitpid(pid, &status, 0), pid);
    assert_true(WIFEXITED(status));
    assert_int_equal(WEXITSTATUS(status), 0);
}

/* Needs a small tmpfs: mounted in a private user and mount namespace, where
 * the environment allows one. Exit code 77: skipped. */
static int enospc_child(void)
{
    char dir[600], map[64];
    snprintf(dir, sizeof dir, "%s/small", test_dir);
    if (mkdir(dir, 0700) != 0)
        return 2;
    uid_t uid = getuid();
    gid_t gid = getgid();
    if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0)
        return 77;
    snprintf(map, sizeof map, "0 %u 1", (unsigned)uid);
    if (write_proc("/proc/self/setgroups", "deny") != 0 ||
        write_proc("/proc/self/uid_map", map) != 0)
        return 77;
    snprintf(map, sizeof map, "0 %u 1", (unsigned)gid);
    if (write_proc("/proc/self/gid_map", map) != 0)
        return 77;
    if (mount("tmpfs", dir, "tmpfs", 0, "size=256k") != 0)
        return 77;

    psmsgr_state_options o = make_opts(1u << 20, 2, 0);
    o.dir = dir;
    psmsgr_state_writer *w = NULL;
    errno = 0;
    int rc = psmsgr_state_writer_open(CHAN, &o, &w);
    int ok = rc == PSMSGR_E_SYS && errno == ENOSPC;
    /* Nothing is left behind but the lock file. */
    char tmp[700];
    snprintf(tmp, sizeof tmp, "%s/psmsgr.%s.state", dir, CHAN);
    ok = ok && access(tmp, F_OK) != 0;
    o.capacity = 1024; /* fits */
    ok = ok && psmsgr_state_writer_open(CHAN, &o, &w) == PSMSGR_OK;
    return ok ? 0 : 1;
}

static void enospc_on_full_tmpfs(void **state)
{
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0)
        _exit(enospc_child());
    int status = 0;
    assert_int_equal(waitpid(pid, &status, 0), pid);
    assert_true(WIFEXITED(status));
    if (WEXITSTATUS(status) == 77) {
        print_message("cannot mount a tmpfs here\n");
        skip();
    }
    assert_int_equal(WEXITSTATUS(status), 0);
}
#endif

#ifdef _WIN32
/* ---- Windows only (state-channel.md §9) ------------------------------------------ */

/* A reader in another process, attached and mapped until it is killed. */
static int child_map_reader(void)
{
    psmsgr_state_reader *r = open_reader(CHAN);
    psmsgr_state_info info;
    return r != NULL && psmsgr_state_peek(r, &info) == PSMSGR_OK ? 0 : 1;
}

/* §9.3: the replace and the deletes work while another process maps the
 * file. */
static void replace_and_unlink_while_mapped_elsewhere(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    assert_rc(publish_str(w, "old", NULL), PSMSGR_OK);
    psmsgr_state_writer_close(w);
    child old = child_start(child_map_reader);
    assert_int_equal(child_result(&old), 0);

    /* And a reader in the middle of attaching holds the file open (§9.4). */
    HANDLE attaching = open_raw(data_path(CHAN), GENERIC_READ);
    assert_true(attaching != INVALID_HANDLE_VALUE);
    int rc = open_writer(CHAN, 16, 2, PSMSGR_STATE_RECREATE, &w);
    CloseHandle(attaching);
    assert_rc(rc, PSMSGR_OK);
    assert_rc(publish_str(w, "new", NULL), PSMSGR_OK);
    psmsgr_state_writer_close(w);
    child cur = child_start(child_map_reader);
    assert_int_equal(child_result(&cur), 0);
    psmsgr_state_reader *r = open_reader(CHAN);
    char buf[16];
    psmsgr_state_info info;
    assert_rc(read_str(r, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "new");

    assert_rc(psmsgr_state_unlink(CHAN, test_dir), PSMSGR_OK);
    assert_false(path_exists(data_path(CHAN)));
    assert_false(path_exists(lock_path(CHAN)));
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_E_NODATA);
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
    assert_int_equal(child_kill(&cur), 0);
    assert_int_equal(child_kill(&old), 0);
}

static void close_after_100ms(void *h)
{
    Sleep(100);
    CloseHandle(h);
}

/* Sets a POSIX deletion on `path` through a handle it returns: the name stays,
 * delete-pending, until that handle closes. */
static HANDLE delete_pending(const char *path)
{
    HANDLE h = open_raw(path, DELETE);
    assert_true(h != INVALID_HANDLE_VALUE);
    assert_true(delete_handle(h));
    return h;
}

/* §9.1: a delete-pending name is missing to a reader, and a writer that
 * needs it retries: it gets the name when the deleting handle closes within
 * 1 s, and gives up after 1 s when it stays open. */
static void delete_pending_names(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    assert_rc(publish_str(w, "a", NULL), PSMSGR_OK);
    psmsgr_state_writer_close(w);

    const char *paths[] = { data_path(CHAN), lock_path(CHAN) };
    for (int i = 0; i < 2; ++i) {
        HANDLE h = delete_pending(paths[i]);
        psmsgr_state_reader *r = open_reader(CHAN);
        psmsgr_state_info info;
        if (i == 0)
            assert_rc(psmsgr_state_peek(r, &info), PSMSGR_E_NODATA);
        assert_int_equal(psmsgr_state_writer_alive(r), 0);
        psmsgr_state_reader_close(r);

        uint64_t start = psmsgr_now_ns();
        errno = 0;
        assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_E_SYS);
        assert_int_equal(errno, EACCES);
        uint64_t ms = elapsed_ms(start);
        assert_true(ms >= 1000 && ms < 1500);

        CloseHandle(h); /* the name goes */
        assert_false(path_exists(paths[i]));
        assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
        assert_rc(publish_str(w, "a", NULL), PSMSGR_OK);
        psmsgr_state_writer_close(w);

        test_thread t;
        assert_int_equal(thread_start(&t, close_after_100ms, delete_pending(paths[i])), 0);
        start = psmsgr_now_ns();
        int rc = open_writer(CHAN, 8, 2, 0, &w);
        ms = elapsed_ms(start);
        thread_join(&t);
        assert_rc(rc, PSMSGR_OK);
        assert_true(ms < 1000);
        assert_rc(publish_str(w, "a", NULL), PSMSGR_OK);
        psmsgr_state_writer_close(w);
    }
}

/* §9.2: liveness reads the locked byte, past the end of an empty file, and
 * the lock goes soon after TerminateProcess. */
static void writer_alive_on_empty_lock_file(void **state)
{
    psmsgr_state_reader *r = open_reader(CHAN);
    assert_int_equal(create_file(lock_path(CHAN)), 0);
    assert_int_equal(psmsgr_state_writer_alive(r), 0);

    child c = child_start(child_open_writer);
    assert_rc(child_result(&c), PSMSGR_OK);
    assert_int_equal(file_size(lock_path(CHAN)), 0);
    assert_int_equal(psmsgr_state_writer_alive(r), 1);

    assert_true(TerminateProcess(c.process, 1));
    assert_int_equal(WaitForSingleObject(c.process, INFINITE), WAIT_OBJECT_0);
    uint64_t start = psmsgr_now_ns();
    int alive;
    while ((alive = psmsgr_state_writer_alive(r)) == 1 && elapsed_ms(start) < 1000)
        Sleep(1);
    assert_int_equal(alive, 0);
    assert_int_equal(child_kill(&c), 0);
    psmsgr_state_reader_close(r);
}

/* A junction at `link` to the directory `target`. */
static int make_junction(const char *target, const char *link)
{
    wchar_t sub[700], print[700];
    swprintf(print, 700, L"%ls", wpath(target));
    for (wchar_t *c = print; *c != L'\0'; ++c)
        if (*c == L'/')
            *c = L'\\'; /* \??\ paths are not normalized */
    swprintf(sub, 700, L"\\??\\%ls", print);
    size_t sub_n = wcslen(sub) * sizeof(wchar_t), print_n = wcslen(print) * sizeof(wchar_t);
    struct {
        DWORD tag;
        WORD data_len, reserved;
        WORD sub_off, sub_len, print_off, print_len;
        wchar_t path[1400];
    } rp = { .tag = IO_REPARSE_TAG_MOUNT_POINT,
             .sub_len = (WORD)sub_n,
             .print_off = (WORD)(sub_n + sizeof(wchar_t)),
             .print_len = (WORD)print_n };
    memcpy(rp.path, sub, sub_n + sizeof(wchar_t));
    memcpy((char *)rp.path + rp.print_off, print, print_n + sizeof(wchar_t));
    rp.data_len = (WORD)(4 * sizeof(WORD) + sub_n + print_n + 2 * sizeof(wchar_t));

    if (make_dir(link) != 0)
        return -1;
    HANDLE h = open_raw(link, GENERIC_WRITE);
    DWORD unused;
    BOOL ok = h != INVALID_HANDLE_VALUE && DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, &rp,
                                                           8 + rp.data_len, NULL, 0, &unused, NULL);
    if (h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
    return ok ? 0 : -1;
}

/* §9.1: a junction cannot be opened as a file, and is ELOOP like a link. */
static void junctions_are_rejected(void **state)
{
    char target[600];
    snprintf(target, sizeof target, "%s/target", test_dir);
    assert_int_equal(make_dir(target), 0);

    assert_int_equal(make_junction(target, data_path(CHAN)), 0);
    psmsgr_state_writer *w = NULL;
    errno = 0;
    assert_rc(open_writer(CHAN, 8, 2, PSMSGR_STATE_RECREATE, &w), PSMSGR_E_SYS);
    assert_int_equal(errno, ELOOP);
    psmsgr_state_reader *r = open_reader(CHAN);
    psmsgr_state_info info;
    errno = 0;
    assert_rc(psmsgr_state_peek(r, &info), PSMSGR_E_SYS);
    assert_int_equal(errno, ELOOP);
    psmsgr_state_reader_close(r);
    assert_int_equal(remove_dir(data_path(CHAN)), 0);

    assert_int_equal(remove_file(lock_path(CHAN)), 0);
    assert_int_equal(make_junction(target, lock_path(CHAN)), 0);
    errno = 0;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_E_SYS);
    assert_int_equal(errno, ELOOP);
    errno = 0;
    assert_rc(psmsgr_state_unlink(CHAN, test_dir), PSMSGR_E_SYS);
    assert_int_equal(errno, ELOOP);
    assert_false(path_exists(data_path(CHAN)));
    assert_true(path_exists(target));
}

/* §9.3: the data file is uncompressed whatever the directory would have a
 * new file inherit. */
static void data_file_uncompressed_in_compressed_dir(void **state)
{
    char dir[600], probe[700], data[700];
    snprintf(dir, sizeof dir, "%s/packed", test_dir);
    snprintf(probe, sizeof probe, "%s/probe", dir);
    snprintf(data, sizeof data, "%s/psmsgr.%s.state", dir, CHAN);
    assert_int_equal(make_dir(dir), 0);
    HANDLE h = open_raw(dir, GENERIC_READ | GENERIC_WRITE);
    assert_true(h != INVALID_HANDLE_VALUE);
    USHORT format = COMPRESSION_FORMAT_DEFAULT;
    DWORD unused;
    BOOL ok =
        DeviceIoControl(h, FSCTL_SET_COMPRESSION, &format, sizeof format, NULL, 0, &unused, NULL);
    DWORD e = GetLastError();
    CloseHandle(h);
    if (!ok && (e == ERROR_INVALID_FUNCTION || e == ERROR_NOT_SUPPORTED)) {
        print_message("this volume has no compression\n");
        skip();
    }
    assert_true(ok);
    assert_int_equal(create_file(probe), 0);
    DWORD a = GetFileAttributesW(wpath(probe));
    assert_true(a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_COMPRESSED));

    psmsgr_state_options o = make_opts(4096, 2, 0);
    o.dir = dir;
    psmsgr_state_writer *w = NULL;
    assert_rc(psmsgr_state_writer_open(CHAN, &o, &w), PSMSGR_OK);
    a = GetFileAttributesW(wpath(data));
    assert_true(a != INVALID_FILE_ATTRIBUTES);
    assert_false(a & FILE_ATTRIBUTE_COMPRESSED);
    psmsgr_state_writer_close(w);
}

/* §9.1: PSMSGR_DIR is read as UTF-16, so a directory outside the ANSI code
 * page names the same files as when given as UTF-8. */
static void env_dir_outside_the_code_page(void **state)
{
    char dir[600], data[700];
    snprintf(dir, sizeof dir, "%s/%s", test_dir, NON_ASCII_NAME);
    snprintf(data, sizeof data, "%s/psmsgr.%s.state", dir, CHAN);
    assert_int_equal(make_dir(dir), 0);
    set_env("PSMSGR_DIR", dir);

    psmsgr_state_options from_env = make_opts(8, 2, 0), given = from_env;
    from_env.dir = NULL;
    given.dir = dir;
    psmsgr_state_writer *w = NULL;
    psmsgr_state_reader *r_env = NULL, *r_given = NULL;
    assert_rc(psmsgr_state_reader_open(CHAN, NULL, &r_env), PSMSGR_OK);
    assert_rc(psmsgr_state_reader_open(CHAN, dir, &r_given), PSMSGR_OK);
    char buf[16];
    psmsgr_state_info info;

    assert_rc(psmsgr_state_writer_open(CHAN, &from_env, &w), PSMSGR_OK);
    assert_true(path_exists(data));
    assert_rc(publish_str(w, "env", NULL), PSMSGR_OK);
    assert_rc(read_str(r_given, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "env");
    psmsgr_state_writer_close(w);

    assert_rc(psmsgr_state_writer_open(CHAN, &given, &w), PSMSGR_OK);
    assert_rc(publish_str(w, "utf8", NULL), PSMSGR_OK);
    assert_rc(read_str(r_env, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "utf8");
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r_given);
    psmsgr_state_reader_close(r_env);
    unset_env("PSMSGR_DIR");
}
#endif

int main(int argc, char **argv)
{
    static const child_entry children[] = {
        CHILD_ENTRY(child_open_writer),
        CHILD_ENTRY(child_crash_mid_publish),
#ifdef _WIN32
        CHILD_ENTRY(child_map_reader),
#endif
    };
    child_dispatch(argc, argv, children, sizeof children / sizeof *children);

    const struct CMUnitTest tests[] = {
        /* Processes first: fork()ing is simplest while single-threaded. */
        TEST(second_writer_other_process),
        TEST(crash_mid_publish),
        TEST(enospc_on_full_tmpfs),
        TEST(recreate_with_two_fds),
#ifdef _WIN32
        TEST(replace_and_unlink_while_mapped_elsewhere),
        TEST(delete_pending_names),
        TEST(writer_alive_on_empty_lock_file),
        TEST(junctions_are_rejected),
        TEST(data_file_uncompressed_in_compressed_dir),
        TEST(env_dir_outside_the_code_page),
#endif

        TEST(names_are_validated),
        TEST(options_defaults_and_limits),
        TEST(options_init_sized),
        TEST(dir_comes_from_env_once),
        TEST(create_then_reuse),
        TEST(mismatch_and_recreate),
        TEST(second_writer_same_process),
        TEST(describe_sized),
        TEST(lazy_reader_attaches_later),
        TEST(read_results_and_sizes),
        TEST(heartbeat_channel),
        TEST(begin_commit_abort),
        TEST(stale_latest_is_not_read),
        TEST(peek_timestamps),
        TEST(minor_version_recreates),
        TEST(invalid_file_needs_recreate),
        TEST(retired_file_is_replaced),
        TEST(attached_flag_once_per_attach),
        TEST(symlinks_are_rejected),
        TEST(missing_dir),
        TEST(fuzz_header),
        TEST(orphaned_file),
        TEST(unlink_keeps_unretirable),
        TEST(wait_wakes_on_publish),
        TEST(wait_timeouts),
        TEST(wait_follows_retire),
        TEST(wait_follows_unlink),
        TEST(wait_returns_once_for_two_publishes),
        TEST(wait_follows_recreate_into_no_notify),
        TEST(wait_not_supported_without_notify),
        TEST(wait_interrupted_by_signal),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
