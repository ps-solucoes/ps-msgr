# SPDX-License-Identifier: Apache-2.0
"""The C unit tests (tests/test_state.c), where relevant, through the binding."""

from __future__ import annotations

import array
import asyncio
import ctypes
import errno
import gc
import json
import os
import pickle
import signal
import stat
import subprocess
import sys
import threading
import time
from collections.abc import Callable
from concurrent.futures import ThreadPoolExecutor
from functools import partial
from pathlib import Path
from typing import Any

import pytest
from conftest import (
    CHAN,
    WINDOWS,
    Helper,
    data_path,
    gen_after,
    interrupt,
    lock_path,
    put_refused,
)

from ps_msgr import (
    ChannelBusyError,
    ChannelDesc,
    ChannelFormatError,
    ChannelMismatchError,
    ErrorCode,
    PayloadTooLargeError,
    PsMsgrError,
    Snapshot,
    StateInfo,
    StateReader,
    StateWriter,
    WriterExistsError,
    _native,
    now_ns,
    unlink,
)


def test_create_then_reuse(tmp_path: Path) -> None:
    w = StateWriter(CHAN, 16, payload_type=0x1234, mode=0o640, directory=tmp_path)
    st = os.stat(data_path(tmp_path))
    assert st.st_size == 128 + 3 * 64
    if not WINDOWS:  # ignored there: the files inherit the directory's ACL
        assert stat.S_IMODE(st.st_mode) == 0o640
        assert stat.S_IMODE(os.stat(lock_path(tmp_path)).st_mode) == 0o640
    assert w.capacity == 16

    first = w.publish(b"one")
    assert first != 0
    assert w.publish(b"two") == gen_after(first, 1)
    w.publish(b"three")
    ino = os.stat(data_path(tmp_path)).st_ino
    w.close()

    with StateWriter(CHAN, 16, payload_type=0x1234, mode=0o640, directory=tmp_path) as w:
        assert os.stat(data_path(tmp_path)).st_ino == ino
        gen = w.publish(b"four")
        assert gen == gen_after(first, 3)
        with StateReader(CHAN, directory=tmp_path) as r:
            assert r.read() == Snapshot(b"four", gen, r.peek().timestamp_ns, True)
            assert r.describe() == ChannelDesc(16, 3, 0x1234, True)


