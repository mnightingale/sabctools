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

#ifndef SABCTOOLS_FILEWRITER_H
#define SABCTOOLS_FILEWRITER_H

/* Must precede Python.h, in every header that includes it */
#define PY_SSIZE_T_CLEAN
#include <Python.h>
// shared_mutex and shared_lock come from <shared_mutex>, unique_lock from <mutex>, and
// placement new from <new>. libc++ happens to pull the latter two in transitively;
// libstdc++ does not, so all three are named rather than relied on.
#include <atomic>
#include <cstdint>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <utility>
#include <vector>

#include "positional_file.h"

#if defined(_WIN32) || defined(__CYGWIN__)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// Otherwise Windows.h defines min/max macros that break std::min/std::max
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <winioctl.h>
typedef HANDLE FileHandle;
#define SABCTOOLS_INVALID_HANDLE INVALID_HANDLE_VALUE
#else
#include <unistd.h>
typedef int FileHandle;
#define SABCTOOLS_INVALID_HANDLE (-1)
#endif

/*
 * A file opened for positional writing.
 *
 * The point of owning the descriptor rather than borrowing one is that nothing
 * outside can close it while a write is in flight. Python cannot hand back a
 * descriptor that has since been reused for something else, which is the failure
 * mode that matters here: a stale descriptor does not error, it writes an article
 * into whatever file now holds that number.
 *
 * Concurrency: writes take the lock in shared mode and run at the same time as one
 * another, which is what both platforms allow. pwrite() carries its own offset and
 * touches no shared file position. WriteFile() with an OVERLAPPED offset is
 * positional too, even on a handle that was not opened for overlapped I/O; it
 * disturbs the file pointer, but not the data. Only close() takes the lock
 * exclusively, so it waits for writes to drain rather than pulling the handle out
 * from under them.
 */
typedef struct {
    PyObject_HEAD

    FileHandle handle;
    PyObject *path;
    // The positional file this writer writes through instead of a handle, and its table
    PyObject *target;
    positional_file_v1 target_table;
    // Guards handle and target against close(), not the writes against each other
    std::shared_mutex lock;
    // Guards the target and path pointers while a reference is taken with the GIL held
    std::mutex ref_lock;
    PyObject *weakreflist;
    // Write-behind writes queued or in progress for this file
    std::atomic<long> pending;
    // Decoder requests and responses streaming into this file
    std::atomic<long> streams;
    // A write-behind write failed on a closed file, or otherwise with async_error the first such failure
    std::atomic<bool> async_closed;
    std::atomic<bool> async_failed;
    // Guards async_error and failed
    std::mutex failed_lock;
    positional_file_error async_error;
    // Offset and length of every write-behind write that failed
    std::vector<std::pair<long long, Py_ssize_t>> failed;
    // Guarded by the write-behind pool lock: the pool holds a reference to this writer,
    // and a write-behind write failed since the last flush(), failed_ranges() or close()
    bool pool_held;
    bool failure_unreported;
    // Guarded by the write-behind pool lock: the [begin, end) of every queued or running write-behind write
    std::vector<std::pair<long long, long long>> queued;
    // Handed out by __positional_file__, with self pointing back at this writer
    positional_file_v1 table;
} FileWriter;

bool filewriter_init(PyObject *);

extern PyObject *SparseUnsupported;

extern PyTypeObject FileWriterType;

inline void filewriter_clear_error(positional_file_error *error) {
    error->kind = POSITIONAL_FILE_OK;
    error->code = 0;
    error->message[0] = '\0';
}

inline void filewriter_set_error(positional_file_error *error, int32_t kind, int32_t code) {
    error->kind = kind;
    error->code = code;
    error->message[0] = '\0';
}

/* Is there a handle or target to write to. Requires writer->lock. */
inline bool filewriter_is_open(FileWriter *writer) {
    return writer->handle != SABCTOOLS_INVALID_HANDLE || writer->target;
}

/*
 * Write a whole buffer at an absolute offset, to the handle or through the target,
 * without touching the Python API.
 *
 * Safe to call with the GIL released, which is the point: the decoder writes from
 * inside its own GIL-free section. Failure is reported through error, whose kind is
 * POSITIONAL_FILE_OK on success, and raised by the caller once the GIL is back.
 */
Py_ssize_t filewriter_write_raw(FileWriter *writer, const char *buffer, Py_ssize_t length, long long offset,
                                positional_file_error *error);

/* Raise the error reported by filewriter_write_raw. Requires the GIL. */
void filewriter_raise(FileWriter *writer, const positional_file_error *error);

/* Record the failure of a write-behind write of length bytes at offset */
void filewriter_record_async_failure(FileWriter *writer, const positional_file_error *error, long long offset,
                                     Py_ssize_t length);

/* The first write-behind failure not of a closed file, if there is one. Safe without the GIL. */
bool filewriter_async_failure(FileWriter *writer, positional_file_error *error);

/* Take a reference to writer for a stream into it, or do nothing for NULL */
void filewriter_stream_begin(PyObject *writer);

/* Release a reference taken by filewriter_stream_begin, or do nothing for NULL */
void filewriter_stream_end(PyObject *writer);

/* Totals for every write through every FileWriter. Requires the GIL. */
PyObject *filewriter_write_stats(PyObject *, PyObject *, PyObject *);

#endif // SABCTOOLS_FILEWRITER_H
