/*
 * Copyright 2007-2026 The SABnzbd-Team (sabnzbd.org)
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 */

#include "filewriter.h"
#include "writebehind.h"

#include <errno.h>
// memset, for zeroing the OVERLAPPED on Windows
#include <string.h>
// snprintf, for the message of a read past the end
#include <stdio.h>
#include <algorithm>
#include <chrono>

#if !defined(_WIN32) && !defined(__CYGWIN__)
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif

/*
 * Largest single write handed to the OS. WriteFile takes a DWORD, and on POSIX some
 * systems refuse writes above SSIZE_MAX, so a long buffer is written in pieces. The
 * loop that does so is also what absorbs a short write, which raw descriptors are
 * allowed to return at any time.
 */
#define FILEWRITER_MAX_CHUNK ((Py_ssize_t)0x3FFFF000)

/* Totals for every write through every FileWriter */
static struct {
    std::atomic<uint64_t> count;
    std::atomic<uint64_t> bytes;
    std::atomic<uint64_t> nanos;
    std::atomic<uint64_t> max_nanos;
} filewriter_stats;

static int positional_size(void *self, uint64_t *out, positional_file_error *error);
static int positional_read_at(void *self, uint64_t offset, void *buffer, size_t length, positional_file_error *error);
static int positional_write_at(void *self, uint64_t offset, const void *buffer, size_t length, positional_file_error *error);

static PyObject *FileWriter_new(PyTypeObject *type, PyObject *Py_UNUSED(args), PyObject *Py_UNUSED(kwargs)) {
    FileWriter *self = (FileWriter *)type->tp_alloc(type, 0);
    if (!self) return NULL;
    self->handle = SABCTOOLS_INVALID_HANDLE;
    self->path = NULL;
    self->target = NULL;
    memset(&self->target_table, 0, sizeof(self->target_table));
    // The mutex is a real C++ object inside a C struct, so it has to be constructed
    // and destroyed by hand
    new (&self->lock) std::shared_mutex();
    new (&self->pending) std::atomic<long>(0);
    new (&self->streams) std::atomic<long>(0);
    new (&self->ref_lock) std::mutex();
    new (&self->async_closed) std::atomic<bool>(false);
    new (&self->async_failed) std::atomic<bool>(false);
    new (&self->failed_lock) std::mutex();
    memset(&self->async_error, 0, sizeof(self->async_error));
    new (&self->failed) std::vector<std::pair<long long, Py_ssize_t>>();
    new (&self->queued) std::vector<std::pair<long long, long long>>();
    self->pool_held = false;
    self->failure_unreported = false;
    self->table.version = POSITIONAL_FILE_VERSION;
    self->table.struct_size = (uint32_t)sizeof(positional_file_v1);
    self->table.self = self;
    self->table.size = positional_size;
    self->table.read_at = positional_read_at;
    self->table.write_at = positional_write_at;
    return (PyObject *)self;
}

/* Close without touching the Python API, so it is safe with the GIL released */
static void filewriter_close_handle(FileWriter *self) {
    if (self->handle != SABCTOOLS_INVALID_HANDLE) {
#if defined(_WIN32) || defined(__CYGWIN__)
        CloseHandle(self->handle);
#else
        close(self->handle);
#endif
        self->handle = SABCTOOLS_INVALID_HANDLE;
    }
}

/* Take the target's positional_file.v1 table and a reference to the target */
static int filewriter_init_target(FileWriter *self, PyObject *target) {
    PyObject *capsule = PyObject_CallMethod(target, "__positional_file__", NULL);
    if (!capsule) {
        if (PyErr_ExceptionMatches(PyExc_AttributeError)) {
            PyErr_Format(PyExc_TypeError, "target must be a positional file, not %.200s", Py_TYPE(target)->tp_name);
        }
        return -1;
    }
    if (!PyCapsule_IsValid(capsule, POSITIONAL_FILE_CAPSULE)) {
        Py_DECREF(capsule);
        PyErr_SetString(PyExc_TypeError, "target's __positional_file__ did not return a " POSITIONAL_FILE_CAPSULE " capsule");
        return -1;
    }
    positional_file_v1 table = *(const positional_file_v1 *)PyCapsule_GetPointer(capsule, POSITIONAL_FILE_CAPSULE);
    Py_DECREF(capsule);
    if (table.version != POSITIONAL_FILE_VERSION) {
        PyErr_Format(PyExc_TypeError, "target's positional file table has unknown version %u", (unsigned)table.version);
        return -1;
    }
    if (table.struct_size < sizeof(positional_file_v1) || !table.size || !table.read_at || !table.write_at) {
        PyErr_SetString(PyExc_TypeError, "target's positional file table is incomplete");
        return -1;
    }
    table.struct_size = (uint32_t)sizeof(positional_file_v1);

    bool already_open;
    Py_INCREF(target);
    Py_BEGIN_ALLOW_THREADS
    {
        std::unique_lock<std::shared_mutex> guard(self->lock);
        std::lock_guard<std::mutex> ref_guard(self->ref_lock);
        already_open = filewriter_is_open(self);
        if (!already_open) {
            self->target_table = table;
            self->target = target;
        }
    }
    Py_END_ALLOW_THREADS
    if (already_open) {
        Py_DECREF(target);
        PyErr_SetString(PyExc_RuntimeError, "FileWriter is already open");
        return -1;
    }
    return 0;
}

