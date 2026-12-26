# Build, packaging and test

Status: **final**.

## Repository layout

The C library is the product and lives at the root; the bindings are thin
wrappers under `bindings/`.

```
README.md
CHANGELOG.md
CMakeLists.txt                libpsmsgr
CMakePresets.json
cmake/                        toolchain file, package config, ABI check, Debian copyright
abi/                          ABI snapshots (abidw) of each release
include/psmsgr/psmsgr.h
include/psmsgr/state.h
include/psmsgr/waitset.h
src/                          implementation: protocol (state.c), OS layer (os.h; os_linux.c), waitset.c
tools/psmsgr-dump.c
tests/                        C unit + torture tests (CTest), interop_helper (layouts, C interop agent)
bench/                        psmsgr-bench: on-target latency benchmark
spec/                         this directory: the contract
bindings/
  python/
    pyproject.toml
    check.sh                  wheel, pytest against the installed wheel, ruff
    src/ps_msgr/              ctypes binding (src layout: tests run against the installed package)
    tests/                    pytest
  csharp/
    PsMsgr.slnx
    check.sh                  build, xUnit, dotnet format, Native AOT smoke, pack
    PsMsgr/PsMsgr.csproj
    PsMsgr.Tests/PsMsgr.Tests.csproj
    PsMsgr.AotSmoke/          Native AOT smoke test (CI only)
  go/
    go.mod                    module github.com/ps-solucoes/ps-msgr/bindings/go
    check.sh                  gofmt, go vet, go test (also -race, static, linux/arm under qemu); Windows
    psmsgr/                   cgo binding and its tests
interop/                      cross-language tests: C, Python and C# writers × readers
  README.md                   the agent protocol and the scenarios
  check.sh                    builds the agents, pytest, ruff, dotnet format
  test_interop.py             pytest driver (conftest.py, pyproject.toml: its settings)
  agent_py.py                 Python agent
  agent_cs/                   C# agent (Native AOT)
examples/                     one small writer/reader pair per language, all on one channel
  README.md                   what they show, running any writer × reader, deploying to the BBB
  check.sh                    builds them, runs writers × readers, ruff, dotnet format
  motor_status.h              the payload: struct motor_status, MOTOR_STATUS_V1, channel name
  c/                          motor_writer.c, motor_reader.c (in-tree or standalone CMake)
  python/                     motor_writer.py, motor_reader.py, motor_status.py (the mirror)
  csharp/                     MotorWriter/, MotorReader/ (Native AOT), MotorStatus.cs (the mirror)
docker/build.Dockerfile       the build container: CI and local builds
docker/run.sh                 runs a command in the build container
.github/workflows/            ci.yml, release.yml
```

## Toolchain

All builds, for every target, run in **one build container** based on
`debian:trixie`, defined in `docker/build.Dockerfile`. CI and developers use
the same image.

- **Why trixie:** a binary built against a newer glibc than the target's
  fails to load there. Building on the target's release rules that out.
- **Contents:**
  - `build-essential`, `crossbuild-essential-armhf`
  - `cmake`, `ninja-build`
  - `qemu-user` (runs armhf tests)
  - cmocka 2.0 (C test framework). trixie ships 1.1.7, which predates the
    current API, so the image builds the upstream release (pinned SHA-256)
    as a static library for the host and for armhf. Test binaries therefore
    need no cmocka at run time, on the board either.
  - `clang` (second compiler, sanitizers) and `clang-format` (the formatting
    reference)
  - `abigail-tools` (`abidw`, `abidiff`: the release ABI snapshots)
  - `python3` with pytest, pip, setuptools and venv, and `ruff` (the Python
    linter and formatter). trixie does not package ruff, so the image
    installs a pinned release into a venv from its wheels, which BuildKit
    fetches and checks against their SHA-256.
  - `golang-go` (trixie's Go, 1.24) for the Go binding. It cross-builds
    for `linux/arm` with `arm-linux-gnueabihf-gcc` as the cgo compiler.
  - the .NET SDK (current LTS, 10) for the C# binding, and `zlib1g-dev`,
    which Native AOT links against. trixie does not package the SDK, so the
    image installs it from Microsoft's apt repository
    (`packages.microsoft.com`), with the repository key checked by BuildKit
    against its SHA-256 and the SDK and runtime packages pinned. Mono is
    not included (bindings.md).
- **Two targets:**
  - host (x86-64 or AArch64, for development and CI). The `release`
    preset built natively on each is what ships for amd64 and arm64:
    arm64 is built on an AArch64 CI runner, not cross-compiled.
  - `armhf` (BeagleBone Black), cross-compiled with Debian's
    `arm-linux-gnueabihf-gcc`
- **Code generation:** keep Debian armhf's defaults (ARMv7-A, Thumb-2,
  VFPv3-D16). No `-mcpu`/`-mfpu` flags: the library has no use for NEON.
- **64-bit `time_t`:** trixie armhf defaults to 64-bit `time_t`
  (`_TIME_BITS=64`) and 64-bit `off_t`. The public API contains no
  `time_t`, `off_t` or `struct timespec`, so the ABI doesn't depend on
  either.
- **Running armhf tests:** the toolchain file sets
  `CMAKE_CROSSCOMPILING_EMULATOR` to `qemu-arm -L /usr/arm-linux-gnueabihf`,
  so `ctest` runs armhf tests unchanged. If qemu-user turns out to mishandle
  OFD locks or cross-process futexes, those tests are marked
  `board-only` and run in the on-target validation instead. qemu-user (10.0)
  does not implement `futex_waitv`, so the waitset tests skip there; the
  x86-64, AArch64 and TSan runs cover them.
- **On-target debugging:** `gdbserver` on the board, `gdb-multiarch` in the
  container.

### CMake presets

`CMakePresets.json` (Ninja generator; builds go to `build/<preset>`):