def test_directory_from_env(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("PSMSGR_DIR", str(tmp_path))
    with StateWriter(CHAN, 0) as w, StateReader(CHAN) as r:
        assert data_path(tmp_path).exists()
        w.publish(b"")
        assert r.peek() is not None


@pytest.mark.skipif(not WINDOWS, reason="Linux has a default directory")
def test_directory_is_required(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    def check(name: str, text: str) -> None:
        for call in (
            partial(StateReader, name),
            partial(StateWriter, name, 8),
            partial(unlink, name),
        ):
            with pytest.raises(PsMsgrError) as e:
                call()
            assert type(e.value) is PsMsgrError
            assert e.value.code == ErrorCode.INVAL
            assert str(e.value) == f"{text}: {name!r}"

    missing = "no channel directory (set PSMSGR_DIR or pass directory=)"
    monkeypatch.delenv("PSMSGR_DIR", raising=False)
    check(CHAN, missing)
    monkeypatch.setenv("PSMSGR_DIR", "")
    check(CHAN, missing)
    monkeypatch.setenv("PSMSGR_DIR", str(tmp_path))
    check("bad name", "invalid argument")


@pytest.mark.parametrize("parts", [["d\xedr \u65e5\u672c"], ["d" * 100] * 3], ids=["utf8", "long"])
def test_directory_names(tmp_path: Path, parts: list[str]) -> None:
    directory = tmp_path.joinpath(*parts)
    # Windows needs the prefix for a path longer than 260 characters; the binding does not.
    prefix = "\\\\?\\" if WINDOWS else ""
    os.makedirs(f"{prefix}{directory}")
    with (
        StateWriter(CHAN, 8, directory=directory) as w,
        StateReader(CHAN, directory=directory) as r,
    ):
        w.publish(b"a")
        assert r.read().data == b"a"
        assert os.path.exists(f"{prefix}{data_path(directory)}")
    assert unlink(CHAN, directory=directory) is True


@pytest.mark.skipif(not WINDOWS, reason="a Windows path is UTF-16, and the library takes UTF-8")
def test_directory_encoding(tmp_path: Path, child_env: dict[str, str]) -> None:
    # A lone surrogate, which a Windows name can have, is not UTF-8.
    with pytest.raises(PsMsgrError) as e:
        StateReader(CHAN, directory=f"{tmp_path}\\\ud800")
    assert e.value.code == ErrorCode.INVAL

    directory = tmp_path / "d\xedr \u65e5\u672c"
    directory.mkdir()
    script = (
        "import sys; from ps_msgr import *; StateWriter('chan', 8, directory=sys.argv[1]).close()"
    )
    subprocess.run(
        [sys.executable, "-W", "ignore", "-c", script, str(directory)],
        env={**child_env, "PYTHONLEGACYWINDOWSFSENCODING": "1"},
        check=True,
    )
    assert data_path(directory).exists()


def test_c_writer_and_reader(tmp_path: Path, helper: Helper) -> None:
    # The directory as ".": on Windows the helper takes its arguments in the ANSI code page.
    with StateReader(CHAN, directory=tmp_path) as r:
        with helper("write", ".", CHAN, "--hold", "5", cwd=tmp_path) as p:
            assert json.loads(p.stdout.readline()) == {"opened": True}
            gen = json.loads(p.stdout.readline())["generation"]
            assert r.wait(0, 10) is True
            snap = r.read()
            assert snap is not None and snap.generation == gen
            assert r.describe() == ChannelDesc(24, 3, 0x0001_0001, True)
            assert r.writer_alive()
            p.communicate()  # end of its stdin: it closes the channel
        assert not r.writer_alive()

        with StateWriter(CHAN, 24, payload_type=0x0001_0001, directory=tmp_path) as w:
            with helper("wait", ".", CHAN, str(gen), "10000", cwd=tmp_path) as p:
                time.sleep(0.05)  # likely blocked by now; the test holds either way
                new = w.publish(snap.data)
                assert json.loads(p.communicate()[0]) == {"changed": True}
            with helper("read", ".", CHAN, cwd=tmp_path) as p:
                read = json.loads(p.communicate()[0])
            assert (read["generation"], read["hex"]) == (new, snap.data.hex())
            assert read["value"]["sequence"] == 5
            assert read["timestamp_ns"] == r.peek().timestamp_ns


def test_mismatch_and_recreate(tmp_path: Path) -> None:
    with StateWriter(CHAN, 16, directory=tmp_path) as w:
        old_gen = w.publish(b"old")
    r = StateReader(CHAN, directory=tmp_path)
    snap = r.read()
    assert snap is not None and snap.data == b"old" and snap.attached

    for kwargs in (
        {"capacity": 32},
        {"capacity": 16, "slot_count": 4},
        {"capacity": 16, "notify": False},
        {"capacity": 16, "payload_type": 9},
    ):
        with pytest.raises(ChannelMismatchError) as e:
            StateWriter(CHAN, directory=tmp_path, **kwargs)
        assert e.value.code == ErrorCode.MISMATCH
    assert r.peek().generation == old_gen

    ino = os.stat(data_path(tmp_path)).st_ino
    w = StateWriter(CHAN, 32, recreate=True, directory=tmp_path)
    assert os.stat(data_path(tmp_path)).st_ino != ino
    assert w.capacity == 32

    # The reader follows the retire to the new, still empty file.
    assert r.peek() is None
    assert r.describe().capacity == 32
    gen = w.publish(b"new")
    assert gen == gen_after(old_gen, 1)
    assert r.read() == Snapshot(b"new", gen, r.peek().timestamp_ns, True)

    # recreate on a compatible file is a plain reuse.
    w.close()
    ino = os.stat(data_path(tmp_path)).st_ino
    StateWriter(CHAN, 32, recreate=True, directory=tmp_path).close()
    assert os.stat(data_path(tmp_path)).st_ino == ino
    r.close()


def test_second_writer_same_process(tmp_path: Path) -> None:
    a = StateWriter(CHAN, 8, slot_count=2, directory=tmp_path)
    with pytest.raises(WriterExistsError) as e:
        StateWriter(CHAN, 8, slot_count=2, directory=tmp_path)
    assert e.value.code == ErrorCode.WRITER_EXISTS
    assert e.value.filename == CHAN
    with pytest.raises(WriterExistsError):
        StateWriter(CHAN, 8, slot_count=2, recreate=True, directory=tmp_path)
    with pytest.raises(WriterExistsError):
        unlink(CHAN, directory=tmp_path)
    a.close()
    StateWriter(CHAN, 8, slot_count=2, directory=tmp_path).close()


CHILD_WRITER = """
import sys
from ps_msgr import StateWriter
w = StateWriter(sys.argv[1], 8, slot_count=2, directory=sys.argv[2])
w.publish(b"child")
print("ready", flush=True)
sys.stdin.read()
"""


def test_second_writer_other_process(tmp_path: Path, child_env: dict[str, str]) -> None:
    r = StateReader(CHAN, directory=tmp_path)
    assert not r.writer_alive()  # no lock file yet
    child = subprocess.Popen(
        [sys.executable, "-c", CHILD_WRITER, CHAN, str(tmp_path)],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        env=child_env,
        text=True,
    )
    try:
        assert child.stdout is not None
        assert child.stdout.readline() == "ready\n"
        with pytest.raises(WriterExistsError):
            StateWriter(CHAN, 8, slot_count=2, directory=tmp_path)
        assert r.writer_alive()
    finally:
        child.kill()  # SIGKILL, TerminateProcess: the lock goes with the process
        child.wait()
        child.stdin.close()
        child.stdout.close()
    if WINDOWS:  # which releases it a moment after the process has ended
        deadline = time.monotonic() + 5
        while r.writer_alive() and time.monotonic() < deadline:
            time.sleep(0.001)
    assert not r.writer_alive()
    assert r.read().data == b"child"
    with StateWriter(CHAN, 8, slot_count=2, directory=tmp_path):
        assert r.writer_alive()
    assert not r.writer_alive()
    r.close()


def test_lazy_reader_attaches_later(tmp_path: Path) -> None:
    with StateReader(CHAN, directory=tmp_path) as r:
        assert r.read() is None
        assert r.read_into(bytearray(16)) is None
        assert r.peek() is None
        assert r.describe() is None
        assert r.wait(0, 0) is False
        assert not r.writer_alive()

        with StateWriter(CHAN, 8, slot_count=2, directory=tmp_path) as w:
            assert r.peek() is None  # attached, nothing published
            assert r.describe().capacity == 8
            assert r.writer_alive()
            gen = w.publish(b"hi")
            snap = r.read()
            assert snap is not None
            assert (snap.data, snap.generation, snap.attached) == (b"hi", gen, True)
            assert type(snap.data) is bytes


def test_read_results_and_sizes(tmp_path: Path) -> None:
    with (
        StateWriter(CHAN, 8, slot_count=2, directory=tmp_path) as w,
        StateReader(CHAN, directory=tmp_path) as r,
    ):
        with pytest.raises(PayloadTooLargeError) as e:
            w.publish(b"123456789")
        assert e.value.code == ErrorCode.TOOBIG
        assert isinstance(e.value, ValueError)
        assert r.peek() is None  # failures publish nothing
        gen = w.publish(b"12345678")

        small = bytearray(b"\xaa" * 7)
        with pytest.raises(PayloadTooLargeError) as e:
            r.read_into(small)
        assert e.value.code == ErrorCode.TOOSMALL
        assert "8 bytes" in str(e.value)
        assert small == b"\xaa" * 7  # nothing copied
        buf = bytearray(8)
        # The attach that the TOOSMALL result carried is reported now.
        assert r.read_into(buf) == StateInfo(gen, 8, r.peek().timestamp_ns, True)
        assert buf == b"12345678"
        assert r.read_into(buf).attached is False

        # Into the middle of a larger buffer, through a memoryview.
        big = bytearray(16)
        assert r.read_into(memoryview(big)[4:12]).length == 8
        assert big == bytes(4) + b"12345678" + bytes(4)
        with pytest.raises(TypeError):
            r.read_into(b"12345678")

        w.publish(b"")
        assert r.read_into(bytearray()).length == 0
        assert r.read().data == b""


def test_publish_buffers(tmp_path: Path) -> None:
    class Sample(ctypes.Structure):
        _fields_ = [("a", ctypes.c_uint32), ("b", ctypes.c_double)]

    with (
        StateWriter(CHAN, 64, directory=tmp_path) as w,
        StateReader(CHAN, directory=tmp_path) as r,
    ):
        cases: list[tuple[object, bytes]] = [
            (b"bytes", b"bytes"),
            (bytearray(b"bytearray"), b"bytearray"),
            (memoryview(bytearray(b"writable view"))[1:], b"ritable view"),
            (memoryview(b"read-only view")[5:], b"only view"),
            (memoryview(bytearray(b"abcdef"))[::2], b"ace"),
            (array.array("I", [1, 2]), array.array("I", [1, 2]).tobytes()),
            (Sample(7, 2.5), bytes(Sample(7, 2.5))),
            (bytearray(), b""),
            (memoryview(b""), b""),
        ]
        for data, expected in cases:
            gen = w.publish(data)
            snap = r.read()
            assert snap is not None
            assert (snap.data, snap.generation) == (expected, gen)
        with pytest.raises(TypeError):
            w.publish("str")


def test_heartbeat_channel(tmp_path: Path) -> None:
    with StateWriter(CHAN, 0, slot_count=2, directory=tmp_path) as w:
        assert w.capacity == 0
        assert os.stat(data_path(tmp_path)).st_size == 128 + 2 * 64
        with pytest.raises(PayloadTooLargeError):
            w.publish(b"x")
        first = w.publish(b"")
        gen = w.publish(b"")
        assert gen == gen_after(first, 1)
        with StateReader(CHAN, directory=tmp_path) as r:
            snap = r.read()
            assert snap is not None and (snap.data, snap.generation) == (b"", gen)
            assert r.describe().capacity == 0


def test_receive_buffer_follows_capacity(tmp_path: Path) -> None:
    with StateReader(CHAN, directory=tmp_path) as r:
        with StateWriter(CHAN, 8, directory=tmp_path) as w:
            w.publish(b"12345678")
            assert r.read().data == b"12345678"
        with StateWriter(CHAN, 64, recreate=True, directory=tmp_path) as w:
            w.publish(bytes(range(64)))
            snap = r.read()
            assert snap is not None
            assert (snap.data, snap.attached) == (bytes(range(64)), True)
            assert len(r._buf) == 64
        with StateWriter(CHAN, 4, recreate=True, directory=tmp_path) as w:
            w.publish(b"abcd")
            assert r.peek().attached
            snap = r.read()
            assert snap is not None
            assert (snap.data, snap.attached) == (b"abcd", False)  # peek reported it
            assert len(r._buf) == 4


def test_peek_timestamps(tmp_path: Path) -> None:
    with (
        StateWriter(CHAN, 8, directory=tmp_path) as w,
        StateReader(CHAN, directory=tmp_path) as r,
    ):
        prev = 0
        first = 0
        for i in range(1, 21):
            before = now_ns()
            gen = w.publish(i.to_bytes(4, "little"))
            after = now_ns()
            if i == 1:
                first = gen
            assert gen == gen_after(first, i - 1)
            info = r.peek()
            assert info is not None
            assert (info.generation, info.length) == (gen, 4)
            assert before <= info.timestamp_ns <= after
            assert info.timestamp_ns >= prev
            assert info.attached == (i == 1)
            assert 0 <= info.age_ns < 10**10
            prev = info.timestamp_ns


def test_age_of_timestamp_ahead_is_zero() -> None:
    now = now_ns()
    assert StateInfo(1, 0, now + 10**12, False).age_ns == 0
    assert 10**9 <= StateInfo(1, 0, now - 10**9, False).age_ns < 10**11


def test_wait_wakes_on_publish(tmp_path: Path) -> None:
    with (
        StateWriter(CHAN, 8, slot_count=2, directory=tmp_path) as w,
        StateReader(CHAN, directory=tmp_path) as r,
    ):
        gen = w.publish(b"a")
        # A value that differs from last_generation returns at once.
        assert r.wait(0, 0) is True
        assert r.wait(gen_after(gen, 1), None) is True

        with ThreadPoolExecutor(1) as pool:
            waiting = pool.submit(r.wait, gen, 10)
            time.sleep(0.05)  # likely blocked by now; the test holds either way
            w.publish(b"b")
            assert waiting.result() is True
        assert r.peek().generation == gen_after(gen, 1)


def test_wait_timeouts(tmp_path: Path) -> None:
    with (
        StateWriter(CHAN, 8, slot_count=2, directory=tmp_path) as w,
        StateReader(CHAN, directory=tmp_path) as r,
    ):
        assert r.wait(0, 0) is False  # nothing published counts as unchanged
        gen = w.publish(b"a")
        assert r.wait(gen, 0) is False

        t0 = time.perf_counter_ns()
        assert r.wait(gen, 0.12) is False
        assert time.perf_counter_ns() - t0 >= 120_000_000

        with StateReader("absent", directory=tmp_path) as none:
            t0 = time.perf_counter_ns()
            assert none.wait(0, 0.05) is False
            assert time.perf_counter_ns() - t0 >= 50_000_000

        for bad in (-1, -0.001, float("nan")):
            with pytest.raises(ValueError):
                r.wait(gen, bad)
        with pytest.raises(ValueError):
            r.wait(-1, 0)
        with pytest.raises(ValueError):
            r.wait(1 << 32, 0)


def test_wait_does_not_end_early(tmp_path: Path) -> None:
    # It could on Windows before Python 3.13, with a deadline on time.monotonic,
    # which ticks every 15.6 ms: a wait that starts 12 ms after a tick finds 8 ticks
    # (125 ms) gone when its first slice, of 100 ms, ends at a tick.
    with (
        StateWriter(CHAN, 8, directory=tmp_path) as w,
        StateReader(CHAN, directory=tmp_path) as r,
    ):
        gen = w.publish(b"a")
        for _ in range(10):
            time.sleep(0.012)  # the last wait ended at a tick
            t0 = time.perf_counter_ns()
            assert r.wait(gen, 0.124) is False
            assert time.perf_counter_ns() - t0 >= 124_000_000


def test_wait_huge_timeout(tmp_path: Path) -> None:
    with (
        StateWriter(CHAN, 8, slot_count=2, directory=tmp_path) as w,
        StateReader(CHAN, directory=tmp_path) as r,
    ):
        w.publish(b"a")
        assert r.wait(0, 1e300) is True
        assert r.wait(0, sys.float_info.max) is True


def test_wait_follows_retire(tmp_path: Path) -> None:
    with StateReader(CHAN, directory=tmp_path) as r:
        with StateWriter(CHAN, 8, slot_count=2, directory=tmp_path) as w:
            gen = w.publish(b"a")
        assert r.wait(0, 0) is True  # attach
        with ThreadPoolExecutor(1) as pool:
            waiting = pool.submit(r.wait, gen, 10)
            time.sleep(0.05)
            with StateWriter(CHAN, 16, slot_count=2, recreate=True, directory=tmp_path) as w:
                time.sleep(0.05)
                assert not waiting.done()  # the retire alone does not return
                w.publish(b"b")
                assert waiting.result() is True
        assert r.describe().capacity == 16


def test_wait_follows_unlink(tmp_path: Path) -> None:
    with StateReader(CHAN, directory=tmp_path) as r:
        with StateWriter(CHAN, 8, slot_count=2, directory=tmp_path) as w:
            gen = w.publish(b"a")
        assert r.wait(0, 0) is True
        with ThreadPoolExecutor(1) as pool:
            waiting = pool.submit(r.wait, gen, 10)
            time.sleep(0.05)
            assert unlink(CHAN, directory=tmp_path) is True
            assert not data_path(tmp_path).exists() and not lock_path(tmp_path).exists()
            time.sleep(0.05)
            assert not waiting.done()
            with StateWriter(CHAN, 8, slot_count=2, directory=tmp_path) as w:
                new_gen = w.publish(b"c")  # must not reuse gen
                assert waiting.result() is True
        assert r.peek().generation == new_gen
        assert unlink(CHAN, directory=tmp_path) is True
        assert r.peek() is None
        assert unlink(CHAN, directory=tmp_path) is False


def test_wait_not_supported_without_notify(tmp_path: Path) -> None:
    with (
        StateWriter(CHAN, 8, slot_count=2, notify=False, directory=tmp_path) as w,
        StateReader(CHAN, directory=tmp_path) as r,
    ):
        w.publish(b"a")
        with pytest.raises(PsMsgrError) as e:
            r.wait(0, 0.1)
        assert e.value.code == ErrorCode.NOTSUP
        assert type(e.value) is PsMsgrError
        assert r.describe() == ChannelDesc(8, 2, 0, False)


READER_CALLS: list[Callable[[StateReader], object]] = [
    StateReader.read,
    lambda r: r.read_into(bytearray(8)),
    StateReader.peek,
    StateReader.describe,
    StateReader.writer_alive,
    lambda r: r.wait(0, 0),
    lambda r: asyncio.run(r.wait_async()),
]


def check_busy(r: StateReader) -> None:
    for call in READER_CALLS:
        with pytest.raises(RuntimeError, match="busy"):
            call(r)


def test_wait_has_the_reader(tmp_path: Path) -> None:
    with (
        ThreadPoolExecutor(1) as pool,  # ends last: closing the reader ends a wait left in it
        StateWriter(CHAN, 8, directory=tmp_path) as w,
        StateReader(CHAN, directory=tmp_path) as r,
    ):

        def wait(gen: int, timeout: float | None) -> bool:
            result = r.wait(gen, timeout)
            for call in READER_CALLS:  # free again, on the waiting thread
                call(r)
            return result

        for _ in range(20):
            waiting = pool.submit(wait, w.publish(b"a"), None)
            while not r._users and not waiting.done():
                time.sleep(0.001)
            check_busy(r)
            w.publish(b"b")
            assert waiting.result(timeout=10) is True
        for timeout in (0, 0.001):
            assert pool.submit(wait, w.publish(b"a"), timeout).result(timeout=10) is False


def test_reader_is_free_after_a_failed_wait(tmp_path: Path) -> None:
    with (
        StateWriter(CHAN, 8, notify=False, directory=tmp_path) as w,
        StateReader(CHAN, directory=tmp_path) as r,
    ):
        w.publish(b"a")
        with pytest.raises(PsMsgrError):
            r.wait()
        assert r.read().data == b"a"


def test_writer_alive_has_the_reader(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    called, go_on = threading.Event(), threading.Event()
    writer_alive = _native.state_writer_alive

    def held(h: object) -> int:
        called.set()
        go_on.wait(10)
        rc: int = writer_alive(h)
        return rc

    with (
        StateWriter(CHAN, 8, directory=tmp_path) as w,
        StateReader(CHAN, directory=tmp_path) as r,
        ThreadPoolExecutor(1) as pool,
    ):
        w.publish(b"a")
        monkeypatch.setattr(_native, "state_writer_alive", held)
        alive = pool.submit(r.writer_alive)
        assert called.wait(10)
        check_busy(r)
        go_on.set()
        assert alive.result(timeout=10) is True
        assert r.read().data == b"a"


def test_close_stops_wait(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    closed: list[object] = []
    close = StateReader._close_fn

    def recording_close(h: object) -> None:
        closed.append(h)
        close(h)

    monkeypatch.setattr(StateReader, "_close_fn", staticmethod(recording_close))
    with StateWriter(CHAN, 8, directory=tmp_path) as w:
        gen = w.publish(b"a")
        for timeout in (None, 30):
            closed.clear()
            r = StateReader(CHAN, directory=tmp_path)
            with ThreadPoolExecutor(1) as pool:
                waiting = pool.submit(r.wait, gen, timeout)
                time.sleep(0.05)  # likely blocked by now; the test holds either way
                t0 = time.monotonic()
                r.close()
                assert r.closed
                with pytest.raises(ValueError, match="closed"):
                    waiting.result(timeout=10)
                assert time.monotonic() - t0 < 2
            assert len(closed) == 1  # by the waiter, once it no longer used the handle
            r.close()
            assert len(closed) == 1
            with pytest.raises(ValueError, match="closed"):
                r.writer_alive()


@pytest.mark.parametrize(
    ("native", "call"),
    [
        ("state_read", lambda r: r.read()),
        ("state_describe_sized", lambda r: r.read()),  # to size the receive buffer
        ("state_read", lambda r: r.read_into(bytearray(8))),
        ("state_read", lambda r: r.read_into(memoryview(bytearray(8)))),
        ("state_peek", lambda r: r.peek()),
        ("state_describe_sized", lambda r: r.describe()),
        ("state_publish", lambda w: w.publish(b"a")),
        ("state_publish", lambda w: w.publish(bytearray(b"a"))),
        ("state_publish", lambda w: w.publish(memoryview(bytearray(b"a")))),
    ],
)
def test_close_between_check_and_call(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, native: str, call: Callable[[Any], object]
) -> None:
    with StateWriter(CHAN, 8, directory=tmp_path) as w, StateReader(CHAN, directory=tmp_path) as r:
        w.publish(b"a")
        handle = w if native == "state_publish" else r
        fn = getattr(_native, native)

        def closed_before(*args: Any) -> int:
            handle.close()  # as another thread can, once the call has got the handle
            rc: int = fn(*args)
            return rc

        monkeypatch.setattr(_native, native, closed_before)
        with pytest.raises(ValueError, match="closed"):
            call(handle)


def test_invalid_argument_is_not_closed(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    with StateReader(CHAN, directory=tmp_path) as r:
        monkeypatch.setattr(_native, "state_peek", lambda *_: _native.E_INVAL)
        with pytest.raises(PsMsgrError) as e:
            r.peek()
        assert e.value.code == ErrorCode.INVAL


@pytest.mark.parametrize("native", ["state_writer_open", "state_writer_capacity"])
def test_interrupted_writer_open(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, native: str
) -> None:
    with monkeypatch.context() as m:
        interrupt(m, _native, native)
        with pytest.raises(KeyboardInterrupt) as e:
            StateWriter(CHAN, 8, directory=tmp_path)
    StateWriter(CHAN, 8, directory=tmp_path).close()  # the lock is free
    del e  # it kept the writer alive, so that its finalizer did not free the lock


def test_interrupted_reader_open(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    closed: list[Any] = []
    close = StateReader._close_fn

    def recording_close(h: Any) -> None:
        closed.append(h)
        close(h)

    monkeypatch.setattr(StateReader, "_close_fn", staticmethod(recording_close))
    interrupt(monkeypatch, _native, "state_reader_open")
    with pytest.raises(KeyboardInterrupt):
        StateReader(CHAN, directory=tmp_path)
    assert len(closed) == 1 and closed[0]


needs_sigalrm = pytest.mark.skipif(
    WINDOWS, reason="no SIGALRM, and no signal interrupts a wait there"
)


def _alarm(handler: object, seconds: float, interval: float = 0.0) -> object:
    old = signal.signal(signal.SIGALRM, handler)
    signal.setitimer(signal.ITIMER_REAL, seconds, interval)
    return old


def _no_alarm(old: object) -> None:
    signal.setitimer(signal.ITIMER_REAL, 0)
    signal.signal(signal.SIGALRM, old)


@needs_sigalrm
def test_wait_raises_keyboard_interrupt(tmp_path: Path) -> None:
    def interrupt(signum: int, frame: object) -> None:
        raise KeyboardInterrupt

    with (
        StateWriter(CHAN, 8, directory=tmp_path) as w,
        StateReader(CHAN, directory=tmp_path) as r,
    ):
        gen = w.publish(b"a")
        old = _alarm(interrupt, 0.1)
        t0 = time.monotonic()
        try:
            with pytest.raises(KeyboardInterrupt):
                r.wait(gen, None)
        finally:
            _no_alarm(old)
        assert time.monotonic() - t0 < 2


def test_wait_sigint_to_main_thread(tmp_path: Path) -> None:
    # Python's own SIGINT handler: what Ctrl-C does.
    old = signal.signal(signal.SIGINT, signal.default_int_handler)
    main = threading.main_thread().ident
    assert main is not None
    if WINDOWS:  # where a thread of the system's runs the handler
        timer = threading.Timer(0.1, signal.raise_signal, (signal.SIGINT,))
    else:
        timer = threading.Timer(0.1, signal.pthread_kill, (main, signal.SIGINT))
    try:
        with (
            StateWriter(CHAN, 8, directory=tmp_path) as w,
            StateReader(CHAN, directory=tmp_path) as r,
        ):
            gen = w.publish(b"a")
            timer.start()
            t0 = time.monotonic()
            with pytest.raises(KeyboardInterrupt):
                r.wait(gen, 30)
            assert time.monotonic() - t0 < 2
    finally:
        timer.cancel()
        timer.join()
        signal.signal(signal.SIGINT, old)


CTRL_C_CHILD = """
import asyncio, ctypes, os, signal, sys, threading, time
from ps_msgr import StateReader
# A process inherits "ignore Ctrl+C", from a background job for one.
ctypes.windll.kernel32.SetConsoleCtrlHandler(None, False)
with StateReader("chan", directory=sys.argv[1]) as r:
    # To every process of the console, which is this one's own.
    threading.Timer(0.3, os.kill, (0, signal.CTRL_C_EVENT)).start()
    t0 = time.perf_counter()
    try:
        if sys.argv[2] == "wait":
            r.wait()
        else:
            asyncio.run(r.wait_async())
    except KeyboardInterrupt:
        print("interrupted", time.perf_counter() - t0 < 2)
"""


@pytest.mark.skipif(not WINDOWS, reason="a console event; test_wait_sigint_to_main_thread on Linux")
@pytest.mark.parametrize("wait", ["wait", "wait_async"])
def test_ctrl_c_in_a_console(tmp_path: Path, child_env: dict[str, str], wait: str) -> None:
    p = subprocess.run(
        [sys.executable, "-c", CTRL_C_CHILD, str(tmp_path), wait],
        env=child_env,
        capture_output=True,
        text=True,
        timeout=20,
        creationflags=subprocess.CREATE_NO_WINDOW,
    )
    assert (p.returncode, p.stdout) == (0, "interrupted True\n"), p.stderr


@needs_sigalrm
def test_wait_resumes_after_signal_handler(tmp_path: Path) -> None:
    calls: list[int] = []
    with (
        StateWriter(CHAN, 8, directory=tmp_path) as w,
        StateReader(CHAN, directory=tmp_path) as r,
    ):
        gen = w.publish(b"a")
        old = _alarm(lambda signum, frame: calls.append(signum), 0.02, 0.02)
        t0 = time.perf_counter_ns()
        try:
            assert r.wait(gen, 0.3) is False
        finally:
            _no_alarm(old)
        assert time.perf_counter_ns() - t0 >= 300_000_000
        assert len(calls) >= 2


@needs_sigalrm
def test_signal_handler_cannot_use_the_waiting_reader(tmp_path: Path) -> None:
    with (
        StateWriter(CHAN, 8, directory=tmp_path) as w,
        StateReader(CHAN, directory=tmp_path) as r,
    ):
        gen = w.publish(b"a")
        old = _alarm(lambda signum, frame: r.read(), 0.02, 0.02)
        try:
            with pytest.raises(RuntimeError, match="busy"):
                r.wait(gen, 10)
        finally:
            _no_alarm(old)
        assert r.read().data == b"a"


def test_writer_alive(tmp_path: Path) -> None:
    with StateReader(CHAN, directory=tmp_path) as r:
        assert not r.writer_alive()
        with StateWriter(CHAN, 8, directory=tmp_path):
            assert r.writer_alive()
        assert not r.writer_alive()


def test_attached_flag_once_per_attach(tmp_path: Path) -> None:
    with StateReader(CHAN, directory=tmp_path) as r:
        with StateWriter(CHAN, 8, slot_count=2, directory=tmp_path) as w:
            w.publish(b"")
            assert r.describe() is not None  # attaches, does not consume
            assert r.wait(0, 0) is True  # neither does wait
            assert r.peek().attached is True
            assert r.peek().attached is False
            assert r.read().attached is False
        with StateWriter(CHAN, 8, slot_count=3, recreate=True, directory=tmp_path) as w:
            assert r.peek() is None
            w.publish(b"")
            assert r.read().attached is True
            assert r.peek().attached is False


def test_unlink(tmp_path: Path) -> None:
    assert unlink(CHAN, directory=tmp_path) is False
    with StateWriter(CHAN, 8, directory=tmp_path), pytest.raises(WriterExistsError):
        unlink(CHAN, directory=tmp_path)
    assert unlink(CHAN, directory=tmp_path) is True
    assert not data_path(tmp_path).exists() and not lock_path(tmp_path).exists()
    assert unlink(CHAN, directory=tmp_path) is False


def test_invalid_arguments(tmp_path: Path) -> None:
    for name in ("", ".x", "a/b", "a b", "\xe4", "n" * 65):
        for call in (
            partial(StateReader, name, directory=tmp_path),
            partial(StateWriter, name, 8, directory=tmp_path),
            partial(unlink, name, directory=tmp_path),
        ):
            with pytest.raises(PsMsgrError) as e:
                call()
            assert type(e.value) is PsMsgrError
            assert e.value.code == ErrorCode.INVAL
            assert e.value.errno is None
    StateReader("n" * 64, directory=tmp_path).close()

    with pytest.raises(ValueError, match="null"):
        StateReader("a\0b", directory=tmp_path)
    with pytest.raises(ValueError, match="null"):
        StateWriter(CHAN, 8, directory=f"{tmp_path}\0x")
    with pytest.raises(TypeError):
        StateReader(b"chan", directory=tmp_path)

    for kwargs in ({"slot_count": 1}, {"slot_count": 17}, {"mode": 0o10644}):
        with pytest.raises(PsMsgrError) as e:
            StateWriter(CHAN, 8, directory=tmp_path, **kwargs)
        assert e.value.code == ErrorCode.INVAL
    with pytest.raises(PsMsgrError):
        StateWriter(CHAN, _native.STATE_MAX_CAPACITY + 1, directory=tmp_path)
    # Out of uint32 range: rejected before ctypes would truncate it.
    for kwargs in ({"capacity": 1 << 32}, {"capacity": -1}, {"payload_type": 1 << 32}):
        with pytest.raises(ValueError, match="out of range"):
            StateWriter(CHAN, **{"capacity": 8, **kwargs}, directory=tmp_path)
    with pytest.raises(TypeError):
        StateWriter(CHAN, 8.0, directory=tmp_path)
    assert not lock_path(tmp_path).exists()  # nothing created


def test_system_errors(tmp_path: Path) -> None:
    with pytest.raises(PsMsgrError) as e:
        StateWriter(CHAN, 8, directory=tmp_path / "missing")
    assert e.value.code == ErrorCode.SYS
    assert e.value.errno == errno.ENOENT
    assert isinstance(e.value, OSError)
    assert str(e.value) == f"[Errno {errno.ENOENT}] {os.strerror(errno.ENOENT)}: 'chan'"
    if WINDOWS:
        assert e.value.winerror is None


def test_system_error_of_every_call(tmp_path: Path) -> None:
    # All that can return PSMSGR_E_SYS but reader_open, which only runs out of memory.
    with StateReader(CHAN, directory=tmp_path) as r:

        def check(call: Callable[[], object], expected: int) -> None:
            _native.state_unlink(b"none", os.fsencode(tmp_path / "missing"))  # ENOENT
            with pytest.raises(PsMsgrError) as e:
                call()
            assert (e.value.code, e.value.errno) == (ErrorCode.SYS, expected)
            assert e.value.strerror != os.strerror(errno.ENOENT)
            assert "nknown" not in e.value.strerror
            copy = pickle.loads(pickle.dumps(e.value))
            assert (copy.errno, str(copy)) == (expected, str(e.value))

        put_refused(data_path(tmp_path))
        for call in (
            r.peek,
            r.read,
            lambda: r.read_into(bytearray(8)),
            r.describe,
            lambda: r.wait(0, 1),
            partial(StateWriter, CHAN, 8, directory=tmp_path),
        ):
            check(call, errno.ELOOP)
        put_refused(lock_path(tmp_path, "locked"))
        with StateReader("locked", directory=tmp_path) as locked:
            check(locked.writer_alive, errno.ELOOP)
        check(partial(unlink, "locked", directory=tmp_path), errno.ELOOP)


def test_format_error(tmp_path: Path) -> None:
    data_path(tmp_path).write_bytes(b"not a channel" * 20)
    with pytest.raises(ChannelFormatError) as e:
        StateWriter(CHAN, 8, directory=tmp_path)
    assert e.value.code == ErrorCode.FORMAT
    with StateReader(CHAN, directory=tmp_path) as r, pytest.raises(ChannelFormatError):
        r.read()
    StateWriter(CHAN, 8, recreate=True, directory=tmp_path).close()


def test_errors() -> None:
    assert issubclass(PsMsgrError, OSError)
    for cls in (WriterExistsError, ChannelMismatchError, ChannelFormatError, ChannelBusyError):
        assert issubclass(cls, PsMsgrError)
    assert issubclass(PayloadTooLargeError, PsMsgrError)
    assert issubclass(PayloadTooLargeError, ValueError)
    assert set(ErrorCode) == {
        getattr(_native, name) for name in dir(_native) if name.startswith("E_")
    }

    e = ChannelBusyError(ErrorCode.BUSY, filename=CHAN)
    assert str(e) == "channel busy: 'chan'"
    assert e.errno is None
    for err in (e, PsMsgrError(ErrorCode.SYS, errno=errno.EACCES), PsMsgrError(-99)):
        copy = pickle.loads(pickle.dumps(err))
        assert type(copy) is type(err)
        assert (copy.code, copy.errno, copy.strerror, copy.filename, str(copy)) == (
            err.code,
            err.errno,
            err.strerror,
            err.filename,
            str(err),
        )
    assert PsMsgrError(-99).strerror == "unknown error"
    assert repr(e) == "ChannelBusyError(<ErrorCode.BUSY: -6>, 'channel busy', None, 'chan')"


def test_use_after_close(tmp_path: Path) -> None:
    w = StateWriter(CHAN, 8, directory=tmp_path)
    r = StateReader(CHAN, directory=tmp_path)
    assert not w.closed and not r.closed
    w.close()
    w.close()
    r.close()
    r.close()
    assert w.closed and r.closed
    assert "closed" in repr(w) and "closed" in repr(r)
    for call in (
        lambda: w.publish(b""),
        lambda: w.capacity,
        lambda: w.__enter__(),
        r.read,
        lambda: r.read_into(bytearray(8)),
        r.peek,
        lambda: r.wait(0, 0),
        r.writer_alive,
        r.describe,
        lambda: r.__enter__(),
    ):
        with pytest.raises(ValueError, match="closed"):
            call()


def test_unclosed_handles_warn(tmp_path: Path) -> None:
    w = StateWriter(CHAN, 8, directory=tmp_path)
    r = StateReader(CHAN, directory=tmp_path)
    with pytest.warns(ResourceWarning, match="unclosed"):
        del w, r
        gc.collect()
    StateWriter(CHAN, 8, directory=tmp_path).close()  # the lock was released
