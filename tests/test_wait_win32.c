/* SPDX-License-Identifier: Apache-2.0 */
/* Notify and wait on Windows (state-channel.md §9.5, §9.7): the named events
 * that replace the futex. Links the static library for the test hooks
 * (src/internal.h). */
#include "internal.h"
#include "os.h"
#include "state_util.h"

#include <aclapi.h>
#include <inttypes.h>

/* ---- the event's name -------------------------------------------------------- */

/* §9.5 pins the format; the writer and the reader build the same name. */
static void event_name_is_pinned(void **state)
{
    psmi_identity id = { .volume = UINT64_C(0x0123456789abcdef) };
    for (int i = 0; i < 16; ++i)
        id.file[i] = (uint8_t)(0x11 * i);
    const wchar_t *want = L"psmsgr.0123456789abcdef.00112233445566778899aabbccddeeff.deadbeef";
    assert_int_equal(wcslen(want), PSMI_EVENT_NAME_LEN);

    wchar_t reader[PSMI_EVENT_NAME_LEN];
    psmi_event_name(reader, &id, UINT32_C(0xdeadbeef));
    assert_memory_equal(reader, want, sizeof reader);

    psmi_waker wk;
    assert_rc(psmi_waker_init(&wk, &id), PSMSGR_OK);
    uint32_t notify = UINT32_C(0xdeadbeef);
    psmi_notify(&wk, &notify); /* wakes the waiters of 0xdeadbeef: none */
    assert_uint_equal(notify, UINT32_C(0xdeadbef0));
    assert_memory_equal(wk.name, want, sizeof wk.name);
    psmi_waker_fini(&wk);
}

/* The event of the channel's data file for notify value n, named from the
 * file's identity as §9.5 says, independently of the library. */
static const wchar_t *event_of(const char *name, uint32_t n)
{
    static wchar_t buf[7 + PSMI_EVENT_NAME_LEN + 1];
    HANDLE f = open_raw(data_path(name), 0);
    FILE_ID_INFO info;
    BOOL ok = f != INVALID_HANDLE_VALUE &&
              GetFileInformationByHandleEx(f, FileIdInfo, &info, sizeof info);
    if (f != INVALID_HANDLE_VALUE)
        CloseHandle(f);
    if (!ok)
        return NULL;
    int at =
        swprintf(buf, 32, L"Global\\psmsgr.%016llx.", (unsigned long long)info.VolumeSerialNumber);
    for (int i = 0; i < 16; ++i)
        at += swprintf(buf + at, 3, L"%02x", info.FileId.Identifier[i]);
    swprintf(buf + at, 10, L".%08x", n);
    return buf;
}

static uint32_t notify_of(const char *name)
{
    psmi_header h;
    return raw_header(name, &h) == 0 ? h.notify : 0;
}

/* ---- hooks ------------------------------------------------------------------- */

/* Counts of the wait points, from every thread. */
static unsigned creates, opened, sleeps, timeouts;

static void count_point(int point, uint32_t n)
{
    (void)n;
    switch (point) {
    case PSMI_TEST_BEFORE_CREATE: __atomic_fetch_add(&creates, 1, __ATOMIC_RELAXED); break;
    case PSMI_TEST_BEFORE_RECHECK: /* right after CreateEventExW */
        if (GetLastError() == ERROR_ALREADY_EXISTS)
            __atomic_fetch_add(&opened, 1, __ATOMIC_RELAXED);
        break;
    case PSMI_TEST_BEFORE_SLEEP: __atomic_fetch_add(&sleeps, 1, __ATOMIC_RELAXED); break;
    case PSMI_TEST_TIMED_OUT:    __atomic_fetch_add(&timeouts, 1, __ATOMIC_RELAXED); break;
    }
}

static void count_points(void)
{
    creates = opened = sleeps = timeouts = 0;
    psmi_test_wait_point = count_point;
}

static int teardown(void **state)
{
    psmi_test_wait_point = NULL;
    psmi_test_notified = NULL;
    return remove_test_dir(state);
}

