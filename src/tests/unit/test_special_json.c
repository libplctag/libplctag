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
 * data_format=json for @tags and @udt/N: the encoders turn the listing and UDT bytes, laid out
 * the Logix way for Logix and Omron alike, into JSON.  Hand-built buffers cover escaping,
 * dimensions, system and unknown types, BOOL bits, arrays, missing names, the ';' in a Logix
 * UDT name, data that runs short, tag strings, and the renaming and dropping of program entries.
 * GHSA-6q98-prqj-73mc: a PLC that splits an entry header across two reply fragments, or claims a
 * name longer than the bytes it sent, gets an error, never a read or write past the buffer.
 * Run under ASan: the tag buffers are allocated to exactly their size.
 *
 * special_tags.c is compiled in to reach its static program-listing helpers.
 */

#include "mini_mock.h"

#include <libplctag/lib/libplctag.h>
#include <libplctag/protocols/ab/special_udt.h>
#include <libplctag/protocols/ab/tag.h>
#include <platform.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../libplctag/protocols/ab/special_tags.c"


#define BUF_SIZE (512)

static int32_t put_u16(uint8_t *buf, int32_t offset, uint16_t value);
static int32_t put_u32(uint8_t *buf, int32_t offset, uint32_t value);
static int32_t put_entry(uint8_t *buf, int32_t offset, uint32_t instance, uint16_t type, uint16_t elem_size,
                         const uint32_t dims[3], const char *name, int32_t name_len);
static int32_t put_member(uint8_t *buf, int32_t offset, uint16_t metadata, uint16_t type, uint32_t member_offset);
static int32_t put_name(uint8_t *buf, int32_t offset, const char *name);
static void set_data(struct ab_tag_t *tag, const uint8_t *data, int32_t size, ab_data_format_t format);
static int32_t put_long_entry(uint8_t *buf, int32_t offset, const char *name, int32_t name_len, uint16_t claimed_len);
static void assert_data(struct ab_tag_t *tag, const char *expected);


static void test_tags_json(void **state) {
    static const uint32_t no_dims[3] = {0, 0, 0};
    static const uint32_t grid[3] = {2, 3, 0};
    struct ab_tag_t tag;
    uint8_t raw[BUF_SIZE];
    int32_t size = 0;

    (void)state;

    size = put_entry(raw, size, 7, 0x00C4, 4, no_dims, "a\"b\\\x01", 5);
    size = put_entry(raw, size, 8, 0x40C3, 2, grid, "Arr", 3);
    size = put_entry(raw, size, 9, 0x9FCE, 88, no_dims, "Sys", 3);
    size = put_entry(raw, size, 70000, 0x00E0, 1, no_dims, "Odd", 3);

    set_data(&tag, raw, size, AB_DATA_FORMAT_JSON);
    tag.tag_string_base = (char *)"p=1&g=\"x";

    assert_int_equal(special_tags_to_json(&tag), PLCTAG_STATUS_OK);
    assert_data(&tag, "{\"format\":\"libplctag.tags\",\"version\":1,\"tags\":["
                      "{\"name\":\"a\\\"b\\\\\\u0001\",\"instance_id\":7,\"type\":{\"kind\":\"atomic\",\"code\":196,\"name\":\"DINT\"},\"elem_size\":4,\"dims\":[],\"dim_starts\":[],"
                      "\"tag_string\":\"p=1&g=\\\"x&elem_count=1&name=a\\\"b\\\\\\u0001\"},"
                      "{\"name\":\"Arr\",\"instance_id\":8,\"type\":{\"kind\":\"atomic\",\"code\":195,\"name\":\"INT\"},\"elem_size\":2,\"dims\":[2,3],\"dim_starts\":[0,0],"
                      "\"tag_string\":\"p=1&g=\\\"x&elem_count=6&name=Arr\"},"
                      "{\"name\":\"Sys\",\"instance_id\":9,\"type\":{\"kind\":\"system\",\"udt_id\":4046},\"elem_size\":88,\"dims\":[],\"dim_starts\":[],"
                      "\"tag_string\":\"p=1&g=\\\"x&elem_count=1&name=Sys\"},"
                      "{\"name\":\"Odd\",\"instance_id\":70000,\"type\":{\"kind\":\"atomic\",\"code\":224,\"name\":null},\"elem_size\":1,\"dims\":[],\"dim_starts\":[],"
                      "\"tag_string\":\"p=1&g=\\\"x&elem_count=1&name=Odd\"}"
                      "]}");
}


