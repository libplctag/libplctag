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
 * Omron @udt/N walks the members by the next instance each one gives.  A hostile PLC can point
 * back to an instance already read and loop; the next instance must be higher than the current
 * one, or 0 at the end, and fit the 16-bit instance the requests carry.  The instance list walk
 * must not run past the last 16-bit instance either.
 *
 * decode_udt_member() is static, so the file is compiled in here.
 */

#include "mini_mock.h"

#include "../../libplctag/protocols/ab/omron_listing.c"

#include <stdio.h>
#include <string.h>


/* a tag that has read the header of a UDT with two members and is on the first, instance 10. */
static void start_walk(struct ab_tag_t *tag) {
    uint8_t header[UDT_HEADER_SIZE] = {0};

    memset(tag, 0, sizeof(*tag));
    header[10] = 2;
    assert_int_equal(append_bytes(tag, header, UDT_HEADER_SIZE), PLCTAG_STATUS_OK);
    assert_int_equal(append_bytes(tag, NULL, 2 * UDT_MEMBER_SIZE), PLCTAG_STATUS_OK);
    tag->udt_get_fields = 1;
    tag->next_id = 10;
}


static omron_vto_t member(uint32_t next_id) {
    omron_vto_t vto;

    memset(&vto, 0, sizeof(vto));
    vto.size = 4;
    vto.type = 0xC4;
    vto.name = (uint8_t *)"x";
    vto.name_len = 1;
    vto.next_id = next_id;

    return vto;
}


static void test_next_member_must_be_higher(void **state) {
    struct ab_tag_t tag;
    omron_vto_t vto;

    (void)state;

    /* forward is fine. */
    start_walk(&tag);
    vto = member(11);
    assert_int_equal(decode_udt_member(&tag, &vto), PLCTAG_STATUS_PENDING);
    assert_int_equal(tag.next_id, 11);
    mem_free(tag.data);

    /* the same instance again. */
    start_walk(&tag);
    vto = member(10);
    assert_int_equal(decode_udt_member(&tag, &vto), PLCTAG_ERR_BAD_REPLY);
    mem_free(tag.data);

    /* back to an earlier one. */
    start_walk(&tag);
    vto = member(3);
    assert_int_equal(decode_udt_member(&tag, &vto), PLCTAG_ERR_BAD_REPLY);
    mem_free(tag.data);
}


static void test_zero_ends_the_walk(void **state) {
    struct ab_tag_t tag;
    omron_vto_t vto;

    (void)state;

    start_walk(&tag);
    vto = member(0);
    assert_int_equal(decode_udt_member(&tag, &vto), PLCTAG_STATUS_OK);
    mem_free(tag.data);
}


static void test_next_member_must_fit_16_bits(void **state) {
    struct ab_tag_t tag;
    omron_vto_t vto;

    (void)state;

    start_walk(&tag);
    vto = member(OMRON_MAX_INSTANCE);
    assert_int_equal(decode_udt_member(&tag, &vto), PLCTAG_STATUS_PENDING);
    mem_free(tag.data);

    start_walk(&tag);
    vto = member(OMRON_MAX_INSTANCE + 1);
    assert_int_equal(decode_udt_member(&tag, &vto), PLCTAG_ERR_BAD_REPLY);
    mem_free(tag.data);
}


static void test_first_member_must_fit_16_bits(void **state) {
    struct ab_tag_t tag;
    omron_vto_t vto;

    (void)state;

    memset(&tag, 0, sizeof(tag));
    vto = member(0);
    vto.type = OMRON_TYPE_STRUCT;
    vto.num_members = 1;
    vto.nesting_id = OMRON_MAX_INSTANCE + 1;
    assert_int_equal(decode_udt_header(&tag, &vto), PLCTAG_ERR_BAD_REPLY);
    mem_free(tag.data);
}


