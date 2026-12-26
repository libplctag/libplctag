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
 * A tag's size is not fixed: a packed string read from a Micro800 grows and shrinks with its text.
 * Every accessor must stay inside the size the tag has at the time of the call.  Each step gives
 * the tag a buffer of exactly its new size, so under ASan a read or write one byte past it fails
 * the run.  lib.c is compiled in to reach the tag behind the handle.
 */

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "../../libplctag/lib/lib.c"

#define SYSTEM_TAG "protocol=system&name=version"

#define check(cond, what)                                                              \
    do {                                                                               \
        if(!(cond)) {                                                                  \
            fprintf(stderr, "FAIL %s:%d: size %d: %s (%s)\n", __FILE__, __LINE__, size, what, #cond); \
            failures++;                                                                \
        }                                                                              \
    } while(0)

static int32_t failures = 0;

/* the getters report a bad offset in the tag's status; plc_tag_status() of a system tag does not show it. */
static plc_tag_p the_tag = NULL;

/* a Micro800 SHORT_STRING: one count byte, then the characters, packed. */
static tag_byte_order_t packed_order = {.str_is_defined = 1,
                                        .str_is_counted = 1,
                                        .str_count_word_bytes = 1,
                                        .str_max_capacity = 255,
                                        .int16_order = {0, 1},
                                        .int32_order = {0, 1, 2, 3},
                                        .int64_order = {0, 1, 2, 3, 4, 5, 6, 7},
                                        .float32_order = {0, 1, 2, 3},
                                        .float64_order = {0, 1, 2, 3, 4, 5, 6, 7}};


/* give the tag a buffer of exactly size bytes, filled with 1, 2, 3... */
static void set_buffer(plc_tag_p tag, int size) {
    critical_block(&tag->api_mutex) {
        mem_free(tag->data);
        tag->data = mem_alloc(size);
        tag->size = size;
        for(int i = 0; i < size; i++) { tag->data[i] = (uint8_t)(i + 1); }
    }
}


/* every fixed-width accessor at the last offset that fits, and one past it. */
static void check_numbers(int32_t id, int size) {
#define CHECK_WIDTH(width, getter, setter, type)                                                         \
    if(size >= (width)) {                                                                                \
        check(setter(id, size - (width), (type)1) == PLCTAG_STATUS_OK, #setter " at the end");           \
        check(getter(id, size - (width)) == (type)1, #getter " reads back at the end");                  \
    }                                                                                                    \
    check(setter(id, size - (width) + 1, (type)1) == PLCTAG_ERR_OUT_OF_BOUNDS, #setter " one past the end"); \
    (void)getter(id, size - (width) + 1);                                                                \
    check(the_tag->status == PLCTAG_ERR_OUT_OF_BOUNDS, #getter " one past the end")

    CHECK_WIDTH(1, plc_tag_get_uint8, plc_tag_set_uint8, uint8_t);
    CHECK_WIDTH(1, plc_tag_get_int8, plc_tag_set_int8, int8_t);
    CHECK_WIDTH(2, plc_tag_get_uint16, plc_tag_set_uint16, uint16_t);
    CHECK_WIDTH(2, plc_tag_get_int16, plc_tag_set_int16, int16_t);
    CHECK_WIDTH(4, plc_tag_get_uint32, plc_tag_set_uint32, uint32_t);
    CHECK_WIDTH(4, plc_tag_get_int32, plc_tag_set_int32, int32_t);
    CHECK_WIDTH(4, plc_tag_get_float32, plc_tag_set_float32, float);
    CHECK_WIDTH(8, plc_tag_get_uint64, plc_tag_set_uint64, uint64_t);
    CHECK_WIDTH(8, plc_tag_get_int64, plc_tag_set_int64, int64_t);
    CHECK_WIDTH(8, plc_tag_get_float64, plc_tag_set_float64, double);
#undef CHECK_WIDTH
}


static void check_bits_and_bytes(int32_t id, int size) {
    uint8_t bytes[300];

    check(plc_tag_set_bit(id, size * 8 - 1, 1) == PLCTAG_STATUS_OK, "last bit set");
    check(plc_tag_get_bit(id, size * 8 - 1) == 1, "last bit reads back");
    check(plc_tag_set_bit(id, size * 8, 1) == PLCTAG_ERR_OUT_OF_BOUNDS, "bit past the end set");
    check(plc_tag_get_bit(id, size * 8) == PLCTAG_ERR_OUT_OF_BOUNDS, "bit past the end read");

    check(plc_tag_get_raw_bytes(id, 0, bytes, size) == PLCTAG_STATUS_OK, "all raw bytes");
    check(plc_tag_get_raw_bytes(id, 0, bytes, size + 1) == PLCTAG_ERR_OUT_OF_BOUNDS, "one raw byte too many");
    check(plc_tag_get_raw_bytes(id, size, bytes, 1) == PLCTAG_ERR_OUT_OF_BOUNDS, "raw byte past the end");
    check(plc_tag_set_raw_bytes(id, 0, bytes, size) == PLCTAG_STATUS_OK, "write all raw bytes");
    check(plc_tag_set_raw_bytes(id, 0, bytes, size + 1) == PLCTAG_ERR_OUT_OF_BOUNDS, "write one raw byte too many");
}


/* the count byte comes from the PLC: it can fit the buffer or claim one byte more. */
static void check_strings(plc_tag_p tag, int32_t id, int size) {
    char text[300];

    critical_block(&tag->api_mutex) { tag->data[0] = (uint8_t)(size - 1); }
    check(plc_tag_get_string_length(id, 0) == size - 1, "count that fits");
    check(plc_tag_get_string(id, 0, text, (int)sizeof(text)) == PLCTAG_STATUS_OK, "string that fits");

    if(size <= 255) {
        critical_block(&tag->api_mutex) { tag->data[0] = (uint8_t)size; }
        check(plc_tag_get_string_length(id, 0) == PLCTAG_ERR_OUT_OF_BOUNDS, "count one past the end");
        check(plc_tag_get_string(id, 0, text, (int)sizeof(text)) == PLCTAG_ERR_OUT_OF_BOUNDS, "string one past the end");
        check(plc_tag_set_string(id, 0, "x") == PLCTAG_ERR_OUT_OF_BOUNDS, "set over a count one past the end");
    }

    check(plc_tag_get_string_length(id, size) == PLCTAG_ERR_OUT_OF_BOUNDS, "string starting past the end");

    /* set a string: the buffer follows it, and the size with it. */
    critical_block(&tag->api_mutex) { tag->data[0] = 0; }
    check(plc_tag_set_string(id, 0, "abc") == PLCTAG_STATUS_OK, "set a string");
    check(plc_tag_get_size(id) == size + 3, "the size follows the new string");
    check(plc_tag_get_string(id, 0, text, (int)sizeof(text)) == PLCTAG_STATUS_OK && strcmp(text, "abc") == 0,
          "the new string reads back");
}


int main(void) {
    static const int sizes[] = {1, 2, 7, 16, 3, 256, 9, 1};
    int32_t id = plc_tag_create(SYSTEM_TAG, 0);
    plc_tag_p tag = lookup_tag(id);
    int size = 0;
    tag_byte_order_t *old_order = NULL;
    uint8_t *old_data = NULL;
    int32_t old_size = 0;

    the_tag = tag;

    if(!tag) {
        fprintf(stderr, "FAIL: unable to create the system tag.\n");
        return 1;
    }

    critical_block(&tag->api_mutex) {
        old_order = tag->byte_order;
        old_data = tag->data;
        old_size = tag->size;
        tag->byte_order = &packed_order;
        tag->allow_field_resize = 1;
        tag->data_is_fixed = 0;
        tag->data = NULL;
    }

    for(size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        size = sizes[i];

        set_buffer(tag, size);
        check_numbers(id, size);

        set_buffer(tag, size);
        check_bits_and_bytes(id, size);

        set_buffer(tag, size);
        check_strings(tag, id, size);
    }

    critical_block(&tag->api_mutex) {
        mem_free(tag->data);
        tag->data = old_data;
        tag->size = old_size;
        tag->byte_order = old_order;
        tag->allow_field_resize = 0;
        tag->data_is_fixed = 1;
    }

    rc_dec(tag);
    plc_tag_destroy(id);
    plc_tag_shutdown();

    printf("%s: %" PRId32 " failure(s).\n", failures ? "FAILED" : "PASSED", failures);

    return failures ? 1 : 0;
}
