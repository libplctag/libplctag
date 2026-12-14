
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
 * Data encoding (docs/MVP_architecture.md A35): byte orders, the string layout and its string calls, and the
 * check of the encoding attributes at create.  Every string call checks every index against the data before it
 * writes anything.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <libplctag/lib/encoding.h>
#include <libplctag/lib/attr.h>
#include <libplctag/lib/libplctag.h>
#include <utils/byte_slice.h>
#include <utils/debug.h>


static const attr_id_t enc_order_attrs[] = {ATTR_INT16_BYTE_ORDER, ATTR_INT32_BYTE_ORDER, ATTR_INT64_BYTE_ORDER,
                                            ATTR_FLOAT32_BYTE_ORDER, ATTR_FLOAT64_BYTE_ORDER};


static bool order_valid(byte_slice_t order);
static bool width_valid(int64_t width);
static int32_t str_count(const enc_string_t *s, byte_slice_t data, int32_t offset);
static int32_t str_index(const enc_string_t *s, int32_t start, int32_t i);
static int32_t str_extra_bytes(const enc_string_t *s);


extern plctag_error_code_t enc_check(const char *attrs, const char *defaults)
{
    enc_string_t s;
    byte_slice_t order;

    for(size_t i = 0; i < sizeof(enc_order_attrs) / sizeof(enc_order_attrs[0]); i++) {
        if(attr_get_str(attrs, enc_order_attrs[i], &order) == PLCTAG_STATUS_OK && !order_valid(order)) {
            pdebug(DEBUG_WARN, 0, "Byte order \"%.*s\" must use each position once.", (int)byte_slice_len(order),
                   (const char *)byte_slice_get_data(order));
            return PLCTAG_ERR_BAD_PARAM;
        }
    }

    if(!width_valid(enc_get_int(attrs, defaults, ATTR_STR_COUNT_WORD_BYTES))
       || !width_valid(enc_get_int(attrs, defaults, ATTR_WRITE_PAD_ALIGNMENT_BYTES))) {
        pdebug(DEBUG_WARN, 0, "str_count_word_bytes and write_pad_alignment_bytes must be 0, 1, 2 or 4.");
        return PLCTAG_ERR_BAD_PARAM;
    }

    enc_string(attrs, defaults, &s);

    if(s.is_counted && s.count_word_bytes == 0) {
        pdebug(DEBUG_WARN, 0, "A counted string needs str_count_word_bytes.");
        return PLCTAG_ERR_BAD_PARAM;
    }

    if(s.is_fixed_length && s.total_length == 0) {
        pdebug(DEBUG_WARN, 0, "A fixed length string needs str_total_length.");
        return PLCTAG_ERR_BAD_PARAM;
    }

    if(s.total_length > 0 && s.max_capacity + str_extra_bytes(&s) > s.total_length) {
        pdebug(DEBUG_WARN, 0, "str_total_length %d is less than the string's parts, %d.", (int)s.total_length,
               (int)(s.max_capacity + str_extra_bytes(&s)));
        return PLCTAG_ERR_BAD_PARAM;
    }

    return PLCTAG_STATUS_OK;
}


/* both strings passed attr_check(), so the gets cannot fail */
extern int64_t enc_get_int(const char *attrs, const char *defaults, attr_id_t id)
{
    int64_t value = 0;

    if(attr_present(attrs, id)) {
        (void)attr_get_int(attrs, id, &value);
    } else {
        (void)attr_get_int(defaults, id, &value);
    }

    return value;
}


/* the table's length range makes the order string exactly n long; order_valid() passed it at create */
extern void enc_order(const char *attrs, const char *defaults, attr_id_t id, int32_t n, uint8_t order[ENC_ORDER_MAX])
{
    byte_slice_t s;
    const uint8_t *digits = NULL;

    for(int32_t i = 0; i < ENC_ORDER_MAX; i++) { order[i] = (uint8_t)i; }

    if(id == ATTR_NONE) { return; }

    if(attr_get_str(attrs, id, &s) != PLCTAG_STATUS_OK && attr_get_str(defaults, id, &s) != PLCTAG_STATUS_OK) { return; }

    digits = byte_slice_get_data(s);

    for(int32_t i = 0; i < n && i < byte_slice_len(s); i++) { order[i] = (uint8_t)(digits[i] - '0'); }
}


