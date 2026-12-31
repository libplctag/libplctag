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
 * special_tags.c and special_udt.c are compiled in to reach their static helpers.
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
#include <utils/time_utils.h>

#include "../../libplctag/protocols/ab/special_tags.c"
#include "../../libplctag/protocols/ab/special_udt.c"


#define BUF_SIZE (512)

static int32_t put_u16(uint8_t *buf, int32_t offset, uint16_t value);
static int32_t put_u32(uint8_t *buf, int32_t offset, uint32_t value);
static int32_t put_entry(uint8_t *buf, int32_t offset, uint32_t instance, uint16_t type, uint16_t elem_size,
                         const uint32_t dims[3], const char *name, int32_t name_len);
static int32_t put_member(uint8_t *buf, int32_t offset, uint16_t metadata, uint16_t type, uint32_t member_offset);
static int32_t put_name(uint8_t *buf, int32_t offset, const char *name);
static int32_t put_string_udt(uint8_t *buf, uint16_t udt_id, uint16_t data_type, const char *len_name);
static void assert_contains(struct ab_tag_t *tag, const char *expected);
static void set_data(struct ab_tag_t *tag, const uint8_t *data, int32_t size, ab_data_format_t format);
static int32_t put_long_entry(uint8_t *buf, int32_t offset, const char *name, int32_t name_len, uint16_t claimed_len);
static void assert_data(struct ab_tag_t *tag, const char *expected);
static int64_t time_udts_json(int32_t num_udts, uint16_t member_udt_id);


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
    size = put_entry(raw, size, 70001, 0x05C1, 1, no_dims, "Bit", 3);

    set_data(&tag, raw, size, AB_DATA_FORMAT_JSON);
    tag.tag_string_base = (char *)"p=1&g=\"x";

    assert_int_equal(special_tags_to_json(&tag), PLCTAG_STATUS_OK);
    assert_data(&tag, "{\"format\":\"libplctag.tags\",\"version\":1,\"tags\":["
                      "{\"name\":\"a\\\"b\\\\\\u0001\",\"instance_id\":7,\"type\":{\"kind\":\"atomic\",\"code\":196,\"name\":\"DINT\"},\"data_type\":\"INT32\",\"is_system\":false,\"elem_size\":4,\"dims\":[],\"dim_starts\":[],"
                      "\"tag_string\":null},"
                      "{\"name\":\"Arr\",\"instance_id\":8,\"type\":{\"kind\":\"atomic\",\"code\":195,\"name\":\"INT\"},\"data_type\":\"INT16\",\"is_system\":false,\"elem_size\":2,\"dims\":[2,3],\"dim_starts\":[0,0],"
                      "\"tag_string\":\"p=1&g=\\\"x&elem_count=6&name=Arr\"},"
                      "{\"name\":\"Sys\",\"instance_id\":9,\"type\":{\"kind\":\"system\",\"udt_id\":4046},\"data_type\":\"STRING\",\"udt_id\":4046,\"is_system\":true,\"string\":{\"str_is_counted\":1,\"str_count_word_bytes\":4,\"str_is_fixed_length\":1,\"str_is_zero_terminated\":0,\"str_is_byte_swapped\":0,\"str_max_capacity\":82,\"str_pad_bytes\":2,\"str_total_length\":88},\"elem_size\":88,\"dims\":[],\"dim_starts\":[],"
                      "\"tag_string\":\"p=1&g=\\\"x&elem_count=1&name=Sys\"},"
                      "{\"name\":\"Odd\",\"instance_id\":70000,\"type\":{\"kind\":\"atomic\",\"code\":224,\"name\":null},\"data_type\":\"UNKNOWN\",\"is_system\":false,\"elem_size\":1,\"dims\":[],\"dim_starts\":[],"
                      "\"tag_string\":\"p=1&g=\\\"x&elem_count=1&name=Odd\"},"
                      "{\"name\":\"Bit\",\"instance_id\":70001,\"type\":{\"kind\":\"atomic\",\"code\":193,\"name\":\"BOOL\"},\"data_type\":\"BOOL\",\"is_system\":false,\"bit\":5,\"elem_size\":1,\"dims\":[],\"dim_starts\":[],"
                      "\"tag_string\":\"p=1&g=\\\"x&elem_count=1&name=Bit\"}"
                      "]}");
}


