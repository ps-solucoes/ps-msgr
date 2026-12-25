# ps-msgr for Go

`psmsgr` is a cgo binding of `libpsmsgr`: state channels publish the latest
value of a payload from one writer to many readers through shared memory.
Go 1.24 or later (trixie ships 1.24), on Linux and on Windows (x64), no
dependencies. The interface is specified in
[`spec/bindings.md`](../../spec/bindings.md).

## Install

```sh
go get github.com/ps-solucoes/ps-msgr/bindings/go/psmsgr
```

The package links `libpsmsgr` at build time, like a C program. For Windows,
see [below](#windows). On Linux, building needs cgo and the `libpsmsgr-dev`
package (headers, `libpsmsgr.so`, `libpsmsgr.a`), and the executable needs
`libpsmsgr.so.1` (the `libpsmsgr1` package) at run time. For a library that
isn't installed, such as a build tree, point cgo and the loader at it:

```sh
export CGO_CFLAGS="-I$PWD/include" CGO_LDFLAGS="-L$PWD/build/release"
export LD_LIBRARY_PATH=$PWD/build/release   # at run time
```

The build tag `psmsgr_static` links `libpsmsgr.a` into the executable
instead, which then needs nothing but glibc on the device:

```sh
go build -tags psmsgr_static
```

Unlike the Python and C# bindings, the package doesn't read
`PSMSGR_LIBRARY`: the dynamic linker loads the library before any Go code
runs. `LD_LIBRARY_PATH` does that job.

## Windows

Windows 11 24H2 and later, or Windows Server 2025, x64. Building needs:

- a MinGW C compiler for the UCRT:
  [llvm-mingw](https://github.com/mstorsjo/llvm-mingw/releases)
  (`llvm-mingw-<date>-ucrt-x86_64.zip`) or MSYS2's
  `mingw-w64-ucrt-x86_64-gcc`. cgo does not take MSVC;
- `psmsgr-<version>-win-x64.zip` from the
  [GitHub release](https://github.com/ps-solucoes/ps-msgr/releases).

With both unpacked, in PowerShell:

```powershell
$env:PATH = "C:\llvm-mingw\bin;$env:PATH"  # Go runs its gcc
$env:CGO_CFLAGS = "-IC:\psmsgr\include"    # a path with a space: "'-IC:\my libs\include'"
$env:CGO_LDFLAGS = "-LC:\psmsgr\lib"
go build
copy C:\psmsgr\bin\psmsgr-1.dll .         # beside the executable
```

Windows looks for `psmsgr-1.dll` beside the executable, then on `PATH`;
without it the program does not start. `go run` and `go test` put the
executable in a temporary directory, so they need `C:\psmsgr\bin` on `PATH`.
`go build -tags psmsgr_static` needs no DLL.

At run time:

- **The channel directory is required:** `WriterOptions.Dir` and the `dir`
  argument, or `PSMSGR_DIR`. Without one, opening fails with `ErrInval`. It
  must exist, on a local NTFS volume.
- **Empty it at every boot, before any process opens a channel.** Channels
  are ordinary files there and survive a reboot, and after a power loss one
  can hold a torn value that passes every check.
- Access control is the directory's ACL; `WriterOptions.Mode` is validated,
  then ignored.
- After a crash, the writer lock can stay held for a few seconds: retry
  `ErrWriterExists` when restarting a writer.
- Each pending `WaitChan` blocks a thread.

The details are in
[`spec/state-channel.md`, section 9](../../spec/state-channel.md#9-windows).

On Linux, llvm-mingw's Linux build cross-builds for Windows:

```sh
CGO_ENABLED=1 GOOS=windows GOARCH=amd64 CC=x86_64-w64-mingw32-clang \
    CGO_CFLAGS="-I$HOME/psmsgr/include" CGO_LDFLAGS="-L$HOME/psmsgr/lib" go build
```

## Usage

On Windows, set `PSMSGR_DIR` or pass a directory to both opens first: there
is no default.

```go
import "github.com/ps-solucoes/ps-msgr/bindings/go/psmsgr"

const MotorStatusV1 = 0x0001_0001 // schema 1, version 1 (payload type)

// Mirrors the C struct motor_status: same fields, same offsets, 24 bytes.
// The padding field is needed on 32-bit ARM, where Go aligns a uint64 to
// 4 bytes but C to 8; without it the struct is 20 bytes there.
type MotorStatus struct {
	Sequence     uint64
	SpeedRpm     float32
	CurrentA     float32
	TemperatureC float32
	_            uint32
}

// Writer
w, err := psmsgr.OpenWriter("motor", 24, &psmsgr.WriterOptions{PayloadType: MotorStatusV1})
if err != nil {
	return err
}
defer w.Close()
status := MotorStatus{Sequence: 1, SpeedRpm: 1500, CurrentA: 2.5, TemperatureC: 41}
if _, err := psmsgr.PublishValue(w, &status); err != nil {
	return err
}

// Reader: may start before the writer
r, err := psmsgr.OpenReader("motor", "")
if err != nil {
	return err
}
defer r.Close()
var seen uint32
for {
	changed, err := r.Wait(ctx, seen, 500*time.Millisecond) // false after 0.5 s without a change
	if err != nil {
		return err
	}
	if !changed {
		continue
	}
	var s MotorStatus
	info, ok, err := psmsgr.ReadValue(r, &s) // copies straight into the struct
	if err != nil {
		return err
	}
	if !ok {
		continue
	}
	if info.Attached { // a new channel file: check its type, then read again
		desc, ok, err := r.Describe()
		if err != nil {
			return err
		}
		if ok && desc.PayloadType != MotorStatusV1 {
			return errors.New("unexpected payload type")
		}
		continue
	}
	seen = info.Generation
	fmt.Println(s.Sequence, s.SpeedRpm)
}
```

- Payloads are plain structs: `PublishValue` and `ReadValue` copy the raw
  `unsafe.Sizeof` bytes of any type without pointers (they refuse others
  with `ErrInval`). Use fixed-width fields (`int32`, not `int`) and explicit
  padding, so that the layout matches the C definition on every
  architecture. `ReadValue` fails with `ErrMismatch` if the payload has
  another length.
- For bytes: `Publish([]byte)`, and `Read(dst)`, which appends the value to
  `dst` like `append`: reusing the result (`buf, info, ok, err =
  r.Read(buf[:0])`) reads without allocating.
- Zero-copy publish: `PublishFunc(func(buf []byte) (int, error))` builds
  the value in the channel's slot and publishes the length it returns; an
  error or a panic aborts it. It pays off only when the value is built in
  `buf` and is a few KiB or larger; otherwise use `Publish`.
- `Peek` returns the generation, length and timestamp without copying.
  `info.Age()` is the value's age on the library's clock (`NowNs()`).
- No value yet is not an error: the reads return `ok == false`.
- `Wait` takes a `context.Context`, and `psmsgr.NoTimeout` waits until a
  change or the end of the context. Any other negative timeout is `ErrInval`.
- `WaitChan` is the same wait for a `select`: it returns at once, and its
  channel delivers one `WaitResult` (`Changed` and the `Generation`, or
  `Err`). The waits share one goroutine per 127 readers (a libpsmsgr
  waitset), which ends after 10 s without waits; without waitsets (Windows,
  Linux < 5.16, qemu-user) each wait gets a goroutine of its own.

  ```go
  var ch <-chan psmsgr.WaitResult // the wait in progress, if any
  for {
      if ch == nil {
          ch = r.WaitChan(ctx, seen, psmsgr.NoTimeout)
      }
      select {
      case res := <-ch:
          ch = nil // the reader is ours again
          if res.Err != nil {
              return res.Err
          }
          // Read as above: only a value without Attached moves seen.
      case cmd := <-commands:
          handle(cmd) // the wait goes on: don't use r here
      }
  }
  ```

- Channels live in `/dev/shm` unless `WriterOptions.Dir` (or the `dir`
  argument) or `$PSMSGR_DIR` says otherwise. Windows has no default.
- Errors are `*psmsgr.Error`s: `Code` is the library's result code, `Errno`
  the system error for `ErrSys`, one of package `syscall`'s values on
  Windows too (`syscall.EACCES`). `errors.Is(err, psmsgr.ErrWriterExists)`
  and `errors.Is(err, fs.ErrNotExist)` work. `ErrBusy` is transient: retry.
- The hot path (`Publish`, `PublishValue`, `PublishFunc`, `Read` into a
  reused buffer, `ReadValue`, `Peek`) allocates nothing; the tests check
  it. Each call is one cgo call.

## Correct use

- **Never use the value of a result with `Attached` set.** It is the first one
  from a new channel file. Check `Describe`'s `PayloadType`, discard the value
  and read again, as above. The flag comes once: if `Peek` gets it, check
  there. `ok == false` from `Describe` means no data yet, not a wrong type
  ([why](../../spec/state-channel.md#61-attach-lazy)).
- **A reader that only polls** (`Read`, `ReadValue` or `Peek`, never a wait)
  calls `WriterAlive` now and then, in any case when the value ages
  (`info.Age()`) or there is none. Otherwise it can stay for good on a channel
  file that was deleted or replaced
  ([why](../../spec/state-channel.md#62-retire-check)).
- **Don't fork while a writer is open** (Linux). A child that doesn't exec keeps
  the writer lock until it ends, even if the parent closes the writer or dies
  ([why](../../spec/state-channel.md#4-writer-exclusivity)). `os/exec` is fine;
  only C code can get this wrong.
- **To stop a wait, end it, then close the reader.** Cancel its context, then
  receive from `WaitChan`'s channel, or let the goroutine in `Wait` return:
  both give `ctx.Err()`, unless a change or the timeout still comes in within
  100 ms.
- **Use one handle per goroutine.** While a goroutine is in `Wait` or
  `WriterAlive`, or a `WaitChan` is pending, any other call on that reader but
  `Close` fails with `ErrState`. Other calls take turns, but only one of the
  goroutines gets the result with `Attached`.
- **Any goroutine may `Close` a reader or a writer at any time.** The call in
  progress ends normally, except that a wait ends with `ErrClosed` within
  100 ms, and a `PublishFunc` publishes nothing. Later calls return `ErrClosed`.
  A handle that is garbage collected without `Close` is closed then.

## For the BeagleBone Black

Cross-build with Debian's armhf toolchain and the armhf `libpsmsgr-dev` (in
the build container, `build/armhf-release` has the library):

```sh
CGO_ENABLED=1 GOOS=linux GOARCH=arm GOARM=7 CC=arm-linux-gnueabihf-gcc \
    CGO_CFLAGS="-I$PWD/include" CGO_LDFLAGS="-L$PWD/build/armhf-release" \
    go build -tags psmsgr_static ./cmd/yourapp
```

## Development

The tests run against a build of the C library. In the build container:

```sh
docker/run.sh cmake --workflow --preset release
docker/run.sh bindings/go/check.sh
```

`check.sh` checks `gofmt` and `go vet`, and runs the tests linked
dynamically, with the race detector and linked statically, and the
benchmarks for a few iterations. If `build/armhf-release` has been built
(`cmake --preset armhf-release && cmake --build --preset armhf-release`),
it also cross-builds the tests for `linux/arm` and runs them under
`qemu-arm`. On a Windows host, run it in Git's `bash` after the
`win-release` preset, with Go on `PATH`. `go test -bench .` in `psmsgr/` measures the per-call cost.