/* a program's entries, listed after the controller's, are renamed Program:X.Tag. */
static void test_program_entries_are_prefixed(void **state) {
    static const uint32_t no_dims[3] = {0, 0, 0};
    static const uint32_t three[3] = {3, 0, 0};
    struct ab_tag_t tag;
    uint8_t raw[BUF_SIZE];
    int32_t program = 0;
    int32_t size = 0;

    (void)state;

    size = put_entry(raw, size, 1, 0x00C4, 4, no_dims, "A", 1);
    program = size;
    size = put_entry(raw, size, 2, 0x1068, 0, no_dims, "Program:Main", 12);
    size = put_entry(raw, size, 3, 0x00C4, 4, no_dims, "B", 1);

    set_data(&tag, raw, size, AB_DATA_FORMAT_JSON);
    tag.tag_string_base = (char *)"base";
    tag.controller_end = size;

    assert_int_equal(find_program_entry(&tag, 0), program);
    assert_int_equal(find_program_entry(&tag, program + entry_size(tag.data + program)), tag.controller_end);

    /* the program's listing came in after the controller's. */
    size = put_entry(raw, size, 1, 0x20C4, 4, three, "x", 1);
    size = put_entry(raw, size, 2, 0x00CA, 4, no_dims, "yy", 2);
    mem_free(tag.data);
    tag.data = (uint8_t *)mem_alloc(size);
    memcpy(tag.data, raw, (size_t)size);
    tag.program_start = tag.size;
    tag.size = size;
    tag.program_entry = program;

    assert_int_equal(prefix_program_entries(&tag), PLCTAG_STATUS_OK);
    assert_int_equal(tag.offset, tag.size);
    assert_int_equal(special_tags_to_json(&tag), PLCTAG_STATUS_OK);
    assert_data(&tag, "{\"format\":\"libplctag.tags\",\"version\":1,\"tags\":["
                      "{\"name\":\"A\",\"instance_id\":1,\"type\":{\"kind\":\"atomic\",\"code\":196,\"name\":\"DINT\"},\"elem_size\":4,\"dims\":[],\"dim_starts\":[],"
                      "\"tag_string\":\"base&elem_count=1&name=A\"},"
                      "{\"name\":\"Program:Main\",\"instance_id\":2,\"type\":{\"kind\":\"system\",\"code\":104,\"name\":null},\"elem_size\":0,\"dims\":[],\"dim_starts\":[],"
                      "\"tag_string\":\"base&elem_count=1&name=Program:Main\"},"
                      "{\"name\":\"B\",\"instance_id\":3,\"type\":{\"kind\":\"atomic\",\"code\":196,\"name\":\"DINT\"},\"elem_size\":4,\"dims\":[],\"dim_starts\":[],"
                      "\"tag_string\":\"base&elem_count=1&name=B\"},"
                      "{\"name\":\"Program:Main.x\",\"instance_id\":1,\"type\":{\"kind\":\"atomic\",\"code\":196,\"name\":\"DINT\"},\"elem_size\":4,\"dims\":[3],\"dim_starts\":[0],"
                      "\"tag_string\":\"base&elem_count=3&name=Program:Main.x\"},"
                      "{\"name\":\"Program:Main.yy\",\"instance_id\":2,\"type\":{\"kind\":\"atomic\",\"code\":202,\"name\":\"REAL\"},\"elem_size\":4,\"dims\":[],\"dim_starts\":[],"
                      "\"tag_string\":\"base&elem_count=1&name=Program:Main.yy\"}"
                      "]}");
}