/* a tag string has no escaping: a name that would add attributes to it, or end it, gets none.  The entry stays. */
static void test_unsafe_name_has_no_tag_string(void **state) {
    const struct {
        const char *name;
        int32_t name_len;
        const char *expected;
    } cases[] = {
        {"T&gateway=127.0.0.1:46021", 25, "\"tag_string\":null}"},
        {"T&", 2, "\"tag_string\":null}"},
        {"&", 1, "\"tag_string\":null}"},
        {"Program:X.T&path=1,5", 20, "\"tag_string\":null}"},
        {"T\x01", 2, "\"tag_string\":null}"},
        {"T\x1f", 2, "\"tag_string\":null}"},
        {"T\0U", 3, "\"tag_string\":null}"},
        {"a\"b\\", 4, "\"tag_string\":\"base&elem_count=1&name=a\\\"b\\\\\"}"},
        {"T=5 \xc3\xa9", 6, "\"tag_string\":\"base&elem_count=1&name=T=5 \xc3\xa9\"}"},
    };
    static const uint32_t no_dims[3] = {0, 0, 0};

    (void)state;

    for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct ab_tag_t tag;
        uint8_t raw[BUF_SIZE];
        char expected[BUF_SIZE];
        int32_t size = put_entry(raw, 0, 1, 0x00C4, 4, no_dims, cases[i].name, cases[i].name_len);

        size = put_entry(raw, size, 2, 0x00C4, 4, no_dims, "Next", 4);
        set_data(&tag, raw, size, AB_DATA_FORMAT_JSON);
        tag.tag_string_base = (char *)"base";

        snprintf(expected, sizeof(expected), "\"dim_starts\":[],%s,{\"name\":\"Next\",\"instance_id\":2,", cases[i].expected);

        assert_int_equal(special_tags_to_json(&tag), PLCTAG_STATUS_OK);
        assert_contains(&tag, expected);
    }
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
                      "{\"name\":\"A\",\"instance_id\":1,\"type\":{\"kind\":\"atomic\",\"code\":196,\"name\":\"DINT\"},\"data_type\":\"INT32\",\"is_system\":false,\"elem_size\":4,\"dims\":[],\"dim_starts\":[],"
                      "\"tag_string\":\"base&elem_count=1&name=A\"},"
                      "{\"name\":\"Program:Main\",\"instance_id\":2,\"type\":{\"kind\":\"system\",\"code\":104,\"name\":null},\"data_type\":\"UNKNOWN\",\"is_system\":true,\"elem_size\":0,\"dims\":[],\"dim_starts\":[],"
                      "\"tag_string\":\"base&elem_count=1&name=Program:Main\"},"
                      "{\"name\":\"B\",\"instance_id\":3,\"type\":{\"kind\":\"atomic\",\"code\":196,\"name\":\"DINT\"},\"data_type\":\"INT32\",\"is_system\":false,\"elem_size\":4,\"dims\":[],\"dim_starts\":[],"
                      "\"tag_string\":\"base&elem_count=1&name=B\"},"
                      "{\"name\":\"Program:Main.x\",\"instance_id\":1,\"type\":{\"kind\":\"atomic\",\"code\":196,\"name\":\"DINT\"},\"data_type\":\"INT32\",\"is_system\":false,\"elem_size\":4,\"dims\":[3],\"dim_starts\":[0],"
                      "\"tag_string\":\"base&elem_count=3&name=Program:Main.x\"},"
                      "{\"name\":\"Program:Main.yy\",\"instance_id\":2,\"type\":{\"kind\":\"atomic\",\"code\":202,\"name\":\"REAL\"},\"data_type\":\"FLOAT32\",\"is_system\":false,\"elem_size\":4,\"dims\":[],\"dim_starts\":[],"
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
                      "{\"name\":\"A\",\"instance_id\":1,\"type\":{\"kind\":\"atomic\",\"code\":196,\"name\":\"DINT\"},\"data_type\":\"INT32\",\"is_system\":false,\"elem_size\":4,\"dims\":[],\"dim_starts\":[],"
                      "\"tag_string\":\"base&elem_count=1&name=A\"},"
                      "{\"name\":\"Program:Bad\",\"instance_id\":2,\"type\":{\"kind\":\"system\",\"code\":104,\"name\":null},\"data_type\":\"UNKNOWN\",\"is_system\":true,\"elem_size\":0,\"dims\":[],\"dim_starts\":[],"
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

    assert_int_equal(logix_udt_to_record(&tag), PLCTAG_STATUS_OK);
    assert_int_equal(udt_records_to_json(&tag), PLCTAG_STATUS_OK);
    assert_data(&tag, "{\"format\":\"libplctag.udt\",\"version\":1,\"udt_id\":9,\"name\":\"Thing\",\"instance_size\":24,\"fields\":["
                      "{\"name\":\"x\",\"offset\":0,\"type\":{\"kind\":\"atomic\",\"code\":196,\"name\":\"DINT\"},\"data_type\":\"INT32\",\"is_system\":false},"
                      "{\"name\":\"flag\",\"offset\":4,\"type\":{\"kind\":\"atomic\",\"code\":193,\"name\":\"BOOL\"},\"data_type\":\"BOOL\",\"is_system\":false,\"bit\":3},"
                      "{\"name\":\"arr\",\"offset\":8,\"type\":{\"kind\":\"atomic\",\"code\":196,\"name\":\"DINT\"},\"data_type\":\"INT32\",\"is_system\":false,\"array\":3},"
                      "{\"name\":null,\"offset\":20,\"type\":{\"kind\":\"udt\",\"udt_id\":2},\"data_type\":\"UDT\",\"udt_id\":2,\"is_system\":false}"
                      "]}");
}


