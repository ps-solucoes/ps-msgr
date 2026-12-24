#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Builds the wheel, installs it into a scratch directory and runs the tests
# against it and the built library, then ruff. Runs in the build container
# after the release preset (or the build directory given):
#
#   docker/run.sh cmake --workflow --preset release
#   docker/run.sh bindings/python/check.sh [build/<preset> [psmsgr-<version>-win-x64.zip]]
#
# With the release zip (of the mingw-x64 preset) it also builds the Windows wheel,
# which carries the zip's psmsgr-1.dll. On Windows it installs that one into an
# environment of its own, over the py3-none-any one and as pip picks it, and runs the
# tests again on the DLL inside it. On Linux the wheels stay in <build>/python.
#
# On Windows, in Git's bash after the win-release preset, it gets pytest and
# setuptools from PyPI, into a scratch environment, and leaves ruff to Linux
# (the same sources). PYTHON names the Python to test (default: python).
set -eu

here=$(cd "$(dirname "$0")" && pwd -P)
[ $# -le 2 ] || { echo "check.sh: too many arguments (more than one zip?): $*" >&2; exit 1; }
zip=
if [ $# -ge 2 ]; then
    [ -f "$2" ] || { echo "check.sh: no file $2" >&2; exit 1; }
    zip=$(cd "$(dirname "$2")" && pwd -P)/$(basename "$2")
fi
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

case $(uname -s) in
    MINGW* | MSYS*)
        windows=1
        here=$(cygpath -m "$here")
        tmp=$(cygpath -m "$tmp")
        build=$(cygpath -m "$(cd "${1:-$here/../../build/win-release}" && pwd -P)")
        library=$(cygpath -w "$build/psmsgr-1.dll")
        dist=$tmp/dist
        [ -z "$zip" ] || zip=$(cygpath -m "$zip")
        base=${PYTHON:-python}
        python=$tmp/venv/Scripts/python.exe
        # Installing pip there too would take longer than the tests.
        "$base" -m venv --without-pip "$tmp/venv"
        pip() { "$base" -m pip --disable-pip-version-check --python "$python" "$@"; }
        pip install --quiet pytest==9.2.0 setuptools==84.2.1
        ;;
    *)
        windows=
        build=$(cd "${1:-$here/../../build/release}" && pwd -P)
        library=$build/libpsmsgr.so.1
        dist=$build/python
        rm -rf "$dist"
        python=python3
        pip() { python3 -m pip "$@"; }
        ;;
esac

# copy NAME, then wheel NAME [PIP-OPTION...]: a wheel from a copy of the sources, $tmp/NAME.
copy() {
    mkdir "$tmp/$1"
    cp -R "$here/pyproject.toml" "$here/README.md" "$here/src" "$tmp/$1/"
}
wheel() {
    name=$1
    shift
    pip wheel --quiet --no-deps --no-build-isolation --wheel-dir "$dist" "$@" "$tmp/$name"
}

copy any
wheel any
pip install --quiet --no-deps --no-index --target "$tmp/site" "$dist"/*-none-any.whl
if [ "$zip" ]; then
    "$python" -m zipfile -e "$zip" "$tmp/zip"
    copy windows
    cp "$tmp/zip/bin/psmsgr-1.dll" "$tmp/windows/src/ps_msgr/"
    cp "$here/../../LICENSE" "$tmp/windows/"
    wheel windows -C--build-option=--plat-name=win_amd64
    "$python" -m zipfile -e "$dist"/*-none-win_amd64.whl "$tmp/unpacked"
    cmp "$tmp/unpacked/ps_msgr/psmsgr-1.dll" "$tmp/zip/bin/psmsgr-1.dll"
    cmp "$tmp"/unpacked/*.dist-info/licenses/LICENSE "$here/../../LICENSE"
fi

cd "$here"
PSMSGR_LIBRARY="$library" PYTHONPATH="$tmp/site" "$python" -m pytest -ra tests
if [ "$windows" ]; then
    [ "$zip" ] || exit 0
    unset PSMSGR_LIBRARY
    "$base" -m venv --without-pip "$tmp/empty"
    python=$tmp/empty/Scripts/python.exe
    # The other wheel has no DLL, and its ImportError names the command that helps.
    pip install --quiet --no-index "$dist"/*-none-any.whl
    if "$python" -I -c "import ps_msgr" 2>"$tmp/err" || ! grep -qF "pip install --force-reinstall" "$tmp/err"; then
        cat "$tmp/err" >&2
        echo "check.sh: expected an ImportError that says how to install the Windows wheel" >&2
        exit 1
    fi
    pip install --quiet --no-index --force-reinstall "$dist"/*-none-win_amd64.whl
    # -I: neither the working directory nor PYTHONPATH.
    "$python" -I - "$tmp" <<'EOS'
import sys
from ps_msgr import StateReader, StateWriter, _native
assert _native.library_path.startswith(sys.prefix), _native.library_path
with StateWriter("chan", 8, directory=sys.argv[1]) as w, StateReader("chan", directory=sys.argv[1]) as r:
    w.publish(b"value")
    assert r.wait(timeout=1) and r.read().data == b"value"
print("the installed wheel works with", _native.library_path)
EOS
    # With both wheels to choose from, pip must pick the Windows one: the other has no DLL.
    pip install --quiet --no-index --force-reinstall --find-links "$dist" ps-msgr
    PYTHONPATH="$tmp/empty/Lib/site-packages" "$tmp/venv/Scripts/python.exe" -m pytest -ra tests
    exit
fi
ruff check .
ruff format --check .