static int FileWriter_init(FileWriter *self, PyObject *args, PyObject *kwargs) {
    static char *keywords[] = {(char *)"path", (char *)"target", NULL};
    PyObject *path_obj = Py_None;
    PyObject *target = Py_None;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|O$O:FileWriter", keywords, &path_obj, &target))
        return -1;

    if (self->handle != SABCTOOLS_INVALID_HANDLE || self->target) {
        PyErr_SetString(PyExc_RuntimeError, "FileWriter is already open");
        return -1;
    }

    if ((path_obj == Py_None) == (target == Py_None)) {
        PyErr_SetString(PyExc_TypeError, "FileWriter takes exactly one of path and target");
        return -1;
    }

    if (target != Py_None) return filewriter_init_target(self, target);

    // Accept str, bytes or anything implementing os.PathLike
    PyObject *fspath = PyOS_FSPath(path_obj);
    if (!fspath) return -1;

#if defined(_WIN32) || defined(__CYGWIN__)
    PyObject *as_str = NULL;
    if (PyBytes_Check(fspath)) {
        as_str = PyUnicode_DecodeFSDefaultAndSize(PyBytes_AS_STRING(fspath), PyBytes_GET_SIZE(fspath));
        if (!as_str) {
            Py_DECREF(fspath);
            return -1;
        }
        Py_SETREF(fspath, as_str);
    }

    wchar_t *wide = PyUnicode_AsWideCharString(fspath, NULL);
    if (!wide) {
        Py_DECREF(fspath);
        return -1;
    }

    // Opened directly rather than through msvcrt, so there is a real HANDLE for both
    // the positional writes and the sparse ioctl without a descriptor in between.
    // OPEN_ALWAYS matches O_CREAT without O_TRUNC: create it, or open what is there.
    HANDLE handle = CreateFileW(
        wide,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        NULL);
    PyMem_Free(wide);

    if (handle == INVALID_HANDLE_VALUE) {
        PyErr_SetExcFromWindowsErrWithFilenameObject(PyExc_OSError, 0, fspath);
        Py_DECREF(fspath);
        return -1;
    }
#else
    PyObject *encoded = NULL;
    if (!PyUnicode_FSConverter(fspath, &encoded)) {
        Py_DECREF(fspath);
        return -1;
    }

    int handle;
    const char *filename = PyBytes_AS_STRING(encoded);
    Py_BEGIN_ALLOW_THREADS
    do {
        handle = open(filename, O_CREAT | O_RDWR, 0666);
    } while (handle < 0 && errno == EINTR);
    Py_END_ALLOW_THREADS
    Py_DECREF(encoded);

    if (handle < 0) {
        PyErr_SetFromErrnoWithFilenameObject(PyExc_OSError, fspath);
        Py_DECREF(fspath);
        return -1;
    }
#endif

    self->handle = handle;
    {
        std::lock_guard<std::mutex> guard(self->ref_lock);
        std::swap(fspath, self->path);
    }
    Py_XDECREF(fspath);
    return 0;
}

static int FileWriter_traverse(FileWriter *self, visitproc visit, void *arg) {
    Py_VISIT(self->target);
    return 0;
}

static int FileWriter_clear(FileWriter *self) {
    Py_CLEAR(self->target);
    return 0;
}

static void FileWriter_dealloc(FileWriter *self) {
    PyObject_GC_UnTrack(self);
    if (self->weakreflist) PyObject_ClearWeakRefs((PyObject *)self);
    if (self->pending.load(std::memory_order_acquire)) {
        Py_BEGIN_ALLOW_THREADS
        writebehind_drain(self);
        Py_END_ALLOW_THREADS
    }
    filewriter_close_handle(self);
    Py_CLEAR(self->target);
    Py_CLEAR(self->path);
    self->lock.~shared_mutex();
    self->ref_lock.~mutex();
    self->failed_lock.~mutex();
    self->failed.~vector();
    self->queued.~vector();
    Py_TYPE(self)->tp_free((PyObject *)self);
}