/* a type word gives the same data_type whatever the PLC calls it, and a DWORD means what the PLC means by it. */
static void test_data_types(void **state) {
    const struct {
        plc_type_t plc_type;
        uint16_t type;
        const char *expected;
    } cases[] = {
        {AB_PLC_LGX, 0x00C1, "\"data_type\":\"BOOL\""},           {AB_PLC_LGX, 0x20D3, "\"data_type\":\"BOOL_ARRAY\""},
        {AB_PLC_LGX, 0x00C2, "\"data_type\":\"INT8\""},           {AB_PLC_LGX, 0x00C5, "\"data_type\":\"INT64\""},
        {AB_PLC_LGX, 0x00C9, "\"data_type\":\"UINT64\""},         {AB_PLC_LGX, 0x00CB, "\"data_type\":\"FLOAT64\""},
        {AB_PLC_LGX, 0x0007, "\"data_type\":\"UNKNOWN\""},        {AB_PLC_LGX, 0x00DE, "\"data_type\":\"STRING\""},
        {AB_PLC_LGX, 0x0068, "\"data_type\":\"UNKNOWN\""},        {AB_PLC_MICRO800, 0x20D3, "\"data_type\":\"UINT32\""},
        {AB_PLC_OMRON_NJNX, 0x20D3, "\"data_type\":\"UINT32\""},  {AB_PLC_OMRON_NJNX, 0x20C1, "\"data_type\":\"BOOL_ARRAY\""},
        {AB_PLC_OMRON_NJNX, 0x0007, "\"data_type\":\"INT32\""},   {AB_PLC_OMRON_NJNX, 0x0009, "\"data_type\":\"TIME\""},
        {AB_PLC_OMRON_NJNX, 0x0004, "\"data_type\":\"BCD16\""},   {AB_PLC_OMRON_NJNX, 0x0005, "\"data_type\":\"BCD32\""},
        {AB_PLC_OMRON_NJNX, 0x0006, "\"data_type\":\"BCD64\""},   {AB_PLC_OMRON_NJNX, 0x0003, "\"data_type\":\"UNKNOWN\""},
        {AB_PLC_OMRON_NJNX, 0x000C, "\"data_type\":\"UNION\""},   {AB_PLC_OMRON_NJNX, 0x000D, "\"data_type\":\"UNKNOWN\""},
        {AB_PLC_OMRON_NJNX, 0x00D2, "\"data_type\":\"UINT16\""},  {AB_PLC_OMRON_NJNX, 0x8FCE, "\"data_type\":\"UDT\""},
    };
    static const uint32_t no_dims[3] = {1, 0, 0};

    (void)state;

    for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct ab_tag_t tag;
        uint8_t raw[BUF_SIZE];
        int32_t size = put_entry(raw, 0, 1, cases[i].type, 4, no_dims, "A", 1);

        set_data(&tag, raw, size, AB_DATA_FORMAT_JSON);
        tag.plc_type = cases[i].plc_type;
        tag.tag_string_base = (char *)"base";

        assert_int_equal(special_tags_to_json(&tag), PLCTAG_STATUS_OK);
        assert_contains(&tag, cases[i].expected);
    }
}