| Preset | Target | Purpose |
|---|---|---|
| `dev` | host | Debug build with ASan+UBSan: the everyday build. |
| `dev-clang` | host | Same as `dev`, built with clang. |
| `tsan` | host | Debug build with ThreadSanitizer. |
| `release` | host | `RelWithDebInfo`; used by the binding tests, interop and the examples. Also builds the host `.deb`. |
| `armhf` | armhf | Debug build; tests run under qemu. |
| `armhf-release` | armhf | Release build plus CPack `.deb` for the board, including `psmsgr-bench`. |
| `mingw-x64` | win-x64 | Cross build in the container; see *Windows*. |
| `win-dev`, `win-release` | win-x64 | On a Windows host, not in the container; see *Windows*. |

Each preset also has a workflow preset (configure → build → test, plus
package for the release presets and `mingw-x64`), so one command
reproduces a CI job:
`cmake --workflow --preset dev`. `docker/run.sh` runs it in the build
container. All presets set `PSMSGR_WERROR=ON`; the option defaults to `OFF`
for people building from source with other compilers.

Packages install into the Debian multiarch directory
(`/usr/lib/<triplet>`) and ship a `shlibs` file, so programs built against
the library get correct package dependencies.

## C library

- CMake ≥ 3.25 (presets v6, workflow presets; trixie ships 3.31), C11, and
  no dependencies beyond glibc and the kernel headers (≥ 5.16, for
  `struct futex_waitv`; trixie ships 6.12). `_GNU_SOURCE` is set internally. The tests
  also need cmocka ≥ 2.0; `-DPSMSGR_BUILD_TESTS=OFF` builds without them.
- `CMAKE_EXPORT_COMPILE_COMMANDS` is on, for clangd.
- Build outputs:
  - `libpsmsgr.so.1` (SONAME) and `libpsmsgr.a`
  - `psmsgr-dump`
  - a CMake package config (`find_package(psmsgr)`) and `psmsgr.pc`
- Flags:
  - Build: `-std=c11 -O2 -fPIC -fvisibility=hidden`.
  - Warnings: `-Wall -Wextra -Wpedantic -Wconversion -Wshadow`, promoted to
    `-Werror` in CI.
  - Hardening, matching Debian's `dpkg-buildflags`: `-D_FORTIFY_SOURCE=3`,
    `-fstack-protector-strong`, `-fstack-clash-protection` and
    `-Wl,-z,relro,-z,now`.
  - Link with `-Wl,--no-undefined`, `-Wl,--no-undefined-version` (where
    the linker has it) and a version script that lists every exported
    symbol (c-api.md).
- **ABI check** (`abi_check`): CI fails unless the exported symbols and
  their version nodes are exactly those in the version script, and the
  `PSMSGR_API` declarations in the public headers are exactly those
  symbols. Node names must be `PSMSGR_<major>[.<minor>]`, with the
  library's major and a minor no newer than the library's. The SONAME must
  be `libpsmsgr.so.<major>`. A declaration inside a comment doesn't count.
- **Module-definition file** (`def_generate`, `def_check`): every build
  generates the Windows DLL's `.def` from the version script
  (`cmake/MapToDef.cmake`) and checks it on its own terms
  (`cmake/CheckDef.cmake`): `LIBRARY psmsgr-<major>.dll`, then exactly the
  version script's symbols, sorted. The Windows build checks the very file
  it links with: a name missing there would still be exported by
  `dllexport`, but not by the import libraries made from the file.
  `abi_selftest` (`tests/abi/`) shows that the checkers reject a commented
  declaration and a `.def` missing a symbol, ignore symbols named in the
  version script's comments, and that the PE check, fed canned
  `llvm-readobj` output, fails closed: on no imports, an unnamed import and
  a DLL off the allowlist.
- **ABI snapshots** (`abi/`): `abi_check` doesn't see struct layouts, so
  each release records its public ABI, types and layouts included, per
  architecture. After the `release` (amd64 and arm64) and `armhf-release`
  builds:

  ```
  abidw --headers-dir include/psmsgr --drop-private-types --no-corpus-path \
        --no-comp-dir-path --short-locs \
        --out-file abi/libpsmsgr-<version>-<amd64|arm64|armhf>.abi \
        build/<release|armhf-release>/libpsmsgr.so.<version>
  ```

  The arm64 snapshot comes from a native AArch64 build: on an x86-64
  machine, run the build container (or `debian:trixie` with the compiler,
  CMake, Ninja and `abigail-tools`) with `--platform linux/arm64` under
  qemu binfmt.

  A later build is compared against the last release's snapshot for the
  same architecture:

  ```
  abidiff --drop-private-types --headers-dir2 include/psmsgr \
          abi/libpsmsgr-<version>-amd64.abi build/release/libpsmsgr.so.<new>
  ```

  Exit status 0 means no change. The status is a bit mask: value 8
  (`ABIDIFF_ABI_INCOMPATIBLE_CHANGE`, e.g. a removed symbol) always comes
  with 4, so an incompatible change exits 12, and requires a SONAME bump.
  Value 4 alone (`ABIDIFF_ABI_CHANGE`) does too, unless every reported
  change is an added function or variable (which needs a new version
  node, c-api.md): abidiff reports a changed struct size or layout with 4
  only.
- **No `libatomic`:** CI fails if `nm -D libpsmsgr.so.1` lists any
  `__atomic_*` symbol, or if `readelf -d` shows `libatomic` in `NEEDED`.
  Either would mean a non-lock-free (e.g. 64-bit) atomic slipped in, which
  on ARMv7 becomes a library call instead of an `ldrex`/`strex` loop.
- Options:

  | Option | Default | Effect |
  |---|---|---|
  | `PSMSGR_BUILD_TESTS` | `ON` | Build the unit and torture tests. |
  | `PSMSGR_BUILD_TOOLS` | `ON` | Build `psmsgr-dump`. |
  | `PSMSGR_BUILD_BENCH` | `OFF` | Build `psmsgr-bench`, installed with the tools. `dev`, `dev-clang` and `armhf-release` turn it on. |
  | `PSMSGR_BUILD_EXAMPLES` | `OFF` | Build the C examples (`examples/c`), not installed or packaged. `dev`, `dev-clang`, `release` and `armhf-release` turn it on. |
  | `PSMSGR_SANITIZE` | empty | Sanitizer to enable: `address`, `undefined` or `thread`. |

