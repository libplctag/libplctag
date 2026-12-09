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
 * bytes_t: a counted array allocated once at its final size.  Its length lives only here, so a size and its
 * buffer cannot disagree.  bytes_check() is the one bounds check for tag data.  It is read and written through
 * byte_slice_t views, which never outlive the function that made them.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <libplctag/lib/libplctag.h>
#include <utils/native.h>
#include <utils/byte_slice.h>


typedef struct {
    uint32_t len; /* set once by bytes_alloc(); never changed */
    uint8_t data[];
} bytes_t;

/*
 * len zeroed bytes plus a NUL after them, so a string kept in a bytes_t can go to C functions.  Any size limit
 * is the caller's; this refuses only a len that a byte_slice_t cannot view (over INT32_MAX), which also keeps
 * the size arithmetic from overflowing.  NULL then or when the allocation fails.
 */
static inline bytes_t *bytes_alloc(size_t len)
{
    bytes_t *b = NULL;

    if(len > (size_t)INT32_MAX) { return NULL; }

    b = (bytes_t *)mem_alloc(sizeof(bytes_t) + len + 1);
    if(!b) { return NULL; }

    b->len = (uint32_t)len;

    return b;
}

/* a copy of a C string, without its NUL in len; NULL for a NULL string or as bytes_alloc() */
static inline bytes_t *bytes_from_str(const char *str)
{
    bytes_t *b = NULL;
    size_t len = 0;

    if(!str) { return NULL; }

    len = strlen(str);

    b = bytes_alloc(len);
    if(!b) { return NULL; }

    memcpy(b->data, str, len);

    return b;
}

static inline void bytes_free(bytes_t *b) { mem_free(b); }

/* true only when b exists and [offset, offset + n) lies inside it; int64_t so the sum cannot overflow */
static inline bool bytes_check(bytes_t *b, int64_t offset, int64_t n)
{
    if(!b) { return false; }
    if(offset < 0 || n < 0) { return false; }

    return (offset + n) <= (int64_t)b->len;
}

static inline byte_slice_t bytes_slice(bytes_t *b) { return byte_slice_make(b->data, (int32_t)b->len); }