/* strings on their own: the layout an Omron and a Micro800 give them. */
static void test_atomic_string_layouts(void **state) {
    static const uint32_t no_dims[3] = {0, 0, 0};
    struct ab_tag_t tag;
    uint8_t raw[BUF_SIZE];
    int32_t size = put_entry(raw, 0, 1, 0x00D0, 256, no_dims, "S", 1);

    (void)state;

    set_data(&tag, raw, size, AB_DATA_FORMAT_JSON);
    tag.plc_type = AB_PLC_OMRON_NJNX;
    tag.tag_string_base = (char *)"base";
    assert_int_equal(special_tags_to_json(&tag), PLCTAG_STATUS_OK);
    assert_contains(&tag, "\"data_type\":\"STRING\",\"is_system\":false,\"string\":{\"str_is_counted\":1,\"str_count_word_bytes\":2,"
                          "\"str_is_fixed_length\":0,\"str_is_zero_terminated\":0,\"str_is_byte_swapped\":0,"
                          "\"str_max_capacity\":255,\"str_pad_bytes\":0,\"str_total_length\":0}");

    size = put_entry(raw, 0, 1, 0x00DA, 0, no_dims, "S", 1);
    set_data(&tag, raw, size, AB_DATA_FORMAT_JSON);
    tag.plc_type = AB_PLC_MICRO800;
    tag.tag_string_base = (char *)"base";
    assert_int_equal(special_tags_to_json(&tag), PLCTAG_STATUS_OK);
    assert_contains(&tag, "\"string\":{\"str_is_counted\":1,\"str_count_word_bytes\":1,");

    /* a type with no layout that the attributes can give. */
    size = put_entry(raw, 0, 1, 0x00D5, 0, no_dims, "S", 1);
    set_data(&tag, raw, size, AB_DATA_FORMAT_JSON);
    tag.tag_string_base = (char *)"base";
    assert_int_equal(special_tags_to_json(&tag), PLCTAG_STATUS_OK);
    assert_contains(&tag, "\"data_type\":\"STRING\",\"is_system\":false,\"string\":null,");
}


