# ps-msgr

Inter-process state exchange for embedded Linux, with a primary target of
the BeagleBone Black. The core is one C library (`libpsmsgr`) with thin
Python, C# and Go bindings.

**State channels** publish the latest value of an opaque payload from one
writer to many readers through a shared-memory file in `/dev/shm`:

- Lock-free reads that never see a torn value.
- No syscalls on the hot path.
- Generation and timestamp without copying the payload (`peek`).
- Optional blocking `wait`, also for many readers at once from one thread
  (waitset, Linux 5.16).
- Readers can start before the writer.

Status: the C library with state channels, `psmsgr-dump`, `psmsgr-bench`,
the Python binding and the C# binding are implemented and tested by CI in the
build container (x86-64, arm64, and armhf under qemu). Releases ship `.deb`
packages for amd64, arm64 and armhf (Debian trixie). The C library,
`psmsgr-dump` and the C#, Python and Go bindings also run on Windows (11 24H2
and later, Server 2025, x64); releases ship a zip, and the C# package and the
Python wheel for Windows carry the DLL.
On a BeagleBone Black (1.0.0) and a BeagleBone Green (1.2.0), the C library
passed the torture test and was benchmarked
([`bench/results/2026-09-25-bbb-adea019/`](bench/results/2026-09-25-bbb-adea019/),
[`bench/results/2026-12-22-bbg-9dde5b4/`](bench/results/2026-12-22-bbg-9dde5b4/)).
On the Black, the bindings, the interop suite and the examples ran, with one
timing-sensitive interop test failing
([`bench/results/2026-09-24-bbb-bindings-ebc2ba0/`](bench/results/2026-09-24-bbb-bindings-ebc2ba0/REPORT.md)).
The Go binding is tested in the build container (x86-64, and linux/arm
under qemu) and passed its tests on the board
([`bench/results/2026-09-25-bbb-go-803cba5/`](bench/results/2026-09-25-bbb-go-803cba5/REPORT.md)).
See [`spec/`](spec/README.md).

| Directory | Contents |
|---|---|
| `spec/` | Channel format, protocol, APIs, build and test requirements |
| `include/`, `src/`, `tests/`, `cmake/` | `libpsmsgr`: headers, implementation, C tests, build support |
| `tools/` | `psmsgr-dump`: inspect a channel |
| `bench/` | `psmsgr-bench`: latency on the target ([how to run it](bench/README.md)) |
| `bindings/python/` | `ps_msgr`: ctypes binding ([usage](bindings/python/README.md)) |
| `bindings/csharp/` | `PsMsgr`: P/Invoke binding, Native AOT compatible ([usage](bindings/csharp/README.md)) |
| `bindings/go/` | `psmsgr`: cgo binding, optionally linked statically ([usage](bindings/go/README.md)) |
| `examples/` | A writer and a reader in C, Python and C#, all on one channel ([how to run them](examples/README.md)) |
| `docker/` | Build container and `run.sh` |

**Before you use it**, read *Correct use*, a short list of rules that the
library doesn't enforce, for your language:
[C](spec/c-api.md#correct-use), [Python](bindings/python/README.md#correct-use),
[C#](bindings/csharp/README.md#correct-use) or
[Go](bindings/go/README.md#correct-use).

## Building

All builds run in a Debian trixie container (`docker/build.Dockerfile`),
the same one CI uses. `docker/run.sh` builds the image on first use and runs
a command in it with the repository mounted:

```sh
docker/run.sh cmake --workflow --preset dev            # host: debug, ASan+UBSan, tests
docker/run.sh cmake --workflow --preset release        # host .debs (amd64, or arm64 on an AArch64 host)
PSMSGR_NO_ASLR=1 docker/run.sh cmake --workflow --preset tsan  # ThreadSanitizer (needs ASLR off)
docker/run.sh cmake --workflow --preset armhf          # BeagleBone Black: tests under qemu
docker/run.sh cmake --workflow --preset armhf-release  # + libpsmsgr1, -dev and psmsgr-tools .debs
docker/run.sh bindings/python/check.sh                 # Python binding, after the release preset
docker/run.sh bindings/csharp/check.sh                 # C# binding, after the release preset
docker/run.sh bindings/go/check.sh                     # Go binding, after the release preset
docker/run.sh examples/check.sh                        # examples, after the release preset
```

Presets: `dev`, `dev-clang`, `tsan`, `release`, `armhf`, `armhf-release` and
`mingw-x64` (the Windows zip); on a Windows host, `win-dev` and `win-release`.
See [`spec/build-and-test.md`](spec/build-and-test.md).

License: Apache-2.0.