/* Clear error after a target call that succeeded, and make the error of one that failed a known kind */
static void filewriter_normalise_target_error(int result, positional_file_error *error) {
    error->message[sizeof(error->message) - 1] = '\0';
    if (result == 0) {
        filewriter_clear_error(error);
    } else if (error->kind < POSITIONAL_FILE_OS || error->kind > POSITIONAL_FILE_OTHER) {
        error->kind = POSITIONAL_FILE_OTHER;
        if (!error->message[0]) snprintf(error->message, sizeof(error->message), "target failed without an error");
    }
}

/*
 * Write the whole buffer at an absolute offset.
 *
 * The GIL is dropped for the duration, so nothing here may touch the Python API; the
 * buffer is pinned by the caller beforehand and any failure is carried out in error
 * and raised once the GIL is back.
 */
Py_ssize_t filewriter_write_raw(FileWriter *writer, const char *buffer, Py_ssize_t length, long long offset,
                                positional_file_error *error) {
    Py_ssize_t written_total = 0;
    filewriter_clear_error(error);

    // Shared: concurrent writes are allowed and are the whole point. Only close()
    // takes this exclusively, so the handle cannot be pulled away mid-write.
    std::shared_lock<std::shared_mutex> guard(writer->lock);

    if (!filewriter_is_open(writer)) {
        filewriter_set_error(error, POSITIONAL_FILE_CLOSED, 0);
        return 0;
    }

    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();

    if (writer->target) {
        positional_file_v1 *table = &writer->target_table;
        int result = table->write_at(table->self, (uint64_t)offset, buffer, (size_t)length, error);
        filewriter_normalise_target_error(result, error);
        if (result == 0) written_total = length;
    } else {
        while (written_total < length) {
            Py_ssize_t remaining = length - written_total;
            if (remaining > FILEWRITER_MAX_CHUNK) remaining = FILEWRITER_MAX_CHUNK;

#if defined(_WIN32) || defined(__CYGWIN__)
            // WriteFile with an OVERLAPPED offset writes positionally even on a handle not
            // opened for overlapped I/O. It shifts the file pointer, which nothing here
            // reads, so no lock is needed to keep writes apart.
            OVERLAPPED overlapped;
            memset(&overlapped, 0, sizeof(overlapped));
            ULARGE_INTEGER position;
            position.QuadPart = (ULONGLONG)(offset + written_total);
            overlapped.Offset = position.LowPart;
            overlapped.OffsetHigh = position.HighPart;

            DWORD written = 0;
            if (!WriteFile(writer->handle, buffer + written_total, (DWORD)remaining, &written, &overlapped)) {
                filewriter_set_error(error, POSITIONAL_FILE_OS, (int32_t)GetLastError());
                break;
            }
            if (written == 0) {
                filewriter_set_error(error, POSITIONAL_FILE_OS, (int32_t)ERROR_DISK_FULL);
                break;
            }
            written_total += (Py_ssize_t)written;
#else
            ssize_t written = pwrite(writer->handle, buffer + written_total, (size_t)remaining,
                                     (off_t)(offset + written_total));
            if (written < 0) {
                if (errno == EINTR) continue;
                filewriter_set_error(error, POSITIONAL_FILE_OS, errno);
                break;
            }
            if (written == 0) {
                // Not documented to happen for a regular file, but looping on it forever
                // would be worse than reporting a full disk
                filewriter_set_error(error, POSITIONAL_FILE_OS, ENOSPC);
                break;
            }
            written_total += (Py_ssize_t)written;
#endif
        }
    }

    uint64_t elapsed =
        (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started)
            .count();
    filewriter_stats.count.fetch_add(1, std::memory_order_relaxed);
    filewriter_stats.bytes.fetch_add((uint64_t)written_total, std::memory_order_relaxed);
    filewriter_stats.nanos.fetch_add(elapsed, std::memory_order_relaxed);
    uint64_t worst = filewriter_stats.max_nanos.load(std::memory_order_relaxed);
    while (elapsed > worst &&
           !filewriter_stats.max_nanos.compare_exchange_weak(worst, elapsed, std::memory_order_relaxed)) {
    }

    return written_total;
}

/* The target's path attribute, or None if it has none. Requires the GIL. */
static PyObject *filewriter_target_path(PyObject *target) {
    PyObject *path = PyObject_GetAttrString(target, "path");
    if (!path && PyErr_ExceptionMatches(PyExc_AttributeError)) {
        PyErr_Clear();
        Py_RETURN_NONE;
    }
    return path;
}

/* The path of the file, read from the target while there is one. Requires the GIL. */
static PyObject *filewriter_path(FileWriter *self) {
    PyObject *target;
    PyObject *path;
    {
        std::lock_guard<std::mutex> guard(self->ref_lock);
        target = self->target;
        path = self->path;
        Py_XINCREF(target);
        Py_XINCREF(path);
    }
    if (target) {
        Py_XDECREF(path);
        path = filewriter_target_path(target);
        Py_DECREF(target);
        return path;
    }
    if (!path) Py_RETURN_NONE;
    return path;
}