/* a UDT of LEN, a DINT, and DATA, a SINT array, is a string: the UDTs read after the listing say which are. */
static void test_len_and_data_is_a_string(void **state) {
    const struct {
        uint16_t data_type;
        const char *len_name;
        bool is_string;
    } cases[] = {{0x20C2, "LEN", true}, {0x20C2, "Len", true}, {0x20C2, "Count", false}, {0x20CA, "LEN", false}, {0x00C2, "LEN", false}};
    static const uint32_t no_dims[3] = {0, 0, 0};
    static const uint32_t four[3] = {4, 0, 0};

    (void)state;

    for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct ab_tag_t tag;
        uint8_t raw[BUF_SIZE] = {0};
        int32_t size = put_entry(raw, 0, 1, 0x8300, 16, no_dims, "Other", 5);
        int32_t listing = 0;

        size = put_entry(raw, size, 2, 0xA123, 16, four, "S", 1);
        size = put_entry(raw, size, 3, 0x8FCE, 88, no_dims, "Built", 5);
        size = put_entry(raw, size, 4, 0x9050, 88, no_dims, "Sys", 3);
        listing = size;
        size += put_string_udt(raw + size, 0x123, cases[i].data_type, cases[i].len_name);

        set_data(&tag, raw, size, AB_DATA_FORMAT_JSON);
        tag.elem_type = AB_TYPE_TAG_ENTRY;
        tag.tag_string_base = (char *)"base";
        tag.string_udts = listing;
        tag.udt_start = listing;

        assert_int_equal(logix_udt_to_record(&tag), PLCTAG_STATUS_OK);

        /* the UDTs to read, in order: not the built-in STRING, nor a system type. */
        assert_int_equal(next_udt_id(&tag), 0x123);
        tag.udt_id = 0x123;
        assert_int_equal(next_udt_id(&tag), 0x300);
        tag.udt_id = 0x300;
        assert_int_equal(next_udt_id(&tag), 0);

        assert_int_equal(special_tags_to_json(&tag), PLCTAG_STATUS_OK);

        if(cases[i].is_string) {
            assert_contains(&tag, "\"data_type\":\"STRING\",\"udt_id\":291,\"is_system\":false,\"string\":{\"str_is_counted\":1,"
                                  "\"str_count_word_bytes\":4,\"str_is_fixed_length\":1,\"str_is_zero_terminated\":0,"
                                  "\"str_is_byte_swapped\":0,\"str_max_capacity\":10,\"str_pad_bytes\":2,\"str_total_length\":16},"
                                  "\"elem_size\":16,\"dims\":[4],\"dim_starts\":[0],"
                                  "\"tag_string\":\"base&str_max_capacity=10&str_pad_bytes=2&str_total_length=16&elem_count=4&name=S\"}");
        } else {
            assert_contains(&tag, "\"data_type\":\"UDT\",\"udt_id\":291,\"is_system\":false,\"elem_size\":16");
        }
    }
}


/* @udt/9 with a member that is a string: the string's own definition, read after it, is not in the JSON. */
static void test_udt_with_a_string_member(void **state) {
    struct ab_tag_t tag;
    uint8_t raw[BUF_SIZE] = {0};
    int32_t size = 0;

    (void)state;

    size = put_u16(raw, size, 9);
    size = put_u32(raw, size, 0);
    size = put_u32(raw, size, 36);
    size = put_u16(raw, size, 2);
    size = put_u16(raw, size, 0x1234);
    size = put_member(raw, size, 0, 0x00C4, 0);
    size = put_member(raw, size, 2, 0xA123, 4);
    size = put_name(raw, size, "Outer;n");
    size = put_name(raw, size, "n");
    size = put_name(raw, size, "s");

    set_data(&tag, raw, size, AB_DATA_FORMAT_JSON);
    tag.elem_type = AB_TYPE_TAG_UDT;
    tag.udt_id = 9;
    assert_int_equal(logix_udt_to_record(&tag), PLCTAG_STATUS_OK);

    tag.string_udts = (int32_t)tag.size;
    tag.udt_start = (int32_t)tag.size;
    tag.udt_id = 0;
    assert_int_equal(next_udt_id(&tag), 0x123);
    tag.udt_id = 0x123;
    assert_int_equal(next_udt_id(&tag), 0);

    size = put_string_udt(raw, 0x123, 0x20C2, "LEN");
    tag.data = mem_realloc(tag.data, tag.size, tag.size + size);
    assert_non_null(tag.data);
    mem_copy(tag.data + tag.size, raw, size);
    tag.size += size;
    assert_int_equal(logix_udt_to_record(&tag), PLCTAG_STATUS_OK);

    assert_int_equal(end_udt_read(&tag), PLCTAG_STATUS_OK);
    assert_int_equal(tag.elem_size, tag.size);
    assert_int_equal(tag.data[tag.size - 1], '}');
    for(int i = 0; i + 6 <= tag.size; i++) { assert_true(memcmp(tag.data + i, "Text10", 6) != 0); }
    assert_contains(&tag, "\"data_type\":\"STRING\",\"udt_id\":291,\"is_system\":false,\"string\":{\"str_is_counted\":1,"
                          "\"str_count_word_bytes\":4,\"str_is_fixed_length\":1,\"str_is_zero_terminated\":0,"
                          "\"str_is_byte_swapped\":0,\"str_max_capacity\":10,\"str_pad_bytes\":2,\"str_total_length\":16},"
                          "\"array\":2}]}");
}


