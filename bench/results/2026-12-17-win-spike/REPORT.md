# Windows spike: 2026-12-17

Probes for the Windows behaviours that spec/state-channel.md §9 relies on,
run before any Windows code exists. They are standalone Win32 C programs, not
libpsmsgr.

## Summary

| Question | Result |
|---|---|
| Can a file that another process maps be replaced or deleted? | Yes. POSIX rename over it, rename aside, legacy rename over it and POSIX delete all succeed, whether the other process maps it read-write or read-only. Its view keeps the old contents and stays writable, and the path serves the new file at once. Truncation fails with `ERROR_USER_MAPPED_FILE` (1224). |
| Can a reader see whether the writer holds its `LockFileEx` lock without taking it? | Yes. `ReadFile` of byte 0 on a read-only handle fails with `ERROR_LOCK_VIOLATION` (33) while the lock is held, and returns end of file (38) or the byte when it is not, also on an empty lock file. A second handle in the same process conflicts. |
| When is the lock released after the writer dies? | `TerminateProcess`: median 1.3 ms, p99 6.4 ms, max 7.0 ms (200 of 200), always before the process handle is signaled. A real crash (access violation): 1.8–2.7 s (10 of 10), while Windows Error Reporting keeps the process alive. |
| Does the per-notify-value event protocol lose wake-ups? | No: 0 lost and 0 spurious wake-ups in 2 × 20 s, 1 writer and 8 waiter processes, 45,904 publishes and 148,811 waiter sleeps. |
| What does a publish cost when nobody waits? | One failed event lookup: 2.5–3.3 µs through `OpenEventW`, plus 0.75 µs for `swprintf`; 1.75 µs through `NtOpenEvent` relative to a preopened `\BaseNamedObjects` with hand-formatted hex. The cheapest failing syscall costs 0.42 µs here. |
| ... and when someone waits? | Open, set and close: 5.3 µs (Win32), 2.9 µs (`NtOpenEvent`). A waiter's `CreateEventW` and `CloseHandle`: 13 µs per sleep. |
| Clocks | `QueryPerformanceCounter` 64 ns, `QueryUnbiasedInterruptTimePrecise` 78 ns, `QueryInterruptTimePrecise` 76 ns, `GetSystemTimePreciseAsFileTime` 71 ns. QPC runs at 10 MHz. |
| Are dirty mapped pages written to disk at the publish rate? | Not seen: a 64 MiB mapped file dirtied at 10 Hz for 60 s wrote no more to `C:` than the idle periods around it, with or without `FILE_ATTRIBUTE_TEMPORARY`. The machine was not short of memory. |
| Wait completion packets (a future waitset) | `NtCreateWaitCompletionPacket`, `NtAssociateWaitCompletionPacket` and `NtCancelWaitCompletionPacket` are exported. Associating with a signaled event returns success with `AlreadySignaled` = 1 *and* queues a packet. Associating a packet that is already associated: `0xC00000EF`. Cancel while waiting: success, no packet later. Cancel with the packet queued: `STATUS_PENDING` (0x103) with `RemoveSignaledPacket` FALSE; success and the packet removed with TRUE. `PostQueuedCompletionStatus` works as a kick. |
| `CreateEventW` in `Global\` | Works from session 0 (OpenSSH, like a service). Not tried from a desktop session. |
| Sharing an event under a descriptor granting Everyone `SYNCHRONIZE \| EVENT_MODIFY_STATE` | A second `CreateEventW` of the existing event fails with `ERROR_ACCESS_DENIED` (5): it asks for `EVENT_ALL_ACCESS`. `CreateEventExW` asking for `SYNCHRONIZE` opens it, and an `OpenEventW` for `EVENT_MODIFY_STATE` sets it ([`scripts/evsd.c`](scripts/evsd.c), [`evsd.txt`](evsd.txt)). |
| When a POSIX-semantics delete removes the name | When the deleting handle closes, mapped or not. Before that, opening or creating the name fails with `ERROR_ACCESS_DENIED` and NT status `STATUS_DELETE_PENDING` (0xC0000056); after, `ERROR_FILE_NOT_FOUND`. A directory opened as a file fails with `ERROR_ACCESS_DENIED` and `STATUS_FILE_IS_A_DIRECTORY` (0xC00000BA) ([`scripts/pdel.c`](scripts/pdel.c), [`pdel.txt`](pdel.txt)). |

Not measured: the wake-up latency of a wait. The stress test's timestamps
are overwritten by later publishes, so its latency line is not meaningful.

## Setup

- **Machine:** dell-pc, Intel Core i7-13650HX (20 logical CPUs), 32 GiB,
  Windows 11 Home Single Language build 26300, x64. Virtualization-based
  security running, power plan Balanced. `C:` is NTFS.
- **Build:** MSVC from Visual Studio Community 2026 (18),
  `cl /W4 /O2 /std:c11`; see [`scripts/build.cmd`](scripts/build.cmd).
- Every process ran in session 0, started over OpenSSH as an administrator.
  Files were in `C:\Users\iurid\psmsgr-spike`.
- Commands: `spike.exe map`, `lock`, `evcost` (with the clocks), `wcp`,
  `r1` (twice), `ntopen`; `wb.ps1` for the writeback probe. The raw output
  is in the `.txt` files, one per command.

## Probes

[`scripts/spike.c`](scripts/spike.c) holds all of them. Children are the
same executable, started with `CreateProcessW` and inherited event handles.

- **map:** the parent creates `chan.state` (64 KiB of `A`) and `chan.tmp`
  (`B`). A child opens `chan.state`, maps it read-write or read-only, closes
  the file and section handles and keeps the view. The parent then renames,
  replaces, deletes or truncates the file, and the child reports what its
  view holds afterwards. In the legacy case, `MoveFileExW`'s error 2 only
  means the preceding rename had already moved `chan.tmp`.
- **lock:** a child locks byte 0 of `chan.lock` with `LockFileEx` and
  sleeps. The parent probes it, kills the child 200 times with
  `TerminateProcess` (and lets it crash 10 times), and spins on
  `LockFileEx` until it gets the lock.
- **evcost, ntopen:** loops of 200,000 calls, timed with QPC.
- **r1:** a writer publishes into a shared counter at random intervals
  (back to back, up to 50 µs, up to 1 ms, or `Sleep(1)`). After each
  publish it increments `notify` and sets the event named after the
  previous value, if one exists. Each waiter loads `notify`, checks the
  value, creates the event for that `notify` value, re-checks `notify` and
  waits up to 1 s. A wait that times out while `notify` has moved would be a
  lost wake-up.
- **wb:** maps a 64 MiB file and writes one word in each page ten times a
  second. [`scripts/wb.ps1`](scripts/wb.ps1) reads `C:`'s
  `DiskWriteBytesPersec` raw counter (WMI) around 60 s runs, alternating with
  idle periods.