- Packaging: CPack DEB for `armhf`, `amd64` and `arm64`, built in the
  trixie container, produces `libpsmsgr1`, `libpsmsgr-dev` and
  `psmsgr-tools`, each with its `/usr/share/doc/<package>/copyright`
  (machine-readable format, Apache-2.0). A plain `cmake --install`
  installs these three files too (on Linux; the Windows zip has one
  `copyright` at its top). The `release` preset's package is
  native: amd64 on x86-64, arm64 on AArch64.
  Installing the `.deb` is the supported deployment path on the BBB and
  on arm64 boxes.
  Package dependencies come from `dpkg-shlibdeps` (the container has
  `libc6:armhf` via multiarch for that) and are therefore trixie's.

## Python

`pyproject.toml` with the setuptools PEP 517 backend; it also holds the
pytest and ruff settings. Tests use pytest and need the built C library
(`PSMSGR_LIBRARY=<build>/libpsmsgr.so.1`). The layout tests also take
`tests/interop_helper` from the same build directory; they are skipped only
when `PSMSGR_LIBRARY` is unset.

`bindings/python/check.sh [build-dir [zip]]` (default `build/release`) is what
CI runs, in the build container: it builds the wheel, installs it into a
scratch directory, runs pytest against that, and then `ruff check` and
`ruff format --check`. Warnings fail the tests, including a
`ResourceWarning` from a handle a test forgot to close. The same script is
the Python check on Windows, in Git's `bash` (see *Windows*).

Given the Windows release zip, `check.sh` also builds the `py3-none-win_amd64`
wheel (`bdist_wheel --plat-name`), from the same sources plus the zip's
`psmsgr-1.dll` and `LICENSE`, and checks that the DLL in the wheel is the zip's,
byte for byte. On Linux the wheels stay in `<build-dir>/python/`; Windows
installs and tests that one (see *Windows*). Without the zip there is only the
`py3-none-any` wheel.

`tests/interop_helper.c` is built with the C tests but is not a CTest test.
`interop_helper layout` prints every size, offset and constant of the
public headers that the bindings mirror, and the bindings compare them, so
that a C layout change fails the binding tests instead of corrupting data.
That includes `<psmsgr/waitset.h>`'s `psmsgr_waitset_event` and
`PSMSGR_WAITSET_MAX`.
Its other commands make it the C agent of the interop suite
(`interop/README.md`).

## C#

SDK-style projects in `bindings/csharp/PsMsgr.slnx`. The library targets
`netstandard2.1` and `net10.0` (bindings.md). The test project must target a
concrete runtime: the current .NET LTS, with xUnit v3 on
Microsoft.Testing.Platform (`global.json` selects it for `dotnet test`, and
the LTS SDK where a newer one is installed too). Package versions are
pinned centrally in `Directory.Packages.props`, `nuget.config` names
nuget.org as the only source, and `Directory.Build.props` holds the common
settings, including `TreatWarningsAsErrors` and `EnforceCodeStyleInBuild`.
The tests and the smoke app use the `net10.0` build of the library, or the
`netstandard2.1` one with `-p:PsMsgrFramework=netstandard2.1`. The tests
point `PSMSGR_LIBRARY` at the built library, which also exercises the
`dlopen` preload path of `netstandard2.1` and the resolver of `net10.0`
(bindings.md), and take `tests/interop_helper` from the same build directory
(for the layouts, and as a writer in another process); they are skipped only
when `PSMSGR_LIBRARY` is unset.

`bindings/csharp/check.sh [build-dir [zip]]` (default `build/release`) is what
CI runs, in the build container: it builds the solution, runs the tests, checks
`dotnet format --verify-no-changes`, publishes `PsMsgr.AotSmoke` with Native
AOT for the host (`linux-x64` or `linux-arm64`) and runs it, runs it with the
JIT too, checks that a missing library, or a file that is not one, fails with
a readable message, and packs the library into `<build-dir>/csharp/nupkg/`.
The tests and the smoke app run against both builds of the library, and the
smoke app also with a relative `PSMSGR_LIBRARY` (it changes its working
directory after the first call), without the variable, and with
`libpsmsgr.a` linked in (`-p:PsMsgrStaticLibrary=<path>`). NuGet packages
are cached in `build/nuget` (`NUGET_PACKAGES` overrides it). The same script
is the C# check on Windows, in Git's `bash` (see *Windows*).

Given the Windows release zip, `check.sh` packs its `psmsgr-1.dll`
(`-p:PsMsgrWindowsLibrary=<path>`) and checks that the DLL in the package has
the same SHA-256. It then builds `PsMsgr.AotSmoke` against the package
(`-p:PsMsgrPackage=<version>`) as an application would: outside the
repository, with an empty NuGet cache and `PSMSGR_LIBRARY` unset. On Linux it
publishes that app for `win-x64`, self-contained, and checks that the same DLL
is beside the executable; Windows runs it (see *Windows*). Without the zip the
package has no DLL.

`bindings/csharp/PsMsgr.AotSmoke/` is a console app that calls every public
API, used only by `check.sh`.

## Go

A module in `bindings/go` with no dependencies; `go.mod` sets the minimum
Go version. The package links the C library through cgo, so the tests
build against a build of it: `CGO_CFLAGS=-I include`,
`CGO_LDFLAGS=-L <build>` and `LD_LIBRARY_PATH=<build>`. They take
`tests/interop_helper` (a writer in another process, and the waitset's
layout) from `$PSMSGR_BUILD_DIR`, and skip only those tests when it is
unset. The `WaitChan` tests run twice, with waitsets and with the thread
per reader that replaces them without `futex_waitv` (forced by a switch in
`export_test.go`); under `qemu-arm` both are the thread per reader.

`bindings/go/check.sh [build-dir [armhf-build-dir]]` (defaults
`build/release` and `build/armhf-release`) is what CI runs, in the build
container: `gofmt -l` (must be empty) and `go vet`, then the tests linked
dynamically, with `-race`, and linked statically (`psmsgr_static`; the
test binary must not need `libpsmsgr.so.1`), and the benchmarks for 100
iterations. The tests include runnable examples, and check that the hot
path allocates nothing. If the armhf build exists, the tests are also
cross-built for `linux/arm` (`GOARM=7`) and run under `qemu-arm`: 32-bit
ARM is where Go's struct alignment differs from C's. The Go build cache is
`build/go` (`GOCACHE` overrides it).

