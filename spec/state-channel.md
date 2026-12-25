# State channel — format and protocol

Status: **final**. Format version **1.0**.

A *state channel* publishes the latest value of an opaque payload from one
writer to any number of readers on the same host. Readers always get the most
recent complete value, or nothing. They never get a torn value, and they are
never guaranteed to see every value.

Sections 1–8 describe Linux. Section 9 is the Windows profile: it lists what
differs there, and everything it doesn't mention applies unchanged. The file
format is the same on both.

## 1. Model

- **One writer per channel**, enforced system-wide (section 4). A process MAY
  hold writers for different channels.
- **Any number of readers.** Readers map the channel read-only and cannot
  corrupt it.
- The writer rotates through `slot_count` ≥ 2 slots, and each slot is
  protected by its own seqlock. A publish always writes into a slot that is
  not the current `latest`. A reader therefore has to retry only if the
  writer publishes `slot_count - 1` more times while that reader is copying
  one payload.
- Each publish carries a **generation** (u32 change token) and a
  **timestamp** (`CLOCK_MONOTONIC`, ns). Readers can get both without
  copying the payload (`peek`), which is the intended way to decide whether
  and how often to poll.

## 2. Files

Both files live in a directory `dir`:

- An explicit API argument, if given; otherwise
- the environment variable `PSMSGR_DIR`, if set and non-empty; otherwise
- `/dev/shm`.

- `dir` MUST be on tmpfs for the performance properties to hold. The library
  does not check this.
- The library never creates `dir`. A missing `dir` is `PSMSGR_E_SYS`
  (`ENOENT`) for a writer; a reader simply stays unattached. Creating the
  directory is a deployment job: systemd `RuntimeDirectory=` or
  `tmpfiles.d`.
- `PSMSGR_DIR` is read once, when a handle is opened.
- Every `open` uses `O_NOFOLLOW`, and a symlink in place of a channel file is
  an error.
- All writers of a channel MUST run as the same user. `/dev/shm` is
  sticky: only a file's owner can rename over it or unlink it. In addition,
  `fs.protected_regular` makes `O_CREAT` fail on another user's file there.

| File | Purpose |
|---|---|
| `psmsgr.<name>.state` | Channel data, mapped by the writer and readers. |
| `psmsgr.<name>.lock` | Writer lock (section 4). Never replaced or truncated, so its identity is stable. |
| `psmsgr.<name>.state.tmp.XXXXXX` | Transient file, only while the writer creates or recreates the data file. |

`<name>` MUST match `[A-Za-z0-9_-][A-Za-z0-9_.-]{0,63}`: 1 to 64
characters, and not starting with `.`.

All multi-byte fields are **little-endian, native alignment**. The library
MUST refuse to build on big-endian targets.

## 3. Data file layout

```
+----------------------+  offset 0
| channel header       |  header_size bytes (128 in v1.0)
+----------------------+  header_size
| slot 0               |  slot_stride bytes
+----------------------+
| ...                  |
+----------------------+
| slot slot_count-1    |
+----------------------+  file_size = header_size + slot_count * slot_stride
```

### 3.1 Channel header (128 bytes)

| Off | Type | Field | Access | Description |
|---:|---|---|---|---|
| 0 | u32 | `magic` | const | `0x534D5350` (bytes `"PSMS"`) |
| 4 | u16 | `version_major` | const | `1` |
| 6 | u16 | `version_minor` | const | `0` |
| 8 | u32 | `header_size` | const | `128` |
| 12 | u32 | `slot_header_size` | const | `32` |
| 16 | u32 | `slot_count` | const | 2 … 16 |
| 20 | u32 | `slot_stride` | const | `align_up(slot_header_size + capacity, 64)` |
| 24 | u32 | `capacity` | const | Max payload bytes, 0 … 16 MiB. 0 means a heartbeat channel (generation and timestamp only). |
| 28 | u32 | `payload_type` | const | Application-defined tag; 0 means unspecified. |
| 32 | u32 | `config_flags` | const | bit 0 `NO_NOTIFY`: the writer never wakes waiters. Other bits: 0. |
| 36 | u32 | `state` | atomic | bit 0 `RETIRED`: this file was replaced or unlinked, so readers must reattach. Other bits: 0. |
| 40 | u32 | `latest` | atomic | The most recently published slot, or `0xFFFFFFFF` if nothing has been published. Bits 0–3: slot index. Bits 4–30: that slot's `seq / 2` at the publish, modulo 2²⁷. Bit 31: 0. |
| 44 | u32 | `notify` | atomic | Wake counter, incremented after every publish and on retire. The futex word on Linux; on Windows its value names an event (9.5). |
| 48 | u32 | `writer_pid` | plain | PID of the last writer to open the channel. Diagnostic only. |
| 52 | u32 | reserved | — | 0 |
| 56 | u64 | `created_realtime_ns` | const | `CLOCK_REALTIME` when the file was created. Diagnostic only. |
| 64 | — | reserved | — | 64 bytes, all 0 |

*const* fields are written before the file becomes visible (section 5.2) and
never change afterwards, so readers validate them once when they attach.

Rules within format major version 1:

- `header_size` is 128 and `slot_header_size` is 32. Both are fixed.
- A new minor version may only give meaning to reserved bytes or reserved
  flag bits, and every such addition MUST be safe for older readers to
  ignore.

### 3.2 Slot (at `header_size + i * slot_stride`)

| Off | Type | Field | Description |
|---:|---|---|---|
| 0 | u32 | `seq` | Seqlock counter: odd = write in progress, even = stable. Atomic. |
| 4 | u32 | `generation` | Generation of the payload in this slot. |
| 8 | u64 | `timestamp_ns` | `CLOCK_MONOTONIC` when the writer committed the payload. |
| 16 | u32 | `length` | Payload length, ≤ `capacity`. |
| 20 | — | reserved | 12 bytes, 0 |
| 32 | u8[] | `data` | Payload bytes. |

The payload is 32-byte aligned within the mapping, and the mapping is
page-aligned. So a writer using the zero-copy API can store `double`s and
other aligned types directly. This matters on ARMv7, where VFP loads and
stores fault on unaligned addresses.