/* a program whose listing fails is dropped: its entries and their count go, the controller's stay. */
static void test_failed_program_is_dropped(void **state) {
    static const uint32_t no_dims[3] = {0, 0, 0};
    struct ab_tag_t tag;
    uint8_t raw[BUF_SIZE];
    int32_t program = 0;
    int32_t controller_end = 0;
    int32_t size = 0;

    (void)state;

    size = put_entry(raw, size, 1, 0x00C4, 4, no_dims, "A", 1);
    program = size;
    size = put_entry(raw, size, 2, 0x1068, 0, no_dims, "Program:Bad", 11);
    controller_end = size;
    size = put_entry(raw, size, 3, 0x00C4, 4, no_dims, "partial", 7);

    set_data(&tag, raw, size, AB_DATA_FORMAT_JSON);
    tag.tag_string_base = (char *)"base";
    tag.controller_end = controller_end;
    tag.program_entry = program;
    tag.program_start = controller_end;
    tag.program_elem_count = 2;
    tag.elem_count = 3;
    tag.offset = size;

    assert_int_equal(drop_program_entries(&tag, PLCTAG_ERR_NOT_FOUND), PLCTAG_STATUS_OK);
    assert_int_equal(tag.size, controller_end);
    assert_int_equal(tag.offset, controller_end);
    assert_int_equal(tag.elem_count, 2);

    /* nothing is left to rename, and the next search starts after the dropped program. */
    assert_int_equal(prefix_program_entries(&tag), PLCTAG_STATUS_OK);
    assert_int_equal(find_program_entry(&tag, program + entry_size(tag.data + program)), controller_end);
    assert_int_equal(special_tags_to_json(&tag), PLCTAG_STATUS_OK);
    assert_data(&tag, "{\"format\":\"libplctag.tags\",\"version\":1,\"tags\":["
                      "{\"name\":\"A\",\"instance_id\":1,\"type\":{\"kind\":\"atomic\",\"code\":196,\"name\":\"DINT\"},\"elem_size\":4,\"dims\":[],\"dim_starts\":[],"
                      "\"tag_string\":\"base&elem_count=1&name=A\"},"
                      "{\"name\":\"Program:Bad\",\"instance_id\":2,\"type\":{\"kind\":\"system\",\"code\":104,\"name\":null},\"elem_size\":0,\"dims\":[],\"dim_starts\":[],"
                      "\"tag_string\":\"base&elem_count=1&name=Program:Bad\"}"
                      "]}");
}


static void test_tags_entry_past_the_end(void **state) {
    static const uint32_t no_dims[3] = {0, 0, 0};
    struct ab_tag_t tag;
    uint8_t raw[BUF_SIZE];
    int32_t size = put_entry(raw, 0, 1, 0x00C4, 4, no_dims, "Name", 4);

    (void)state;

    /* the name length says 4 bytes, but only 3 are there. */
    set_data(&tag, raw, size - 1, AB_DATA_FORMAT_JSON);

    assert_int_equal(special_tags_to_json(&tag), PLCTAG_ERR_BAD_DATA);
    assert_int_equal(tag.size, size - 1);
    assert_int_equal(memcmp(tag.data, raw, (size_t)(size - 1)), 0);

    mem_free(tag.data);
}


/* each reply fragment must hold whole entries: a header split over two fragments is refused. */
static void test_fragment_with_partial_entry_is_refused(void **state) {
    static const uint32_t no_dims[3] = {0, 0, 0};
    struct ab_tag_t tag;
    uint8_t raw[BUF_SIZE];
    int32_t first = put_entry(raw, 0, 5, 0x00C4, 4, no_dims, "A", 1);
    int32_t size = put_entry(raw, first, 9, 0x00C4, 4, no_dims, "Bb", 2);

    (void)state;

    memset(&tag, 0, sizeof(tag));

    assert_int_equal(scan_listing_fragment(&tag, raw, raw + size), PLCTAG_STATUS_OK);
    assert_int_equal(tag.next_id, 10);
    assert_int_equal(tag.elem_count, 2);

    /* the first 21 bytes of the second header, then its last byte as the next fragment. */
    tag.next_id = 0;
    assert_int_equal(scan_listing_fragment(&tag, raw, raw + first + ENTRY_HEADER_SIZE - 1), PLCTAG_ERR_OUT_OF_BOUNDS);
    assert_int_equal(scan_listing_fragment(&tag, raw + first + ENTRY_HEADER_SIZE - 1, raw + first + ENTRY_HEADER_SIZE),
                     PLCTAG_ERR_OUT_OF_BOUNDS);

    /* a whole header whose name is cut short. */
    tag.next_id = 0;
    assert_int_equal(scan_listing_fragment(&tag, raw, raw + size - 1), PLCTAG_ERR_OUT_OF_BOUNDS);
}