## Tests

The C unit tests use cmocka 2's current API: typed assertions
(`assert_int_*` for signed values, `assert_uint_*` for unsigned ones) and
nothing deprecated. Each test program is one CTest test; cmocka's
`CMOCKA_TEST_FILTER` selects tests by name (e.g. `wait_*`). Every test has
a fixture that creates and removes its channel directory. Assertions are
fatal, so a test asserts nothing while a helper thread it started can still
touch its stack. Result codes are checked with `assert_rc`, which prints
both codes with their `psmsgr_strerror` text. In ASan builds CTest sets
`ASAN_OPTIONS=allow_user_segv_handler=0`, so that a crash gets ASan's
report and stack trace instead of cmocka's signal handler.

Every test uses its own temporary directory as the channel `dir`, never
`/dev/shm`, so that tests can run in parallel.

### Unit (C; mirrored where relevant in the bindings)

- Name validation, and the options defaults and limits.
- Create, then reuse, with the generation carried across a writer restart.
- `MISMATCH`, and `RECREATE` → old file `RETIRED`, readers reattach.
- A second writer in the same process and in another process gets
  `WRITER_EXISTS`. The lock is released when the holder is killed with
  `SIGKILL`.
- Crash mid-publish: a slot left with an odd `seq` stays unreadable until
  the next publish rewrites it, and stale `.tmp` files are cleaned up.
- A lazy reader opened before the writer exists attaches after the first
  publish.
- `NODATA` before the first publish, `TOOSMALL` (with the length reported),
  `TOOBIG`, and `capacity == 0` heartbeat channels.
- `begin`/`commit`/`abort`, and `publish` during an open `begin`
  (`STATE`).
- Generation wrap: a test hook sets the generation near `UINT32_MAX`, and the
  test checks that 0 is skipped.
- `peek`: the timestamp is monotonic across publishes and close to
  `psmsgr_now_ns()`.
- `wait`: wakes on publish, times out, returns 0-timeout immediately, wakes
  on retire and on unlink, returns `NOTSUP` on `NO_NOTIFY` channels, and
  returns `INTR` when a signal arrives without `SA_RESTART`. Two publishes
  during one wait wake it; a recreate into
  `NO_NOTIFY` during a wait wakes it, and it returns `NOTSUP`.
- Waitset (`tests/test_waitset.c`): argument checks, `TOOBIG` and `STATE`
  on `add`; one-shot reports with token and generation, in registration
  order and `cap` at a time; wakes on publish, on an `add` while blocked,
  and on `wake` (sticky, and from another thread); `remove` while blocked,
  then closing the reader at once; `STATE` for a second waiting thread;
  timeouts and `INTR`; per-reader `NOTSUP` and `FORMAT`; follows a lazy
  attach, a retire and an orphaned file; two readers of one channel woken
  by one publish; and a race of `add`/`remove` against a waiting thread in
  which every registration ends exactly once. In `test_state_hooks.c`, a
  test hook makes `futex_waitv` fail with `ENOSYS` to check `NOTSUP` from
  `open`.
- `writer_alive` before open, during, after close, and after `SIGKILL`.
- Lock identity: `unlink` racing a second writer's open never produces two
  writers (fault-injection hook between `open` and `F_OFD_SETLK`).
- Orphans: `rm` the data file under an attached reader, then start a new
  writer. `writer_alive` and `wait` reattach the reader; `read`/`peek` alone
  keep the old value.
- Format minor mismatch → automatic recreate; `RECREATE` over an invalid
  file; `FORMAT` without it.
- `PSMSGR_INFO_ATTACHED` appears exactly once per attach.
- Symlinked channel or lock files are rejected (`O_NOFOLLOW`), and a missing
  `dir` gives `ENOENT`.
- Reader validation: fuzz the header (random bytes, extreme field values).
  Attach must fail with `FORMAT` and never crash.
- `psmsgr-dump` (`tests/test_dump.c`), run as a child process: usage errors,
  a missing channel, never published, published, `RETIRED`, a corrupt
  header (each §6.1 check, random bytes), a stale `latest` and odd `seq`,
  `--hex` and its cap, and `--watch` with and without `NO_NOTIFY`. Checks
  the exit code and key lines of the output. Under qemu the test runs the
  tool through the same emulator.
- `ENOSPC` from `posix_fallocate` on a size-limited tmpfs, where the
  environment allows mounting one.

### Torture (C)

`tests/test_torture.c`: one writer and N readers (threads *and* processes),
for a fixed duration. Each reader opens its own handle, so every reader has
its own mapping of the file.

- Each payload is `{generation, length, bytes derived from generation, CRC32}`,
  with a random length in `[0, capacity]`. A payload shorter than that
  12-byte frame is only the derived bytes.
- The writer mixes `publish`, `begin`/`commit` and, rarely, `begin` with a
  partial overwrite and `abort`. It starts just below the generation wrap.
- Every successful read MUST validate: the CRC is correct (for a short
  payload, the bytes match the ones derived from `info.generation`), the
  embedded generation equals `info.generation`, and the embedded length
  equals `info.length`.
- Per reader, the sequence of generations read and peeked MUST be
  non-decreasing as a wrapped sequence (`(int32_t)(g - prev) >= 0`), and so
  MUST the timestamps.
- `BUSY` is counted and reported, and must stay rare. It is not a hard
  threshold, because the rate depends on the machine.
- Variants cover `slot_count` 2 and 3, and capacities 16 B, 4 KiB and 1 MiB.
- Reader processes are forked while the test program is single-threaded,
  with `PR_SET_PDEATHSIG`, and report their counts through a pipe. On
  Windows a reader process is the test program in child mode, in the job
  that kills it with the test program (*Windows*). It gets the run's
  slots, capacity and duration from the environment, says when it is
  ready, and reports its counts through the pipe of its result. The
  deadline is set once every reader process is ready, and they start on an
  event, so that starting a process does not eat into a short run. A
  reader process that fails without reporting is a failure, not a hang:
  a child's pipe closes after its result.
