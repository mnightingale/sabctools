import ctypes
import errno
import gc
import io
import os
import sys
import weakref

import pytest

import sabctools
from tests.test_decoder_sink import build_article, feed
from tests.test_positional_io import CAPSULE_NAME, CLOSED, HELD, OS, OTHER, READ_AT, SIZE, WRITE_AT, Table

STAGING = 256 * 1024
# A full disk as the table reports it: ERROR_DISK_FULL on Windows, errno elsewhere
DISK_FULL = 112 if sys.platform == "win32" else errno.ENOSPC


class FailingTarget:
    """A positional I/O object whose every call fails with one error"""

    def __init__(self, kind, code=0, message=b"", version=1, name=CAPSULE_NAME):
        self.kind = kind
        self.code = code
        self.message = message
        self.name = name
        self.path = "failing.bin"
        self.table = Table(
            version, ctypes.sizeof(Table), None, SIZE(self.fail), READ_AT(self.fail), WRITE_AT(self.fail)
        )

    def fail(self, *args):
        error = args[-1].contents
        error.kind = self.kind
        error.code = self.code
        error.message = self.message
        return -1

    def __rars_positional_io__(self):
        return ctypes.pythonapi.PyCapsule_New(ctypes.addressof(self.table), self.name, None)


class Renamable:
    """A positional I/O object over another, with a path it can change"""

    def __init__(self, inner):
        self.inner = inner
        self.path = "first.bin"

    def __rars_positional_io__(self):
        return self.inner.__rars_positional_io__()


FAILURES = {
    "os": (FailingTarget(OS, DISK_FULL), OSError, errno.ENOSPC, None),
    "closed": (FailingTarget(CLOSED), ValueError, None, None),
    "other": (FailingTarget(OTHER, message=b"map lookup failed"), OSError, errno.EIO, "map lookup failed"),
}


def check_failure(error, target, kind, expected_errno, expected_message):
    assert type(error) is kind
    if kind is OSError:
        assert error.errno == expected_errno
        assert error.filename == target.path
    if expected_message:
        assert error.strerror == expected_message


@pytest.fixture
def path(tmp_path):
    return str(tmp_path / "inner.bin")


@pytest.fixture
def write_behind():
    sabctools.set_write_behind(2, 4 * STAGING)
    yield
    sabctools.set_write_behind(0)


class TestConstruction:
    def test_takes_exactly_one_of_path_and_target(self, path):
        inner = sabctools.FileWriter(path)
        with pytest.raises(TypeError):
            sabctools.FileWriter()
        with pytest.raises(TypeError):
            sabctools.FileWriter(path, target=inner)

    def test_target_is_keyword_only(self, path):
        with pytest.raises(TypeError):
            sabctools.FileWriter(None, sabctools.FileWriter(path))

    def test_an_object_without_a_capsule_is_refused(self):
        with pytest.raises(TypeError):
            sabctools.FileWriter(target=object())

    def test_an_unknown_capsule_version_is_refused(self):
        with pytest.raises(TypeError):
            sabctools.FileWriter(target=FailingTarget(OS, version=2))

    def test_an_unknown_capsule_name_is_refused(self):
        with pytest.raises(TypeError):
            sabctools.FileWriter(target=FailingTarget(OS, name=b"positional_io"))

    def test_a_table_without_its_functions_is_refused(self):
        target = FailingTarget(OS)
        target.table.write_at = WRITE_AT()
        with pytest.raises(TypeError):
            sabctools.FileWriter(target=target)

    def test_a_target_referring_back_to_its_writer_is_collected(self, path):
        target = Renamable(sabctools.FileWriter(path))
        target.writer = sabctools.FileWriter(target=target)
        reference = weakref.ref(target.writer)
        del target
        gc.collect()
        assert reference() is None