void filewriter_raise(FileWriter *writer, const positional_file_error *error) {
    if (error->kind == POSITIONAL_FILE_CLOSED) {
        PyErr_SetString(PyExc_ValueError, "write on closed FileWriter");
        return;
    }
    PyObject *path = filewriter_path(writer);
    if (!path) {
        PyErr_Clear();
        path = Py_NewRef(Py_None);
    }
    if (error->kind == POSITIONAL_FILE_OS) {
#if defined(_WIN32) || defined(__CYGWIN__)
        PyErr_SetExcFromWindowsErrWithFilenameObject(PyExc_OSError, (int)error->code, path);
#else
        errno = (int)error->code;
        PyErr_SetFromErrnoWithFilenameObject(PyExc_OSError, path);
#endif
    } else {
        char message[sizeof(error->message)];
        memcpy(message, error->message, sizeof(message));
        message[sizeof(message) - 1] = '\0';
        PyObject *text = PyUnicode_DecodeUTF8(message, (Py_ssize_t)strlen(message), "replace");
        if (text) {
            PyObject *exception = PyObject_CallFunction(PyExc_OSError, "iOO", EIO, text, path);
            if (exception) {
                PyErr_SetObject((PyObject *)Py_TYPE(exception), exception);
                Py_DECREF(exception);
            }
            Py_DECREF(text);
        }
    }
    Py_DECREF(path);
}

void filewriter_record_async_failure(FileWriter *writer, const positional_file_error *error, long long offset,
                                     Py_ssize_t length) {
    std::lock_guard<std::mutex> guard(writer->failed_lock);
    if (error->kind == POSITIONAL_FILE_CLOSED) {
        writer->async_closed.store(true, std::memory_order_relaxed);
    } else if (!writer->async_failed.load(std::memory_order_relaxed)) {
        writer->async_error = *error;
        writer->async_failed.store(true, std::memory_order_release);
    }
    writer->failed.emplace_back(offset, length);
}