- `PSMSGR_TORTURE_SECONDS` sets the duration per variant (default 1;
  fractions allowed). `docker/run.sh` passes it through. CTest's 300 s
  timeout still applies, so for long runs, run the binary directly. On the
  board, use `PSMSGR_TORTURE_SECONDS=60` (at 1 s the 1 MiB variants get
  only about 15 publishes): the 6 variants then take 6 minutes.
- **Fault injection.** A last test sets the hidden hook
  `psmi_test_skip_seq_recheck` (`src/internal.h`), which makes readers skip
  the second `seq` comparison, and MUST detect torn reads. Without this, a
  passing torture test would prove nothing. The hook is why the test links
  the static library.
- The CTest label is `torture`, not `unit`: `ctest -L torture` runs it, and
  `-LE torture` skips it. It still runs in every preset.

### Interop

`interop/` runs C, Python and C# on either side of a channel, each in its
own process. One agent per language (`tests/interop_helper`,
`interop/agent_py.py` with the installed wheel, and `interop/agent_cs/`
published with Native AOT) speaks the same small command-line protocol
through its binding: `write`, `read`, `wait`, `alive` and `payload-layout`,
one JSON result per line of stdout, and a session mode that keeps reader
handles open across commands on stdin. The payload is the motor-status
struct of c-api.md, with every field derived from its sequence number.
`interop/README.md` defines the protocol and the scenarios.

The pytest driver runs every writer language against every reader
language, the same one included (9 pairs), for: the last of several values
bit-exact; a lazy reader attaching exactly once; `wait` woken by a publish,
and `NOTSUP` on a `NO_NOTIFY` channel; `RECREATE` with another capacity and
payload type under an attached reader; a writer killed with `SIGKILL` and
replaced by one in another language; and a writer at 1 kHz for 2 s with a
polling and a waiting reader per language at once (one run per writer
language), checking every value read for consistency and the generations for
order. It also checks that `WRITER_EXISTS` and `MISMATCH` from another
language's channel map to each binding's exception or code, and that the
three agents agree on the struct's size and offsets.

The bindings' own tests stay single-language: the layout comparison with
`interop_helper layout`, and a C# test that uses `interop_helper write` as
the writer in another process.

### Examples

`examples/` holds a writer and a reader per language, written for people to
read; the interop agents are the test tools. They share the channel
`motor` and the payload of c-api.md's usage example, so that any writer
works with any reader. `examples/check.sh [build-dir]` (default
`build/release`), in the build container:

- builds the C examples in-tree, and standalone with `find_package(psmsgr)`
  against the build installed to a scratch prefix (the way an application
  builds), with `-Werror`;
- installs the Python wheel, and publishes the C# examples with Native AOT
  for the host, and on x86-64 hosts also for `linux-arm` (built, not run);
- runs every writer language against every reader language (9 pairs), plus
  the standalone C pair. Each reader starts before its writer, and its
  printed values must be ones the writer printed, in order;
- checks that each reader started after its writer exited reports its last
  value and `writer gone`, reports a live but silent writer as `stale`, and
  refuses a channel with another payload type (written by `interop_helper`),
  also when it is recreated with that type while the reader runs;
  and that a writer replaces that channel (`RECREATE`);
- runs `ruff check` and `ruff format --check` on `examples/python` with the
  binding's settings (`bindings/python/pyproject.toml`), and
  `dotnet format --verify-no-changes` on `examples/csharp/Examples.slnx`.

### Sanitizers

- ASan+UBSan on the unit and torture tests.
- TSan on the unit and torture tests. Any report is a bug. TSan cannot see
  the seqlock race itself, because each handle maps the file separately
  (state-channel.md §5.4); the torture test covers that. TSan cannot map
  its shadow memory with the ASLR entropy of current Ubuntu kernels
  (`vm.mmap_rnd_bits=32`), so the `tsan` preset runs with ASLR off:
  `PSMSGR_NO_ASLR=1 docker/run.sh cmake --workflow --preset tsan`, in CI
  too.

## Conventions

- Every source file starts with `SPDX-License-Identifier: Apache-2.0`.
- Formatting and linting are enforced in CI: `.clang-format` for C, `ruff`
  for Python, `gofmt` and `go vet` for Go (`bindings/go/check.sh`), and
  `.editorconfig` plus `dotnet format` for C# (in the `check.sh` of
  `bindings/csharp`, `interop` and `examples`; the build also fails on the
  style rules marked `warning`). The format job checks every
  C source in git, examples included. `.editorconfig`
  also sets encoding, line endings and indentation for every other file.
- The C check uses the build container's `clang-format`, because releases
  format differently. To reformat the tree:
  `docker/run.sh sh -c 'git ls-files -z "*.c" "*.h" "*.cpp" | xargs -0 clang-format -i'`.
- User-visible changes go into `CHANGELOG.md` (Keep a Changelog format).
- C header layouts are pinned with `_Static_assert(offsetof(...))`, matching
  the offset tables in state-channel.md.

## CI matrix