class TestAccessors:
    def test_path_follows_the_target(self, path):
        target = Renamable(sabctools.FileWriter(path))
        with sabctools.FileWriter(target=target) as writer:
            assert writer.path == "first.bin"
            target.path = "second.bin"
            assert writer.path == "second.bin"

    def test_path_is_none_for_a_target_without_one(self):
        target = FailingTarget(OS)
        del target.path
        writer = sabctools.FileWriter(target=target)
        assert writer.path is None

    def test_path_keeps_the_last_one_after_close(self, path):
        target = Renamable(sabctools.FileWriter(path))
        writer = sabctools.FileWriter(target=target)
        target.path = "renamed.bin"
        writer.close()
        assert writer.path == "renamed.bin"

    def test_size_is_the_targets(self, path):
        inner = sabctools.FileWriter(path)
        inner.write(b"x" * 1234, 0)
        assert sabctools.FileWriter(target=inner).size == 1234

    def test_preallocate_is_unsupported(self, path):
        with sabctools.FileWriter(target=sabctools.FileWriter(path)) as writer:
            with pytest.raises(io.UnsupportedOperation):
                writer.preallocate(1000)

    def test_close_leaves_the_target_open(self, path):
        inner = sabctools.FileWriter(path)
        writer = sabctools.FileWriter(target=inner)
        writer.close()
        assert writer.closed
        assert not inner.closed
        inner.write(b"still open", 0)
        with pytest.raises(ValueError):
            writer.write(b"closed", 0)


class TestHeld:
    """The target wrote every byte given to it, but not ones it held from an earlier write"""

    def test_a_write_landed(self):
        assert sabctools.FileWriter(target=FailingTarget(HELD, DISK_FULL)).write(b"data", 0) == 4

    def test_a_queued_write_landed(self, write_behind):
        writer = sabctools.FileWriter(target=FailingTarget(HELD, DISK_FULL))
        decoder = sabctools.Decoder(STAGING)
        decoder.expect("article", writer)
        response = feed(decoder, build_article(os.urandom(1000)))[0]
        writer.flush()
        assert not response.sink_failed
        assert writer.failed_ranges() == []


class TestMalformedFailures:
    @pytest.mark.parametrize("kind", [0, -1, 99])
    def test_an_unknown_kind_is_an_eio_oserror(self, kind):
        with pytest.raises(OSError) as error:
            sabctools.FileWriter(target=FailingTarget(kind)).write(b"data", 0)
        assert type(error.value) is OSError
        assert error.value.errno == errno.EIO

    def test_a_path_that_raises_keeps_the_write_error(self):
        class BrokenPath(FailingTarget):
            @property
            def path(self):
                raise RuntimeError("no path")

            @path.setter
            def path(self, value):
                pass

        with pytest.raises(OSError) as error:
            sabctools.FileWriter(target=BrokenPath(OS, DISK_FULL)).write(b"data", 0)
        assert error.value.errno == errno.ENOSPC
        assert error.value.filename is None


@pytest.mark.parametrize("failure", FAILURES.values(), ids=FAILURES.keys())
class TestFailures:
    def test_through_write(self, failure):
        target, kind, expected_errno, expected_message = failure
        with pytest.raises(kind) as error:
            sabctools.FileWriter(target=target).write(b"data", 0)
        check_failure(error.value, target, kind, expected_errno, expected_message)

    def test_through_the_sink(self, failure):
        target, kind, expected_errno, expected_message = failure
        writer = sabctools.FileWriter(target=target)
        decoder = sabctools.Decoder(STAGING)
        decoder.expect("article", writer)
        response = feed(decoder, build_article(os.urandom(1000)))[0]
        assert response.sink_failed
        check_failure(response.sink_error, target, kind, expected_errno, expected_message)

    def test_through_flush(self, failure, write_behind):
        target, kind, expected_errno, expected_message = failure
        writer = sabctools.FileWriter(target=target)
        decoder = sabctools.Decoder(STAGING)
        decoder.expect("article", writer)
        feed(decoder, build_article(os.urandom(1000)))
        with pytest.raises(kind) as error:
            writer.flush()
        check_failure(error.value, target, kind, expected_errno, expected_message)
        assert writer.failed_ranges() == [(0, 1000)]