extern uint64_t enc_read_uint(const uint8_t *data, int32_t n, const uint8_t order[ENC_ORDER_MAX])
{
    uint64_t value = 0;

    for(int32_t i = 0; i < n; i++) { value |= (uint64_t)data[order[i]] << (8 * i); }

    return value;
}


extern void enc_write_uint(uint8_t *data, int32_t n, const uint8_t order[ENC_ORDER_MAX], uint64_t value)
{
    for(int32_t i = 0; i < n; i++) { data[order[i]] = (uint8_t)(value >> (8 * i)); }
}


extern void enc_string(const char *attrs, const char *defaults, enc_string_t *out)
{
    memset(out, 0, sizeof(*out));

    out->count_word_bytes = enc_get_int(attrs, defaults, ATTR_STR_COUNT_WORD_BYTES);
    out->max_capacity = enc_get_int(attrs, defaults, ATTR_STR_MAX_CAPACITY);
    out->pad_bytes = enc_get_int(attrs, defaults, ATTR_STR_PAD_BYTES);
    out->total_length = enc_get_int(attrs, defaults, ATTR_STR_TOTAL_LENGTH);
    out->is_byte_swapped = enc_get_int(attrs, defaults, ATTR_STR_IS_BYTE_SWAPPED) != 0;
    out->is_counted = enc_get_int(attrs, defaults, ATTR_STR_IS_COUNTED) != 0;
    out->is_fixed_length = enc_get_int(attrs, defaults, ATTR_STR_IS_FIXED_LENGTH) != 0;
    out->is_zero_terminated = enc_get_int(attrs, defaults, ATTR_STR_IS_ZERO_TERMINATED) != 0;

    enc_order(attrs, defaults, ATTR_INT16_BYTE_ORDER, 2, out->int16_order);
    enc_order(attrs, defaults, ATTR_INT32_BYTE_ORDER, 4, out->int32_order);
}


extern int32_t enc_str_length(const enc_string_t *s, byte_slice_t data, int32_t offset) { return str_count(s, data, offset); }


/* the capacity, or the length when the layout gives none */
extern int32_t enc_str_capacity(const enc_string_t *s, byte_slice_t data, int32_t offset)
{
    int32_t count = str_count(s, data, offset);

    if(count < 0 || s->max_capacity == 0) { return count; }

    return (int32_t)s->max_capacity;
}


/* the bytes the string takes in the data: a fixed length string always takes its whole capacity */
extern int32_t enc_str_total_length(const enc_string_t *s, byte_slice_t data, int32_t offset)
{
    int32_t count = str_count(s, data, offset);

    if(count < 0) { return count; }

    return (s->is_fixed_length ? (int32_t)s->max_capacity : count) + str_extra_bytes(s);
}


extern plctag_error_code_t enc_str_get(const enc_string_t *s, byte_slice_t data, int32_t offset, char *buf, int32_t buf_len)
{
    const uint8_t *d = byte_slice_get_data(data);
    int32_t count = 0;
    int32_t n = 0;
    int32_t idx = 0;

    if(!buf) { return PLCTAG_ERR_NULL_PTR; }

    if(buf_len < 1) { return PLCTAG_ERR_BAD_PARAM; }

    buf[0] = 0;

    count = str_count(s, data, offset);
    if(count < 0) { return count; }

    n = count < buf_len - 1 ? count : buf_len - 1;

    for(int32_t i = 0; i < n; i++) {
        idx = str_index(s, offset + (int32_t)s->count_word_bytes, i);
        if(idx >= byte_slice_len(data)) {
            buf[0] = 0;
            return PLCTAG_ERR_OUT_OF_BOUNDS;
        }

        buf[i] = (char)d[idx];
    }

    buf[n] = 0;

    return PLCTAG_STATUS_OK;
}