/* instance IDs only go up: a duplicate, or one below where the fragment was asked from, would loop. */
static void test_fragment_instances_must_increase(void **state) {
    static const uint32_t no_dims[3] = {0, 0, 0};
    struct ab_tag_t tag;
    uint8_t raw[BUF_SIZE];
    int32_t size = 0;

    (void)state;

    /* the same instance twice. */
    size = put_entry(raw, 0, 5, 0x00C4, 4, no_dims, "A", 1);
    size = put_entry(raw, size, 5, 0x00C4, 4, no_dims, "B", 1);
    memset(&tag, 0, sizeof(tag));
    assert_int_equal(scan_listing_fragment(&tag, raw, raw + size), PLCTAG_ERR_BAD_REPLY);

    /* going backward. */
    size = put_entry(raw, 0, 5, 0x00C4, 4, no_dims, "A", 1);
    size = put_entry(raw, size, 3, 0x00C4, 4, no_dims, "B", 1);
    memset(&tag, 0, sizeof(tag));
    assert_int_equal(scan_listing_fragment(&tag, raw, raw + size), PLCTAG_ERR_BAD_REPLY);

    /* a later fragment that repeats the last instance of the one before. */
    size = put_entry(raw, 0, 5, 0x00C4, 4, no_dims, "A", 1);
    memset(&tag, 0, sizeof(tag));
    assert_int_equal(scan_listing_fragment(&tag, raw, raw + size), PLCTAG_STATUS_OK);
    assert_int_equal(scan_listing_fragment(&tag, raw, raw + size), PLCTAG_ERR_BAD_REPLY);
}


/* a controller listing that ends in a header with no name bytes: no program is looked for past it. */
static void test_find_program_entry_stops_at_a_short_entry(void **state) {
    static const uint32_t no_dims[3] = {0, 0, 0};
    struct ab_tag_t tag;
    uint8_t raw[BUF_SIZE];
    int32_t good = put_entry(raw, 0, 1, 0x00C4, 4, no_dims, "A", 1);
    int32_t size = put_long_entry(raw, good, "", 0, 20);

    (void)state;

    set_data(&tag, raw, size, AB_DATA_FORMAT_JSON);
    tag.list_programs = true;
    tag.controller_end = -1;
    tag.program_entry = -1;

    assert_int_equal(find_program_entry(&tag, 0), -1);
    assert_int_equal(list_next_program(&tag), PLCTAG_ERR_BAD_DATA);

    /* only part of a header. */
    tag.size = good + ENTRY_HEADER_SIZE - 1;
    tag.controller_end = tag.size;
    assert_int_equal(find_program_entry(&tag, 0), -1);

    mem_free(tag.data);
}


/* a Program: entry that claims more name than it has is not used to start a program listing. */
static void test_find_program_entry_refuses_a_long_program_name(void **state) {
    struct ab_tag_t tag;
    uint8_t raw[BUF_SIZE];
    int32_t size = put_long_entry(raw, 0, "Program:Main", 12, 200);

    (void)state;

    set_data(&tag, raw, size, AB_DATA_FORMAT_JSON);
    tag.list_programs = true;
    tag.controller_end = -1;
    tag.program_entry = -1;

    assert_int_equal(list_next_program(&tag), PLCTAG_ERR_BAD_DATA);
    assert_int_equal(tag.program_entry, -1);

    mem_free(tag.data);
}


