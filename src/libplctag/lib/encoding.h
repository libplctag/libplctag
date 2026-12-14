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
 * Data encoding (docs/MVP_architecture.md A35): the byte orders, the string layout and write padding, all read
 * from the tag string with the protocol's defaults under it.  Pure functions: no lock, no allocation, no state.
 * Every value is derived again on each call, from the strings, never stored (A28).
 */

#include <stdbool.h>
#include <stdint.h>

#include <libplctag/lib/attr.h>
#include <libplctag/lib/libplctag.h>
#include <utils/byte_slice.h>


/* the widest value a byte order covers */
#define ENC_ORDER_MAX (8)

/* the string layout of str_*; a string is defined when it is counted or zero terminated */
typedef struct {
    int64_t count_word_bytes; /* 0, 1, 2 or 4 */
    int64_t max_capacity;     /* characters; 0: no limit but the data */
    int64_t pad_bytes;
    int64_t total_length;     /* bytes of a fixed length string in the data */
    uint8_t int16_order[ENC_ORDER_MAX];
    uint8_t int32_order[ENC_ORDER_MAX];
    bool is_byte_swapped;
    bool is_counted;
    bool is_fixed_length;
    bool is_zero_terminated;
} enc_string_t;


/*
 * The encoding attributes of attrs over defaults, both of which passed attr_check(): each byte order uses each
 * position once; str_count_word_bytes and write_pad_alignment_bytes are 0, 1, 2 or 4; a counted string has a
 * count word; a fixed length string has a total length at least the sum of its parts.  PLCTAG_ERR_BAD_PARAM.
 */
extern plctag_error_code_t enc_check(const char *attrs, const char *defaults);

/* an INT attribute from attrs, else from defaults, else the table's default */
extern int64_t enc_get_int(const char *attrs, const char *defaults, attr_id_t id);

/* order[i] is where byte i of an n-byte value (least significant first) is in the data; id ATTR_NONE: in order */
extern void enc_order(const char *attrs, const char *defaults, attr_id_t id, int32_t n, uint8_t order[ENC_ORDER_MAX]);

/* n bytes at the start of data, which holds at least n, in the given order */
extern uint64_t enc_read_uint(const uint8_t *data, int32_t n, const uint8_t order[ENC_ORDER_MAX]);
extern void enc_write_uint(uint8_t *data, int32_t n, const uint8_t order[ENC_ORDER_MAX], uint64_t value);

extern void enc_string(const char *attrs, const char *defaults, enc_string_t *out);

/*
 * The string calls on data, the tag's whole buffer, at offset.  Each returns a count, or an error:
 * PLCTAG_ERR_UNSUPPORTED when the layout defines no string, PLCTAG_ERR_OUT_OF_BOUNDS for a string that does
 * not fit in the data.
 */
extern int32_t enc_str_length(const enc_string_t *s, byte_slice_t data, int32_t offset);
extern int32_t enc_str_capacity(const enc_string_t *s, byte_slice_t data, int32_t offset);
extern int32_t enc_str_total_length(const enc_string_t *s, byte_slice_t data, int32_t offset);

/* copies at most buf_len - 1 characters and a NUL */
extern plctag_error_code_t enc_str_get(const enc_string_t *s, byte_slice_t data, int32_t offset, char *buf, int32_t buf_len);

/* PLCTAG_ERR_TOO_LARGE past the capacity; PLCTAG_ERR_NOT_ALLOWED when the string would change size in the data */
extern plctag_error_code_t enc_str_set(const enc_string_t *s, byte_slice_t data, int32_t offset, const char *str);
