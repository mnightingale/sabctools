import ctypes
import errno
import os
import sys
import threading

import pytest

import sabctools

CAPSULE_NAME = b"positional_file.v1"

OK, OS, CLOSED, OTHER = 0, 1, 2, 3


class Error(ctypes.Structure):
    _fields_ = [("kind", ctypes.c_int32), ("code", ctypes.c_int32), ("message", ctypes.c_char * 256)]


SIZE = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint64), ctypes.POINTER(Error))
READ_AT = ctypes.CFUNCTYPE(
    ctypes.c_int, ctypes.c_void_p, ctypes.c_uint64, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(Error)
)
WRITE_AT = ctypes.CFUNCTYPE(
    ctypes.c_int, ctypes.c_void_p, ctypes.c_uint64, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(Error)
)


class Table(ctypes.Structure):
    _fields_ = [
        ("version", ctypes.c_uint32),
        ("struct_size", ctypes.c_uint32),
        ("self", ctypes.c_void_p),
        ("size", SIZE),
        ("read_at", READ_AT),
        ("write_at", WRITE_AT),
    ]


ctypes.pythonapi.PyCapsule_GetPointer.restype = ctypes.c_void_p
ctypes.pythonapi.PyCapsule_GetPointer.argtypes = [ctypes.py_object, ctypes.c_char_p]
ctypes.pythonapi.PyCapsule_IsValid.restype = ctypes.c_int
ctypes.pythonapi.PyCapsule_IsValid.argtypes = [ctypes.py_object, ctypes.c_char_p]
ctypes.pythonapi.PyCapsule_New.restype = ctypes.py_object
ctypes.pythonapi.PyCapsule_New.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_void_p]


class PositionalFile:
    """Calls a positional file's table the way a C consumer does, with the GIL released"""

    def __init__(self, obj):
        self.obj = obj
        self.capsule = obj.__positional_file__()
        assert ctypes.pythonapi.PyCapsule_IsValid(self.capsule, CAPSULE_NAME)
        pointer = ctypes.pythonapi.PyCapsule_GetPointer(self.capsule, CAPSULE_NAME)
        self.table = Table.from_address(pointer)

    def size(self):
        out = ctypes.c_uint64()
        error = Error()
        result = self.table.size(self.table.self, ctypes.byref(out), ctypes.byref(error))
        return result, out.value, error

    def read_at(self, offset, length):
        buffer = ctypes.create_string_buffer(length)
        error = Error()
        result = self.table.read_at(self.table.self, offset, buffer, length, ctypes.byref(error))
        return result, buffer.raw, error

    def write_at(self, offset, data):
        error = Error()
        result = self.table.write_at(self.table.self, offset, data, len(data), ctypes.byref(error))
        return result, error


@pytest.fixture
def path(tmp_path):
    return str(tmp_path / "positional.bin")


