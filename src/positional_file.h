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
 * The positional-file protocol, version 1.
 *
 * A positional file is any Python object whose __positional_file__() method returns a
 * PyCapsule named POSITIONAL_FILE_CAPSULE holding a positional_file_v1.
 *
 * Every function may be called with the GIL released, from any thread, several at once
 * on one file, and none touches the Python API. Each returns 0 on success, or -1 with
 * *error filled.
 *
 * read_at fills the whole buffer and write_at writes the whole buffer, or the call
 * fails. A range the file holds nothing for reads as zeros, and reads lie within size.
 * Once write_at returns, read_at of that range returns those bytes.
 *
 * The consumer keeps a strong reference to the Python object while it calls the table,
 * and self and the function pointers are valid for as long as that object lives. After
 * the object is closed, calls fail with POSITIONAL_FILE_CLOSED.
 *
 * Fields may be appended within version 1: read one only when struct_size covers it.
 */

#ifndef POSITIONAL_FILE_H
#define POSITIONAL_FILE_H

#include <stddef.h>
#include <stdint.h>

#define POSITIONAL_FILE_CAPSULE "positional_file.v1"
#define POSITIONAL_FILE_VERSION 1

enum {
    POSITIONAL_FILE_OK = 0,
    POSITIONAL_FILE_OS = 1,
    POSITIONAL_FILE_CLOSED = 2,
    POSITIONAL_FILE_OTHER = 3
};

typedef struct {
    /* POSITIONAL_FILE_OK, _OS, _CLOSED or _OTHER */
    int32_t kind;
    /* For _OS: errno on POSIX, the Win32 error code on Windows */
    int32_t code;
    /* For _OTHER, and optionally _OS: UTF-8, NUL-terminated */
    char message[256];
} positional_file_error;

typedef struct {
    /* POSITIONAL_FILE_VERSION */
    uint32_t version;
    /* sizeof the table as the implementer built it */
    uint32_t struct_size;
    /* Passed back to every call; valid while the Python object lives */
    void *self;

    int (*size)(void *self, uint64_t *out, positional_file_error *error);
    int (*read_at)(void *self, uint64_t offset, void *buffer, size_t length, positional_file_error *error);
    int (*write_at)(void *self, uint64_t offset, const void *buffer, size_t length, positional_file_error *error);
} positional_file_v1;

#endif /* POSITIONAL_FILE_H */