/* the time to make the @udts JSON of num_udts UDTs, all of whose members have the type member_udt_id. */
static int64_t time_udts_json(int32_t num_udts, uint16_t member_udt_id) {
    const int32_t num_members = 100;
    const int32_t names = UDT_RECORD_HEADER_SIZE + (num_members * UDT_RECORD_MEMBER_SIZE);
    const int32_t record_size = names + num_members + 4; /* the names are all empty */
    struct ab_tag_t tag;
    int64_t start = 0;

    memset(&tag, 0, sizeof(tag));
    tag.data = (uint8_t *)mem_alloc(num_udts * record_size);
    assert_non_null(tag.data);
    tag.size = num_udts * record_size;
    tag.data_format = AB_DATA_FORMAT_JSON;
    tag.plc_type = AB_PLC_LGX;
    tag.elem_type = AB_TYPE_TAG_UDT;
    tag.all_udts = true;

    for(int32_t i = 0; i < num_udts; i++) {
        uint8_t *record = tag.data + (i * record_size);

        /* the last one has an ID that a Logix cannot have. */
        special_put_u32(record, (uint32_t)record_size);
        special_put_u32(record + UDT_RECORD_ID_OFFSET, (i < num_udts - 1) ? (uint32_t)(i + 1) : 65535);
        special_put_u16(record + UDT_RECORD_NUM_MEMBERS_OFFSET, (uint16_t)num_members);

        for(int32_t j = 0; j < num_members; j++) {
            uint8_t *member = record + UDT_RECORD_HEADER_SIZE + (j * UDT_RECORD_MEMBER_SIZE);

            special_put_u16(member, SPECIAL_TYPE_STRUCT | member_udt_id);
            special_put_u32(member + UDT_RECORD_MEMBER_UDT_ID_OFFSET, member_udt_id);
        }
    }

    start = time_ms();
    assert_int_equal(udt_records_to_json(&tag), PLCTAG_STATUS_OK);
    start = time_ms() - start;

    mem_free(tag.data);

    return start;
}


/* no other AB tag gets its replies while the JSON is made: a type the PLC does not have must not take longer to look up. */
static void test_missing_udts_are_not_slow(void **state) {
    int64_t first_ms = time_udts_json(2000, 1);
    int64_t missing_ms = time_udts_json(2000, 4090);

    (void)state;

    printf("type in the first UDT %d ms, type not there %d ms\n", (int32_t)first_ms, (int32_t)missing_ms);
    assert_true(missing_ms < (5 * first_ms) + 50);
}


