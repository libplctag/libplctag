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


int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_next_member_must_be_higher),
        cmocka_unit_test(test_zero_ends_the_walk),
        cmocka_unit_test(test_next_member_must_fit_16_bits),
        cmocka_unit_test(test_first_member_must_fit_16_bits),
        cmocka_unit_test(test_walk_of_300_members),
        cmocka_unit_test(test_instance_list_stops_at_the_last_instance),
        cmocka_unit_test(test_instance_list_refuses_duplicates),
    };

    return cmocka_run_group_tests(tests, NULL, NULL);
}
