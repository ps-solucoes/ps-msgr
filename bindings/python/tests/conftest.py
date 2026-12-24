# SPDX-License-Identifier: Apache-2.0
from __future__ import annotations

import os
import subprocess
import sys
import time
from collections.abc import Callable, Iterator
from pathlib import Path
from typing import Any

import pytest

import ps_msgr

CHAN = "chan"
WINDOWS = sys.platform == "win32"


def gen_after(gen: int, n: int) -> int:
    """The generation n publishes after ``gen``: a new channel starts at a
    random one, and 0 is skipped on wrap."""
    for _ in range(n):
        gen = 1 if gen == 0xFFFF_FFFF else gen + 1
    return gen


def data_path(directory: Path, name: str = CHAN) -> Path:
    return directory / f"psmsgr.{name}.state"


def lock_path(directory: Path, name: str = CHAN) -> Path:
    return directory / f"psmsgr.{name}.lock"


def put_refused(path: Path) -> None:
    """Puts something in place of a channel file that fails with ELOOP: a
    symbolic link, on Windows a directory, which any account can create."""
    if WINDOWS:
        path.mkdir()
    else:
        path.symlink_to(path.parent / "elsewhere")


@pytest.fixture(autouse=True)
def no_channel_left_open(tmp_path: Path) -> Iterator[None]:
    """Fails a test that leaves a writer or an attached reader open, or a
    binding that does not close one. Windows only: a mapped file cannot be
    truncated there. Removing it would not show it, nor would os.truncate,
    which ignores the failure."""
    yield
    if not WINDOWS:
        return
    # The files of a killed process stay mapped for a moment after it has ended.
    deadline = time.monotonic() + 2
    for path in filter(Path.is_file, tmp_path.rglob("psmsgr.*.state")):
        while True:
            try:
                path.open("wb").close()
                break
            except OSError:
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.01)


def interrupt(monkeypatch: pytest.MonkeyPatch, owner: object, name: str) -> None:
    """Makes a call end like one during which a signal came whose handler
    raises: it has its effect, and its result is lost."""
    call = getattr(owner, name)

    def interrupted(*args: Any) -> None:
        call(*args)
        raise KeyboardInterrupt

    monkeypatch.setattr(owner, name, interrupted)


Helper = Callable[..., "subprocess.Popen[str]"]


@pytest.fixture(scope="session")
def helper() -> Helper:
    """Starts tests/interop_helper (interop/README.md) with the arguments given."""
    library = os.environ.get("PSMSGR_LIBRARY")
    if not library:
        pytest.skip("PSMSGR_LIBRARY is not set, so there is no build tree with the C helpers")
    build = Path(library).resolve().parent
    path = build / "tests" / ("interop_helper.exe" if WINDOWS else "interop_helper")
    if not path.is_file():
        pytest.fail(f"{path} is missing: build the preset that built {library}")
    env = dict(os.environ)
    if WINDOWS:  # where it finds psmsgr-1.dll
        env["PATH"] = f"{build}{os.pathsep}{env['PATH']}"

    def start(*args: str, cwd: Path | None = None) -> subprocess.Popen[str]:
        return subprocess.Popen(
            [path, *args],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            env=env,
            cwd=cwd,
            text=True,
        )

    return start


@pytest.fixture(scope="session")
def child_env() -> dict[str, str]:
    """Environment for a Python child process that imports this ps_msgr."""
    return {**os.environ, "PYTHONPATH": str(Path(ps_msgr.__file__).parent.parent)}
