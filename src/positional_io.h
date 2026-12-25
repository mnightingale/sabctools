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

/*
 * The rars_positional_io protocol, version 1, which rars defines in rars.pyi.
 *
 * A positional I/O object is any Python object whose __rars_positional_io__() method returns a
 * PyCapsule named RARS_POSITIONAL_IO_CAPSULE holding a rars_positional_io.
 *
 * Every function may be called with the GIL released, from any thread, several at once
 * on one file, and none touches the Python API. Each returns 0 on success, or -1 with
 * *error filled unless error is NULL.
 *
 * read_at fills the whole buffer and write_at writes the whole buffer, or the call
 * fails. A range the file holds nothing for reads as zeros, and reads lie within size.
 * Once write_at returns, read_at of that range returns those bytes.
 *
 * The consumer keeps a strong reference to the Python object while it calls the table,
 * and self and the function pointers are valid for as long as that object lives. After
 * the object is closed, calls fail with RARS_POSITIONAL_IO_CLOSED.
 *
 * Fields may be appended within version 1: read one only when struct_size covers it.
 */

#ifndef POSITIONAL_IO_H
#define POSITIONAL_IO_H

#include <stddef.h>
#include <stdint.h>

#define RARS_POSITIONAL_IO_CAPSULE "rars_positional_io"
#define RARS_POSITIONAL_IO_VERSION 1

enum {
    RARS_POSITIONAL_IO_OK = 0,
    RARS_POSITIONAL_IO_OS = 1,
    RARS_POSITIONAL_IO_CLOSED = 2,
    RARS_POSITIONAL_IO_OTHER = 3,
    /* All of a write_at landed, but not bytes held from an earlier one, which are tried again later */
    RARS_POSITIONAL_IO_HELD = 4
};

typedef struct {
    /* RARS_POSITIONAL_IO_OK, _OS, _CLOSED, _OTHER or _HELD */
    int32_t kind;
    /* For _OS, and optionally _HELD: errno on POSIX, the Win32 error code on Windows */
    int32_t code;
    /* For _OTHER, and optionally _OS and _HELD: UTF-8, NUL-terminated */
    char message[256];
} rars_positional_io_error;

typedef struct {
    /* RARS_POSITIONAL_IO_VERSION */
    uint32_t version;
    /* sizeof the table as the implementer built it */
    uint32_t struct_size;
    /* Passed back to every call; valid while the Python object lives */
    void *self;

    int (*size)(void *self, uint64_t *out, rars_positional_io_error *error);
    int (*read_at)(void *self, uint64_t offset, void *buffer, size_t length, rars_positional_io_error *error);
    int (*write_at)(void *self, uint64_t offset, const void *buffer, size_t length, rars_positional_io_error *error);
} rars_positional_io;

#endif /* POSITIONAL_IO_H */