/* more than 255 members: the member count must not wrap. */
static void test_walk_of_300_members(void **state) {
    struct ab_tag_t tag;
    omron_vto_t vto;
    uint8_t header[UDT_HEADER_SIZE] = {0};

    (void)state;

    memset(&tag, 0, sizeof(tag));
    header[10] = (uint8_t)(300 & 0xFF);
    header[11] = (uint8_t)(300 >> 8);
    assert_int_equal(append_bytes(&tag, header, UDT_HEADER_SIZE), PLCTAG_STATUS_OK);
    assert_int_equal(append_bytes(&tag, NULL, 300 * UDT_MEMBER_SIZE), PLCTAG_STATUS_OK);
    tag.udt_get_fields = 1;
    tag.next_id = 10;

    for(uint32_t i = 1; i < 300; i++) {
        vto = member(10 + i);
        assert_int_equal(decode_udt_member(&tag, &vto), PLCTAG_STATUS_PENDING);
        assert_int_equal(tag.udt_get_fields, i + 1);
    }

    vto = member(0);
    assert_int_equal(decode_udt_member(&tag, &vto), PLCTAG_STATUS_OK);
    assert_int_equal(tag.udt_get_fields, 0);
    mem_free(tag.data);
}


/* an instance list reply with one variable named "v" and more to follow. */
static int32_t one_variable(uint8_t *p, uint32_t instance) {
    memset(p, 0, 18);
    for(int32_t i = 0; i < 4; i++) { p[4 + 8 + i] = (uint8_t)(instance >> (8 * i)); }
    p[0] = 1;    /* count */
    p[2] = 1;    /* more follow */
    p[4 + 4] = 8; /* the rest: class (2), instance (4), name length (1) and name (1) */
    p[4 + 12] = 1;
    p[4 + 13] = 'v';

    return 4 + 6 + 8;
}


static void test_instance_list_stops_at_the_last_instance(void **state) {
    struct ab_tag_t tag;
    uint8_t reply[32];
    int32_t size = one_variable(reply, OMRON_MAX_INSTANCE);

    (void)state;

    memset(&tag, 0, sizeof(tag));
    tag.udt_get_fields = OMRON_LIST_USER;
    tag.next_id = OMRON_MAX_INSTANCE;

    /* the last instance is fine. */
    assert_int_equal(decode_instance_list(&tag, reply, size), PLCTAG_STATUS_PENDING);
    assert_int_equal(tag.next_id, OMRON_MAX_INSTANCE + 1);

    /* one more is past it, however much the PLC says follows. */
    size = one_variable(reply, OMRON_MAX_INSTANCE + 1);
    assert_int_equal(decode_instance_list(&tag, reply, size), PLCTAG_ERR_BAD_REPLY);

    mem_free(tag.data);
}


static void test_instance_list_refuses_duplicates(void **state) {
    struct ab_tag_t tag;
    uint8_t reply[64];
    int32_t size = 0;

    (void)state;

    memset(&tag, 0, sizeof(tag));
    tag.udt_get_fields = OMRON_LIST_USER;
    tag.next_id = 5;

    /* below the instance asked for. */
    size = one_variable(reply, 4);
    assert_int_equal(decode_instance_list(&tag, reply, size), PLCTAG_ERR_BAD_REPLY);

    /* the same instance twice in one reply. */
    size = one_variable(reply, 5);
    memcpy(reply + size, reply + 4, 14);
    reply[0] = 2;
    assert_int_equal(decode_instance_list(&tag, reply, size + 14), PLCTAG_ERR_BAD_REPLY);

    mem_free(tag.data);
}


/* instances have gaps, so the next page starts after the last instance sent, not after the count (issue 466). */
static void test_next_page_starts_after_the_last_instance(void **state) {
    struct ab_tag_t tag;
    uint8_t reply[32];
    int32_t size = one_variable(reply, 174);

    (void)state;

    memset(&tag, 0, sizeof(tag));
    tag.udt_get_fields = OMRON_LIST_USER;
    tag.next_id = 1;

    assert_int_equal(decode_instance_list(&tag, reply, size), PLCTAG_STATUS_PENDING);
    assert_int_equal(tag.elem_count, 1);
    assert_int_equal(tag.next_id, 175);

    mem_free(tag.data);
}


/* list one user variable named "v" with these attributes and return the finished tag's data. */
static void list_one_variable(struct ab_tag_t *tag, ab_data_format_t format, uint8_t *attributes, int32_t size) {
    uint8_t reply[32];
    int32_t reply_size = one_variable(reply, 7);

    memset(tag, 0, sizeof(*tag));
    tag->udt_get_fields = OMRON_LIST_SYSTEM;
    tag->next_id = 1;
    tag->data_format = format;
    tag->plc_type = AB_PLC_OMRON_NJNX;
    tag->tag_string_base = (char *)"base";
    reply[2] = 0;

    assert_int_equal(decode_instance_list(tag, reply, reply_size), PLCTAG_STATUS_PENDING);
    /* the kind only sets the system bit, which these tests do not want. */
    tag->data[LIST_ENTRY_TYPE_OFFSET + 1] = 0;
    assert_int_equal(decode_variable_attributes(tag, attributes, size), PLCTAG_STATUS_OK);
    assert_int_equal(encode_result(tag), PLCTAG_STATUS_OK);
}


