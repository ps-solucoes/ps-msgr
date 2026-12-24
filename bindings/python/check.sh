#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Builds the wheel, installs it into a scratch directory and runs the tests
# against it and the built library, then ruff. Runs in the build container
# after the release preset (or the build directory given):
#
#   docker/run.sh cmake --workflow --preset release
#   docker/run.sh bindings/python/check.sh [build/<preset>]
#
# On Windows, in Git's bash after the win-release preset, it gets pytest and
# setuptools from PyPI, into a scratch environment, and leaves ruff to Linux
# (the same sources). PYTHON names the Python to test (default: python).
set -eu

here=$(cd "$(dirname "$0")" && pwd -P)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

case $(uname -s) in
    MINGW* | MSYS*)
        windows=1
        here=$(cygpath -m "$here")
        tmp=$(cygpath -m "$tmp")
        build=$(cygpath -m "$(cd "${1:-$here/../../build/win-release}" && pwd -P)")
        library=$(cygpath -w "$build/psmsgr-1.dll")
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
        python=python3
        pip() { python3 -m pip "$@"; }
        ;;
esac

cp -R "$here/pyproject.toml" "$here/README.md" "$here/src" "$tmp/"
pip wheel --quiet --no-deps --no-build-isolation --wheel-dir "$tmp/dist" "$tmp"
pip install --quiet --no-deps --no-index --target "$tmp/site" "$tmp"/dist/*.whl

cd "$here"
PSMSGR_LIBRARY="$library" PYTHONPATH="$tmp/site" "$python" -m pytest -ra tests
[ -z "$windows" ] || exit 0
ruff check .
ruff format --check .