/* a program listing whose last entry claims a 60000-byte name: refused, the buffer unchanged. */
static void test_prefix_program_entries_refuses_a_long_name(void **state) {
    static const uint32_t no_dims[3] = {0, 0, 0};
    struct ab_tag_t tag;
    uint8_t raw[BUF_SIZE];
    int32_t program = 0;
    int32_t program_start = 0;
    int32_t size = 0;

    (void)state;

    program = size;
    size = put_entry(raw, size, 2, 0x1068, 0, no_dims, "Program:Main", 12);
    program_start = size;
    size = put_entry(raw, size, 1, 0x00C4, 4, no_dims, "x", 1);
    size = put_long_entry(raw, size, "y", 1, 60000);

    set_data(&tag, raw, size, AB_DATA_FORMAT_JSON);
    tag.controller_end = program_start;
    tag.program_entry = program;
    tag.program_start = program_start;

    assert_int_equal(prefix_program_entries(&tag), PLCTAG_ERR_BAD_DATA);
    assert_int_equal(tag.size, size);
    assert_int_equal(memcmp(tag.data, raw, (size_t)size), 0);

    mem_free(tag.data);
}


static void test_tags_raw_is_untouched(void **state) {
    static const uint32_t no_dims[3] = {0, 0, 0};
    struct ab_tag_t tag;
    uint8_t raw[BUF_SIZE];
    int32_t size = put_entry(raw, 0, 1, 0x00C4, 4, no_dims, "Name", 4);

    (void)state;

    set_data(&tag, raw, size, AB_DATA_FORMAT_RAW);

    assert_int_equal(special_tags_to_json(&tag), PLCTAG_STATUS_OK);
    assert_int_equal(tag.size, size);
    assert_int_equal(memcmp(tag.data, raw, (size_t)size), 0);

    mem_free(tag.data);
}


static void test_udt_json(void **state) {
    struct ab_tag_t tag;
    uint8_t raw[BUF_SIZE] = {0};
    int32_t size = 0;

    (void)state;

    /* header: ID, member description words, instance size, members, handle. */
    size = put_u16(raw, size, 9);
    size = put_u32(raw, size, 0);
    size = put_u32(raw, size, 24);
    size = put_u16(raw, size, 4);
    size = put_u16(raw, size, 0x1234);

    size = put_member(raw, size, 0, 0x00C4, 0);
    size = put_member(raw, size, 3, 0x00C1, 4);
    size = put_member(raw, size, 3, 0x20C4, 8);
    size = put_member(raw, size, 0, 0x8002, 20);

    /* the last member's name is missing. */
    size = put_name(raw, size, "Thing;n1234");
    size = put_name(raw, size, "x");
    size = put_name(raw, size, "flag");
    size = put_name(raw, size, "arr");

    set_data(&tag, raw, size, AB_DATA_FORMAT_JSON);

    assert_int_equal(special_udt_to_json(&tag), PLCTAG_STATUS_OK);
    assert_int_equal(tag.elem_size, tag.size);
    assert_data(&tag, "{\"format\":\"libplctag.udt\",\"version\":1,\"udt_id\":9,\"name\":\"Thing\",\"instance_size\":24,\"fields\":["
                      "{\"name\":\"x\",\"offset\":0,\"type\":{\"kind\":\"atomic\",\"code\":196,\"name\":\"DINT\"}},"
                      "{\"name\":\"flag\",\"offset\":4,\"type\":{\"kind\":\"atomic\",\"code\":193,\"name\":\"BOOL\"},\"bit\":3},"
                      "{\"name\":\"arr\",\"offset\":8,\"type\":{\"kind\":\"atomic\",\"code\":196,\"name\":\"DINT\"},\"array\":3},"
                      "{\"name\":null,\"offset\":20,\"type\":{\"kind\":\"udt\",\"udt_id\":2}}"
                      "]}");
}


static void test_udt_too_short_for_its_members(void **state) {
    struct ab_tag_t tag;
    uint8_t raw[BUF_SIZE] = {0};
    int32_t size = 0;

    (void)state;

    size = put_u16(raw, size, 9);
    size = put_u32(raw, size, 0);
    size = put_u32(raw, size, 8);
    size = put_u16(raw, size, 2);
    size = put_u16(raw, size, 0);
    size = put_member(raw, size, 0, 0x00C4, 0);

    set_data(&tag, raw, size, AB_DATA_FORMAT_JSON);

    assert_int_equal(special_udt_to_json(&tag), PLCTAG_ERR_BAD_DATA);
    assert_int_equal(tag.size, size);

    mem_free(tag.data);
}