#undef TEST
#define TEST(test_fn) cmocka_unit_test_setup_teardown(test_fn, make_test_dir, teardown)

typedef struct waiter {
    test_thread thread;
    psmsgr_state_reader *r;
    uint32_t last;
    int rc;
} waiter;

static void waiter_main(void *arg)
{
    waiter *wt = arg;
    wt->rc = psmsgr_state_wait(wt->r, wt->last, 10000);
}

/* ---- no lost wake-ups: the exact proof ---------------------------------------- */

static psmsgr_state_writer *hook_writer;
static int hook_point, hook_rc;

/* At one point of the wait, a publish (one shot). */
static void publish_at_point(int point, uint32_t n)
{
    count_point(point, n);
    if (point == hook_point && hook_writer != NULL) {
        psmsgr_state_writer *w = hook_writer;
        hook_writer = NULL;
        hook_rc = publish_str(w, "b", NULL);
    }
}

/* §9.5: a publish before the event's create, between the create and the
 * re-check, or after the re-check wakes the waiter at once, without a sleep
 * that times out. */
static void publish_at_each_point_wakes(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    psmsgr_state_reader *r = open_reader(CHAN);
    uint32_t gen;
    assert_rc(publish_str(w, "a", &gen), PSMSGR_OK);
    assert_rc(psmsgr_state_wait(r, 0, 0), PSMSGR_OK); /* attach */

    const int points[] = { PSMI_TEST_BEFORE_CREATE, PSMI_TEST_BEFORE_RECHECK,
                           PSMI_TEST_BEFORE_SLEEP };
    for (int i = 0; i < 3; ++i) {
        count_points();
        hook_point = points[i];
        hook_writer = w;
        psmi_test_wait_point = publish_at_point;
        uint64_t start = psmsgr_now_ns();
        int rc = psmsgr_state_wait(r, gen, 5000);
        uint64_t ms = elapsed_ms(start);
        psmi_test_wait_point = NULL;
        print_message("point %d: %d creates, %d sleeps, %" PRIu64 " ms\n", points[i], creates,
                      sleeps, ms);
        assert_null(hook_writer); /* the publish happened */
        assert_rc(hook_rc, PSMSGR_OK);
        assert_rc(rc, PSMSGR_OK);
        assert_int_equal(timeouts, 0);
        assert_true(ms < 500);
        assert_int_equal(sleeps, points[i] == PSMI_TEST_BEFORE_SLEEP ? 1 : 0);
        gen = gen_after(gen, 1);
        psmsgr_state_info info;
        assert_rc(psmsgr_state_peek(r, &info), PSMSGR_OK);
        assert_uint_equal(info.generation, gen);
    }
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

/* ---- the event's security descriptor ------------------------------------------ */

/* The DACL of the event for CHAN's value n: exactly one ACE, which allows
 * Everyone SYNCHRONIZE | EVENT_MODIFY_STATE. The test is the event's owner,
 * which may always read its descriptor. */
static bool event_dacl_is_everyone(uint32_t n)
{
    const wchar_t *name = event_of(CHAN, n);
    HANDLE h = name == NULL ? NULL : OpenEventW(READ_CONTROL, FALSE, name);
    if (h == NULL)
        return false;
    PACL dacl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    DWORD e = GetSecurityInfo(h, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &dacl,
                              NULL, &sd);
    CloseHandle(h);
    if (e != ERROR_SUCCESS)
        return false;
    BYTE everyone[SECURITY_MAX_SID_SIZE];
    DWORD size = sizeof everyone;
    ACCESS_ALLOWED_ACE *ace = NULL;
    bool ok = dacl != NULL && dacl->AceCount == 1 && GetAce(dacl, 0, (void **)&ace) &&
              ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE &&
              ace->Mask == (SYNCHRONIZE | EVENT_MODIFY_STATE) &&
              CreateWellKnownSid(WinWorldSid, NULL, everyone, &size) &&
              EqualSid(&ace->SidStart, everyone);
    LocalFree(sd);
    return ok;
}

/* Static: a waiter can outlive a test that failed while it waited. */
static waiter waiter_a, waiter_b;

/* §9.5: a second waiter on the same value opens the event the first one
 * created, which its descriptor (Everyone: SYNCHRONIZE | EVENT_MODIFY_STATE)
 * allows only for the access a waiter asks. */
static void second_waiter_opens_the_event(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    psmsgr_state_reader *ra = open_reader(CHAN), *rb = open_reader(CHAN);
    uint32_t gen;
    assert_rc(publish_str(w, "a", &gen), PSMSGR_OK);
    uint32_t n = notify_of(CHAN);

    count_points();
    waiter_a = (waiter){ .r = ra, .last = gen };
    waiter_b = (waiter){ .r = rb, .last = gen };
    assert_int_equal(thread_start(&waiter_a.thread, waiter_main, &waiter_a), 0);
    for (int i = 0; i < 1000 && __atomic_load_n(&sleeps, __ATOMIC_ACQUIRE) < 1; ++i)
        sleep_ms(1);
    int rc_b = thread_start(&waiter_b.thread, waiter_main, &waiter_b);
    for (int i = 0; rc_b == 0 && i < 1000 && __atomic_load_n(&sleeps, __ATOMIC_ACQUIRE) < 2; ++i)
        sleep_ms(1);
    unsigned both = __atomic_load_n(&sleeps, __ATOMIC_ACQUIRE);
    bool dacl = event_dacl_is_everyone(n);
    int rc_pub = publish_str(w, "b", NULL);
    thread_join(&waiter_a.thread);
    if (rc_b == 0)
        thread_join(&waiter_b.thread);
    psmi_test_wait_point = NULL;

    assert_int_equal(rc_b, 0);
    assert_int_equal(both, 2);
    assert_int_equal(opened, 1);
    assert_true(dacl);
    assert_rc(rc_pub, PSMSGR_OK);
    assert_rc(waiter_a.rc, PSMSGR_OK);
    assert_rc(waiter_b.rc, PSMSGR_OK);
    assert_int_equal(timeouts, 0);
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(ra);
    psmsgr_state_reader_close(rb);
}

/* ---- a third party (§9.7) -------------------------------------------------- */

/* An event held set by someone else wakes the waiter spuriously, about 100
 * times a second at most, and the wait still times out on time. */
static void third_party_set_is_bounded(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    psmsgr_state_reader *r = open_reader(CHAN);
    uint32_t gen;
    assert_rc(publish_str(w, "a", &gen), PSMSGR_OK);
    const wchar_t *name = event_of(CHAN, notify_of(CHAN));
    assert_non_null(name);
    HANDLE set = CreateEventW(NULL, TRUE, TRUE, name);
    assert_non_null(set);

    count_points();
    uint64_t start = psmsgr_now_ns();
    int rc = psmsgr_state_wait(r, gen, 1000);
    uint64_t ms = elapsed_ms(start);
    psmi_test_wait_point = NULL;
    CloseHandle(set);
    print_message("%u wake-ups in %" PRIu64 " ms\n", creates, ms);
    assert_rc(rc, PSMSGR_E_TIMEOUT);
    assert_true(ms >= 1000 && ms < 1500);
    assert_true(creates >= 10); /* woken: the name is the library's */
    assert_true(creates <= 150);
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

/* The data file replaced without RETIRED (deleted, then a new writer) while
 * someone else holds the old file's event set: the sleeps never time out,
 * but the identity check still runs once a second, and the wait returns with
 * the new file's publish. */
static void replace_under_a_set_event(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    psmsgr_state_reader *r = open_reader(CHAN);
    uint32_t gen;
    assert_rc(publish_str(w, "a", &gen), PSMSGR_OK);
    assert_rc(psmsgr_state_wait(r, 0, 0), PSMSGR_OK); /* attach */
    const wchar_t *name = event_of(CHAN, notify_of(CHAN));
    assert_non_null(name);
    HANDLE set = CreateEventW(NULL, TRUE, TRUE, name);
    assert_non_null(set);

    count_points();
    waiter_a = (waiter){ .r = r, .last = gen };
    uint64_t start = psmsgr_now_ns();
    assert_int_equal(thread_start(&waiter_a.thread, waiter_main, &waiter_a), 0);
    sleep_ms(50);
    psmsgr_state_writer_close(w);
    int rc_rm = remove_file(data_path(CHAN));
    int rc_open = open_writer(CHAN, 8, 2, 0, &w);
    uint32_t new_gen = 0;
    int rc_pub = rc_open == PSMSGR_OK ? publish_str(w, "new", &new_gen) : rc_open;
    thread_join(&waiter_a.thread);
    uint64_t ms = elapsed_ms(start);
    psmi_test_wait_point = NULL;
    CloseHandle(set);

    print_message("returned after %" PRIu64 " ms, %u wake-ups\n", ms, creates);
    assert_int_equal(rc_rm, 0);
    assert_rc(rc_open, PSMSGR_OK);
    assert_rc(rc_pub, PSMSGR_OK);
    assert_rc(waiter_a.rc, PSMSGR_OK);
    assert_int_equal(timeouts, 0);
    assert_true(creates >= 10); /* the old event kept waking it */
    assert_true(ms < 1500);     /* the first check, 1 s after the attach */
    char buf[8];
    psmsgr_state_info info;
    assert_rc(read_str(r, buf, sizeof buf, &info), PSMSGR_OK);
    assert_string_equal(buf, "new");
    assert_uint_equal(info.generation, new_gen);
    psmsgr_state_writer_close(w);
    psmsgr_state_reader_close(r);
}

/* ---- no lost wake-ups: the stress run ---------------------------------------- */

#define WAITERS     8
#define STRESS_MS   2000
#define STOP        UINT32_MAX
#define MAX_RECORDS 256
#define LATE_NS     UINT64_C(200000000)

/* A sleep of a waiter that timed out: the value it slept on, and when. */
typedef struct {
    uint32_t n;
    uint64_t t;
} slice_timeout;

typedef struct {
    uint32_t wakes, sleeps, timeouts;
} waiter_counts;

static slice_timeout records[MAX_RECORDS];

static void record_point(int point, uint32_t n)
{
    count_point(point, n);
    if (point == PSMI_TEST_TIMED_OUT && timeouts <= MAX_RECORDS)
        records[timeouts - 1] = (slice_timeout){ n, psmsgr_now_ns() };
}

/* A waiter process: attached read-only through the library, waits for every
 * value until STOP, then reports its counts and its timed-out sleeps. */
static int waiter_child(void)
{
    psmsgr_state_reader *r = open_reader(CHAN);
    psmsgr_state_info info;
    if (r == NULL || psmsgr_state_peek(r, &info) != PSMSGR_OK)
        return 2;
    count_points();
    psmi_test_wait_point = record_point;
    char ready = 1;
    if (!child_send(&ready, 1))
        return 3;
    uint32_t last = info.generation, wakes = 0;
    for (;;) {
        int rc = psmsgr_state_wait(r, last, 10000);
        if (rc != PSMSGR_OK)
            return 4;
        uint32_t v;
        rc = psmsgr_state_read(r, &v, sizeof v, &info);
        if (rc == PSMSGR_E_BUSY)
            continue;
        if (rc != PSMSGR_OK)
            return 5;
        last = info.generation;
        ++wakes;
        if (v == STOP)
            break;
    }
    psmi_test_wait_point = NULL;
    waiter_counts c = { wakes, sleeps, timeouts };
    uint32_t kept = timeouts < MAX_RECORDS ? timeouts : MAX_RECORDS;
    return child_send(&c, sizeof c) && child_send(records, kept * sizeof *records) ? 0 : 3;
}

/* When the writer moved notify past each value: stamps[m - stamp_base]. */
static uint64_t stamps[1u << 20];
static uint32_t stamp_base;

static void stamp(uint32_t m)
{
    uint32_t i = m - stamp_base;
    if (i < sizeof stamps / sizeof *stamps)
        stamps[i] = psmsgr_now_ns();
}

/* §9.5: one writer and 8 waiter processes. A lost wake-up is a sleep that
 * times out at least 200 ms after notify moved past its value. */
static void no_lost_wake_ups(void **state)
{
    psmsgr_state_writer *w = NULL;
    assert_rc(open_writer(CHAN, 8, 2, 0, &w), PSMSGR_OK);
    uint32_t v = 0;
    assert_rc(psmsgr_state_publish(w, &v, sizeof v, NULL), PSMSGR_OK);

    child c[WAITERS];
    for (int i = 0; i < WAITERS; ++i) {
        c[i] = child_start(waiter_child);
        char ready;
        assert_true(child_recv(&c[i], &ready, 1));
    }

    memset(stamps, 0, sizeof stamps);
    stamp_base = notify_of(CHAN);
    psmi_test_notified = stamp;
    uint64_t end = psmsgr_now_ns() + (uint64_t)STRESS_MS * 1000000u;
    int rc = PSMSGR_OK;
    while (rc == PSMSGR_OK && psmsgr_now_ns() < end) {
        ++v;
        rc = psmsgr_state_publish(w, &v, sizeof v, NULL);
        /* Uneven gaps of up to 300 us, so that waiters both sleep and race
         * the publish. (Sleep(1) would take a whole timer tick.) */
        uint64_t until = psmsgr_now_ns() + (uint64_t)(v * 7919u % 300u) * 1000u;
        while (psmsgr_now_ns() < until)
            YieldProcessor();
    }
    psmi_test_notified = NULL; /* the stop is not stamped */
    uint32_t published = v;
    v = STOP;
    int rc_stop = psmsgr_state_publish(w, &v, sizeof v, NULL);

    unsigned failed = 0, lost = 0, slept = 0, woke = 0, timed_out = 0;
    for (int i = 0; i < WAITERS; ++i) {
        waiter_counts counts;
        bool ok = child_recv(&c[i], &counts, sizeof counts);
        uint32_t kept = ok && counts.timeouts < MAX_RECORDS ? counts.timeouts : MAX_RECORDS;
        ok = ok && counts.timeouts <= MAX_RECORDS &&
             child_recv(&c[i], records, kept * sizeof *records);
        int result = child_result(&c[i]);
        if (!ok || result != 0) {
            print_message("waiter %d: exit code %d\n", i, result);
            ++failed;
            continue;
        }
        slept += counts.sleeps;
        woke += counts.wakes;
        timed_out += counts.timeouts;
        for (uint32_t k = 0; k < kept; ++k) {
            uint32_t at = records[k].n - stamp_base;
            if (at < published && stamps[at] != 0 && records[k].t >= stamps[at] + LATE_NS)
                ++lost;
        }
    }
    /* Every published value stamped, and the stop not. */
    unsigned unstamped = published >= sizeof stamps / sizeof *stamps ? 1 : 0;
    for (uint32_t k = 0; unstamped == 0 && k < published; ++k)
        unstamped += stamps[k] == 0;
    bool stop_stamped = published < sizeof stamps / sizeof *stamps && stamps[published] != 0;
    psmsgr_state_writer_close(w);
    for (int i = 0; i < WAITERS; ++i)
        (void)child_kill(&c[i]);
    print_message("%u publishes; waiters: %u wake-ups, %u sleeps, %u timed out, %u lost\n",
                  published, woke, slept, timed_out, lost);
    assert_rc(rc, PSMSGR_OK);
    assert_rc(rc_stop, PSMSGR_OK);
    assert_int_equal(failed, 0);
    assert_int_equal(unstamped, 0);
    assert_false(stop_stamped);
    assert_int_equal(lost, 0);
    assert_true(slept >= 1000); /* the waiters did sleep */
}

int main(int argc, char **argv)
{
    static const child_entry children[] = {
        CHILD_ENTRY(waiter_child),
    };
    child_dispatch(argc, argv, children, sizeof children / sizeof *children);

    const struct CMUnitTest tests[] = {
        TEST(no_lost_wake_ups),
        TEST(event_name_is_pinned),
        TEST(publish_at_each_point_wakes),
        TEST(second_waiter_opens_the_event),
        TEST(third_party_set_is_bounded),
        TEST(replace_under_a_set_event),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