| Job | Purpose |
|---|---|
| x86-64, gcc + clang, ASan/UBSan, TSan | Main correctness gate. All jobs run in the build container. |
| Format | `clang-format --dry-run --Werror` on the C and C++ sources, in the build container. |
| AArch64 native runner (`ubuntu-24.04-arm`), `release` preset | Weakly ordered memory on real hardware: runs the torture test for 10 s per variant and prints its counters from CTest's `LastTest.log`, since CTest shows the output of passing tests only in verbose mode. x86 hides ordering bugs, and qemu-user on an x86 host keeps x86 ordering, so the armhf job cannot catch them. Uses the arm64 build of the same container image. Also runs `bindings/python/check.sh`, `bindings/csharp/check.sh`, `bindings/go/check.sh`, `interop/check.sh` and `examples/check.sh` (Native AOT for `linux-arm64`), the binding, interop and example tests on weakly ordered memory. |
| armhf cross build + tests under `qemu-arm` | Target ABI (32-bit atomics, alignment, 64-bit `time_t`) plus the `libatomic` check. |
| Go (x86-64) | `release` preset, and the `armhf-release` library (configure and build only), then `bindings/go/check.sh`: gofmt, go vet, the tests (dynamic, `-race`, static) and the tests for `linux/arm` under `qemu-arm`. |
| Python (x86-64) | `release` preset, then `bindings/python/check.sh`: binding tests against the installed wheel, and ruff. It also runs the `mingw-x64` preset and gives the check its zip, with the command of the release workflow, and keeps both wheels as an artifact. |
| C# (x86-64) | `release` preset, then `bindings/csharp/check.sh`: binding tests on .NET LTS, `dotnet format`, the Native AOT smoke below. It also runs the `mingw-x64` preset and gives the check its zip, with the command of the release workflow. Its `.nupkg` is not kept; the Windows job packs the one that is kept. |
| Interop (x86-64) | `release` preset, then `interop/check.sh`: the cross-language suite with the C agent, the Python agent on the installed wheel and the C# agent published with Native AOT for linux-x64, then ruff and `dotnet format`. Then `examples/check.sh` (see *Examples*). |
| C# Native AOT (in the C# job) | `dotnet publish` of `PsMsgr.AotSmoke` (`PublishAot=true`) with `TrimmerSingleWarn=false` (per-warning detail for library code) and IL2xxx/IL3xxx as errors (`TreatWarningsAsErrors`). Publish-time analysis only covers code the app reaches, so the smoke app MUST call every public API, including the generic helpers with a sample struct. Builds for linux-x64 and runs it, with each build of the library. |
| CPack | Build the `.deb` for armhf, amd64 and arm64 (in the AArch64 job), each kept as an artifact. |
| Windows cross (x86-64) | `mingw-x64` workflow preset in the build container: build with `-Werror`, the PE ABI check, and the zip as an artifact. |
| Windows (`windows-2025`) | `win-dev` and `win-release` workflow presets on the runner, with the torture test for 10 s per variant and its counters printed from `LastTest.log` as in the AArch64 job, then, on Windows, the C# check, the Python check (the oldest supported Python and the newest) and the Go check (Go 1.24). See *Windows*. |

## Releases

Pushing a `v<version>` tag runs `.github/workflows/release.yml` (it can
also be run by hand for an existing tag). In the build container it runs
the `release` and `armhf-release` workflow presets, `bindings/csharp/check.sh`
and `bindings/python/check.sh`. It also runs the `mingw-x64` workflow preset,
before these two checks, which get its zip, so that the `.nupkg` and the
Windows wheel carry `psmsgr-1.dll`. A
second job runs the `release` workflow
preset on an AArch64 runner (`ubuntu-24.04-arm`) for the arm64 `.deb`
packages, tests included. A third job, `.github/ci-passed.sh`, waits for the
`ci` run of the push to `main` that carried the tag's commit, and passes only
if that run did: this is the release gate. If the run failed or was cancelled
(the next push to `main` cancels it), or none appears within 5 minutes,
nothing is published, and the job's error says what to do. Once the other two
have passed, the first job creates the GitHub release for the tag: its notes
are the tag's section of `CHANGELOG.md`, and it carries the `.deb` packages for amd64, arm64 and armhf, the Windows zip,
the `.nupkg` and the two `.whl` files. The Go
binding is released by its own `bindings/go/v<version>` tag, from which
`go get` fetches it.

## On-target validation (before each release)

Run the torture test and `psmsgr-bench` on a real BeagleBone Black, with the
`performance` CPU frequency governor. `bench/README.md` describes the run.
The test fixture creates its channels under `$TMPDIR` (default `/tmp`),
which is not a tmpfs on the BeagleBoard.org image: run the unit tests and
the torture test on the board with `TMPDIR=/dev/shm`.
Record in the release notes, under "On-target measurements", the
benchmark's CSV output with its header lines. It covers the publish, read
and peek latency for 16 B, 256 B, 4 KiB and 64 KiB payloads, uncontended
and against a writer in another process (with the `BUSY` count), a
producer filling the payload and publishing it against filling it in place
through `begin`/`commit`, the wake-up latency of `wait` and of polling a
`NO_NOTIFY` channel, and the cost of `clock_gettime`, both through libc and
as a raw syscall. Note whether it ran under `chrt`. Also commit the CSVs
and the torture output to `bench/results/<date>-bbb-<commit>/`, the
baseline the next run compares against. There are no numeric targets yet; the current baseline is
`bench/results/2026-09-25-bbb-adea019/`; the last run, of 1.2.0 on a
BeagleBone Green, is `bench/results/2026-12-22-bbg-9dde5b4/`.

CI builds `psmsgr-bench` (in `dev`, `dev-clang` and `armhf-release`) but
never runs it: numbers from x86 or qemu mean nothing.

There is no on-target step for arm64 boxes: the AArch64 CI job (torture
test for 10 s per variant, bindings, interop, examples on real AArch64
hardware) is their release gate. Nor for Windows: the Windows CI job is
its release gate.

## Windows

Windows (state-channel.md §9) is built with **llvm-mingw**: clang, lld and
the UCRT, one pinned release (checked against its SHA-256). MSVC does
not build the library; it builds one test caller, the static-CRT one of the
`errno` test below.