/* the PLC's own list of its UDTs, in two replies, and lists that cannot be used. */
static void test_udt_id_list(void **state) {
    struct ab_tag_t tag;
    uint8_t entries[24] = {0};
    int32_t size = 0;

    (void)state;

    size = put_u32(entries, size, 0x13D);
    size = put_u32(entries, size, 0);
    size = put_u32(entries, size, 0x1E7);
    size = put_u32(entries, size, 0);
    size = put_u32(entries, size, 0xFCE);
    size = put_u32(entries, size, 0);

    memset(&tag, 0, sizeof(tag));
    tag.all_udts = true;
    tag.elem_type = AB_TYPE_TAG_UDT;
    tag.last_udt_id = MAX_TEMPLATE_ID;

    assert_int_equal(store_udt_ids(&tag, entries, 16, true), PLCTAG_STATUS_OK);
    assert_int_equal(tag.udt_id, 0x1E7);
    assert_int_equal(store_udt_ids(&tag, entries + 16, 8, false), PLCTAG_STATUS_OK);
    assert_int_equal(tag.size, 3 * UDT_ID_SIZE);

    /* the first ID is not above the last one, and more to come but nothing here: both could go on forever. */
    assert_int_equal(store_udt_ids(&tag, entries, 16, true), PLCTAG_ERR_BAD_REPLY);
    assert_int_equal(store_udt_ids(&tag, entries, 0, true), PLCTAG_ERR_BAD_REPLY);
    assert_int_equal(store_udt_ids(&tag, entries, 7, false), PLCTAG_ERR_BAD_REPLY);

    tag.udt_ids_size = 3 * UDT_ID_SIZE;
    tag.udt_id = 0;
    assert_int_equal(next_udt_id(&tag), 0x13D);
    tag.udt_id = 0x13D;
    assert_int_equal(next_udt_id(&tag), 0x1E7);
    tag.udt_id = 0xFCE;
    assert_int_equal(next_udt_id(&tag), 0);

    /* an ID that a Logix cannot have. */
    tag.udt_id = 0;
    put_u32(entries, 0, MAX_TEMPLATE_ID + 1);
    assert_int_equal(store_udt_ids(&tag, entries, 8, false), PLCTAG_ERR_BAD_REPLY);

    /* no list: every ID. */
    tag.udt_ids_size = 0;
    assert_int_equal(next_udt_id(&tag), 1);

    mem_free(tag.data);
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

    assert_int_equal(logix_udt_to_record(&tag), PLCTAG_ERR_BAD_DATA);
    assert_int_equal(tag.size, size);

    mem_free(tag.data);
}


int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_tags_json),
        cmocka_unit_test(test_unsafe_name_has_no_tag_string),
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
        cmocka_unit_test(test_data_types),
        cmocka_unit_test(test_atomic_string_layouts),
        cmocka_unit_test(test_len_and_data_is_a_string),
        cmocka_unit_test(test_udt_with_a_string_member),
        cmocka_unit_test(test_missing_udts_are_not_slow),
        cmocka_unit_test(test_udt_id_list),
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


/* as a Logix sends it: 16 bytes, <len_name>:DINT and DATA:<data_type>[10]. */
static int32_t put_string_udt(uint8_t *buf, uint16_t udt_id, uint16_t data_type, const char *len_name) {
    int32_t size = put_u16(buf, 0, udt_id);

    size = put_u32(buf, size, 0);
    size = put_u32(buf, size, 16);
    size = put_u16(buf, size, 2);
    size = put_u16(buf, size, 0x4321);
    size = put_member(buf, size, 0, 0x00C4, 0);
    size = put_member(buf, size, 10, data_type, 4);
    size = put_name(buf, size, "Text10;n");
    size = put_name(buf, size, len_name);

    return put_name(buf, size, "DATA");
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
    tag->plc_type = AB_PLC_LGX;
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


/* the tag's data has the text; frees the data. */
static void assert_contains(struct ab_tag_t *tag, const char *expected) {
    size_t len = strlen(expected);
    bool found = false;

    for(size_t i = 0; !found && i + len <= (size_t)tag->size; i++) { found = (memcmp(tag->data + i, expected, len) == 0); }

    if(!found) { fprintf(stderr, "looked for: %s\nin: %.*s\n", expected, (int)tag->size, (const char *)tag->data); }

    mem_free(tag->data);

    assert_true(found);
}
