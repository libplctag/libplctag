#pragma once

/***************************************************************************
 *   Copyright (C) 2026 by Kyle Hayes                                      *
 *   Author Kyle Hayes  kyle.hayes@gmail.com                               *
 *                                                                         *
 * This software is available under either the Mozilla Public License      *
 * version 2.0 or the GNU LGPL version 2 (or later) license, whichever     *
 * you choose.                                                             *
 *                                                                         *
 * MPL 2.0:                                                                *
 *                                                                         *
 *   This Source Code Form is subject to the terms of the Mozilla Public   *
 *   License, v. 2.0. If a copy of the MPL was not distributed with this   *
 *   file, You can obtain one at http://mozilla.org/MPL/2.0/.              *
 *                                                                         *
 *                                                                         *
 * LGPL 2:                                                                 *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU Library General Public License as       *
 *   published by the Free Software Foundation; either version 2 of the    *
 *   License, or (at your option) any later version.                       *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU Library General Public     *
 *   License along with this program; if not, write to the                 *
 *   Free Software Foundation, Inc.,                                       *
 *   59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.             *
 ***************************************************************************/

/*
 * Owned byte arrays (docs/MVP_architecture.md A29).
 *
 * byte_buf_t: a counted array allocated once at its final size.  Its length lives only here, so a size and its
 * buffer cannot disagree.  byte_buf_check() is the one bounds check for tag data.  It is read and written through
 * byte_slice_t views, which never outlive the function that made them.
 *
 * A stream buffer (a connection's tx or rx) is the one exception: its owner keeps a slice "data" of the bytes held.
 * New bytes go into byte_buf_space() and are added with byte_buf_extend(); byte_slice_skip() cuts bytes off the
 * front; byte_slice_compress() moves what is left down to offset 0.  The buffer is never reallocated, so the slice
 * stays valid while the buffer lives.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <libplctag/lib/libplctag.h>
#include <utils/native.h>
#include <utils/byte_slice.h>


typedef struct {
    uint32_t len; /* set once by byte_buf_alloc(); never changed */
    uint8_t data[];
} byte_buf_t;

/*
 * len zeroed bytes plus a NUL after them, so a string kept in a byte_buf_t can go to C functions.  Any size limit
 * is the caller's; this refuses only a len that a byte_slice_t cannot view (over INT32_MAX), which also keeps
 * the size arithmetic from overflowing.  NULL then or when the allocation fails.
 */
static inline byte_buf_t *byte_buf_alloc(size_t len)
{
    byte_buf_t *b = NULL;

    if(len > (size_t)INT32_MAX) { return NULL; }

    b = (byte_buf_t *)mem_alloc(sizeof(byte_buf_t) + len + 1);
    if(!b) { return NULL; }

    b->len = (uint32_t)len;

    return b;
}

/* a copy of a C string, without its NUL in len; NULL for a NULL string or as byte_buf_alloc() */
static inline byte_buf_t *byte_buf_from_str(const char *str)
{
    byte_buf_t *b = NULL;
    size_t len = 0;

    if(!str) { return NULL; }

    len = strlen(str);

    b = byte_buf_alloc(len);
    if(!b) { return NULL; }

    memcpy(b->data, str, len);

    return b;
}

static inline void byte_buf_free(byte_buf_t *b) { mem_free(b); }

/* true only when b exists and [offset, offset + n) lies inside it; int64_t so the sum cannot overflow */
static inline bool byte_buf_check(byte_buf_t *b, int64_t offset, int64_t n)
{
    if(!b) { return false; }
    if(offset < 0 || n < 0) { return false; }

    return (offset + n) <= (int64_t)b->len;
}

static inline byte_slice_t byte_buf_slice(byte_buf_t *b) { return byte_slice_make(b->data, (int32_t)b->len); }

/* the free space in b after data, where the next bytes are written */
static inline byte_slice_t byte_buf_space(byte_buf_t *b, byte_slice_t data)
{
    if(byte_slice_has_error(data)) { return data; }

    return byte_slice_skip(byte_buf_slice(b), data.start + data.len);
}

/* data grown up to rest, the remainder of byte_buf_space(b, data) after the bytes just written; an error otherwise */
static inline byte_slice_t byte_buf_extend(byte_buf_t *b, byte_slice_t data, byte_slice_t rest)
{
    int64_t end = 0;

    if(byte_slice_has_error(data)) { return data; }

    if(byte_slice_has_error(rest)) { return rest; }

    /* both views are of b */
    if(data.data != b->data || rest.data != b->data) { return byte_slice_fail(data, PLCTAG_ERR_BAD_PARAM); }

    /* rest starts in the free space: after data, not past the end of b; int64_t so the sum cannot overflow */
    end = (int64_t)data.start + data.len;
    if(rest.start < end || (int64_t)rest.start > (int64_t)b->len) { return byte_slice_fail(data, PLCTAG_ERR_BAD_PARAM); }

    data.len = rest.start - data.start;

    return data;
}

/* every byte zeroed, so nothing old is sent or parsed again (A12); returns the empty data slice */
static inline byte_slice_t byte_buf_clear(byte_buf_t *b)
{
    memset(b->data, 0, b->len);

    return byte_slice_make(b->data, 0);
}
