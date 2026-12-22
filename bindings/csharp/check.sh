#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Builds the solution, runs the xUnit tests against the built library (through
# PSMSGR_LIBRARY), checks dotnet format, publishes PsMsgr.AotSmoke with Native AOT and
# runs it (and with the JIT), and packs the library. Runs in the build container after
# the release preset (or the build directory given):
#
#   docker/run.sh cmake --workflow --preset release
#   docker/run.sh bindings/csharp/check.sh [build/<preset>]
#
# The tests and the smoke app run twice, with the net10.0 and the netstandard2.1 build of
# the library. On Windows, in Git's bash after the win-release preset, only with net10.0,
# without dotnet format (the same sources) and without the package.
#
# Outputs go to <build>/csharp: aot/ (the smoke binary) and nupkg/.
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
repo=${here%/bindings/csharp}
build=$(cd "${1:-$repo/build/$preset}" && pwd -P)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

if [ "$windows" ]; then
    rid=win-x64
    build=$(cygpath -m "$build")
    PSMSGR_LIBRARY=$(cygpath -w "$build/psmsgr-1.dll")
    relative='.\psmsgr-1.dll'
    missing='C:\nonexistent\psmsgr-1.dll'
    # The loader's own text is in the system's language.
    missing_reason="Unable to load DLL '$missing'"
else
    case $(uname -m) in
        x86_64) rid=linux-x64 ;;
        aarch64) rid=linux-arm64 ;;
        *) echo "check.sh: no Native AOT runtime identifier for $(uname -m)" >&2; exit 1 ;;
    esac
    PSMSGR_LIBRARY=$build/libpsmsgr.so.1
    relative=./libpsmsgr.so.1
    missing=/nonexistent
    missing_reason="$missing: cannot open shared object file"
fi
export PSMSGR_LIBRARY
export NUGET_PACKAGES="${NUGET_PACKAGES:-$repo/build/nuget}"
out=$build/csharp

# load_error LIBRARY REASON COMMAND...: a library that cannot be loaded fails the first
# call with a readable message.
# The unhandled exception aborts the process: no core file in the tree.
load_error() {
    library=$1 reason=$2
    shift 2
    if ([ "$windows" ] || ulimit -c 0; PSMSGR_LIBRARY=$library "$@") >/dev/null 2>"$tmp/err"; then
        echo "check.sh: PsMsgr.AotSmoke ran with $library as its library" >&2
        exit 1
    fi
    if ! grep -qF "DllNotFoundException: PsMsgr cannot load $library (PSMSGR_LIBRARY): " "$tmp/err" \
        || ! grep -qF "$reason" "$tmp/err"; then
        cat "$tmp/err" >&2
        exit 1
    fi
}

# check FRAMEWORK AOT-DIR: the tests and the smoke app with that build of the library.
check() {
    jit=$here/PsMsgr.AotSmoke/bin/Release/net10.0/$rid/PsMsgr.AotSmoke.dll
    dotnet test --project PsMsgr.Tests -c Release -p:PsMsgrFramework="$1"
    dotnet publish PsMsgr.AotSmoke -c Release -r "$rid" -p:PsMsgrFramework="$1" -o "$2"
    "$2/PsMsgr.AotSmoke"
    dotnet "$jit"
    # The smoke app changes its working directory after the first call. Only Windows can
    # fail here: glibc finds the library it loaded under the same relative name.
    (cd "$build" && PSMSGR_LIBRARY=$relative dotnet "$jit")
    load_error "$missing" "$missing_reason" "$2/PsMsgr.AotSmoke"
    load_error "$missing" "$missing_reason" dotnet "$jit"
    # Not a library.
    load_error "$here/README.md" "" "$2/PsMsgr.AotSmoke"
    load_error "$here/README.md" "" dotnet "$jit"
}

cd "$here"
if [ "$windows" ]; then
    check net10.0 "$out/aot"
    # Without PSMSGR_LIBRARY: psmsgr-1.dll beside the application.
    unset PSMSGR_LIBRARY
    cp -R "$out/aot" "$tmp/aot"
    cp -R "PsMsgr.AotSmoke/bin/Release/net10.0/$rid" "$tmp/jit"
    cp "$build/psmsgr-1.dll" "$tmp/aot/"
    cp "$build/psmsgr-1.dll" "$tmp/jit/"
    "$tmp/aot/PsMsgr.AotSmoke"
    dotnet "$(cygpath -m "$tmp/jit")/PsMsgr.AotSmoke.dll"
    exit
fi
check netstandard2.1 "$out/aot-netstandard2.1"
check net10.0 "$out/aot"
# Without PSMSGR_LIBRARY: the system's search.
(unset PSMSGR_LIBRARY; LD_LIBRARY_PATH=$build dotnet "$jit")
# With libpsmsgr.a linked in, PSMSGR_LIBRARY has no effect.
dotnet publish PsMsgr.AotSmoke -c Release -r "$rid" -p:PsMsgrStaticLibrary="$build/libpsmsgr.a" -o "$out/aot-static"
PSMSGR_LIBRARY=/nonexistent "$out/aot-static/PsMsgr.AotSmoke"
dotnet build PsMsgr.slnx -c Release
dotnet format PsMsgr.slnx --verify-no-changes --no-restore
dotnet pack PsMsgr -c Release --no-build -o "$out/nupkg"