class TestTable:
    def test_capsule_has_version_one_and_its_size(self, path):
        with sabctools.FileWriter(path) as writer:
            table = PositionalFile(writer).table
            assert table.version == 1
            assert table.struct_size == ctypes.sizeof(Table)

    def test_size_is_the_file_length(self, path):
        with open(path, "wb") as f:
            f.write(b"x" * 12345)
        with sabctools.FileWriter(path) as writer:
            result, size, _ = PositionalFile(writer).size()
            assert result == 0
            assert size == 12345

    def test_writes_from_several_threads_land_at_their_offsets(self, path):
        chunk = 64 * 1024
        blocks = [bytes([i]) * chunk for i in range(16)]
        with sabctools.FileWriter(path) as writer:
            positional = PositionalFile(writer)
            results = []

            def write(i):
                results.append(positional.write_at(i * chunk, blocks[i])[0])

            threads = [threading.Thread(target=write, args=(i,)) for i in range(len(blocks))]
            for thread in threads:
                thread.start()
            for thread in threads:
                thread.join()
            assert results == [0] * len(blocks)

        with open(path, "rb") as f:
            assert f.read() == b"".join(blocks)

    def test_reads_from_several_threads_match_the_file(self, path):
        content = os.urandom(1024 * 1024)
        with open(path, "wb") as f:
            f.write(content)
        chunk = 64 * 1024
        with sabctools.FileWriter(path) as writer:
            positional = PositionalFile(writer)
            reads = {}

            def read(i):
                reads[i] = positional.read_at(i * chunk, chunk)

            threads = [threading.Thread(target=read, args=(i,)) for i in range(len(content) // chunk)]
            for thread in threads:
                thread.start()
            for thread in threads:
                thread.join()

        for i, (result, data, _) in reads.items():
            assert result == 0
            assert data == content[i * chunk : (i + 1) * chunk]

    def test_read_after_write_returns_what_was_written(self, path):
        with sabctools.FileWriter(path) as writer:
            positional = PositionalFile(writer)
            assert positional.write_at(100, b"hello")[0] == 0
            result, data, _ = positional.read_at(100, 5)
            assert result == 0
            assert data == b"hello"

    def test_a_read_across_a_hole_reads_zeros(self, path):
        with sabctools.FileWriter(path) as writer:
            writer.write(b"end", 1024 * 1024 - 3)
            result, data, _ = PositionalFile(writer).read_at(1000, 4096)
            assert result == 0
            assert data == bytes(4096)

    def test_a_read_past_the_end_fails_with_a_message(self, path):
        with sabctools.FileWriter(path) as writer:
            writer.write(b"short", 0)
            result, _, error = PositionalFile(writer).read_at(0, 10)
            assert result == -1
            assert error.kind == OTHER
            assert error.message


class TestFailure:
    def test_calls_after_close_fail_as_closed(self, path):
        writer = sabctools.FileWriter(path)
        positional = PositionalFile(writer)
        writer.close()

        result, _, error = positional.size()
        assert (result, error.kind) == (-1, CLOSED)
        result, _, error = positional.read_at(0, 1)
        assert (result, error.kind) == (-1, CLOSED)
        result, error = positional.write_at(0, b"x")
        assert (result, error.kind) == (-1, CLOSED)

    def test_the_capsule_keeps_the_writer_alive(self, path):
        writer = sabctools.FileWriter(path)
        positional = PositionalFile(writer)
        positional.obj = None
        del writer
        result, _ = positional.write_at(0, b"still here")
        assert result == 0

    @pytest.mark.skipif(sys.platform == "win32", reason="needs RLIMIT_FSIZE")
    def test_a_write_failure_reports_the_os_error_code(self, path):
        import resource
        import signal

        with sabctools.FileWriter(path) as writer:
            positional = PositionalFile(writer)
            previous_handler = signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
            previous_limit = resource.getrlimit(resource.RLIMIT_FSIZE)
            resource.setrlimit(resource.RLIMIT_FSIZE, (1000, previous_limit[1]))
            try:
                result, error = positional.write_at(2000, b"beyond the limit")
            finally:
                resource.setrlimit(resource.RLIMIT_FSIZE, previous_limit)
                signal.signal(signal.SIGXFSZ, previous_handler)

        assert result == -1
        assert error.kind == OS
        assert error.code == errno.EFBIG

    def test_close_while_calls_are_in_flight_gives_success_or_closed(self, path):
        writer = sabctools.FileWriter(path)
        positional = PositionalFile(writer)
        positional.write_at(0, bytes(1024 * 1024))
        outcomes = set()
        start = threading.Barrier(9)

        def hammer(i):
            start.wait()
            for _ in range(200):
                result, error = positional.write_at(i * 4096, b"x" * 4096)
                outcomes.add(error.kind if result else OK)
                result, _, error = positional.read_at(i * 4096, 4096)
                outcomes.add(error.kind if result else OK)
                result, _, error = positional.size()
                outcomes.add(error.kind if result else OK)

        threads = [threading.Thread(target=hammer, args=(i,)) for i in range(8)]
        for thread in threads:
            thread.start()
        start.wait()
        writer.close()
        for thread in threads:
            thread.join()

        assert outcomes <= {OK, CLOSED}
