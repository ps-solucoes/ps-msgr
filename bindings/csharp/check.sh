#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Builds the solution, runs the xUnit tests against the built library (through
# PSMSGR_LIBRARY), checks dotnet format, publishes PsMsgr.AotSmoke with Native AOT and
# runs it (and with the JIT), and packs the library. Runs in the build container after
# the release preset (or the build directory given):
#
#   docker/run.sh cmake --workflow --preset release
#   docker/run.sh bindings/csharp/check.sh [build/<preset> [psmsgr-<version>-win-x64.zip]]
#
# With the release zip (of the mingw-x64 preset), the package carries its psmsgr-1.dll and
# is checked as an application gets it: on Windows by running the smoke app from it, on
# Linux by publishing that for Windows.
#
# The tests and the smoke app run twice, with the net10.0 and the netstandard2.1 build of
# the library. On Windows, in Git's bash after the win-release preset, only with net10.0,
# without dotnet format (the same sources), and with the package only if given the zip.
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
[ $# -le 2 ] || { echo "check.sh: too many arguments (more than one zip?): $*" >&2; exit 1; }
build=$(cd "${1:-$repo/build/$preset}" && pwd -P)
zip=
if [ $# -ge 2 ]; then
    [ -f "$2" ] || { echo "check.sh: no file $2" >&2; exit 1; }
    zip=$(cd "$(dirname "$2")" && pwd -P)/$(basename "$2")
fi
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

if [ "$windows" ]; then
    rid=win-x64
    build=$(cygpath -m "$build")
    tmp=$(cygpath -m "$tmp")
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

same_dll() {
    [ "$(sha256sum <"$1")" = "$(sha256sum <"$dll")" ] || { echo "check.sh: $1 is not the DLL of $zip" >&2; exit 1; }
}

pack() {
    rm -rf "$out/nupkg"
    if [ -z "$zip" ]; then
        dotnet pack PsMsgr -c Release -o "$out/nupkg"
        return
    fi
    mkdir "$tmp/zip" "$tmp/nupkg"
    (cd "$tmp/zip" && cmake -E tar xf "$zip")
    dll=$tmp/zip/bin/psmsgr-1.dll
    dotnet pack PsMsgr -c Release -o "$out/nupkg" -p:PsMsgrWindowsLibrary="$dll"
    (cd "$tmp/nupkg" && cmake -E tar xf "$out"/nupkg/PsMsgr.*.nupkg)
    same_dll "$tmp/nupkg/runtimes/win-x64/native/psmsgr-1.dll"
}

# The smoke app as an application of the package: outside the tree, with a NuGet cache of
# its own, so that nothing but the package can give it the library.
# shellcheck disable=SC2086  # $self_contained is several arguments
consume() {
    PsMsgrPackage=$(dotnet msbuild PsMsgr -getProperty:Version)
    export PsMsgrPackage
    export RestoreAdditionalProjectSources="$out/nupkg"
    export NUGET_PACKAGES="$tmp/packages"
    unset PSMSGR_LIBRARY
    mkdir "$tmp/app" "$tmp/extract"
    cp PsMsgr.AotSmoke/*.cs PsMsgr.AotSmoke/*.csproj Directory.*.props global.json nuget.config "$tmp/app/"
    cd "$tmp/app"
    self_contained="-c Release -r win-x64 --self-contained -p:PublishAot=false"
    dotnet publish $self_contained -o "$tmp/app-jit"
    same_dll "$tmp/app-jit/psmsgr-1.dll"
    [ "$windows" ] || return 0
    dotnet publish -c Release -r win-x64 -o "$tmp/app-aot"
    dotnet publish $self_contained -p:PublishSingleFile=true -o "$tmp/app-single"
    dotnet publish $self_contained -p:PublishSingleFile=true -p:IncludeNativeLibrariesForSelfExtract=true \
        -o "$tmp/app-extract"
    same_dll "$tmp/app-aot/psmsgr-1.dll"
    same_dll "$tmp/app-single/psmsgr-1.dll"
    [ ! -e "$tmp/app-extract/psmsgr-1.dll" ] || { echo "check.sh: psmsgr-1.dll is not in the single file" >&2; exit 1; }
    dotnet run -c Release
    "$tmp/app-jit/PsMsgr.AotSmoke"
    "$tmp/app-aot/PsMsgr.AotSmoke"
    "$tmp/app-single/PsMsgr.AotSmoke"
    # The directory must exist: .NET does not create it from a path with slashes.
    DOTNET_BUNDLE_EXTRACT_BASE_DIR="$tmp/extract" "$tmp/app-extract/PsMsgr.AotSmoke"
}

cd "$here"
if [ "$windows" ]; then
    check net10.0 "$out/aot"
    [ -z "$zip" ] || { pack; consume; }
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
pack
[ -z "$zip" ] || consume
