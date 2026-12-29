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
    uint8_t header[UDT_RECORD_HEADER_SIZE] = {0};

    memset(tag, 0, sizeof(*tag));
    header[UDT_RECORD_NUM_MEMBERS_OFFSET] = 2;
    assert_int_equal(append_bytes(tag, header, UDT_RECORD_HEADER_SIZE), PLCTAG_STATUS_OK);
    assert_int_equal(append_bytes(tag, NULL, 2 * UDT_RECORD_MEMBER_SIZE), PLCTAG_STATUS_OK);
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
    uint8_t header[UDT_RECORD_HEADER_SIZE] = {0};

    (void)state;

    memset(&tag, 0, sizeof(tag));
    special_put_u16(header + UDT_RECORD_NUM_MEMBERS_OFFSET, 300);
    assert_int_equal(append_bytes(&tag, header, UDT_RECORD_HEADER_SIZE), PLCTAG_STATUS_OK);
    assert_int_equal(append_bytes(&tag, NULL, 300 * UDT_RECORD_MEMBER_SIZE), PLCTAG_STATUS_OK);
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
               "\"type\":{\"kind\":\"atomic\",\"code\":193,\"name\":\"BOOL\"},\"data_type\":\"BOOL_ARRAY\",\"is_system\":false,\"elem_size\":2,\"dims\":[192],\"dim_starts\":[1]");
    check_json(union_var, (int32_t)sizeof(union_var),
               "\"type\":{\"kind\":\"atomic\",\"code\":12,\"name\":\"UNION\"},\"data_type\":\"UNION\",\"is_system\":false,\"elem_size\":8,\"dims\":[],\"dim_starts\":[]");
    check_json(large, (int32_t)sizeof(large),
               "\"type\":{\"kind\":\"udt\",\"udt_id\":5000},\"data_type\":\"UDT\",\"udt_id\":5000,\"is_system\":false,\"elem_size\":70000,\"dims\":[],\"dim_starts\":[]");
}


/* a member that is DINT[2,3]: the JSON's record has both dimensions, the raw @udt/N only the array bit. */
static void test_member_dimensions(void **state) {
    struct ab_tag_t tag;
    omron_vto_t vto = member(0);
    uint8_t *desc = NULL;

    (void)state;

    vto.type = OMRON_TYPE_ARRAY;
    vto.array_type = 0xC4;
    vto.num_dims = 2;
    vto.elem_count = 6;

    start_walk(&tag);
    tag.data_format = AB_DATA_FORMAT_JSON;
    assert_int_equal(decode_udt_member(&tag, &vto), PLCTAG_STATUS_OK);
    desc = tag.data + UDT_RECORD_HEADER_SIZE;
    assert_int_equal(special_get_u16(desc), 0x40C4);
    assert_int_equal(special_get_u32(desc + UDT_RECORD_MEMBER_COUNT_OFFSET), 6);
    mem_free(tag.data);

    start_walk(&tag);
    assert_int_equal(decode_udt_member(&tag, &vto), PLCTAG_STATUS_OK);
    desc = tag.data + UDT_HEADER_SIZE;
    assert_int_equal(special_get_u16(desc), 6);
    assert_int_equal(special_get_u16(desc + UDT_MEMBER_TYPE_OFFSET), 0x20C4);
    mem_free(tag.data);
}


/* a Variable Type Object instance with no dimensions, and what the scan makes of the reply. */
static int scan_reply(struct ab_tag_t *tag, uint8_t type, uint16_t num_members, const char *name, uint32_t next_id,
                      uint32_t nesting_id) {
    uint8_t reply[64] = {0};
    int32_t name_len = (int32_t)strlen(name);
    int32_t name_end = 17 + name_len + ((name_len & 1) ? 0 : 1);

    special_put_u32(reply, 4);
    reply[5] = type;
    special_put_u16(reply + 8, num_members);
    reply[16] = (uint8_t)name_len;
    memcpy(reply + 17, name, (size_t)name_len);
    special_put_u32(reply + name_end, next_id);
    special_put_u32(reply + name_end + 4, nesting_id);

    return decode_udt_reply(tag, reply, name_end + 8, PLCTAG_STATUS_OK);
}


