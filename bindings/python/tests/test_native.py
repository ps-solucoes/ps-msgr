# SPDX-License-Identifier: Apache-2.0
"""The ctypes mirrors against the C header, and loading the library."""

from __future__ import annotations

import ctypes
import os
import shutil
import subprocess
import sys
from pathlib import Path

import pytest
from conftest import WINDOWS, Helper

import ps_msgr
from ps_msgr import ErrorCode, _native


@pytest.fixture(scope="module")
def c_layout(helper: Helper) -> dict[tuple[str, str], int]:
    with helper("layout") as p:
        out, _ = p.communicate()
    assert p.returncode == 0
    layout = {}
    for line in out.splitlines():
        kind, key, value = line.split()
        layout[kind, key] = int(value)
    return layout


@pytest.mark.parametrize(
    ("c_name", "mirror"),
    [
        ("psmsgr_state_options", _native.StateOptions),
        ("psmsgr_state_info", _native.StateInfo),
        ("psmsgr_state_desc", _native.StateDesc),
        ("psmsgr_waitset_event", _native.WaitsetEvent),
    ],
)
def test_struct_layout(
    c_layout: dict[tuple[str, str], int], c_name: str, mirror: type[ctypes.Structure]
) -> None:
    assert ctypes.sizeof(mirror) == c_layout["sizeof", c_name]
    c_offsets = {
        key.split(".", 1)[1]: value
        for (kind, key), value in c_layout.items()
        if kind == "offsetof" and key.startswith(c_name + ".")
    }
    offsets = {name: getattr(mirror, name).offset for name, *_ in mirror._fields_}
    assert offsets == c_offsets


def test_constants(c_layout: dict[tuple[str, str], int]) -> None:
    consts = {key: value for (kind, key), value in c_layout.items() if kind == "const"}
    assert consts.pop("PSMSGR_VERSION_MAJOR") == _native.VERSION_MAJOR
    assert consts.pop("PSMSGR_VERSION_MINOR") >= _native.MIN_VERSION_MINOR
    for key, value in consts.items():
        assert getattr(_native, key.removeprefix("PSMSGR_")) == value, key
        if key.startswith("PSMSGR_E_"):
            assert ErrorCode[key.removeprefix("PSMSGR_E_")] == value


def test_options_init_sets_struct_size() -> None:
    opt = _native.StateOptions()
    ctypes.memset(ctypes.byref(opt), 0xA5, ctypes.sizeof(opt))
    _native.state_options_init_sized(ctypes.byref(opt), ctypes.sizeof(opt))
    assert opt.struct_size == ctypes.sizeof(opt)
    assert (opt.capacity, opt.slot_count, opt.payload_type, opt.mode, opt.flags, opt.dir) == (
        0,
        _native.STATE_DEFAULT_SLOTS,
        0,
        0o644,
        0,
        None,
    )


def test_version_check() -> None:
    _native.check_version(_native.version(), "lib")
    _native.check_version((1 << 16) | (_native.MIN_VERSION_MINOR << 8) | 7, "lib")
    for bad in (2 << 16, 0 << 16 | 9 << 8, 1 << 16 | (_native.MIN_VERSION_MINOR - 1) << 8 | 9):
        with pytest.raises(ImportError, match=r"needs libpsmsgr 1\.\d+ or a later 1\.x"):
            _native.check_version(bad, "lib")


def run_import(env: dict[str, str], cwd: Path) -> subprocess.CompletedProcess[str]:
    code = "import ps_msgr; print(ps_msgr._native.library_path)"
    return subprocess.run(
        [sys.executable, "-c", code], env=env, cwd=cwd, capture_output=True, text=True
    )


def test_import_fails_clearly_without_library(tmp_path: Path, child_env: dict[str, str]) -> None:
    missing = tmp_path / "libpsmsgr.so.1"
    p = run_import({**child_env, "PSMSGR_LIBRARY": str(missing)}, tmp_path)
    assert p.returncode != 0
    assert f"ImportError: ps_msgr cannot load {missing}" in p.stderr


def test_import_fails_clearly_on_another_file(tmp_path: Path, child_env: dict[str, str]) -> None:
    other = tmp_path / "other"
    other.write_text("not a library")
    p = run_import({**child_env, "PSMSGR_LIBRARY": str(other)}, tmp_path)
    assert p.returncode != 0
    assert f"ImportError: ps_msgr cannot load {other}" in p.stderr


@pytest.mark.skipif(not WINDOWS, reason="Linux loads the library by its SONAME")
def test_library_in_the_package(tmp_path: Path, child_env: dict[str, str]) -> None:
    site = tmp_path / "site"
    package = site / "ps_msgr"
    shutil.copytree(
        Path(ps_msgr.__file__).parent,
        package,
        ignore=shutil.ignore_patterns("*.dll", "__pycache__"),
    )
    elsewhere = tmp_path / "elsewhere"
    elsewhere.mkdir()
    dll = shutil.copy(_native.library_path, elsewhere / _native.WINDOWS_DLL)
    env = {
        **child_env,
        "PYTHONPATH": str(site),
        "PATH": f"{elsewhere}{os.pathsep}{child_env['PATH']}",
    }
    env.pop("PSMSGR_LIBRARY", None)

    # Neither PATH nor the working directory is searched.
    expected = package / _native.WINDOWS_DLL
    p = run_import(env, elsewhere)
    assert p.returncode != 0
    assert f"ImportError: ps_msgr cannot load {expected}" in p.stderr

    shutil.copy(dll, expected)
    p = run_import(env, tmp_path)
    assert p.stdout == f"{expected}\n", p.stderr
    # PSMSGR_LIBRARY wins, also as a relative path.
    p = run_import({**env, "PSMSGR_LIBRARY": rf".\{_native.WINDOWS_DLL}"}, elsewhere)
    assert p.stdout == f".\\{_native.WINDOWS_DLL}\n", p.stderr