static void check_json(uint8_t *attributes, int32_t size, const char *expected) {
    struct ab_tag_t tag;
    char json[512] = {0};

    snprintf(json, sizeof(json), "{\"format\":\"libplctag.tags\",\"version\":1,\"tags\":[{\"name\":\"v\",\"instance_id\":7,%s,"
             "\"tag_string\":\"base&elem_count=1&name=v\"}]}", expected);

    list_one_variable(&tag, AB_DATA_FORMAT_JSON, attributes, size);
    assert_int_equal(tag.size, (int)strlen(json));
    assert_int_equal(memcmp(tag.data, json, strlen(json)), 0);
    mem_free(tag.data);
}


/* replies from an NJ (issue 466), and sizes and type numbers too large for the binary listing. */
static void test_listing_json(void **state) {
    /* _EC_EntrySlavTbl, ARRAY[1..192] OF BOOL. */
    uint8_t bool_array[] = {0x02, 0, 0, 0, 0xA3, 0xC1, 0x01, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                            0x04, 0x02, 0, 0, 0, 0, 0, 0x01, 0, 0, 0};
    /* Ballast_Control_Sequence, a union. */
    uint8_t union_var[] = {0x08, 0, 0, 0, 0x0C, 0, 0, 0, 0x62, 0, 0, 0, 0, 0, 0, 0, 0, 0x04, 0, 0, 0x62, 0, 0, 0};
    /* a structure of 70000 bytes, type 5000. */
    uint8_t large[] = {0x70, 0x11, 0x01, 0, 0xA2, 0, 0, 0, 0x88, 0x13, 0, 0, 0, 0, 0, 0, 0, 0x04, 0, 0, 0x88, 0x13, 0, 0};

    (void)state;

    check_json(bool_array, (int32_t)sizeof(bool_array),
               "\"type\":{\"kind\":\"atomic\",\"code\":193,\"name\":\"BOOL\"},\"elem_size\":2,\"dims\":[192],\"dim_starts\":[1]");
    check_json(union_var, (int32_t)sizeof(union_var),
               "\"type\":{\"kind\":\"atomic\",\"code\":12,\"name\":\"UNION\"},\"elem_size\":8,\"dims\":[],\"dim_starts\":[]");
    check_json(large, (int32_t)sizeof(large),
               "\"type\":{\"kind\":\"udt\",\"udt_id\":5000},\"elem_size\":70000,\"dims\":[],\"dim_starts\":[]");
}


/* the binary listing keeps the 22-byte Logix entry. */
static void test_listing_binary(void **state) {
    uint8_t bool_array[] = {0x02, 0, 0, 0, 0xA3, 0xC1, 0x01, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                            0x04, 0x02, 0, 0, 0, 0, 0, 0x01, 0, 0, 0};
    uint8_t expected[] = {7, 0, 0, 0, 0xC1, 0x20, 2, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 'v'};
    struct ab_tag_t tag;

    (void)state;

    list_one_variable(&tag, AB_DATA_FORMAT_RAW, bool_array, (int32_t)sizeof(bool_array));
    assert_int_equal(tag.size, (int)sizeof(expected));
    assert_int_equal(memcmp(tag.data, expected, sizeof(expected)), 0);
    mem_free(tag.data);
}


int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_next_member_must_be_higher),
        cmocka_unit_test(test_zero_ends_the_walk),
        cmocka_unit_test(test_next_member_must_fit_16_bits),
        cmocka_unit_test(test_first_member_must_fit_16_bits),
        cmocka_unit_test(test_walk_of_300_members),
        cmocka_unit_test(test_instance_list_stops_at_the_last_instance),
        cmocka_unit_test(test_instance_list_refuses_duplicates),
        cmocka_unit_test(test_next_page_starts_after_the_last_instance),
        cmocka_unit_test(test_listing_json),
        cmocka_unit_test(test_listing_binary),
    };

    return cmocka_run_group_tests(tests, NULL, NULL);
}
