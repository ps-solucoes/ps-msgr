#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Checks gofmt and go vet, and runs the tests against the built library:
# linked dynamically, with the race detector, and linked statically
# (psmsgr_static). Runs in the build container after the release preset (or
# the build directory given):
#
#   docker/run.sh cmake --workflow --preset release
#   docker/run.sh bindings/go/check.sh [build/<preset> [build/<armhf-preset>]]
#
# If the armhf build exists (default build/armhf-release; built, not
# necessarily tested), the tests are also cross-built for linux/arm and run
# under qemu-arm. The Go build cache is build/go (GOCACHE overrides it).
#
# On Windows, in Git's bash after the win-release preset (or with the build
# directory of another), with Go on PATH and the preset's LLVM_MINGW, whose
# compiler builds the tests unless CC names another: the same, but gofmt
# (Linux checks these files too) and linux/arm.
set -eu

here=$(cd "$(dirname "$0")" && pwd -P)
case $(uname -s) in
    MINGW* | MSYS*)
        windows=1
        here=$(cygpath -m "$here")
        preset=win-release
        ;;
    *)
        windows=
        preset=release
        ;;
esac
repo=${here%/bindings/go}
build=$(cd "${1:-$repo/build/$preset}" && pwd -P)
armhf=${2:-$repo/build/armhf-release}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

export GOTOOLCHAIN=local
export GOCACHE="${GOCACHE:-$repo/build/go/cache}"
export GOPATH="$repo/build/go/path"
if [ "$windows" ]; then
    build=$(cygpath -m "$build")
    tmp=$(cygpath -m "$tmp")
fi
# The library's headers from the source tree, the library from the build.
export CGO_CFLAGS="'-I$repo/include' -O2 -g"
export CGO_LDFLAGS="'-L$build'"
export LD_LIBRARY_PATH="$build"
# The tests take tests/interop_helper from here.
export PSMSGR_BUILD_DIR="$build"

# start NAME COMMAND...: runs it beside the others.
started=
start() {
    name=$1
    shift
    "$@" >"$tmp/$name.log" 2>&1 &
    started="$started $name:$!"
}

# finish: waits for all of them and prints their output; fails if one did.
finish() {
    failed=
    for s in $started; do
        wait "${s#*:}" || failed="$failed ${s%:*}"
        echo "== ${s%:*}"
        cat "$tmp/${s%:*}.log"
    done
    started=
    [ -z "$failed" ] || { echo "check.sh: failed:$failed" >&2; exit 1; }
}

check_windows() {
    PATH=$(cygpath "$LLVM_MINGW")/bin:$PATH
    # psmsgr-1.dll beside the executables, as beside an application.
    mkdir "$tmp/dll" "$tmp/static"
    cp "$build/psmsgr-1.dll" "$tmp/dll/"
    start vet go vet ./...
    start vet-static go vet -tags psmsgr_static ./...
    start build go test -c -o "$tmp/dll/psmsgr.test.exe" ./psmsgr
    start build-race go test -c -race -o "$tmp/dll/race.test.exe" ./psmsgr
    start build-static go test -c -tags psmsgr_static -o "$tmp/static/psmsgr.test.exe" ./psmsgr
    finish
    llvm-readobj --coff-imports "$tmp/static/psmsgr.test.exe" >"$tmp/imports"
    grep -q 'Name: KERNEL32.dll' "$tmp/imports"
    if grep -i 'Name: .*psmsgr' "$tmp/imports"; then
        echo "check.sh: the psmsgr_static build still needs psmsgr-1.dll" >&2
        exit 1
    fi
    cd psmsgr
    start test "$tmp/dll/psmsgr.test.exe" -test.count=1
    start test-race "$tmp/dll/race.test.exe" -test.count=1
    start test-static "$tmp/static/psmsgr.test.exe" -test.count=1
    start bench "$tmp/dll/psmsgr.test.exe" -test.run '^$' -test.bench . -test.benchtime 100x
    finish
}

cd "$here"
if [ "$windows" ]; then
    check_windows
    exit
fi
unformatted=$(gofmt -l .)
if [ -n "$unformatted" ]; then
    echo "check.sh: not gofmt-formatted: $unformatted" >&2
    gofmt -d . >&2
    exit 1
fi
go vet ./...
go vet -tags psmsgr_static ./...

go test -count=1 ./...
go test -count=1 -race ./...
# The benchmarks run, for a few iterations: numbers from here mean nothing.
go test -count=1 -run '^$' -bench . -benchtime 100x ./...

# Linked statically: the executable must not need libpsmsgr.so.1.
go test -c -tags psmsgr_static -o "$tmp/static.test" ./psmsgr
if readelf -d "$tmp/static.test" | grep -q 'libpsmsgr'; then
    echo "check.sh: the psmsgr_static build still needs libpsmsgr.so.1" >&2
    exit 1
fi
(cd psmsgr && env -u LD_LIBRARY_PATH "$tmp/static.test" -test.count=1)

# 32-bit ARM (the BeagleBone Black) under qemu, without the helper process.
# There every wait blocks a thread, whose stack is as large as the stack limit:
# 1 MiB, or the 264 of TestWaitChanManyReaders can fill the address space.
if [ -f "$armhf/libpsmsgr.so.1" ]; then
    armhf=$(cd "$armhf" && pwd -P)
    CGO_ENABLED=1 GOOS=linux GOARCH=arm GOARM=7 CC=arm-linux-gnueabihf-gcc \
        CGO_LDFLAGS="-L$armhf" go test -c -o "$tmp/armhf.test" ./psmsgr
    (cd psmsgr && ulimit -s 1024 &&
        env -u PSMSGR_BUILD_DIR qemu-arm -L /usr/arm-linux-gnueabihf \
        -E LD_LIBRARY_PATH="$armhf" "$tmp/armhf.test" -test.count=1)
else
    echo "check.sh: no $armhf/libpsmsgr.so.1, skipping linux/arm"
fi