Why these choices:

- All atomics are **32-bit**. ARMv7-A has no single-copy-atomic plain 64-bit
  load, and 32-bit atomics are lock-free everywhere.
- The 64-bit `timestamp_ns` is protected by the slot's seqlock and doesn't
  need to be atomic itself.
- There is no cache-line padding between the hot fields: the primary target
  is single-core. The layout is still correct on SMP, where the padding would
  only have been a performance tweak.

## 4. Writer exclusivity

A writer MUST hold an **open-file-description lock** (`F_OFD_SETLK`,
`F_WRLCK`, whole file) on `psmsgr.<name>.lock` for as long as its handle is
open.

- OFD locks rather than `flock`/POSIX locks: they conflict between two
  handles in the *same* process (POSIX locks don't), and the kernel releases
  them when the last copy of the descriptor closes, at the latest when the
  process dies. So a crashed writer doesn't leave the channel locked, unless
  it had forked.
- **Fork.** A child of `fork` has a copy of the descriptor until it execs
  (`O_CLOEXEC`) or ends. If the parent closes the writer or dies before that,
  the channel still counts as written: `writer_alive` reports 1, and opening
  a writer fails with `PSMSGR_E_WRITER_EXISTS`. So a process MUST NOT fork a
  child that doesn't exec while it has a writer open.
- If the lock is already held, opening a writer fails with
  `PSMSGR_E_WRITER_EXISTS`.
- **Identity check.** After acquiring the lock, the writer MUST verify that
  the path still names the inode it locked (`fstat(fd)` against
  `stat(path)`, comparing `st_dev` and `st_ino`). If they differ, it closes
  the descriptor and starts over. Without this check, `unlink` (section 7)
  could leave two writers: B opens the old lock file, A unlinks it and
  releases, B then locks the orphaned inode while C creates and locks a new
  one.
- **Writer liveness** from a reader: `F_OFD_GETLK` with `F_WRLCK` on a
  read-only descriptor of the lock file. It reports a conflicting lock
  without acquiring one, so checking liveness can never make a starting
  writer fail. This costs a syscall, so it is not on the hot path.
- The lock file is created with the channel `mode` and never deleted by the
  library, except by `unlink` (section 7).

## 5. Writer protocol

### 5.1 Open

1. Validate the name and options.
2. Open or create the lock file and take the OFD write lock (section 4).
   Create it with `O_CREAT|O_EXCL` and `fchmod(mode)`; if it exists, open it
   `O_RDWR` without `O_CREAT`, which also avoids `fs.protected_regular`.
3. Delete any leftover `psmsgr.<name>.state.tmp.XXXXXX` files, matching
   exactly six characters after `.tmp.`, none of them a dot (so
   `psmsgr.<name>.state.tmp.a.lock` is not one). Longer names belong to other
   channels (e.g. `psmsgr.<name>.state.tmp.a.state` is the data file of a
   channel named `<name>.state.tmp.a`). Holding the lock guarantees none of
   ours is in use.
4. Open the data file `O_RDWR|O_CLOEXEC`.
   - **Missing** → *create* (5.2).
   - **Present** → map it and validate it, then take the first case that
     applies:
     - **Invalid** (it fails the reader validation in 6.1, e.g. bad magic,
       an unknown major version, or out-of-range fields, or `latest` is
       neither `0xFFFFFFFF` nor has bit 31 clear and a slot index below
       `slot_count`) → *create* (5.2) if
       `RECREATE` is requested, else fail with `PSMSGR_E_FORMAT`.
     - **Already `RETIRED`** (an `unlink` was interrupted between retiring
       and deleting the file) → *create* (5.2), automatically, like a
       missing file.
     - **Different geometry**: `capacity`, `slot_count`, `payload_type` or
       `config_flags` differ from the request → *create* (5.2) if
       `RECREATE` is requested, else fail with `PSMSGR_E_MISMATCH`. A
       different geometry is an application decision, so it is never
       replaced silently, also not together with a format upgrade.
     - **Different format version** (same major, different minor) →
       *create* (5.2), automatically. Attached readers follow through the
       retire, so upgrading the library needs no flag and no reboot.
     - Otherwise, **compatible** → *reuse* (5.3).
5. Set `writer_pid`.

### 5.2 Create

1. `mkostemp` a `psmsgr.<name>.state.tmp.XXXXXX` file in `dir`, then
   `fchmod(mode)`. Using `fchmod` makes the mode independent of the umask.
2. `posix_fallocate(0, file_size)`. **This is mandatory.** tmpfs files are
   sparse, and a store to an unbacked page on a full tmpfs raises `SIGBUS`
   in *every* process that maps it. `fallocate` turns that into an
   `ENOSPC` error at open time instead.
3. Map it, fill in the header (`latest = 0xFFFFFFFF`, `notify = 0`,
   `state = 0`, all slots zeroed), then `rename(2)` it over
   `psmsgr.<name>.state`. Readers therefore only ever open fully
   initialized files.
4. If an old data file was replaced and it has at least 128 bytes and a
   valid magic: set `RETIRED` in the old header's `state` (release),
   increment its `notify`, `FUTEX_WAKE` all waiters on it, then unmap it.
5. If the old file passed the validation in 6.1, carry its generation over
   (5.3). Otherwise start at a random nonzero generation (6.5).

### 5.3 Reuse

- A slot left with an odd `seq` (a writer crashed mid-publish, or closed with
  a `begin` open) is **left odd**. Its payload may be partly overwritten
  while its `generation` and `length` are still the old ones, so it must
  never become readable again in that state. It is never `latest`, because
  `latest` is only updated after a commit, and it is exactly the slot the
  next publish writes (the slot after `latest`'s index), which then makes it
  even again.
- The writer's next generation is `slots[i].generation + 1` for `latest`'s
  slot index `i`, or a random nonzero generation if `latest == 0xFFFFFFFF`
  (6.5). A slot committed by a writer that crashed before it stored `latest`
  was never readable (6.3), so reusing its generation is harmless.

Readers that are already attached keep working through a writer restart: the
file and its mapping stay the same.

### 5.4 Publish

In C11 atomics, where `W` is the writer's private state:

```c
if (len > capacity) return PSMSGR_E_TOOBIG;
uint32_t i = (W.latest == NONE) ? 0 : (W.latest + 1) % slot_count;
slot *s = &slots[i];

uint32_t q = atomic_load_explicit(&s->seq, relaxed) & ~1u;  // odd if an aborted or
                                                            // crashed publish left it so
atomic_store_explicit(&s->seq, q + 1, relaxed);             // odd: writing
atomic_thread_fence(memory_order_release);

s->generation   = W.gen;
s->length       = len;
memcpy(s->data, data, len);
s->timestamp_ns = clock_gettime_ns(CLOCK_MONOTONIC);      // commit time

atomic_store_explicit(&s->seq, q + 2, release);             // even: stable
atomic_store_explicit(&hdr->latest, LATEST(i, q + 2), release);
// LATEST(i, q) = ((q >> 1) & 0x07FFFFFF) << 4 | i   (§3.1)
W.latest = i;

if (!(config_flags & NO_NOTIFY)) {
    atomic_fetch_add_explicit(&hdr->notify, 1, release);
    futex(&hdr->notify, FUTEX_WAKE, INT_MAX);               // shared futex, not _PRIVATE
}
W.gen = (W.gen == UINT32_MAX) ? 1 : W.gen + 1;             // 0 is never a valid generation
```

- The zero-copy variant (`begin` / `commit` / `abort`) splits this at the
  `memcpy`:
  - `begin` performs everything up to the release fence and returns
    `s->data`.
  - `commit(len)` writes the slot header fields and does the rest.
  - `abort` leaves `seq` odd and does not update `latest`. Making the slot
    even again would be wrong: the caller may have overwritten part of the
    payload, and a reader that loaded `latest` when this slot last held the
    latest value (possible with 2 slots and a preempted reader) would then
    pass the seqlock check and return a torn value under the old
    generation. The next `begin` picks the same slot.
- While a `begin` is open, other readers are unaffected: the slot being
  written is never `latest`.
- `publish` with `len == 0` is valid. On a `capacity == 0` channel it is the
  only valid length, which makes a heartbeat channel.
- The payload copy is a data race in the C11 sense, as in any seqlock. It is
  sound in practice because the fences are full compiler barriers and emit
  `dmb ish` on ARMv7. The implementation MUST keep the copy strictly between
  the fences, e.g. an out-of-line copy routine.
- ThreadSanitizer cannot see this race, so the copy needs no annotation.
  TSan tracks memory by virtual address, and every handle maps the file
  separately: writer and readers reach the same pages through different
  addresses, even inside one process. If handles ever share a mapping
  (e.g. a per-process mapping cache), TSan will see the copies, and they
  must then be annotated. The seqlock itself is verified by the torture
  test, not by TSan.

### 5.5 Close

An open `begin` is aborted first. The writer then releases the lock and
unmaps the file. It does **not** delete the data file: readers keep the last value (and can see from `peek` and
`writer_alive` that it is aging), and the next writer reuses the file.

## 6. Reader protocol

### 6.1 Attach (lazy)

Opening a reader always succeeds when the name is valid, whether or not the
channel exists. This makes process start-up order irrelevant, which matters
for systemd units that start in parallel. An unattached reader tries to
attach on every `read` / `peek` / `describe` and while it waits.

To attach:

1. `open(O_RDONLY|O_CLOEXEC)`, then `fstat`. If the file is missing, return
   `PSMSGR_E_NODATA` and stay unattached.
2. Check `st_size >= 128`, then map the header and validate it. The checks
   are:
   - `magic`
   - `version_major == 1` (any minor)
   - `header_size == 128` and `slot_header_size == 32`
   - `2 <= slot_count <= 16`
   - `capacity <= 16 MiB`
   - `slot_stride == align_up(32 + capacity, 64)`
   - `file_size`, computed in 64-bit arithmetic, `<= st_size`

   Anything wrong → `PSMSGR_E_FORMAT`, and stay unattached. A reader never
   trusts a header field it hasn't range-checked.
3. `mmap(file_size, PROT_READ, MAP_SHARED | MAP_POPULATE)`. `MAP_POPULATE`
   pre-faults the pages, so the first read isn't slowed by page faults.
   Then remember `st_dev` and `st_ino`, and **close the descriptor**: an
   attached reader holds no file descriptors.
4. Cache the const header fields. The first `read` / `peek` result from a
   newly attached file carries `PSMSGR_INFO_ATTACHED` in `info.flags`.
   `describe` and `wait` do not consume the flag.
   - **The caller MUST NOT use the value of a result with the flag.** It
     checks `describe()` (capacity, `payload_type`), discards the value and
     reads again. It uses a value only from a result without the flag.
   - The reason: `describe` follows a replacement too (6.2). If the file was
     replaced after the read, `describe` gives the type of the new file, not
     of the bytes that were read. The next result then carries the flag
     again, so a result without it is always from the file described last.
   - `PSMSGR_E_NODATA` from `describe` means that the file is gone and there
     is no data yet, not that the type is wrong.
5. If the file is already `RETIRED` (a replacement or `unlink` in progress,
   or an interrupted `unlink`), unmap it and try once more; if that file is
   retired too, stay unattached (`PSMSGR_E_NODATA`).

A missing file is `PSMSGR_E_NODATA`. Other `open` errors (e.g. `EACCES`, or
`ELOOP` for a symlink) are `PSMSGR_E_SYS`.

### 6.2 Retire check

Before every `read` / `peek` / `describe`, and in `wait`: if
`atomic_load(&hdr->state, acquire) & RETIRED`, unmap and attach again. This
costs one load while attached, and needs no syscalls until a retire actually
happens.

**Orphaned files.** `RETIRED` covers replacements made by the library. It
does not cover a data file deleted behind the library's back, e.g. by `rm`
or by systemd `RemoveIPC`, nor one replaced by a writer that was killed
between the rename and the retire (5.2, steps 3 and 4). In those cases the
reader keeps a mapping of a dead file while writers use a new one, and
nothing in shared memory tells the reader. So readers also do an **identity
check**: `stat` the path, compare `st_dev`/`st_ino` with the mapped file, and
reattach if they differ (or go unattached if the path is gone). The check
costs a syscall and runs only:

- in every `writer_alive` call; and
- in `wait`, at least once per second of waiting (6.6).

`read` and `peek` never do it. So a reader that only polls, without `wait`,
MUST call `writer_alive` now and then, in any case when its data ages or it
gets none: otherwise it can stay on the dead file for good.

### 6.3 Read

```c
for (int attempt = 0; attempt < READ_RETRIES; ++attempt) {   // READ_RETRIES = 64
    uint32_t l = atomic_load_explicit(&hdr->latest, acquire);
    if (l == NONE) return PSMSGR_E_NODATA;
    if ((l >> 31) || (l & 0xF) >= slot_count) return PSMSGR_E_FORMAT;
    uint32_t i = l & 0xF;
    slot *s = &slots[i];

    uint32_t q1 = atomic_load_explicit(&s->seq, acquire);
    if (!(q1 & 1) && LATEST(i, q1) == l) {                  // the version `latest` published
        uint32_t gen = s->generation, len = s->length;
        uint64_t ts  = s->timestamp_ns;
        bool fits    = len <= size;
        if (len <= capacity && fits) memcpy(buf, s->data, len);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&s->seq, relaxed) == q1) {
            if (len > capacity) return PSMSGR_E_FORMAT;
            *info = (info){gen, len, ts, attached_flag()};   // PSMSGR_INFO_ATTACHED once per attach
            return fits ? PSMSGR_OK : PSMSGR_E_TOOSMALL;     // info->length valid either way
        }
    }
    if (attempt >= 3) sched_yield();   // single core: let a preempted writer finish
}
return PSMSGR_E_BUSY;
```

Every attempt re-reads `latest`, so after a retry the reader gets the
*newest* value, not the one it started with.

**Why `latest` carries the slot's version.** The writer stores `latest`
after the slot's `seq`, so a slot can be committed without being published
yet. With an index alone, a reader that loaded `latest = i` and was then
preempted could find slot `i` committed again (after `slot_count - 1`
publishes into other slots) and read it before the writer stored
`latest = i`. Its next read would follow the real `latest` to an *older*
value, which an equality check on the generation reports as a change. The
version check rejects that copy; the retry reloads `latest`. A publish into
another slot during the copy does not cause a retry: the copied value was
published, and it is newer than anything this reader returned before. The
27-bit version wraps only after 2²⁷ commits of one slot during a single
read attempt.

### 6.4 Peek

Same as the read loop, but it copies no payload and returns
`{generation, length, timestamp_ns}` of the latest value. It makes no
syscalls while attached. This is the primitive meant for controlling polling:

- **Change detection:** compare `generation` with the last one consumed.
- **Freshness:** the age of the latest value is `now > ts ? now - ts : 0`,
  with `now = now_ns()` and `ts = timestamp_ns`: both are unsigned, and on
  Windows `ts` can be slightly ahead (9.6). `now_ns()` MUST use
  `CLOCK_MONOTONIC` (on Windows, the clock of 9.6), and the C API provides
  `psmsgr_now_ns()` so that bindings use the same clock.
- **Adaptive polling:** a reader that knows the writer's nominal period can
  sleep until `timestamp_ns + period` instead of polling blindly. For a
  stale or dead writer, use `writer_alive` (section 4).

The file's `mtime` is **not** used and is not meaningful: stores through a
shared mapping don't reliably update it, and reading it would take a
`stat()` syscall.

### 6.5 Generation semantics

- The generation is a **change token**. Consumers SHOULD compare it only for
  equality with the last generation they saw, never for ordering (it wraps,
  skipping 0).
- It is monotonic for the lifetime of a data file, and it is carried across
  writer restarts and, when possible, across recreates (5.2).
- A file's first value gets a random nonzero generation (from
  `getrandom(GRND_INSECURE)`, no cryptographic quality needed). Readers keep
  their last generation across a reattach, so a new file that restarted at 1
  would hide its first value from a reader whose last one was 1: `wait` would
  block and a polling loop would skip it. With a random start, that happens
  with probability 2⁻³² per new file.
- A reader handle never returns an older value than one it returned before,
  from `read` or `peek`, as long as it stays attached to the same file.
- 0 is never a valid generation, so callers can use 0 to mean "never seen".

### 6.6 Wait

`wait(last_gen, timeout)` blocks until the latest generation differs from
`last_gen` or the timeout expires. A retire or an orphaned file is handled
inside the loop by reattaching; it is not a return condition:

```c
for (;;) {
    uint32_t n = atomic_load_explicit(&hdr->notify, acquire);  // BEFORE the check
    if (retired) { reattach; continue; }
    if (peek().generation != last_gen) return PSMSGR_OK;       // NODATA counts as "unchanged"
    if (remaining <= 0) return PSMSGR_E_TIMEOUT;
    r = futex(&hdr->notify, FUTEX_WAIT, n, min(remaining, 1 s)); // shared futex
    if (r == -1 && errno == EINTR) return PSMSGR_E_INTR;
    if (r == -1 && errno == ETIMEDOUT) identity_check();         // orphan detection, 6.2
    else if (r == -1 && errno != EAGAIN) return PSMSGR_E_SYS;    // e.g. ENOSYS: never spin
}
```

- Loading `notify` before the generation check prevents lost wake-ups: if a
  publish lands in between, `notify != n`, and `FUTEX_WAIT` returns
  `EAGAIN` immediately.
- There is no waiter count, which keeps reader mappings read-only
  (`FUTEX_WAIT` works on read-only shared mappings). The price is that the
  writer makes one `FUTEX_WAKE` syscall per publish, even when nobody is
  waiting (about 2.8 µs on the BeagleBone Black, 1.6× a small `NO_NOTIFY`
  publish). Channels published at high rates that are only ever polled SHOULD
  be created with `NO_NOTIFY`. On those channels, `wait` returns
  `PSMSGR_E_NOTSUP`.
- An unattached reader waits by retrying the attach every 10 ms until it
  attaches or the timeout expires.
- Besides the check after a sleep that times out, `wait` runs the identity
  check at least once per second, counted across calls and whatever the
  sleeps returned, before it looks at the generation: so a caller that
  waits in short slices, or polls with a timeout of 0 (even for any value),
  still notices an orphaned file. The schedule lives in the reader handle; `writer_alive`'s
  check resets it.
- `timeout`: < 0 means infinite, 0 means check once. Timeouts are measured on
  `CLOCK_MONOTONIC`.

### 6.7 Waitset

A waitset (c-api.md) waits for many readers with one `futex_waitv` call
(Linux 5.16), which sleeps until any of up to 128 futexes is woken. Each
registered reader keeps the per-reader rules of 6.6; the writer side and the
file format are unchanged. Under the set's lock, `wait` loops:

```c
for (;;) {
    k = atomic_load(&set->kick);                 // BEFORE the scan
    for each registered reader r:
        if (unattached && attach retry not due) continue;
        if (orphan check due) identity_check(r); // 6.2, once per second for the set
        step = one pass of the 6.6 loop:         // reattach, notify BEFORE the check, peek
            changed or failed  -> report r, unregister it
            unattached         -> retry the attach in 10 ms
            unchanged          -> sleep on (&hdr->notify, n), shared futex
    if (reported anything || wake pending) return OK;
    if (deadline passed) return TIMEOUT;
    unlock;
    futex_waitv({ armed readers..., (&set->kick, k) private }, until min(deadline, next timer));
    lock;                                        // woken, EAGAIN or ETIMEDOUT: scan again
}
```

- Lost wake-ups are prevented as in 6.6: each reader's `notify` is loaded
  before its generation check. `futex_waitv` returns `EAGAIN` if any of the
  values changed by the time it sleeps.
- `kick` is a private futex in every call. `add` and `remove` bump it while
  `wait` is in the kernel, and `wake` always does. A bump after the load of
  `k` makes `futex_waitv` return at once, so a reader added during a wait
  is armed by the next scan.
- Any wake-up scans every reader; the index `futex_waitv` returns is not
  used. A publish is a few loads per reader to check.
- The kernel may still hold an address in a removed reader's mapping.
  `remove` therefore returns only once `wait` is out of `futex_waitv`, so
  the caller can close the reader and unmap the file at once.
- Timers: an unattached reader retries its attach every 10 ms, and the
  orphan identity check runs at least once per second while any reader is
  attached. With no timer due and no deadline, `wait` sleeps until woken.
- `ENOSYS` or `EPERM` from a probe in `open` (an older kernel, a seccomp
  filter, qemu-user) gives `PSMSGR_E_NOTSUP`. Callers then keep one thread
  per reader in `wait`.

## 7. Unlink

`unlink(name)` requires the writer lock, including the identity check from
section 4, so it fails with `PSMSGR_E_WRITER_EXISTS` while a writer is
active. It then:

1. deletes any leftover `.tmp.XXXXXX` files (5.1 step 3),
2. unlinks the data file, then sets `RETIRED` in its header, increments its
   `notify` and wakes waiters (unlinking first means readers that wake up
   and reattach already find the path gone). If a data file with a valid
   magic cannot be read or mapped for this (`PSMSGR_E_SYS`, e.g. `ENOMEM`),
   `unlink` fails with that error and keeps both names: deleting a file it
   cannot retire would leave attached readers reading the old value. A
   short or foreign file is deleted without retiring,
3. unlinks the lock file while still holding its lock, so that a writer
   that opened it concurrently fails the identity check and starts over.

If the lock file is missing, `unlink` creates it to take the lock, like a
writer, so that it cannot race a starting writer.

Readers go back to unattached and return `PSMSGR_E_NODATA`.

Reboots clear tmpfs, so there is normally no need to unlink.

## 8. Operational notes (non-normative)

- `/dev/shm` defaults to 50% of RAM (about 250 MiB on the BeagleBone Black).
  `file_size` is roughly `slot_count × capacity`, so size channels
  accordingly.
- **systemd `RemoveIPC=`** (default `yes` in `logind.conf` on Debian)
  deletes POSIX shared memory owned by a *regular* user when that user's
  last session ends. Run channel writers as system users (UID < 1000), or
  set `PSMSGR_DIR` to a `RuntimeDirectory=` with
  `RuntimeDirectoryPreserve=yes`.
- Access control is ordinary file permissions. Use `mode` (default `0644`)
  plus a shared group, for example `0640`.
- **`/dev/shm` is world-writable.** Any local user can create
  `psmsgr.<name>.*` first: that blocks the real writer, and it can also feed
  forged data to readers. On a multi-user system, point `PSMSGR_DIR` at a
  dedicated directory that only the application group can write to, e.g.
  `/run/psmsgr` with mode `2770` created via `RuntimeDirectory=`. On a
  single-purpose BeagleBone, `/dev/shm` is fine.
- Another process can still `ftruncate` a channel file it has write access
  to, and readers then get `SIGBUS`. File permissions are the only
  protection; the library does not guard against this.
- **Timestamps on the AM335x.** The Cortex-A8 has no ARM generic timer, and
  the vDSO can't serve `CLOCK_MONOTONIC` from the `dmtimer` clocksource.
  Measured on the BeagleBone Black (kernel 6.18, 1 GHz): `clock_gettime`
  through libc costs the same as the raw syscall, about 1.3 µs (twice
  `getppid`). So every publish and every `psmsgr_now_ns()` makes a syscall:
  a 16 B `NO_NOTIFY` publish costs about 1.7 µs, of which about 1.35 µs is
  the clock. `peek` costs about 0.4 µs, and `read` about 0.46 µs plus the
  copy (about 0.9 GB/s, so 72 µs for 64 KiB).
- **Wake-up latency on the AM335x depends on cpuidle.** The BeagleBoard.org
  image enables the `mpu_gate` idle state (130 µs exit latency). Measured
  with `psmsgr-bench` (16 B at 500 Hz), `wait` takes about 150 µs from
  publish to read (median; p99 about 160 µs), and peeking every 100 µs on a
  `NO_NOTIFY` channel has a p99 of about 525 µs. With `mpu_gate` disabled
  (`echo 1 > /sys/devices/system/cpu/cpu0/cpuidle/state1/disable`, as root,
  at every boot), `wait` drops to about 52 µs (p99 about 115 µs), and the
  polling p99 to about 180 µs. Latency-sensitive systems should disable it,
  at some cost in idle power.
- A reader keeps the last published value after the writer dies. Use
  `timestamp_ns` age and/or `writer_alive` to detect this.

## 9. Windows

Supported: **Windows 11 24H2 (build 26100) and later, and Windows Server
2025, on x64.** Older builds are untested. The measurements quoted here are
from [`bench/results/2026-12-17-win-spike/`](../bench/results/2026-12-17-win-spike/REPORT.md).

### 9.1 Files (section 2)

- There is no default directory. `dir` is the explicit argument, else
  `PSMSGR_DIR`; with neither, opening a writer or a reader, and `unlink`,
  fail with `PSMSGR_E_INVAL`.
- Paths are UTF-16 inside the library. An explicit `dir` is UTF-8, and
  invalid UTF-8 is `PSMSGR_E_INVAL`. `PSMSGR_DIR` is read with
  `GetEnvironmentVariableW`, never through the ANSI code page, so the same
  directory given either way names the same files.
- When a handle is opened, `dir` is made absolute once
  (`GetFullPathNameW`, against the working directory of that moment) and
  turned into a verbatim `\\?\` path (`\\?\UNC\` for a share, `\\?\` in place
  of a device path's `\\.\`). A `dir` that is already verbatim is kept as
  given, unresolved. Every file of the handle is opened by that
  path: a later change of the working directory moves nothing, and an open
  names exactly the file given, as the leftover sweep (5.1 step 3) found
  it, without Win32 stripping trailing dots and spaces. A separator is
  added after `dir` only when it does not end in one.
- `dir` MUST be on a local NTFS volume, and SHOULD NOT be compressed. The
  library does not check either.
- **`dir` MUST hold no channel files from a previous boot** when the first
  writer or reader opens a channel, as tmpfs guarantees on Linux. The
  channel files are ordinary disk files and survive a reboot, and after a
  power loss their pages may have reached the disk in any order, so a file
  can pass every check in 6.1 and still hold a torn value. A clean reboot
  leaves a value with a `timestamp_ns` from the previous boot's clock (9.6),
  which a new writer would reuse (5.3). Emptying the directory is a
  deployment job, like creating it: a step that runs at boot before any
  service that uses the channels, or a directory per boot.
- In steady state, publishing does not write the files to disk (none seen in
  60 s of publishing), but Windows MAY write the pages back at any time,
  e.g. under memory pressure.
- Every open shares read, write and delete access, so no open by the
  library blocks a replace or an unlink. Another program's handle opened
  without `FILE_SHARE_DELETE` (an antivirus or backup scanner, say) makes the
  rename or deletion fail with `ERROR_SHARING_VIOLATION`, reported as
  `PSMSGR_E_SYS` and `EACCES`; the open, recreate or `unlink` that hit it
  can be retried, and 9.9 says how to avoid it. No handle is inheritable.
- Every open uses `FILE_FLAG_OPEN_REPARSE_POINT` and rejects a reparse point
  in place of a channel file (a symbolic link, from its attributes after the
  open) with `PSMSGR_E_SYS` and `ELOOP`. A junction or a directory cannot be
  opened as a file: the open fails with `ERROR_ACCESS_DENIED` and the NT
  status `STATUS_FILE_IS_A_DIRECTORY` (`RtlGetLastNtStatus`), which the
  library reports as `ELOOP` too, not `EACCES`.
- A file whose deletion is pending (9.3) counts as missing: an open that
  fails with `ERROR_ACCESS_DENIED` and the NT status `STATUS_DELETE_PENDING`
  is `ENOENT`, so a reader stays unattached. A writer whose create of the
  name fails that way retries every millisecond for up to 1 s, then fails
  with `PSMSGR_E_SYS` and `EACCES`: the library's own deleting handles close
  at once, but another program's might not.
- `mode` is validated as on Linux (only the bits of `07777`), then ignored.
  The files inherit the access control list of `dir`, so
  access control is that directory's ACL. A process that writes a channel
  needs to create, modify and delete files in `dir`.
- Whether two names that differ only in case are the same channel depends
  on the directory: NTFS directories are case-insensitive unless
  per-directory case sensitivity is enabled. Applications MUST NOT use
  channel names that differ only in case.
- **File identity** replaces `st_dev`/`st_ino` everywhere: the volume serial
  number and the 128-bit file ID (`FILE_ID_INFO`).

### 9.2 Writer exclusivity (section 4)

- The writer lock is `LockFileEx` with `LOCKFILE_EXCLUSIVE_LOCK |
  LOCKFILE_FAIL_IMMEDIATELY` on byte 0, length 1, of the lock file, through
  a handle opened for reading, writing and deletion. Like an OFD lock, it
  conflicts between two handles in the same process, and it is released
  when the handle is closed or the process ends.
- After a process dies, the release is not immediate. After
  `TerminateProcess` it took at most 7 ms. A crash is first handled by
  Windows Error Reporting, which keeps the process alive, and with it the
  lock, for a few seconds (1.8–2.7 s measured). Until then `writer_alive`
  reports 1, and a restarted writer fails with `PSMSGR_E_WRITER_EXISTS`: a
  supervisor that restarts a crashed writer SHOULD retry.
- **Writer liveness:** read one byte at offset 0 of the lock file through a
  read-only handle. `ERROR_LOCK_VIOLATION` means a writer holds the lock;
  success or end of file (the lock file may be empty) means none does. Like
  `F_OFD_GETLK`, this never acquires the lock.
- The lock file is created with `CREATE_NEW`, or opened with
  `OPEN_EXISTING` if it exists.

### 9.3 Create and unlink (sections 5.1, 5.2 and 7)

- The temporary file is created with `CREATE_NEW` under a random suffix of
  six characters of `[A-Za-z0-9]`, retried on a collision. It is made
  uncompressed (`FSCTL_SET_COMPRESSION` with `COMPRESSION_FORMAT_NONE`),
  whatever `dir` would have it inherit, and it is not sparse.
- Setting its end of file then allocates it, so a full volume fails there
  (`ERROR_DISK_FULL`), with `PSMSGR_E_SYS` and `ENOSPC`. This replaces
  `posix_fallocate`. Compression, which a file could still get later from
  outside the library, would give the space back and turn a full volume into
  an in-page error at a store into the mapping: hence the rule in 9.1.
- The rename over `psmsgr.<name>.state` uses POSIX semantics
  (`FileRenameInfoEx` with `FILE_RENAME_FLAG_POSIX_SEMANTICS |
  FILE_RENAME_FLAG_REPLACE_IF_EXISTS`). It succeeds while other processes
  map the old file, and their views keep the old file's contents, so 5.2
  works as on Linux.
- Deleting a file (a leftover temporary file, or the data and lock files in
  `unlink`) uses POSIX semantics (`FileDispositionInfoEx` with
  `FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS`),
  which works while the file is mapped or locked. The name goes when the
  handle that set the disposition closes; until then, opening or creating
  the name fails as delete-pending (9.1), whether or not another process
  maps the file (`scripts/pdel.c` in the spike). So `unlink` closes the data file's deleting
  handle before it retires the file and wakes its waiters (section 7 step
  2), and deletes the lock file last, through the handle that holds its
  lock: closing that handle removes the name and releases the lock
  together. The identity check of section 4 still guards a writer that
  opened the lock file before that.
- A mapped file cannot be truncated (`ERROR_USER_MAPPED_FILE`), so the
  `SIGBUS` risk of section 8 does not exist. A disk error on the volume
  instead raises `EXCEPTION_IN_PAGE_ERROR` in a process that touches the
  mapping, which is one reason for the local-volume rule in 9.1.

### 9.4 Attach (sections 6.1 and 6.2)

- A reader opens the data file for reading, takes its size and identity
  from the handle, maps it read-only (`PAGE_READONLY`, `FILE_MAP_READ`),
  prefetches the view (`PrefetchVirtualMemory`, in place of
  `MAP_POPULATE`), and closes the file and mapping handles: an attached
  reader holds no handles.
- The library reads a channel file only through views, the header check of
  6.1 included: `ReadFile` is not guaranteed to see what views of the same
  file see, and another program's byte-range lock can refuse it.
- `ERROR_FILE_NOT_FOUND`, `ERROR_PATH_NOT_FOUND` and a delete-pending file
  count as a missing file.
- The orphan identity check compares file identities (9.1): in every
  `writer_alive`, and in `wait` after every sleep that times out, as on
  Linux, and also once per second of waiting whatever the sleeps in
  between returned (9.5).

### 9.5 Notify and wait (sections 5.2, 5.4, 6.6 and 7)

A futex does not work across processes on Windows (`WaitOnAddress` only
works within one). The writer instead sets a named event, one per value of
`notify`:

- **Name:** `Global\psmsgr.<V>.<F>.<n>`, lowercase hex: `<V>` is the volume
  serial number formatted as a 64-bit number (16 digits), `<F>` the file
  ID's `Identifier[0]` to `Identifier[15]` in array order, two digits each
  (32 digits), and `<n>` the `notify` value the waiters sleep on, as a 32-bit
  number (8 digits). The tests pin one example. Both sides know the
  identity: the writer created or opened the file, and a reader recorded it
  when it attached. Another file never shares a name: identities differ.
- The events are manual-reset. Only waiters create them, with a security
  descriptor that grants `SYNCHRONIZE | EVENT_MODIFY_STATE` to Everyone, so
  that a writer under another account can set an event a reader created.
  Every handle asks for only the access it needs: a waiter creates or opens
  the event with `CreateEventExW(..., CREATE_EVENT_MANUAL_RESET,
  SYNCHRONIZE)`, the writer opens it for `EVENT_MODIFY_STATE`. (`CreateEventW`
  asks for `EVENT_ALL_ACCESS` when the event exists, which that descriptor
  denies: a second waiter on the same value would get `ERROR_ACCESS_DENIED`.)
  The library never resets or pulses an event.

Publish replaces the notify block of 5.4 (`if (!(config_flags & NO_NOTIFY))
{ ... }`); everything else in 5.4, including the generation step after it,
is unchanged:

```c
if (!(config_flags & NO_NOTIFY)) {
    uint32_t m = atomic_fetch_add_explicit(&hdr->notify, 1, seq_cst); // waiters sleep on m
    wake(file, m);
}

static void wake(identity file, uint32_t m)
{
    HANDLE h = open_event(name(file, m), EVENT_MODIFY_STATE);         // usually none: nobody waits
    if (h) { SetEvent(h); CloseHandle(h); }
}
```

Retiring a file (5.2 step 4, section 7 step 2) sets `RETIRED`, then
`m = fetch_add(&old->notify, 1)` and `wake(old_identity, m)`: like publish,
it wakes the value the waiters sleep on, the one before the increment. It
does this whether or not the channel is `NO_NOTIFY`, as on Linux. A failed open other
than "not found" is ignored, as a failed `FUTEX_WAKE` is on Linux; the
waiters then notice the change at the end of their 1 s slice.

Wait follows the loop of 6.6, with the event in place of the futex:

```c
for (;;) {                                                     // next_check: in the reader
    if (attached && now() >= next_check) {                     // handle, across calls (6.6):
        identity_check();                                      // orphan detection, 6.2,
        next_check = now() + 1 s;                              // whatever the waits returned
    }
    uint32_t n;
    int s = step(last_gen, &n);    // the internal step of 6.6, as on Linux: attaches or
                                   // reattaches, returns NOTSUP on NO_NOTIFY, OK on a new
                                   // generation, FORMAT or SYS; else loads notify into n
                                   // BEFORE the check and returns ARMED (NODATA and BUSY
                                   // count as unchanged), or UNATTACHED
    if (s != ARMED && s != UNATTACHED) return s;
    if (remaining <= 0) return PSMSGR_E_TIMEOUT;
    if (s == UNATTACHED) { wait_quietly(min(remaining, 10 ms)); continue; }  // no file, no event
    HANDLE h = create_event(name(file, n), SYNCHRONIZE);       // manual-reset; creates or opens
    if (!h) return PSMSGR_E_SYS;
    atomic_thread_fence(seq_cst);
    if (atomic_load_explicit(&hdr->notify, relaxed) != n) { CloseHandle(h); continue; }
    int64_t slice = min(remaining, next_check - now());        // signed: either can have
    if (slice <= 0) { CloseHandle(h); continue; }              // passed since the checks above
    DWORD r = WaitForSingleObject(h, ceil_ms(slice));
    DWORD err = r == WAIT_FAILED ? GetLastError() : 0;         // before CloseHandle can change it
    CloseHandle(h);
    if (r == WAIT_FAILED) return set_errno(err), PSMSGR_E_SYS;
    if (r == WAIT_TIMEOUT) {                                   // as in 6.6, however short
        identity_check();                                      // the slice
        next_check = now() + 1 s;
    }
    if (r == WAIT_OBJECT_0 && atomic_load(&hdr->notify) == n)  // set by someone else: 9.7
        wait_quietly(max(0, min(remaining, next_check - now(), 10 ms)));
}
```

- **No lost wake-ups between cooperating processes.** The kernel's object
  namespace serializes the writer's open and the waiter's create of the
  same name. If the open comes first, it found nothing, and the writer's
  increment of `notify` precedes it, so the waiter's re-check after its
  create sees `notify != n` and loops. If the create comes first, the open
  finds the event (the waiter holds it until its wait ends) and sets it. A
  manual-reset event stays set, so the wait returns whether it began before
  or after the set. The spike found no lost wake-up in about 46,000
  publishes and 149,000 sleeps across 8 waiter processes. Interference from
  other processes is 9.7.
- Many waiters on one value share one event, and one `SetEvent` wakes them
  all. An event disappears with its last handle, so a crashed waiter leaves
  nothing behind, and nothing is ever written to the mapping by a reader.
- **Cost.** Without `NO_NOTIFY`, every publish makes one kernel call even
  when nobody waits: a failed open, about 1.75 µs measured through
  `NtOpenEvent` relative to a preopened `\BaseNamedObjects` directory, and
  2.5–4 µs through `OpenEventW`. With waiters it makes three (open, set,
  close). Each sleep of a waiter costs a create and a close (about 13 µs).
  The implementation SHOULD use the cheaper route: the writer opens the
  directory in `writer_open` and keeps the handle in its own handle, so
  there is no process-wide state (c-api.md). As on Linux, there is no
  waiter count, which would need writable reader mappings.
- Every error is captured with `GetLastError()` right after the call that
  failed, before any cleanup call, and stored as c-api.md says.
- The wait is not alertable, and Windows has no signals: `wait` never
  returns `PSMSGR_E_INTR`.
- An unattached reader retries its attach every 10 ms, as on Linux.

### 9.6 Clocks and random numbers (sections 1, 3.1, 6.4 and 6.5)

- `timestamp_ns` and `psmsgr_now_ns()` come from
  `QueryUnbiasedInterruptTimePrecise`, in 100 ns units times 100. Like
  `CLOCK_MONOTONIC`, it is not adjusted by the time service, does not count
  time asleep or hibernating, and restarts at boot. It is interpolated from
  the performance counter, which Windows keeps consistent across processors
  and processes except on hardware with the timer defects that Microsoft
  documents ("Acquiring high-resolution time stamps"). Where it is not, a
  reader can see a `timestamp_ns` slightly ahead of its own `now_ns()`, so
  an age computed as in 6.4 MUST compare before subtracting: both values are
  unsigned. It is read in
  user mode: 78 ns on the spike machine, no syscall. It is imported from
  `api-ms-win-core-realtime-l1-1-1.dll`, which `KERNEL32` does not forward.
- `created_realtime_ns` comes from `GetSystemTimePreciseAsFileTime`,
  converted to nanoseconds since the Unix epoch.
- Random generations come from `BCryptGenRandom` with the system-preferred
  generator.

### 9.7 Trust (section 8)

The channel files are protected by the ACL of `dir`, but the event names
are global, and any local user can create, set and reset them. The proof in
9.5 holds between cooperating processes. Another local user can:

- set an event, which only wakes waiters spuriously; the quiet wait after
  such a wake bounds that to about 100 checks per second per waiter;
- reset an event after a publish, or create the event first as auto-reset
  so that one set wakes only one waiter, which delays a wake-up until the
  waiter's slice ends, at most 1 s, after which the loop sees the change;
- create the event first with a descriptor that denies access, which makes
  `wait` fail with `PSMSGR_E_SYS` (`EACCES`).

None of this corrupts or forges a value. On a machine shared with untrusted
local users, expect waits to be delayed or to fail, as with a
world-writable channel directory on Linux.

### 9.8 Waitset (section 6.7)

`psmsgr_waitset_open` returns `PSMSGR_E_NOTSUP` on Windows, and callers keep
one thread per reader in `wait`, as on Linux without `futex_waitv`.

*Non-normative:* a waitset can be built on an I/O completion port with one
wait completion packet per reader (`NtAssociateWaitCompletionPacket` on that
reader's event) and `PostQueuedCompletionStatus` as the kick, which keeps
127 readers per set. The spike checked the packets' semantics.

### 9.9 Operational notes (non-normative)

- Give the channel directory an ACL that lets only the application's
  accounts create and change files, e.g. a directory under the
  application's data directory, and empty it at boot (9.1). Services and
  desktop processes can share channels: the events are in the `Global\`
  namespace, which does not need `SeCreateGlobalPrivilege` for events.
- Real-time antivirus scanning and backup agents open files as they are
  created and renamed, sometimes without sharing delete access. Exclude the
  channel directory from them, so that they add no latency to a writer's
  open and to replacements and cannot make those fail (9.1).