/* every index is checked before the first write, so a refused set changes nothing */
extern plctag_error_code_t enc_str_set(const enc_string_t *s, byte_slice_t data, int32_t offset, const char *str)
{
    uint8_t *d = byte_slice_get_data(data);
    int32_t len = byte_slice_len(data);
    int32_t start = offset + (int32_t)s->count_word_bytes;
    int32_t count = 0;
    int32_t total = 0;
    size_t slen = 0;

    if(!str) { return PLCTAG_ERR_NULL_PTR; }

    /* a fixed length string is written whole, so the count in the data, which may be garbage, is not needed */
    count = str_count(s, data, offset);
    if(count < 0 && !(s->is_fixed_length && count == PLCTAG_ERR_BAD_DATA)) { return count; }

    slen = strlen(str);

    if((s->max_capacity > 0 && slen > (size_t)s->max_capacity) || slen > (size_t)len
       || (s->count_word_bytes == 1 && slen > UINT8_MAX) || (s->count_word_bytes == 2 && slen > INT16_MAX)) {
        return PLCTAG_ERR_TOO_LARGE;
    }

    /* ponytail: no allow_field_resize, so a string that is not fixed length keeps its length */
    if(!s->is_fixed_length && (int32_t)slen != count) { return PLCTAG_ERR_NOT_ALLOWED; }

    total = (s->is_fixed_length ? (int32_t)s->max_capacity : (int32_t)slen) + str_extra_bytes(s);
    if(total > len - offset || (slen > 0 && str_index(s, start, (int32_t)slen - 1) >= len)) {
        return PLCTAG_ERR_OUT_OF_BOUNDS;
    }

    memset(d + offset, 0, (size_t)total);

    if(s->count_word_bytes == 1) { d[offset] = (uint8_t)slen; }
    if(s->count_word_bytes == 2) { enc_write_uint(d + offset, 2, s->int16_order, slen); }
    if(s->count_word_bytes == 4) { enc_write_uint(d + offset, 4, s->int32_order, slen); }

    for(int32_t i = 0; i < (int32_t)slen; i++) { d[str_index(s, start, i)] = (uint8_t)str[i]; }

    return PLCTAG_STATUS_OK;
}


/* "0123", "3210", "10": each position below the length exactly once */
static bool order_valid(byte_slice_t order)
{
    const uint8_t *digits = byte_slice_get_data(order);
    int32_t n = byte_slice_len(order);
    bool taken[ENC_ORDER_MAX] = {false};

    for(int32_t i = 0; i < n; i++) {
        if(digits[i] < '0' || digits[i] >= '0' + n || taken[digits[i] - '0']) { return false; }

        taken[digits[i] - '0'] = true;
    }

    return true;
}


static bool width_valid(int64_t width) { return width == 0 || width == 1 || width == 2 || width == 4; }


/*
 * The characters in the data: the count word, or a scan to the NUL that stops at the end of a fixed length
 * string's capacity or of the data.  A fixed length string must lie wholly inside the data.  The count comes from
 * the PLC, so a negative count, or one past the capacity or the data, is PLCTAG_ERR_BAD_DATA.
 */
static int32_t str_count(const enc_string_t *s, byte_slice_t data, int32_t offset)
{
    const uint8_t *d = byte_slice_get_data(data);
    int32_t len = byte_slice_len(data);
    int32_t start = 0;
    int32_t end = len;
    int32_t count = 0;

    if(!s->is_counted && !s->is_zero_terminated) { return PLCTAG_ERR_UNSUPPORTED; }

    if(offset < 0 || offset > len - (int32_t)s->count_word_bytes) { return PLCTAG_ERR_OUT_OF_BOUNDS; }

    if(s->is_fixed_length && (int64_t)offset + s->max_capacity + str_extra_bytes(s) > len) {
        return PLCTAG_ERR_OUT_OF_BOUNDS;
    }

    start = offset + (int32_t)s->count_word_bytes;

    if(s->is_counted) {
        if(s->count_word_bytes == 1) { count = d[offset]; }
        if(s->count_word_bytes == 2) { count = (int16_t)enc_read_uint(d + offset, 2, s->int16_order); }
        if(s->count_word_bytes == 4) { count = (int32_t)enc_read_uint(d + offset, 4, s->int32_order); }

        if(count < 0 || (s->is_fixed_length && count > s->max_capacity) || count > len - start) {
            return PLCTAG_ERR_BAD_DATA;
        }

        return count;
    }

    if(s->is_fixed_length && s->max_capacity <= len - start) { end = start + (int32_t)s->max_capacity; }

    while(str_index(s, start, count) < end && d[str_index(s, start, count)] != 0) { count++; }

    return count;
}


/* where character i is: byte swapped strings swap each pair (PLC-5) */
static int32_t str_index(const enc_string_t *s, int32_t start, int32_t i) { return start + (s->is_byte_swapped ? (i ^ 1) : i); }


/* the bytes a string takes besides its characters */
static int32_t str_extra_bytes(const enc_string_t *s)
{
    return (int32_t)s->count_word_bytes + (s->is_zero_terminated ? 1 : 0) + (int32_t)s->pad_bytes;
}
