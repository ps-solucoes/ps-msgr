# ps-msgr for Python

`ps_msgr` is a `ctypes` binding of `libpsmsgr`: state channels publish the
latest value of a payload from one writer to many readers through shared
memory. Pure Python, no dependencies, Python 3.11 or later, on Linux and
Windows (x64). The interface is specified in
[`spec/bindings.md`](../../spec/bindings.md).

## Install

The binding needs the C library. On Windows the wheel carries it: see
[*Windows*](#windows). On Linux it is `libpsmsgr.so.1`: on the target, install
the `libpsmsgr1` package. Then install the binding in a virtual environment
(Debian doesn't let `pip` install into the system Python; there
`python3 -m venv` needs the `python3-venv` package):

```sh
python3 -m venv .venv
.venv/bin/pip install bindings/python
```

and run programs with `.venv/bin/python`. Installing from the source tree
fetches `setuptools` and needs network; on an offline target, install
the wheel instead, `ps_msgr-<version>-py3-none-any.whl` of the
[GitHub release](https://github.com/ps-solucoes/ps-msgr/releases) (see
[`examples/README.md`](../../examples/README.md)).

At import, `ps_msgr` loads `libpsmsgr.so.1` through the normal library
search path, on Windows the `psmsgr-1.dll` inside the package. To use another
copy, such as a build tree, set `PSMSGR_LIBRARY` to its path:

```sh
export PSMSGR_LIBRARY=$PWD/build/release/libpsmsgr.so.1
```

The import fails with an `ImportError` if the library is missing or its
major version differs, or its minor version is older than the binding needs
(1.1).

## Usage

On Windows, set `PSMSGR_DIR` or pass `directory=` to both classes first: there
is no default (see [*Windows*](#windows)).

```python
import ctypes

from ps_msgr import StateReader, StateWriter


class MotorStatus(ctypes.Structure):
    """Mirrors the C `struct motor_status`: same fields, same natural alignment."""

    _fields_ = [
        ("sequence", ctypes.c_uint64),
        ("speed_rpm", ctypes.c_float),
        ("current_a", ctypes.c_float),
        ("temperature_c", ctypes.c_float),
    ]


MOTOR_STATUS_V1 = 0x0001_0001  # schema 1, version 1 (payload_type)

# Writer
with StateWriter("motor", ctypes.sizeof(MotorStatus), payload_type=MOTOR_STATUS_V1) as w:
    w.publish(memoryview(MotorStatus(1, 1500.0, 2.5, 41.0)))

# Reader: may start before the writer
with StateReader("motor") as r:
    status, seen = MotorStatus(), 0
    while True:
        if not r.wait(seen, timeout=0.5):
            continue  # 0.5 s without a change
        info = r.read_into(memoryview(status))  # copies straight into the struct
        if info is None:
            continue
        if info.attached:  # a new channel file: check its type, then read again
            desc = r.describe()
            if desc is not None and desc.payload_type != MOTOR_STATUS_V1:
                raise RuntimeError("unexpected payload type")
            continue
        seen = info.generation
        print(status.sequence, status.speed_rpm)
```

[`examples/python/`](../../examples/python/) has the complete programs,
which work with the C and C# examples: a writer at a steady rate, a reader
that tells a stale writer from a dead one, and Ctrl-C.

- Payloads are plain C structs mirrored with `ctypes.Structure`: declare the
  same fields in the same order and ctypes lays them out like the C compiler
  does. Pass `memoryview(obj)` to `publish()` and `read_into()`; with
  `read()`, use `MotorStatus.from_buffer_copy(snapshot.data)`.
- `read()` returns a `Snapshot` with a copy of the value; `read_into(buf)`
  copies into a `bytearray` or writable `memoryview` without allocating.
  Both return `None` while there is no value.
- `peek()` returns the generation, length and timestamp without copying.
  `info.age_ns` is the value's age on the library's clock (`now_ns()`).
- `wait()` releases the GIL while it blocks. Ctrl-C raises
  `KeyboardInterrupt` as usual (on Windows within about 100 ms).
- `await r.wait_async(seen, timeout=0.5)` is `wait()` for `asyncio`. One
  daemon thread waits for up to 127 readers (on Windows and on kernels before
  5.16, a thread per wait instead, reused by the next wait and ended after
  10 s idle), so many readers need no thread each. Starting, cancelling or
  closing a wait can block the loop while that thread scans its readers
  (attaching channels).
- Channels live in `/dev/shm` unless `directory=` or `$PSMSGR_DIR` says
  otherwise. Windows has no default.
- Errors raise `PsMsgrError` (an `OSError`) or one of its subclasses; `code`
  is the library's result code.

## Correct use

- **Never use the value of a result with `attached` set.** It is the first one
  from a new channel file. Check `describe().payload_type`, discard the value
  and read again, as above. The flag comes once: if `peek()` gets it, check
  there. `None` from `describe()` means no data yet, not a wrong type
  ([why](../../spec/state-channel.md#61-attach-lazy)).
- **A reader that only polls** (`read()`, `read_into()` or `peek()`, never a
  wait) calls `writer_alive()` now and then, in any case when the value ages
  (`info.age_ns`) or there is none. Otherwise it can stay for good on a channel
  file that was deleted or replaced
  ([why](../../spec/state-channel.md#62-retire-check)).
- **Don't fork while a writer is open** (Linux). The child keeps the writer
  lock until it ends, even if the parent closes the writer or dies
  ([why](../../spec/state-channel.md#4-writer-exclusivity)). Start the children
  first, or use `multiprocessing`'s `spawn` or `forkserver`: its default is
  `fork` up to Python 3.13. `subprocess` is fine.
- **To stop a wait, end it, then close the reader.** `wait_async()`: cancel its
  task and await it. `wait()`: give it a timeout, check a flag between waits,
  and join the thread.
- **Use one handle per thread.** While a thread is in `wait()` or
  `writer_alive()`, or a `wait_async()` is pending, any other call on that
  reader but `close()` raises `RuntimeError`. This is not a lock: a `read()`
  already in progress when another thread's wait starts isn't noticed, and can
  crash the process.
- **Any thread may `close()` a reader or a writer at any time.** A call in
  progress returns its result or raises `ValueError`, a `wait()` within about
  100 ms. (On a free-threaded Python, not during `publish()`, a read, `peek()`
  or `describe()`.)
- **A signal handler must not use the reader its own thread is waiting on, nor
  close it:** `close()` can deadlock there. To stop the wait, raise from the
  handler, or set a flag and check it between waits with a timeout. Close the
  reader after the wait.

## Windows

Windows 11 24H2 and later, or Windows Server 2025, with a 64-bit (x64)
Python. Download `ps_msgr-<version>-py3-none-win_amd64.whl` from the
[GitHub release](https://github.com/ps-solucoes/ps-msgr/releases): it carries
the C library, `psmsgr-1.dll`, and needs nothing else. In PowerShell:

```powershell
py -m venv .venv  # python -m venv .venv if there is no py
.venv\Scripts\pip install ps_msgr-x.y.z-py3-none-win_amd64.whl
```

and run programs with `.venv\Scripts\python`. Installed from the source tree
or from the `py3-none-any` wheel, the binding has no DLL: set `PSMSGR_LIBRARY`
to the path of `bin\psmsgr-1.dll` from the release's
`psmsgr-<version>-win-x64.zip`. To replace it with the Windows wheel, use
`pip install --force-reinstall`: without that, `pip` keeps what is installed,
because the version is the same.

Close the programs that use `ps_msgr` before you reinstall or upgrade it, or
`pip` leaves the old DLL behind in a `~s_msgr` folder.

- **The channel directory is required:** `directory=` or `PSMSGR_DIR`.
  Without one, opening raises `PsMsgrError` with code `INVAL`. It must exist,
  on a local NTFS volume.
- **Empty it at every boot, before any process opens a channel.** Channels
  are ordinary files there and survive a reboot, and after a power loss one
  can hold a torn value that passes every check.
- Access control is the directory's ACL; `mode` is validated, then ignored.
- After a crash, the writer lock can stay held for a few seconds: retry
  `WriterExistsError` when restarting a writer.

The details are in
[`spec/state-channel.md`, section 9](../../spec/state-channel.md#9-windows).

## Development

The tests run against a build of the C library. In the build container:

```sh
docker/run.sh cmake --workflow --preset release
docker/run.sh bindings/python/check.sh
```

`check.sh` builds and installs the wheel into a scratch directory, runs
pytest against it with `PSMSGR_LIBRARY` pointing at `build/release`, and
runs `ruff check` and `ruff format --check`.

On a Windows host, run it in Git's `bash` after
`cmake --workflow --preset win-release`; it tests `build/win-release` with
the Python that `PYTHON` names (default `python`), and takes pytest from PyPI.

For the Windows wheel too, give it the release zip, from the `mingw-x64` preset
or a release. The wheels are then in `build/release/python/`:

```sh
docker/run.sh cmake --workflow --preset mingw-x64
docker/run.sh bindings/python/check.sh build/release build/mingw-x64/psmsgr-*-win-x64.zip
```