/*
 * @udts on instances 1 to 8: the UDT "A" at 1, whose members at 2, 3 and 5 are chained by their next
 * instances.  Member "s" at 3 is a structure of type 6: it has no members, so it is not a UDT itself.  4 is a
 * lone type and 5 is reached a second time by the scan.  The UDT "B" at 6 has a next member that goes back, so
 * it is left out, and 8 is the UDT "C".
 */
static void test_scan_of_all_udts(void **state) {
    static const char *expected = "{\"format\":\"libplctag.udts\",\"version\":1,\"udts\":["
                                  "{\"format\":\"libplctag.udt\",\"version\":1,\"udt_id\":1,\"name\":\"A\",\"instance_size\":4,\"fields\":["
                                  "{\"name\":\"x\",\"offset\":0,\"type\":{\"kind\":\"atomic\",\"code\":196,\"name\":\"DINT\"},"
                                  "\"data_type\":\"INT32\",\"is_system\":false},"
                                  "{\"name\":\"s\",\"offset\":4,\"type\":{\"kind\":\"udt\",\"udt_id\":6},"
                                  "\"data_type\":\"UDT\",\"udt_id\":6,\"is_system\":false},"
                                  "{\"name\":\"y\",\"offset\":8,\"type\":{\"kind\":\"atomic\",\"code\":196,\"name\":\"DINT\"},"
                                  "\"data_type\":\"INT32\",\"is_system\":false}]},"
                                  "{\"format\":\"libplctag.udt\",\"version\":1,\"udt_id\":8,\"name\":\"C\",\"instance_size\":4,\"fields\":["
                                  "{\"name\":\"z\",\"offset\":0,\"type\":{\"kind\":\"atomic\",\"code\":196,\"name\":\"DINT\"},"
                                  "\"data_type\":\"INT32\",\"is_system\":false}]}]}";
    /* the class attributes of an NJ (issue 466), with 9 in place of its 198 instances. */
    uint8_t class_attributes[] = {0x00, 0x01, 9, 0, 9, 0, 0xFF, 0xFF, 9, 0, 0, 0, 9, 0, 0, 0};
    struct ab_tag_t tag;

    (void)state;

    memset(&tag, 0, sizeof(tag));
    tag.elem_type = AB_TYPE_TAG_UDT;
    tag.plc_type = AB_PLC_OMRON_NJNX;
    tag.data_format = AB_DATA_FORMAT_JSON;
    tag.all_udts = true;
    reset_read(&tag);

    assert_int_equal(decode_udt_reply(&tag, class_attributes, (int32_t)sizeof(class_attributes), PLCTAG_STATUS_OK),
                     PLCTAG_STATUS_PENDING);
    assert_int_equal(tag.last_udt_id, 9);
    assert_int_equal(tag.udt_id, 1);

    assert_int_equal(scan_reply(&tag, OMRON_TYPE_STRUCT, 3, "A", 0, 2), PLCTAG_STATUS_PENDING);
    assert_int_equal(tag.next_id, 2);
    assert_int_equal(scan_reply(&tag, 0xC4, 0, "x", 3, 0), PLCTAG_STATUS_PENDING);
    assert_int_equal(scan_reply(&tag, OMRON_TYPE_STRUCT, 0, "s", 5, 6), PLCTAG_STATUS_PENDING);
    assert_int_equal(tag.next_id, 5);
    assert_int_equal(scan_reply(&tag, 0xC4, 0, "y", 0, 0), PLCTAG_STATUS_PENDING);
    assert_int_equal(tag.elem_count, 1);

    /* the chain has shown 2 and 3 to be members. */
    assert_int_equal(tag.udt_id, 4);
    assert_int_equal(scan_reply(&tag, 0xC4, 0, "t", 0, 0), PLCTAG_STATUS_PENDING);
    assert_int_equal(tag.udt_id, 5);
    assert_int_equal(scan_reply(&tag, 0xC4, 0, "y", 0, 0), PLCTAG_STATUS_PENDING);

    assert_int_equal(tag.udt_id, 6);
    assert_int_equal(scan_reply(&tag, OMRON_TYPE_STRUCT, 2, "B", 0, 7), PLCTAG_STATUS_PENDING);
    assert_int_equal(scan_reply(&tag, 0xC4, 0, "bad", 3, 0), PLCTAG_STATUS_PENDING);
    assert_int_equal(tag.elem_count, 1);
    assert_int_equal(tag.size, tag.udt_start);

    assert_int_equal(tag.udt_id, 7);
    assert_int_equal(scan_reply(&tag, 0xC4, 0, "bad", 3, 0), PLCTAG_STATUS_PENDING);
    assert_int_equal(scan_reply(&tag, OMRON_TYPE_STRUCT, 1, "C", 0, 9), PLCTAG_STATUS_PENDING);
    assert_int_equal(scan_reply(&tag, 0xC4, 0, "z", 0, 0), PLCTAG_STATUS_OK);
    assert_int_equal(tag.elem_count, 2);

    assert_int_equal(encode_result(&tag), PLCTAG_STATUS_OK);
    if(tag.size != (int)strlen(expected)) { fprintf(stderr, "got: %.*s\n", tag.size, (const char *)tag.data); }
    assert_int_equal(tag.size, (int)strlen(expected));
    assert_int_equal(memcmp(tag.data, expected, strlen(expected)), 0);
    mem_free(tag.data);
}


