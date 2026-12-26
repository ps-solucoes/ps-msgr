# Changelog

All notable changes to this project are documented in this file. The format
is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the
library follows [Semantic Versioning](https://semver.org/spec/v2.0.0.html)
as described in [`spec/README.md`](spec/README.md).

## [Unreleased]

## [1.3.0] - 2026-12-26

The Python and Go bindings now also run on Windows, and the three bindings
return errors where some mistakes used to crash the process: `ps_msgr`
(Python) 1.3.0, `PsMsgr` (C#) 1.3.0 and `psmsgr` (Go) `bindings/go/v1.3.0`,
the first Go release since 1.1.0. Library 1.3.0 has no change from 1.2.0 in
its code, its functions or the channel format. All three bindings still need
`libpsmsgr` 1.1 or a later 1.x.

### Added

- `ps_msgr` (Python) on Windows 11 24H2 and later and Windows Server 2025,
  x64. The release has a wheel for it, `ps_msgr-<version>-py3-none-win_amd64.whl`,
  which carries `psmsgr-1.dll`; the `py3-none-any` wheel is still the one for
  Linux. Each pending `wait_async` uses a thread there.
- `psmsgr` (Go) on Windows 11 24H2 and later and Windows Server 2025, x64,
  with a MinGW compiler for the UCRT, against the release's
  `psmsgr-<version>-win-x64.zip`: linked to `psmsgr-1.dll`, or statically with
  `psmsgr_static`. Each pending `WaitChan` uses a thread there.
- *Correct use*, a section in `spec/c-api.md` and in each binding's README:
  the rules that the library doesn't enforce. Among them: a reader that only
  polls must call `writer_alive` now and then, or it can stay on a deleted
  channel file for good; a process must not fork a child that doesn't exec
  while it has a writer open; and after a waitset event or a `WaitChan`
  result, wait again from the generation of the last value used, not from the
  event's.
- `abi/`: `abidw` snapshots of the 1.3.0 public ABI for amd64, arm64 and
  armhf; `abidiff` reports no change from 1.2.0.

### Changed

- The rule for checking the payload type, in the documentation and the
  examples: never use the value of a result with the attached flag. Check
  `describe` on it, discard the value and read again
  (`spec/state-channel.md`, 6.1). The old rule, to use the value after the
  check, could accept bytes of a channel file with the type of the one that
  replaced it.
- `psmsgr` (Go): `Wait` and `WaitChan` fail with `ErrInval` for a negative
  timeout other than `NoTimeout`; before, any negative one waited
  indefinitely.
- `ps_msgr`, `PsMsgr` and `psmsgr` (Go): while one thread is in `wait` or
  `writer_alive`, every other call on that reader except closing it fails with
  `RuntimeError`, `InvalidOperationException` or `ErrState`, as during an
  asynchronous wait. Before, both used the reader at once, which could end
  the process with a SIGSEGV. In Python this includes a signal handler that
  calls `peek()` or `read()` on the reader its own thread is waiting on, which
  worked before.
- `PsMsgr` on Windows: `Open` and `Channel.Unlink` without a channel directory
  say so, instead of "invalid argument".

### Fixed

- `PsMsgr` on Linux: `PSMSGR_DIR` works when the program sets it itself, with
  `Environment.SetEnvironmentVariable`.
- `ps_msgr`: `StateInfo.age_ns` is 0, not negative, when the timestamp is
  ahead of the clock.
- `ps_msgr`: without waitsets (Linux before 5.16), a cancelled `wait_async`
  whose reader is closed right after raises `CancelledError`, not
  `ValueError`.
- `ps_msgr`: a `close()` from another thread during or just before a call on a
  reader or a writer no longer crashes the process. The call returns its
  result or raises `ValueError`.
- `ps_msgr`: an exception from a signal handler (Ctrl-C, or `sys.exit()` on
  `SIGTERM`) during `wait_async` no longer crashes the process once the reader
  is closed, nor makes the cancelled wait hang without waitsets (Linux before
  5.16). During `wait` or `writer_alive`, it no longer keeps a later `close()`
  from closing the handle. While a writer or a reader is opened, it no longer
  leaves the handle open and the writer lock held.
- `psmsgr` (Go): the `psmsgr_static` build with Go 1.26 and later, which refuse
  its former linker flag.
- `psmsgr` (Go): `Info.Age` is 0, not negative, for a timestamp ahead of the
  clock.
- `psmsgr` (Go): `Publish`, `PublishValue`, `Read` and `ReadValue` no longer
  panic with "cgo argument has Go pointer to unpinned Go pointer" when the
  payload is a field of a struct that also holds Go pointers.
- `psmsgr` (Go): another goroutine may `Close` a `Reader` or a `Writer` during
  any call; before, that could end the process with a SIGSEGV. The call in
  progress ends safely, and later ones return `ErrClosed`. A `Close` while
  `PublishFunc`'s `build` runs now releases the writer lock when `PublishFunc`
  returns, not at once: reopening the channel inside `build` fails with
  `ErrWriterExists`.
- `psmsgr` (Go): `Read`, `ReadValue`, `Peek` and `Describe` during a pending
  `WaitChan` fail with `ErrState`, as `Wait` does; before, they used the
  reader while the wait did.
- `PsMsgr`: a `Dispose` from another thread during or just before a call on a
  reader or a writer no longer crashes the process. The call returns its
  result or throws `ObjectDisposedException`.
- `PsMsgr`: `TryRead<T>` with a large struct no longer overflows the stack.

### On-target measurements

None for this release: since 1.2.0, nothing in the library changed but its
version number and a comment in a header. The figures of 1.2.0, measured on a
BeagleBone Green, stand
([`bench/results/2026-12-22-bbg-9dde5b4/`](bench/results/2026-12-22-bbg-9dde5b4/)).

## [1.2.0] - 2026-12-22

Library 1.2.0, now also for Windows, with no change to its functions or to
the channel format; the binding `PsMsgr` (C#) 1.2.0, now also for Windows,
and `ps_msgr` (Python) 1.2.0, unchanged. The Go binding is unchanged. All
three still need `libpsmsgr` 1.1.

### Added

- `libpsmsgr` on Windows 11 24H2 and later and Windows Server 2025, x64: the
  same channel format and API (`spec/state-channel.md`, section 9). Channels
  are files in a directory that the application must name and empty at every
  boot. There are no waitsets there: `psmsgr_waitset_open` returns `NOTSUP`.
- `psmsgr-dump.exe`, the same tool on Windows.
- `psmsgr-<version>-win-x64.zip`, attached to the release: `psmsgr-1.dll`,
  `psmsgr-dump.exe`, the headers, the import libraries for MinGW and MSVC, the
  static library, and the CMake and pkg-config files.
- `PsMsgr`: a `net10.0` build next to the `netstandard2.1` one, for Linux and
  Windows. The package carries `psmsgr-1.dll`, which building or publishing
  for `win-x64` adds to the application. On Windows each pending `WaitAsync`
  uses a thread.
- `abi/`: `abidw` snapshots of the 1.2.0 public ABI for amd64, arm64 and
  armhf; `abidiff` reports no change from 1.1.2.

### Changed

- `PsMsgr` on Linux, in .NET 10+ apps, which now get the `net10.0` build:
  `PSMSGR_LIBRARY` wins over a `libpsmsgr.so.1` in the application's
  directory, and has no effect when `libpsmsgr.a` is linked in; before, that
  copy won, and a bad path failed the first call. The binding sets the
  `DllImportResolver` of its assembly, so an app can no longer set its own on
  it.
- `PsMsgr`: `StateInfo.Age` is zero, not negative, for a timestamp ahead of
  the clock.
- `psmsgr_state_wait` checks at least once per second that the channel's file
  was not replaced, also when its sleeps end early or its timeouts are short.
- `psmsgr_state_unlink` fails with `SYS` and removes nothing when it cannot
  read or map the channel file: its readers would have kept the old value.

### On-target measurements

BeagleBone Green (the AM335x of the Black) at `9dde5b4`, `performance`
governor at 1000 MHz, channels in `/dev/shm`. `psmsgr-bench` without `chrt`
(`bench.csv`):

```csv
# psmsgr: 1.2.0
# kernel: Linux 6.18.39-bone44-preditor.5 armv7l
# cpu: ARMv7 Processor rev 2 (v7l)
# hardware: Generic AM33XX (Flattened Device Tree)
# board: TI AM335x BeagleBone Green
# cpus: 1 online
# governor: performance, 1000 MHz
# clocksource: dmtimer
# cpuidle: arm_idle/ladder: WFI, mpu_gate
# dir: /dev/shm/psmsgr-bench-aqo5dm
# settings: iterations 100000, warm-up 1000, batch 1, 5.0 s at 500 Hz per run
test,size_bytes,n,min_ns,median_ns,p99_ns,max_ns,busy,missed
timer overhead,,100000,1291,1292,1334,213540,,
clock_gettime,,1000,1353,1353,1569,3723,,
clock_gettime syscall,,1000,1293,1293,1506,2248,,
getppid syscall,,1000,655,655,867,1542,,
psmsgr_now_ns,,1000,1423,1423,1666,7439,,
publish NO_NOTIFY,16,100000,2958,3000,3042,1910269,,
fill/publish NO_NOTIFY,16,100000,3041,3083,3084,247497,,
begin/fill/commit NO_NOTIFY,16,100000,2999,3000,3042,145540,,
begin/commit NO_NOTIFY,16,100000,2958,3000,3000,140707,,
publish,16,100000,5791,5917,6042,411204,,
read,16,100000,1708,1791,1792,2005768,,
peek,16,100000,1666,1708,1709,98832,,
publish NO_NOTIFY,256,100000,3166,3208,3250,430495,,
fill/publish NO_NOTIFY,256,100000,3291,3375,3375,225206,,
begin/fill/commit NO_NOTIFY,256,100000,3083,3125,3167,170373,,
begin/commit NO_NOTIFY,256,100000,2958,3000,3000,138624,,
publish,256,100000,5999,6166,6291,2571096,,
read,256,100000,1916,1958,2000,158623,,
peek,256,100000,1666,1708,1709,166081,,
publish NO_NOTIFY,4096,100000,6833,7000,7541,808282,,
fill/publish NO_NOTIFY,4096,100000,8083,8291,8792,2424097,,
begin/fill/commit NO_NOTIFY,4096,100000,5458,5500,5875,429370,,
begin/commit NO_NOTIFY,4096,100000,2958,3000,3000,439995,,
publish,4096,100000,9874,10833,11333,2988716,,
read,4096,100000,5625,5834,6208,241831,,
peek,4096,100000,1666,1708,1709,155623,,
publish NO_NOTIFY,65536,100000,69624,72499,93457,3603211,,
fill/publish NO_NOTIFY,65536,100000,90582,92249,114540,3328298,,
begin/fill/commit NO_NOTIFY,65536,100000,45291,46333,65499,2219102,,
begin/commit NO_NOTIFY,65536,100000,2958,3000,3000,224706,,
publish,65536,100000,72457,76041,101124,2960221,,
read,65536,100000,71166,72041,91957,2378227,,
peek,65536,100000,1666,1708,1709,50458,,
read (writer active),16,2007422,1749,2416,2750,2347352,0,
read (writer active),256,1843921,1958,2625,2958,1959314,0,
read (writer active),4096,764575,4749,6375,7042,3411551,0,
read (writer active),65536,54402,70249,71707,360080,2956139,0,
wait wake-up,16,2499,52750,158748,242622,897909,,0
poll wake-up (100 us),16,2499,43166,78499,523287,575828,,0
```

`bench-fifo.csv` is a second run under `chrt -f 50`, and
`bench-batch100.csv` one with `--batch 100`. The torture test passed all 7
tests at 1 s and at 60 s per variant.

Against 1.0.0 on a BeagleBone Black, `publish` with notify is 1 to 4% slower
up to 4 KiB, and the median `wait` wake-up went from 148 to 159 µs (130 to
134 µs under `chrt`). The board and the kernel changed as well as the
library. 1.1.2 and 1.2.0 on the same Green, three runs each, show the
library's part: 1.2.0 adds about 0.1 µs (2 to 3%, with `--batch 100`) to a
`publish` with notify of 16 or 256 B and about 2.5 µs (2%) to a `wait`
wake-up, and `peek` is 2 to 9% faster. The data is in
[`bench/results/2026-12-22-bbg-9dde5b4/`](bench/results/2026-12-22-bbg-9dde5b4/)
and
[`bench/results/2026-12-22-bbg-1.1.2-1.2.0/`](bench/results/2026-12-22-bbg-1.1.2-1.2.0/).

## [1.1.2] - 2026-11-13

Library 1.1.2, with no change from 1.1.1, now also packaged for arm64; the
bindings `ps_msgr` (Python) and `PsMsgr` (C#) 1.1.2, unchanged. The Go
binding is unchanged.

### Added

- arm64 `.deb` packages (`libpsmsgr1`, `libpsmsgr-dev`, `psmsgr-tools`)
  for Debian trixie, built and tested natively on an AArch64 runner and
  attached to the release next to the amd64 and armhf ones.
- `abi/`: `abidw` snapshots of the 1.1.2 public ABI for amd64, armhf and,
  for the first time, arm64.

## [1.1.1] - 2026-10-07

Library 1.1.1, with no change from 1.1.0; the bindings `ps_msgr` (Python)
and `PsMsgr` (C#) 1.1.1. The Go binding is unchanged.

### Changed

- `ps_msgr`, `PsMsgr`: without `futex_waitv` (Linux < 5.16, qemu-user),
  `wait_async` and `WaitAsync` reuse a shared cache of threads, which end
  after 10 s idle, instead of starting a thread per wait (#47).
- `PsMsgr`: the documentation of `StateReader.WaitAsync` says that it may
  complete synchronously, and points to `Task.Yield` for loops that must
  not starve each other.
- `abi/`: `abidw` snapshots of the 1.1.1 public ABI, identical to 1.1.0.

## [1.1.0] - 2026-10-06

Library 1.1.0; the bindings `ps_msgr` (Python) and `PsMsgr` (C#) 1.1.0, and
the Go binding `bindings/go/v1.1.0`. All three need `libpsmsgr` 1.1.

### Added

- `libpsmsgr` 1.1: waitsets (`<psmsgr/waitset.h>`, symbol version
  `PSMSGR_1.1`). One caller-owned thread waits for up to 127 readers at
  once with `futex_waitv` and gets one event per finished reader, so that
  an event loop or async runtime doesn't need a blocked thread per reader.
  `psmsgr_waitset_open` returns `NOTSUP` without `futex_waitv` (Linux <
  5.16, qemu-user). The library still creates no threads.
- `ps_msgr`: `StateReader.wait_async`, an `asyncio` wait on waitsets (one
  daemon thread per 127 readers, a thread per wait where they are not
  supported).
- `PsMsgr`: `StateReader.WaitAsync`, completed by one background thread per
  waitset of 127 readers instead of a blocked thread per reader (a thread
  per wait without `futex_waitv`).
- `psmsgr` (Go): `Reader.WaitChan`, a `Wait` for `select` that delivers
  its result on a channel. The waits share waitsets, one goroutine per
  127 readers, with a goroutine per wait where `futex_waitv` is missing.
- `abi/`: `abidw` snapshots of the 1.1.0 public ABI for amd64 and armhf.
  Against 1.0.0, `abidiff` reports only the six added `PSMSGR_1.1`
  functions.
- `release` workflow: a `v*` tag creates the GitHub release, with the
  `.deb` packages, the `.nupkg` and the `.whl` attached.

## [1.0.0] - 2026-09-25

### Added

- `libpsmsgr`: state channels (channel format 1.0), which publish the latest
  value of a payload from one writer to many readers through a shared-memory
  file.
- `psmsgr-dump`: inspect a channel.
- `psmsgr-bench`: on-target latency benchmark.
- Debian packages for amd64 and armhf, a CMake package config and `psmsgr.pc`.
- `ps_msgr`: the Python binding (`ctypes`, Python ≥ 3.11, no dependencies),
  in `bindings/python/`.
- `PsMsgr`: the C# binding (P/Invoke, `netstandard2.1`, Native AOT
  compatible, no dependencies), in `bindings/csharp/`. CI builds its NuGet
  package.
- Build container: the .NET SDK 10 from Microsoft's apt repository.
- `psmsgr`: the Go binding (cgo, Go ≥ 1.24, no dependencies, optionally
  linked statically with the `psmsgr_static` build tag), in `bindings/go/`,
  and a CI job that also runs its tests for `linux/arm` under qemu. The
  build container gets trixie's `golang-go`.
- `interop/`: cross-language tests with a C, a Python and a C# (Native AOT)
  agent, every writer against every reader, and a CI job for them. They
  replace the interop tests of the Python and C# bindings.
- `examples/`: a writer and a reader of a motor status in C, Python and C#
  (Native AOT, also for `linux-arm`), all on one channel, so that any
  writer works with any reader. The C examples build in-tree
  (`PSMSGR_BUILD_EXAMPLES`) or against an installed library.
  `examples/check.sh` runs them against each other in CI.
- `bench/results/2026-09-24-bbb-bindings-ebc2ba0/`: first run of the Python
  and C# bindings (Native AOT for `linux-arm`), the interop suite and the
  examples on a BeagleBone Black.
- `bench/results/2026-09-25-bbb-go-803cba5/`: first run of the Go binding
  on a BeagleBone Black, linked dynamically and statically.
- `abi/`: `abidw` snapshots of the 1.0.0 public ABI for amd64 and armhf.

### On-target measurements

BeagleBone Black at `adea019`, `performance` governor at 1000 MHz, channels
in `/dev/shm`. `psmsgr-bench` without `chrt` (`bench.csv`):

```csv
# psmsgr: 1.0.0
# kernel: Linux 6.18.39-bone44-preditor.2 armv7l
# cpu: ARMv7 Processor rev 2 (v7l)
# hardware: Generic AM33XX (Flattened Device Tree)
# board: TI AM335x BeagleBone Black
# cpus: 1 online
# governor: performance, 1000 MHz
# clocksource: dmtimer
# cpuidle: arm_idle/ladder: WFI, mpu_gate
# dir: /dev/shm/psmsgr-bench-k0wB9N
# settings: iterations 100000, warm-up 1000, batch 1, 5.0 s at 500 Hz per run
test,size_bytes,n,min_ns,median_ns,p99_ns,max_ns,busy,missed
timer overhead,,100000,1291,1292,1334,185459,,
clock_gettime,,1000,1353,1353,1562,2404,,
clock_gettime syscall,,1000,1293,1293,1509,1749,,
getppid syscall,,1000,655,655,856,995,,
psmsgr_now_ns,,1000,1413,1413,1648,2725,,
publish NO_NOTIFY,16,100000,2958,3000,3000,372916,,
fill/publish NO_NOTIFY,16,100000,3000,3041,3042,191916,,
begin/fill/commit NO_NOTIFY,16,100000,3000,3000,3042,138084,,
begin/commit NO_NOTIFY,16,100000,2916,2959,3000,191042,,
publish,16,100000,5583,5708,5792,199500,,
read,16,100000,1750,1792,1834,220209,,
peek,16,100000,1709,1750,1792,138500,,
publish NO_NOTIFY,256,100000,3125,3166,3167,154458,,
fill/publish NO_NOTIFY,256,100000,3250,3292,3334,88917,,
begin/fill/commit NO_NOTIFY,256,100000,3083,3125,3167,501708,,
begin/commit NO_NOTIFY,256,100000,2958,3000,3000,139084,,
publish,256,100000,5833,5917,6042,189791,,
read,256,100000,1958,2000,2042,154291,,
peek,256,100000,1708,1750,1792,464333,,
publish NO_NOTIFY,4096,100000,6708,6958,7500,3004417,,
fill/publish NO_NOTIFY,4096,100000,7917,8167,8791,447708,,
begin/fill/commit NO_NOTIFY,4096,100000,5458,5500,5875,1270667,,
begin/commit NO_NOTIFY,4096,100000,2916,2959,3000,993083,,
publish,4096,100000,9666,10500,11125,134625,,
read,4096,100000,5833,6041,6208,6906583,,
peek,4096,100000,1708,1750,1750,53167,,
publish NO_NOTIFY,65536,100000,70083,73000,93583,3903833,,
fill/publish NO_NOTIFY,65536,100000,90084,91458,115292,3951958,,
begin/fill/commit NO_NOTIFY,65536,100000,45291,46375,65500,2200625,,
begin/commit NO_NOTIFY,65536,100000,2958,2959,3000,147959,,
publish,65536,100000,73292,75833,99500,6755917,,
read,65536,100000,71041,71917,92208,3230917,,
peek,65536,100000,1708,1750,1750,148417,,
read (writer active),16,1942155,1791,2500,2833,2245209,0,
read (writer active),256,1787603,2000,2708,3042,2593250,0,
read (writer active),4096,727379,5083,6666,7333,1537750,0,
read (writer active),65536,53492,71125,72417,383917,3408084,0,
wait wake-up,16,2499,43333,148291,158875,970042,,0
poll wake-up (100 us),16,2498,36875,103709,535833,2232250,,1
```

`bench-fifo.csv` is a second run under `chrt -f 50`, and
`bench-batch100.csv` one with `--batch 100`. The torture test passed all 7
tests at 1 s and at 60 s per variant. All of it is in
[`bench/results/2026-09-25-bbb-adea019/`](bench/results/2026-09-25-bbb-adea019/).