- **Where:**
  - The build container gets the Linux-hosted llvm-mingw for the
    `x86_64-w64-mingw32` target, in `/opt/llvm-mingw` and off `PATH` (its
    `clang` would shadow Debian's), and cmocka built for it like the armhf
    one. `cmake/x86_64-w64-mingw32.cmake` is the toolchain file; the
    `LLVM_MINGW` environment variable points it at another install of the
    same release.
    The `mingw-x64` preset cross-builds there: the library, the tools and
    the tests (which it cannot run), the PE ABI check, and the zip. This is
    what ships.
  - The `win-dev` and `win-release` presets run on a Windows host with the
    same llvm-mingw release (its Windows-hosted build), CMake, Ninja, Git
    for Windows (whose `bash` runs the check scripts), the .NET SDK
    (LTS), Go (on `PATH`) and the MSVC build tools (Visual Studio's "Desktop development
    with C++", found with `vswhere`; configuring the tests fails without
    them). They build cmocka from the same pinned release through CMake.
    `docker/run.sh` cannot run them: on a Linux machine only `mingw-x64`
    runs.
- **Presets:**

  | Preset | Purpose |
  |---|---|
  | `mingw-x64` | `RelWithDebInfo` cross build in the container, `-Werror`, PE ABI check, zip. |
  | `win-dev` | Debug build with ASan+UBSan on a Windows host; the unit and torture tests. |
  | `win-release` | `RelWithDebInfo` on a Windows host; the unit and torture tests. The C#, Python and Go checks run against it. |

- **Build outputs:** `psmsgr-1.dll`, its import libraries `libpsmsgr.dll.a`
  (mingw) and `psmsgr.lib` (MSVC, made from the module-definition file by
  `llvm-dlltool`), the static `libpsmsgr.a` (for mingw toolchains only),
  `psmsgr-dump.exe`, the CMake package config and `psmsgr.pc`. The DLL's
  objects are compiled with `PSMSGR_BUILD` (`dllexport`); the static
  library's are compiled separately with `PSMSGR_STATIC`, which its CMake
  target also passes to its users, so that a program linking it exports
  nothing. A program that links it through `psmsgr.pc` passes
  `-DPSMSGR_STATIC` itself, selects the archive with the driver's `-static`
  (or names `libpsmsgr.a`), and takes its flags from `pkg-config --static`,
  whose `Libs.private` adds `-lbcrypt -lntdll`.
- **Flags:** the C11 and warning flags of *C library*, with `-Werror` in
  every preset. The ELF-only flags (`-fPIC`, `-fvisibility=hidden`, the
  version script, `relro`) don't apply; exports come from the module-definition
  file (c-api.md). The DLL is built with ASLR, DEP and high-entropy ASLR
  (lld's defaults) and Control Flow Guard (`-mguard=cf`). All code is
  compiled for CFG, but only the DLL links with it on: the test programs
  do not, since cmocka's `longjmp` to a `setjmp` site built without CFG is
  a fail-fast in a CFG image.
- **PE ABI check** (`cmake/CheckAbiPe.cmake`): with `llvm-readobj
  --coff-exports --coff-imports`, CI fails unless the DLL is
  `psmsgr-<major>.dll`, it exports exactly the symbols of
  `src/libpsmsgr.map` by name, the `PSMSGR_API` declarations are exactly
  those, and
  the DLL imports only from `KERNEL32`, `ADVAPI32`, `bcrypt`, `ntdll`,
  `api-ms-win-core-realtime-l1-1-1` (the clock, state-channel.md §9.6) and
  the UCRT's `api-ms-win-crt-*`: no `libgcc`, `libwinpthread`, `libunwind`
  or `libc++`, so the DLL needs nothing installed on a supported Windows.
  The `abidw` snapshots stay ELF-only; the struct layouts are the same as
  on x86-64 Linux (fixed-width fields and pointers only), and the C# and Python
  tests compare them with `interop_helper layout` on Windows too.
- **Tests:** the C unit and torture tests run on Windows, adapted:
  - Another process is the test binary itself, started with
    `CreateProcessW` in a child mode, in place of `fork`, and killed with
    `TerminateProcess` in place of `SIGKILL`. Torture reader processes are
    in a job object that kills them with the parent, in place of
    `PR_SET_PDEATHSIG`.
  - Channel directories are under `%TEMP%`.
  - Skipped on Windows, each with its reason: `INTR` (no signals), the
    tmpfs `ENOSPC` test, the recreate with two free descriptors (no
    descriptor limit to lower), the unlink out of address space (no
    `RLIMIT_AS`), and the
    symlink tests where the account cannot create symbolic links.
  - The files are read and written through views, as the library does
    (a view is not guaranteed coherent with `ReadFile`/`WriteFile`), and
    deleted with POSIX semantics, so the name goes at once as with
    `unlink`. A killed child's byte locks are released by the system at a
    time of its own after the process exits (`LockFileEx`), so killing one
    also waits, up to 5 s, until the channel's writer lock is free.
  - The PE ABI check does not run in `win-dev`: a sanitized DLL imports
    the sanitizer runtime.
  - `test_dump` starts `psmsgr-dump.exe` with `CreateProcessW` and reads
    its output with the CRLF line ends of a text-mode stdout as LF. A
    `--watch` run is ended with `TerminateProcess`, since there is no
    `SIGINT` to send a process that shares no console with the test, so its
    exit status is checked on Linux only. The tool runs in the test's
    kill-on-close job, and a watch run is stopped and reaped before
    anything is asserted. The test takes its own arguments from the UTF-16
    command line, so a non-ASCII build directory works. A Windows-only case
    checks that the tool reads the file the library opens: `sub ` names
    `sub`, while a verbatim `sub ` names another directory. The fixture
    removes the test directory by its verbatim path, so such a name goes
    with it even when a test fails.
  - Windows only:
    - `RECREATE` and `unlink` while another process maps the channel, and
      an open racing an `unlink` that is held between setting the deletion
      and closing the handle (a test hook): the reader stays unattached
      (`NODATA`), never `EACCES`. A writer open against a delete-pending
      file whose deleting handle stays open fails after 1 s with `EACCES`.
    - `writer_alive` on an empty lock file and after `TerminateProcess`.
    - The notify and wait cases below are in `tests/test_wait_win32.c`,
      which links the static library for its hooks.
    - Lost wake-ups: one writer and 8 waiter processes, each attached
      read-only through the library, which report readiness, counts and
      their exit codes to the parent; the parent fails the test on any
      child failure. A lost wake-up surfaces as a slice that ends in a
      timeout while `notify` has moved (the loop then returns `OK` late,
      never `TIMEOUT`). A slice can also time out a few microseconds after
      an increment whose `SetEvent` is still on its way, so the stress run
      counts only slices that time out at least 200 ms after `notify`
      moved past their value, from a test hook in which the writer stamps
      each increment; that count MUST be 0, and it never sees the shutdown
      increment. The exact proof is deterministic: hooks place a publish
      before the event's create, between the create and the re-check, and
      after the re-check, and each MUST wake the waiter without a
      timeout.
    - A second waiter opening the event a first one created, under the
      event's security descriptor.
    - A third party setting a waiter's event (a spurious wake-up, bounded),
      and a replacement of the channel without `RETIRED` while a third
      party holds the old file's event set: the orphan identity check
      still runs once per second, and the wait sees the new file's
      publishes.
    - The event name of a fixed identity and `notify` value, against a
      string in the test: the writer and the reader build the same one.
    - A reparse point (a symbolic link where the account can create one,
      and a junction) in place of each channel file (`ELOOP`).
    - The temporary file is uncompressed in a compressed `dir`.
    - `PSMSGR_DIR` with non-ASCII characters, against the same directory
      given as UTF-8, for a writer, a reader and `psmsgr-dump.exe`.
    - `psmsgr_waitset_open` returns `NOTSUP`.
    - The `errno` / last-error convention of c-api.md:
      `tests/test_errno_win32.c`, plain C, linked with `psmsgr-1.dll` and
      built twice. llvm-mingw's build shares the library's UCRT: `errno` and
      `GetLastError()` both hold the error. MSVC's, with `/MT` against
      `psmsgr.lib` (`test_errno_win32_mt`), has a static CRT: its own
      `errno` stays 0 and `GetLastError()` holds the error. The failures go
      through the library's cleanup: a writer open in a missing directory
      and over a directory, an unlink in a missing directory and while
      another handle denies delete sharing, and a peek of a directory
      (`ENOENT`, `EACCES`, `ELOOP`). The MSVC build's script
      (`tests/build_errno_mt.cmd`) takes its paths from the environment,
      so a non-ASCII path does not depend on the console's code page.
  - Leftover cleanup (5.1 step 3) also leaves
    `psmsgr.<name>.state.tmp.a.lock` alone, on Linux too.
- **C#:** the C# check on Windows (`bindings/csharp/check.sh`, by default on
  `build/win-release`) builds and tests the `net10.0` build against
  `psmsgr-1.dll` (with `PSMSGR_LIBRARY`, as on Linux), publishes
  `PsMsgr.AotSmoke` with Native AOT for `win-x64` and runs it, and checks
  the readable failure for a missing library. Formatting is checked on Linux
  only. The tests skip what Windows does not have: signals, waitsets
  (`WaitAsync` runs on its fallback, bindings.md) and file modes. Given the
  zip (in CI, the `mingw-x64` job's artifact), the check then packs the
  `.nupkg` that CI keeps and runs `PsMsgr.AotSmoke` from it (see *C#*): with
  `dotnet run`, self-contained, with Native AOT, and as a self-contained
  single file, with the DLL beside it and with the DLL inside it
  (`IncludeNativeLibrariesForSelfExtract`). Native AOT on Windows also needs
  the MSVC linker and the Windows SDK (the Visual Studio "Desktop
  development with C++" workload), which the runner image has and a Windows
  build host needs; the C library is not built with them.
- **Python:** the Python check on Windows (`bindings/python/check.sh`, by
  default on `build/win-release`) builds the wheel, installs it into a scratch
  directory and tests it against `psmsgr-1.dll` (with `PSMSGR_LIBRARY`, as on
  Linux), with the Python that `PYTHON` names (default `python`; it needs
  `pip`). It takes pinned pytest and setuptools from PyPI into a scratch
  environment. `ruff` runs on Linux only. The tests skip `fork`, `SIGALRM`
  and waitsets (`wait_async` runs on its fallback, bindings.md). Windows
  only: Ctrl+C as a console event, which a child process sends to a console
  of its own; loading from the package's directory; and, after every test,
  that no process still maps a channel file. Such a file can be removed, with
  its directory, but not truncated. Given the zip (in CI, the `mingw-x64` job's
  artifact), the check then installs the `py3-none-any` wheel into an
  environment of its own, with `PSMSGR_LIBRARY` unset, where the import must
  fail and name `pip install --force-reinstall`. It installs the Windows wheel
  over it with that command and exchanges a value. Last, it lets `pip` choose
  between the two wheels, without an index, and runs the tests again on the
  DLL it installed, without the ones that need `interop_helper`.
- **Go:** `bindings/go/check.sh`, by default on `build/win-release`, runs
  `go vet` and the tests with the preset's llvm-mingw as the C compiler:
  linked to `psmsgr-1.dll`, which is copied beside the test executable (also
  with `-race`), and linked statically, where the import table
  (`llvm-readobj`) must not name it; and the benchmarks for 100 iterations.
  `gofmt` checks the Windows files on Linux. The tests skip only what needs
  waitsets (`WaitChan` runs on its fallback, bindings.md). Windows-only
  tests cover the translation of every `errno` the library returns, failing
  calls with `EACCES`, `ELOOP` and `EINVAL`, and the missing default
  directory.
- **Not on Windows yet:** `interop/`, the check of `examples/` and
  `psmsgr-bench`.
- **Release zip:** `psmsgr-<version>-win-x64.zip` holds
  `bin/psmsgr-1.dll`, `bin/psmsgr-dump.exe`, the libraries of *Build
  outputs* under `lib/`, `include/psmsgr/`, `lib/cmake/psmsgr/`,
  `lib/pkgconfig/psmsgr.pc` and the copyright file, `copyright`, at its
  top, with no directory around them. It is CPack's ZIP package of the
  `mingw-x64` preset (one archive of every component), with the DLL and
  the tool stripped by llvm-mingw's `llvm-strip`. Its post-build script,
  `cmake/CheckWinZip.cmake`, fails the package unless the zip holds
  exactly these files, the DLL and the tool are x64 PE files with no
  symbol table and no debug sections, and the DLL passes the PE ABI
  check. A zip entry's time has no zone, and PowerShell's `Expand-Archive`
  reads it as local time, so the entries carry the day before the last
  commit's time (`SOURCE_DATE_EPOCH`, unless the environment sets it): in
  the past in every zone, where the packing time would be up to 12 hours
  ahead west of UTC and newer than a consumer's build outputs.
  The `.nupkg` and the Windows wheel carry the same `psmsgr-1.dll`
  (bindings.md).