/* a member that is a structure of type 5000, 70000 of them: the JSON has both numbers whole. */
static void test_large_member_numbers(void **state) {
    const char *expected = "{\"format\":\"libplctag.udt\",\"version\":1,\"udt_id\":300,\"name\":\"x\",\"instance_size\":4,\"fields\":["
                           "{\"name\":\"x\",\"offset\":0,\"type\":{\"kind\":\"udt\",\"udt_id\":5000},"
                                  "\"data_type\":\"UDT\",\"udt_id\":5000,\"is_system\":false,\"array\":70000}]}";
    struct ab_tag_t tag;
    omron_vto_t vto = member(0);

    (void)state;

    memset(&tag, 0, sizeof(tag));
    tag.elem_type = AB_TYPE_TAG_UDT;
    tag.plc_type = AB_PLC_OMRON_NJNX;
    tag.data_format = AB_DATA_FORMAT_JSON;
    tag.udt_id = 300;

    vto.type = OMRON_TYPE_STRUCT;
    vto.num_members = 1;
    vto.nesting_id = 301;
    assert_int_equal(decode_udt_header(&tag, &vto), PLCTAG_STATUS_PENDING);

    vto.type = OMRON_TYPE_ARRAY;
    vto.array_type = OMRON_TYPE_STRUCT;
    vto.num_members = 0;
    vto.num_dims = 1;
    vto.elem_count = 70000;
    vto.nesting_id = 5000;
    assert_int_equal(decode_udt_member(&tag, &vto), PLCTAG_STATUS_OK);

    assert_int_equal(encode_result(&tag), PLCTAG_STATUS_OK);
    if(tag.size != (int)strlen(expected)) { fprintf(stderr, "got: %.*s\n", tag.size, (const char *)tag.data); }
    assert_int_equal(tag.size, (int)strlen(expected));
    assert_int_equal(memcmp(tag.data, expected, strlen(expected)), 0);
    mem_free(tag.data);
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
        cmocka_unit_test(test_member_dimensions),
        cmocka_unit_test(test_scan_of_all_udts),
        cmocka_unit_test(test_large_member_numbers),
    };

    return cmocka_run_group_tests(tests, NULL, NULL);
}
