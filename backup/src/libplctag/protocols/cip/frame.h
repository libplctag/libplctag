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
 * Frame buffers for an EtherNet/IP connection (docs/MVP_architecture.md A29): a counted array of fixed size,
 * for a connection's tx and rx.  Bytes are added at the end and consumed from the front; the rest moves down,
 * so no offset field is needed.  Read and written through byte_slice_t views.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <libplctag/lib/libplctag.h>
#include <libplctag/protocols/cip/cip_limits.h>
#include <utils/byte_slice.h>


typedef struct {
    size_t len; /* bytes held, at most MVP_FRAME_MAX */
    uint8_t data[MVP_FRAME_MAX];
} frame_t;


/* the bytes held */
static inline byte_slice_t frame_slice(frame_t *f) { return byte_slice_make(f->data, (int32_t)f->len); }

/* the free space after the bytes held, for recv() and the encoders */
static inline byte_slice_t frame_space(frame_t *f)
{
    return byte_slice_make(f->data + f->len, (int32_t)(MVP_FRAME_MAX - f->len));
}

/* adds the n bytes just written into frame_space(); fails, changing nothing, if they do not fit */
static inline plctag_error_code_t frame_add(frame_t *f, size_t n)
{
    if(n > MVP_FRAME_MAX - f->len) { return PLCTAG_ERR_TOO_LARGE; }

    f->len += n;

    return PLCTAG_STATUS_OK;
}

/* drops n bytes from the front, moves the rest down and zeroes the space they leave */
static inline plctag_error_code_t frame_consume(frame_t *f, size_t n)
{
    if(n > f->len) { return PLCTAG_ERR_OUT_OF_BOUNDS; }

    memmove(f->data, f->data + n, f->len - n);
    f->len -= n;
    memset(f->data + f->len, 0, n);

    return PLCTAG_STATUS_OK;
}

/* empty, every byte zeroed, so nothing from an old socket is sent or parsed again (A12) */
static inline void frame_clear(frame_t *f)
{
    memset(f->data, 0, sizeof(f->data));
    f->len = 0;
}

