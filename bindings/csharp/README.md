# ps-msgr for C#

`PsMsgr` is a P/Invoke binding of `libpsmsgr`: state channels publish the
latest value of a payload from one writer to many readers through shared
memory. It has no dependencies and two builds, both also for Native AOT apps:
`netstandard2.1`, for .NET Core 3.x and .NET 5+ on Linux, and `net10.0`, for
Linux and Windows (x64). Mono is not supported. The interface
is specified in [`spec/bindings.md`](../../spec/bindings.md).

## Install

Reference the package, `PsMsgr.<version>.nupkg` from the
[GitHub release](https://github.com/ps-solucoes/ps-msgr/releases). It is not
published to nuget.org: put it in a directory and name that as a package
source.

```xml
<PackageReference Include="PsMsgr" Version="x.y.z" />
```

The binding needs the C library:

- **Windows** (.NET 10+ apps): the package carries it, `psmsgr-1.dll`.
  Building or publishing for `win-x64` puts it beside the executable, also
  when publishing on Linux, or inside a single file published with
  `IncludeNativeLibrariesForSelfExtract`.
- **Linux:** install the `libpsmsgr1` package on the target
  (`libpsmsgr.so.1`).

With a reference to the project instead of the package, on Windows also put
`psmsgr-1.dll` from `psmsgr-<version>-win-x64.zip` beside the executable.

At the first call, `PsMsgr` loads `libpsmsgr.so.1` through the normal
library search path, or the application's `psmsgr-1.dll`. To use another
copy, such as a build tree, set `PSMSGR_LIBRARY` to its path:

```sh
export PSMSGR_LIBRARY=$PWD/build/release/libpsmsgr.so.1
```

If the library is missing, or its major version differs, or its minor
version is older than the binding needs (1.1), the first call throws a
`TypeInitializationException` whose inner exception says what is wrong.

## Usage

On Windows, set `PSMSGR_DIR` or pass a directory to both `Open` calls first:
there is no default (see *Windows* below).

```csharp
using System.Runtime.InteropServices;
using PsMsgr;

const uint MotorStatusV1 = 0x0001_0001; // schema 1, version 1 (payload_type)

// Writer
using (var w = StateWriter.Open("motor", new StateOptions(24) { PayloadType = MotorStatusV1 }))
    w.Publish(new MotorStatus { Sequence = 1, SpeedRpm = 1500f, CurrentA = 2.5f, TemperatureC = 41f });

// Reader: may start before the writer
using (var r = StateReader.Open("motor"))
{
    uint seen = 0;
    while (true)
    {
        if (!r.Wait(seen, TimeSpan.FromMilliseconds(500)))
            continue; // 0.5 s without a change
        if (!r.TryRead(out MotorStatus status, out StateInfo info)) // copies straight into the struct
            continue;
        if (info.Attached) // a new channel file: check its type, then read again
        {
            if (r.Describe() is { } desc && desc.PayloadType != MotorStatusV1)
                throw new InvalidDataException("unexpected payload type");
            continue;
        }
        seen = info.Generation;
        Console.WriteLine($"{status.Sequence} {status.SpeedRpm}");
    }
}

// Mirrors the C struct motor_status: same fields, same natural alignment,
// 24 bytes (padded to the 8-byte alignment of Sequence).
[StructLayout(LayoutKind.Sequential)]
struct MotorStatus
{
    public ulong Sequence;
    public float SpeedRpm;
    public float CurrentA;
    public float TemperatureC;
}
```

[`examples/csharp/`](../../examples/csharp/) has the complete programs,
which work with the C and Python examples: a writer at a steady rate, a
reader that tells a stale writer from a dead one, Ctrl-C, and Native AOT
publishing for the BeagleBone Black.

- Payloads are plain structs: `Publish<T>` and `TryRead<T>` copy the raw
  `sizeof(T)` bytes of any `unmanaged` struct. Declare it with
  `[StructLayout(LayoutKind.Sequential)]` (and `Pack` if the C side packs)
  to match the C definition. `TryRead<T>` throws a `PsMsgrException` with
  code `Mismatch` if the payload has another length.
- For bytes: `Publish(ReadOnlySpan<byte>)`, `TryRead(Span<byte>, out info)`
  (no allocation) and `Read(out info)` (returns a copy). Reads return
  `false` or `null` while there is no value.
- Zero-copy publish: `using var scope = w.Begin();` write into
  `scope.Buffer`, then `scope.Commit(length)`. Disposing the scope without a
  commit aborts it. It pays off only when the value is built in
  `scope.Buffer` and is a few KiB or larger; otherwise use `Publish`.
- `TryPeek` returns the generation, length and timestamp without copying.
  `info.Age` is the value's age on the library's clock (`Clock.NowNs()`).
- `Wait` takes a `CancellationToken`; `Timeout.InfiniteTimeSpan` waits
  indefinitely.
- `await r.WaitAsync(seen, timeout, token)` waits the same way without
  blocking a thread per reader: one background thread per 127 waiting
  readers completes the tasks (libpsmsgr waitsets, Linux 5.16; on older
  kernels and on Windows each pending wait blocks a thread of its own, reused
  by the next wait and ended after 10 s idle). A value that changed already
  gives a completed task, so a read/await loop does not yield while the
  writer stays ahead: add `await Task.Yield()` where other work must run in
  between.
- Channels live in `/dev/shm` unless `StateOptions.Directory` (or the
  `directory` argument) or `$PSMSGR_DIR` says otherwise. Windows has no
  default.
- Errors throw `PsMsgrException` (an `IOException`); `Code` is the library's
  result code, `Errno` the system error for `PsMsgrError.Sys`. `Busy` is
  transient: retry.

## Correct use

- **Never use the value of a result with `Attached` set.** It is the first one
  from a new channel file. Check `Describe()`'s `PayloadType`, discard the
  value and read again, as above. The flag comes once: if `TryPeek` gets it,
  check there. `null` from `Describe()` means no data yet, not a wrong type
  ([why](../../spec/state-channel.md#61-attach-lazy)).
- **A reader that only polls** (`TryRead`, `Read` or `TryPeek`, never a wait)
  reads `IsWriterAlive` now and then, in any case when the value ages
  (`info.Age`) or there is none. Otherwise it can stay for good on a channel
  file that was deleted or replaced
  ([why](../../spec/state-channel.md#62-retire-check)).
- **Don't fork while a writer is open** (Linux). A child that doesn't exec keeps
  the writer lock until it ends, even if the parent disposes the writer or dies
  ([why](../../spec/state-channel.md#4-writer-exclusivity)). `Process.Start` is
  fine; only native code can get this wrong.
- **To stop a wait, end it, then dispose the reader.** Cancel its token, then
  await the task or join the thread: `WaitAsync` and `Wait` end with
  `OperationCanceledException`, unless a change or the timeout still comes in
  within 100 ms.
- **Use one handle per thread.** While a thread is in `Wait` or `IsWriterAlive`,
  or a `WaitAsync` is pending, any other call on that reader but `Dispose`
  throws `InvalidOperationException`. This is not a lock: a read already in
  progress when another thread's wait starts isn't noticed, and can crash the
  process.
- **Any thread may `Dispose` a reader or a writer at any time.** A call in
  progress returns its result or throws `ObjectDisposedException`, a wait within
  100 ms. Only a `WriteScope.Buffer` must not be in use when its writer is
  disposed.

## Windows

Windows 11 24H2 and later, or Windows Server 2025, x64, in .NET 10+ apps.

- **The channel directory is required:** `StateOptions.Directory` and the
  `directory` argument, or `PSMSGR_DIR`. Without one, opening fails with
  `Inval`. It must exist, on a local NTFS volume.
- **Empty it at every boot, before any process opens a channel.** Channels
  are ordinary files there and survive a reboot, and after a power loss one
  can hold a torn value that passes every check.
- Access control is the directory's ACL; `StateOptions.Mode` is validated,
  then ignored.
- After a crash, the writer lock can stay held for a few seconds: retry
  `WriterExists` when restarting a writer.

The details are in
[`spec/state-channel.md`, section 9](../../spec/state-channel.md#9-windows).

## Native AOT

The library is Native AOT compatible: blittable P/Invoke signatures, no
reflection, and generic helpers constrained to `unmanaged`. CI publishes a
smoke app that calls every public API with zero trim or AOT warnings.
32-bit ARM (the BeagleBone Black) is a Native AOT target since .NET 9.

An AOT app can link the static library into its executable, so that no
`libpsmsgr.so.1` needs deploying:

```xml
<ItemGroup>
  <DirectPInvoke Include="libpsmsgr.so.1" />
  <NativeLibrary Include="/usr/lib/arm-linux-gnueabihf/libpsmsgr.a" />
</ItemGroup>
```

`libpsmsgr.a` comes with `libpsmsgr-dev`. `PSMSGR_LIBRARY` has no effect
then in a .NET 10+ app. An older one still loads the file it names, although
the calls go to the linked copy, and the first call fails if it cannot.

Both the dynamic and the static build run on the BeagleBone Black
([on-target results](../../bench/results/2026-09-24-bbb-bindings-ebc2ba0/REPORT.md)).

## Development

The tests run against a build of the C library. In the build container:

```sh
docker/run.sh cmake --workflow --preset release
docker/run.sh bindings/csharp/check.sh
```

`check.sh` builds the solution, runs the xUnit tests with `PSMSGR_LIBRARY`
pointing at `build/release`, checks `dotnet format --verify-no-changes`,
publishes and runs the Native AOT smoke app, and packs the library into
`build/release/csharp/nupkg/`. For a package with `psmsgr-1.dll`, run the
`mingw-x64` preset too and give `check.sh` the build directory and the zip:

```sh
docker/run.sh cmake --workflow --preset mingw-x64
docker/run.sh bindings/csharp/check.sh build/release build/mingw-x64/*.zip
```

On a Windows host, run it in Git's `bash` after
`cmake --workflow --preset win-release`; it tests `build/win-release`.