int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_tags_json),
        cmocka_unit_test(test_program_entries_are_prefixed),
        cmocka_unit_test(test_failed_program_is_dropped),
        cmocka_unit_test(test_tags_entry_past_the_end),
        cmocka_unit_test(test_fragment_with_partial_entry_is_refused),
        cmocka_unit_test(test_fragment_instances_must_increase),
        cmocka_unit_test(test_find_program_entry_stops_at_a_short_entry),
        cmocka_unit_test(test_find_program_entry_refuses_a_long_program_name),
        cmocka_unit_test(test_prefix_program_entries_refuses_a_long_name),
        cmocka_unit_test(test_tags_raw_is_untouched),
        cmocka_unit_test(test_udt_json),
        cmocka_unit_test(test_udt_too_short_for_its_members),
    };

    return cmocka_run_group_tests(tests, NULL, NULL);
}


static int32_t put_u16(uint8_t *buf, int32_t offset, uint16_t value) {
    buf[offset] = (uint8_t)(value & 0xFF);
    buf[offset + 1] = (uint8_t)(value >> 8);

    return offset + 2;
}


static int32_t put_u32(uint8_t *buf, int32_t offset, uint32_t value) {
    offset = put_u16(buf, offset, (uint16_t)(value & 0xFFFF));

    return put_u16(buf, offset, (uint16_t)(value >> 16));
}


/* instance (4), type (2), element size (2), three dimensions (4 each), name length (2), name. */
static int32_t put_entry(uint8_t *buf, int32_t offset, uint32_t instance, uint16_t type, uint16_t elem_size,
                         const uint32_t dims[3], const char *name, int32_t name_len) {
    offset = put_u32(buf, offset, instance);
    offset = put_u16(buf, offset, type);
    offset = put_u16(buf, offset, elem_size);

    for(int32_t i = 0; i < 3; i++) { offset = put_u32(buf, offset, dims[i]); }

    offset = put_u16(buf, offset, (uint16_t)name_len);
    memcpy(buf + offset, name, (size_t)name_len);

    return offset + name_len;
}


static int32_t put_member(uint8_t *buf, int32_t offset, uint16_t metadata, uint16_t type, uint32_t member_offset) {
    offset = put_u16(buf, offset, metadata);
    offset = put_u16(buf, offset, type);

    return put_u32(buf, offset, member_offset);
}


/* a zero-terminated name. */
static int32_t put_name(uint8_t *buf, int32_t offset, const char *name) {
    size_t len = strlen(name) + 1;

    memcpy(buf + offset, name, len);

    return offset + (int32_t)len;
}


static void set_data(struct ab_tag_t *tag, const uint8_t *data, int32_t size, ab_data_format_t format) {
    memset(tag, 0, sizeof(*tag));

    tag->data = (uint8_t *)mem_alloc(size);
    memcpy(tag->data, data, (size_t)size);
    tag->size = size;
    tag->data_format = format;
}


/* the tag's data is exactly the expected text; frees it. */
static void assert_data(struct ab_tag_t *tag, const char *expected) {
    int32_t len = (int32_t)strlen(expected);
    bool same = (tag->size == len && memcmp(tag->data, expected, (size_t)len) == 0);

    if(!same) { fprintf(stderr, "got:      %.*s\nexpected: %s\n", (int)tag->size, (const char *)tag->data, expected); }

    mem_free(tag->data);

    assert_true(same);
}


/* an entry with name_len bytes of name that claims claimed_len. */
static int32_t put_long_entry(uint8_t *buf, int32_t offset, const char *name, int32_t name_len, uint16_t claimed_len) {
    static const uint32_t no_dims[3] = {0, 0, 0};
    int32_t end = put_entry(buf, offset, 3, 0x00C4, 4, no_dims, name, name_len);

    put_u16(buf, offset + ENTRY_NAME_LEN_OFFSET, claimed_len);

    return end;
}