bool filewriter_async_failure(FileWriter *writer, positional_file_error *error) {
    if (!writer->async_failed.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> guard(writer->failed_lock);
    *error = writer->async_error;
    return true;
}

static PyObject *FileWriter_write(FileWriter *self, PyObject *args) {
    Py_buffer data;
    long long offset;

    if (!PyArg_ParseTuple(args, "y*L:write", &data, &offset))
        return NULL;

    if (offset < 0) {
        PyBuffer_Release(&data);
        PyErr_SetString(PyExc_ValueError, "offset must not be negative");
        return NULL;
    }

    Py_ssize_t written_total = 0;
    positional_file_error error;

    Py_BEGIN_ALLOW_THREADS
    writebehind_wait_overlapping(self, offset, offset + data.len);
    written_total = filewriter_write_raw(self, (const char *)data.buf, data.len, offset, &error);
    Py_END_ALLOW_THREADS

    PyBuffer_Release(&data);

    if (error.kind != POSITIONAL_FILE_OK) {
        filewriter_raise(self, &error);
        return NULL;
    }
    return PyLong_FromSsize_t(written_total);
}

/*
 * Set the file length, marking it sparse first where the filesystem needs telling.
 *
 * Behaviour matches the older sparse() deliberately, so this stage swaps one for the
 * other without changing what SABnzbd sees. That includes the Windows wart: if the
 * sparse ioctl fails the length is left alone and no error is raised, because a
 * filesystem that cannot do sparse files would otherwise have the full length
 * physically allocated here.
 */
static PyObject *FileWriter_preallocate(FileWriter *self, PyObject *arg) {
    long long length = PyLong_AsLongLong(arg);
    if (length == -1 && PyErr_Occurred()) return NULL;

    if (length < 0) {
        PyErr_SetString(PyExc_ValueError, "length must not be negative");
        return NULL;
    }

    bool was_closed = false;
    bool over_target = false;
    bool not_sparse = false;
#if defined(_WIN32) || defined(__CYGWIN__)
    DWORD error_code = 0;
#else
    int error_code = 0;
#endif

    Py_BEGIN_ALLOW_THREADS
    writebehind_drain(self);
    {
        std::shared_lock<std::shared_mutex> guard(self->lock);

        if (!filewriter_is_open(self)) {
            was_closed = true;
        } else if (self->target) {
            over_target = true;
        } else {
#if defined(_WIN32) || defined(__CYGWIN__)
            DWORD bytes_returned;
            if (!DeviceIoControl(self->handle, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &bytes_returned, NULL)) {
                not_sparse = true;
            } else {
                FILE_END_OF_FILE_INFO info;
                info.EndOfFile.QuadPart = length;
                if (!SetFileInformationByHandle(self->handle, FileEndOfFileInfo, &info, sizeof(info))) {
                    error_code = GetLastError();
                }
            }
#else
            int result;
            do {
                result = ftruncate(self->handle, length);
            } while (result < 0 && errno == EINTR);
            if (result < 0) {
                error_code = errno;
            }
#endif
        }
    }
    Py_END_ALLOW_THREADS

    if (was_closed) {
        PyErr_SetString(PyExc_ValueError, "preallocate on closed FileWriter");
        return NULL;
    }
    if (over_target) {
        PyObject *io = PyImport_ImportModule("io");
        if (!io) return NULL;
        PyObject *unsupported = PyObject_GetAttrString(io, "UnsupportedOperation");
        Py_DECREF(io);
        if (!unsupported) return NULL;
        PyErr_SetString(unsupported, "preallocate on a FileWriter over a target");
        Py_DECREF(unsupported);
        return NULL;
    }
    if (not_sparse) {
        PyErr_SetObject(SparseUnsupported, PyUnicode_FromFormat("%S cannot be stored with holes in it", self->path));
        return NULL;
    }
    if (error_code) {
#if defined(_WIN32) || defined(__CYGWIN__)
        PyErr_SetExcFromWindowsErrWithFilenameObject(PyExc_OSError, (int)error_code, self->path);
#else
        errno = error_code;
        PyErr_SetFromErrnoWithFilenameObject(PyExc_OSError, self->path);
#endif
        return NULL;
    }
    Py_RETURN_NONE;
}

/*
 * Close the file. Idempotent, so it is safe from a finally block or twice over.
 *
 * The GIL is dropped before the exclusive lock is taken. Not for deadlock reasons -
 * a writer releases the shared lock before it reaches for the GIL again, so holding
 * the GIL here would still make progress - but because waiting for a multi-megabyte
 * write to drain while holding the GIL would stall every other Python thread in the
 * process for the duration.
 */
static PyObject *FileWriter_close(FileWriter *self, PyObject *Py_UNUSED(ignored)) {
    // A writer over a target keeps the target's last path once it lets the target go
    PyObject *last_path = NULL;
    PyObject *current = NULL;
    {
        std::lock_guard<std::mutex> guard(self->ref_lock);
        current = self->target;
        Py_XINCREF(current);
    }
    if (current) {
        last_path = filewriter_target_path(current);
        if (!last_path) PyErr_Clear();
        Py_DECREF(current);
    }

    PyObject *target = NULL;
    Py_BEGIN_ALLOW_THREADS
    writebehind_drain(self);
    {
        std::unique_lock<std::shared_mutex> guard(self->lock);
        std::lock_guard<std::mutex> ref_guard(self->ref_lock);
        filewriter_close_handle(self);
        if (self->target) {
            std::swap(target, self->target);
            std::swap(last_path, self->path);
        }
    }
    Py_END_ALLOW_THREADS
    Py_XDECREF(last_path);
    Py_XDECREF(target);
    writebehind_disown(self);
    writebehind_reap();
    Py_RETURN_NONE;
}

/*
 * Wait for every write-behind write to this file, then raise the first that failed.
 *
 * The failure stays recorded, so every later flush() raises it again.
 */
static PyObject *FileWriter_flush(FileWriter *self, PyObject *Py_UNUSED(ignored)) {
    Py_BEGIN_ALLOW_THREADS
    writebehind_drain(self);
    Py_END_ALLOW_THREADS
    writebehind_disown(self);
    writebehind_reap();

    positional_file_error error;
    if (filewriter_async_failure(self, &error)) {
        filewriter_raise(self, &error);
        return NULL;
    }
    if (self->async_closed.load(std::memory_order_relaxed)) {
        filewriter_set_error(&error, POSITIONAL_FILE_CLOSED, 0);
        filewriter_raise(self, &error);
        return NULL;
    }
    Py_RETURN_NONE;
}

/* Wait for every write-behind write to this file, then list where those that failed belonged */
static PyObject *FileWriter_failed_ranges(FileWriter *self, PyObject *Py_UNUSED(ignored)) {
    std::vector<std::pair<long long, Py_ssize_t>> ranges;
    Py_BEGIN_ALLOW_THREADS
    writebehind_drain(self);
    {
        std::lock_guard<std::mutex> guard(self->failed_lock);
        ranges = self->failed;
    }
    std::sort(ranges.begin(), ranges.end());
    Py_END_ALLOW_THREADS
    writebehind_disown(self);
    writebehind_reap();

    PyObject *result = PyList_New(0);
    if (!result) return NULL;
    size_t i = 0;
    while (i < ranges.size()) {
        long long start = ranges[i].first;
        long long end = start + ranges[i].second;
        for (i++; i < ranges.size() && ranges[i].first <= end; i++) {
            end = std::max(end, ranges[i].first + (long long)ranges[i].second);
        }
        PyObject *range = Py_BuildValue("(LL)", start, end - start);
        if (!range || PyList_Append(result, range) < 0) {
            Py_XDECREF(range);
            Py_DECREF(result);
            return NULL;
        }
        Py_DECREF(range);
    }
    return result;
}

static PyObject *FileWriter_enter(FileWriter *self, PyObject *Py_UNUSED(ignored)) {
    bool open;
    Py_BEGIN_ALLOW_THREADS
    {
        std::shared_lock<std::shared_mutex> guard(self->lock);
        open = filewriter_is_open(self);
    }
    Py_END_ALLOW_THREADS
    if (!open) {
        PyErr_SetString(PyExc_ValueError, "FileWriter is closed");
        return NULL;
    }
    Py_INCREF(self);
    return (PyObject *)self;
}

static PyObject *FileWriter_exit(FileWriter *self, PyObject *Py_UNUSED(args)) {
    return FileWriter_close(self, NULL);
}

/* Current length of the file, read from the handle or target under the shared lock */
static uint64_t filewriter_size_raw(FileWriter *self, positional_file_error *error) {
    uint64_t size = 0;
    filewriter_clear_error(error);

    std::shared_lock<std::shared_mutex> guard(self->lock);

    if (!filewriter_is_open(self)) {
        filewriter_set_error(error, POSITIONAL_FILE_CLOSED, 0);
        return 0;
    }
    if (self->target) {
        positional_file_v1 *table = &self->target_table;
        filewriter_normalise_target_error(table->size(table->self, &size, error), error);
        return size;
    }
#if defined(_WIN32) || defined(__CYGWIN__)
    LARGE_INTEGER value;
    if (GetFileSizeEx(self->handle, &value)) {
        size = (uint64_t)value.QuadPart;
    } else {
        filewriter_set_error(error, POSITIONAL_FILE_OS, (int32_t)GetLastError());
    }
#else
    struct stat info{};
    if (fstat(self->handle, &info) == 0) {
        size = (uint64_t)info.st_size;
    } else {
        filewriter_set_error(error, POSITIONAL_FILE_OS, errno);
    }
#endif
    return size;
}

static PyObject *FileWriter_get_size(FileWriter *self, void *Py_UNUSED(closure)) {
    positional_file_error error;
    uint64_t size = 0;

    Py_BEGIN_ALLOW_THREADS
    size = filewriter_size_raw(self, &error);
    Py_END_ALLOW_THREADS

    if (error.kind == POSITIONAL_FILE_CLOSED) {
        PyErr_SetString(PyExc_ValueError, "size of closed FileWriter");
        return NULL;
    }
    if (error.kind != POSITIONAL_FILE_OK) {
        filewriter_raise(self, &error);
        return NULL;
    }
    return PyLong_FromUnsignedLongLong(size);
}

static PyObject *FileWriter_get_closed(FileWriter *self, void *Py_UNUSED(closure)) {
    bool closed;
    Py_BEGIN_ALLOW_THREADS
    {
        std::shared_lock<std::shared_mutex> guard(self->lock);
        closed = !filewriter_is_open(self);
    }
    Py_END_ALLOW_THREADS
    return PyBool_FromLong(closed);
}

static PyObject *FileWriter_get_in_use(FileWriter *self, void *Py_UNUSED(closure)) {
    return PyBool_FromLong(self->streams.load(std::memory_order_acquire) > 0);
}

void filewriter_stream_begin(PyObject *writer) {
    writebehind_reap();
    if (!writer) return;
    Py_INCREF(writer);
    reinterpret_cast<FileWriter *>(writer)->streams.fetch_add(1, std::memory_order_acq_rel);
}

void filewriter_stream_end(PyObject *writer) {
    if (!writer) return;
    reinterpret_cast<FileWriter *>(writer)->streams.fetch_sub(1, std::memory_order_acq_rel);
    if (!writebehind_adopt(reinterpret_cast<FileWriter *>(writer))) Py_DECREF(writer);
}

static PyObject *FileWriter_get_path(FileWriter *self, void *Py_UNUSED(closure)) {
    return filewriter_path(self);
}

PyObject *filewriter_write_stats(PyObject *Py_UNUSED(module), PyObject *args, PyObject *kwargs) {
    static const char *keywords[] = {"reset", NULL};
    int reset = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|p:write_stats", const_cast<char **>(keywords), &reset)) return NULL;

    unsigned long long count, bytes, nanos, max_nanos;
    if (reset) {
        count = filewriter_stats.count.exchange(0, std::memory_order_relaxed);
        bytes = filewriter_stats.bytes.exchange(0, std::memory_order_relaxed);
        nanos = filewriter_stats.nanos.exchange(0, std::memory_order_relaxed);
        max_nanos = filewriter_stats.max_nanos.exchange(0, std::memory_order_relaxed);
    } else {
        count = filewriter_stats.count.load(std::memory_order_relaxed);
        bytes = filewriter_stats.bytes.load(std::memory_order_relaxed);
        nanos = filewriter_stats.nanos.load(std::memory_order_relaxed);
        max_nanos = filewriter_stats.max_nanos.load(std::memory_order_relaxed);
    }
    return Py_BuildValue("{s:K,s:K,s:K,s:K}", "count", count, "bytes", bytes, "nanos", nanos, "max_nanos", max_nanos);
}

static PyObject *FileWriter_repr(FileWriter *self) {
    bool closed;
    Py_BEGIN_ALLOW_THREADS
    {
        std::shared_lock<std::shared_mutex> guard(self->lock);
        closed = !filewriter_is_open(self);
    }
    Py_END_ALLOW_THREADS
    PyObject *path = filewriter_path(self);
    if (!path) return NULL;
    PyObject *repr = PyUnicode_FromFormat("<sabctools.FileWriter path=%R closed=%s>", path, closed ? "True" : "False");
    Py_DECREF(path);
    return repr;
}

static int positional_fail(positional_file_error *error, bool was_closed, unsigned long error_code) {
    filewriter_set_error(error, was_closed ? POSITIONAL_FILE_CLOSED : POSITIONAL_FILE_OS, (int32_t)error_code);
    return -1;
}

static int positional_size(void *self, uint64_t *out, positional_file_error *error) {
    uint64_t size = filewriter_size_raw((FileWriter *)self, error);
    if (error->kind != POSITIONAL_FILE_OK) return -1;
    *out = size;
    return 0;
}

static int positional_read_at(void *self, uint64_t offset, void *buffer, size_t length,
                              positional_file_error *error) {
    FileWriter *writer = (FileWriter *)self;
    std::shared_lock<std::shared_mutex> guard(writer->lock);

    if (!filewriter_is_open(writer)) return positional_fail(error, true, 0);
    if (writer->target) {
        positional_file_v1 *table = &writer->target_table;
        int result = table->read_at(table->self, offset, buffer, length, error);
        filewriter_normalise_target_error(result, error);
        return result == 0 ? 0 : -1;
    }

    size_t read_total = 0;
    while (read_total < length) {
        size_t remaining = length - read_total;
        if (remaining > (size_t)FILEWRITER_MAX_CHUNK) remaining = (size_t)FILEWRITER_MAX_CHUNK;

#if defined(_WIN32) || defined(__CYGWIN__)
        OVERLAPPED overlapped;
        memset(&overlapped, 0, sizeof(overlapped));
        ULARGE_INTEGER position;
        position.QuadPart = (ULONGLONG)(offset + read_total);
        overlapped.Offset = position.LowPart;
        overlapped.OffsetHigh = position.HighPart;

        DWORD read = 0;
        if (!ReadFile(writer->handle, (char *)buffer + read_total, (DWORD)remaining, &read, &overlapped)) {
            DWORD code = GetLastError();
            if (code != ERROR_HANDLE_EOF) return positional_fail(error, false, (unsigned long)code);
            read = 0;
        }
#else
        ssize_t read = pread(writer->handle, (char *)buffer + read_total, remaining, (off_t)(offset + read_total));
        if (read < 0) {
            if (errno == EINTR) continue;
            return positional_fail(error, false, (unsigned long)errno);
        }
#endif
        if (read == 0) {
            error->kind = POSITIONAL_FILE_OTHER;
            error->code = 0;
            snprintf(error->message, sizeof(error->message), "read past the end of the file");
            return -1;
        }
        read_total += (size_t)read;
    }
    return 0;
}

static int positional_write_at(void *self, uint64_t offset, const void *buffer, size_t length,
                               positional_file_error *error) {
    filewriter_write_raw((FileWriter *)self, (const char *)buffer, (Py_ssize_t)length, (long long)offset, error);
    return error->kind == POSITIONAL_FILE_OK ? 0 : -1;
}

static void positional_capsule_destructor(PyObject *capsule) {
    Py_XDECREF((PyObject *)PyCapsule_GetContext(capsule));
}

static PyObject *FileWriter_positional_file(FileWriter *self, PyObject *Py_UNUSED(ignored)) {
    PyObject *capsule = PyCapsule_New(&self->table, POSITIONAL_FILE_CAPSULE, positional_capsule_destructor);
    if (!capsule) return NULL;
    Py_INCREF(self);
    if (PyCapsule_SetContext(capsule, self) < 0) {
        Py_DECREF(self);
        Py_DECREF(capsule);
        return NULL;
    }
    return capsule;
}

static PyMethodDef FileWriter_methods[] = {
    {"write", (PyCFunction)FileWriter_write, METH_VARARGS,
     PyDoc_STR("write(data, offset) -> int\n\nWrite all of data at an absolute offset, returning the bytes written.")},
    {"preallocate", (PyCFunction)FileWriter_preallocate, METH_O,
     PyDoc_STR("preallocate(length)\n\nSet the file length, marking it sparse first where required.")},
    {"close", (PyCFunction)FileWriter_close, METH_NOARGS,
     PyDoc_STR("close()\n\nClose the file. Idempotent, and waits for writes in flight.")},
    {"flush", (PyCFunction)FileWriter_flush, METH_NOARGS,
     PyDoc_STR("flush()\n\nWait for queued write-behind writes, raising the first that failed.")},
    {"failed_ranges", (PyCFunction)FileWriter_failed_ranges, METH_NOARGS,
     PyDoc_STR("failed_ranges() -> list[tuple[int, int]]\n\nWait for queued write-behind writes, then list the offset and length of\nthose that failed, sorted and merged.")},
    {"__positional_file__", (PyCFunction)FileWriter_positional_file, METH_NOARGS,
     PyDoc_STR("__positional_file__() -> PyCapsule\n\nThe positional_file.v1 table over this file.")},
    {"__enter__", (PyCFunction)FileWriter_enter, METH_NOARGS, NULL},
    {"__exit__", (PyCFunction)FileWriter_exit, METH_VARARGS, NULL},
    {NULL, NULL, 0, NULL}
};

static PyGetSetDef FileWriter_getset[] = {
    {"closed", (getter)FileWriter_get_closed, NULL, PyDoc_STR("Has the file been closed"), NULL},
    {"in_use", (getter)FileWriter_get_in_use, NULL,
     PyDoc_STR("Is a Decoder request or response still streaming into this file"), NULL},
    {"path", (getter)FileWriter_get_path, NULL,
     PyDoc_STR("Path the file was opened with, or the target's path attribute"), NULL},
    {"size", (getter)FileWriter_get_size, NULL, PyDoc_STR("Current length of the file in bytes"), NULL},
    {NULL, NULL, NULL, NULL, NULL}
};

PyTypeObject FileWriterType = {
    PyVarObject_HEAD_INIT(nullptr, 0)
    "sabctools.FileWriter",                 // tp_name
    sizeof(FileWriter),                     // tp_basicsize
    0,                                      // tp_itemsize
    (destructor)FileWriter_dealloc,         // tp_dealloc
    0,                                      // tp_vectorcall_offset
    nullptr,                                // tp_getattr
    nullptr,                                // tp_setattr
    nullptr,                                // tp_as_async
    (reprfunc)FileWriter_repr,              // tp_repr
    nullptr,                                // tp_as_number
    nullptr,                                // tp_as_sequence
    nullptr,                                // tp_as_mapping
    nullptr,                                // tp_hash
    nullptr,                                // tp_call
    nullptr,                                // tp_str
    nullptr,                                // tp_getattro
    nullptr,                                // tp_setattro
    nullptr,                                // tp_as_buffer
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC, // tp_flags
    PyDoc_STR("FileWriter(path=None, *, target=None)"), // tp_doc
    (traverseproc)FileWriter_traverse,      // tp_traverse
    (inquiry)FileWriter_clear,              // tp_clear
    nullptr,                                // tp_richcompare
    offsetof(FileWriter, weakreflist),      // tp_weaklistoffset
    nullptr,                                // tp_iter
    nullptr,                                // tp_iternext
    FileWriter_methods,                     // tp_methods
    nullptr,                                // tp_members
    FileWriter_getset,                      // tp_getset
    nullptr,                                // tp_base
    nullptr,                                // tp_dict
    nullptr,                                // tp_descr_get
    nullptr,                                // tp_descr_set
    0,                                      // tp_dictoffset
    (initproc)FileWriter_init,              // tp_init
    PyType_GenericAlloc,                    // tp_alloc
    FileWriter_new,                         // tp_new
};

PyObject *SparseUnsupported = NULL;

bool filewriter_init(PyObject *m) {
    if (PyType_Ready(&FileWriterType) < 0) return false;
    if (PyModule_AddType(m, &FileWriterType) < 0) return false;

    SparseUnsupported = PyErr_NewExceptionWithDoc("sabctools.SparseUnsupported",
                                                  "The filesystem cannot store the file with holes in it.",
                                                  PyExc_OSError, NULL);
    if (!SparseUnsupported) return false;
    if (PyModule_AddObjectRef(m, "SparseUnsupported", SparseUnsupported) < 0) return false;
    return true;
}
