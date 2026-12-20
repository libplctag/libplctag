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
 * A read reply's type byte gives the most data the tag's elements can take: a fixed size for an
 * atomic type, the most the count can say for a counted string.  A reply with more is refused.
 * Without that, a PLC can answer every read with status 0x06 and a byte or two more, for millions
 * of requests, until the 8 MB cap.
 *
 * check_read_status() is static, so eip_cip.c is compiled in here, with no session.
 */

#include "mini_mock.h"

#include "../../libplctag/protocols/ab/eip_cip.c"

#include <stdlib.h>
#include <string.h>

#define REPLY_CAPACITY (512)


static tag_byte_order_t byte_order;


static void free_request(void *arg) { (void)arg; }


/* the tag's request holds a good read reply of the given type and size bytes of data. */
static void set_reply(ab_tag_p tag, uint8_t type, int32_t size) {
    ab_request_p req = (ab_request_p)rc_alloc((int)(sizeof(struct ab_request_t) + REPLY_CAPACITY), free_request);
    cip_header *header = NULL;

    assert_non_null(req);
    req->data = (uint8_t *)(req + 1);
    memset(req->data, 0, REPLY_CAPACITY);

    header = (cip_header *)req->data;
    header->reply_service = (uint8_t)(AB_EIP_CMD_CIP_READ | AB_EIP_CMD_CIP_OK);
    req->data[sizeof(cip_header)] = type;

    /* the data bytes are 1, 2, 3..., after the 2 type bytes. */
    for(int32_t i = 0; i < size && i + 2 + (int32_t)sizeof(cip_header) < REPLY_CAPACITY; i++) {
        req->data[sizeof(cip_header) + 2 + (size_t)i] = (uint8_t)(i + 1);
    }
    req->request_size = (int)sizeof(cip_header) + 2 + size;

    tag->req = req;
}


/* a one-element Micro800 tag whose type is not known yet. */
static ab_tag_p make_tag(void) {
    ab_tag_p tag = (ab_tag_p)calloc(1, sizeof(struct ab_tag_t));

    assert_non_null(tag);
    mutex_init(&tag->api_mutex);
    tag->tag_id = 1;
    tag->plc_type = AB_PLC_MICRO800;
    tag->elem_count = 1;
    tag->elem_size = 4;
    tag->size = 4;
    tag->data = (uint8_t *)mem_alloc(4);
    tag->byte_order = &byte_order;

    return tag;
}


static void free_tag(ab_tag_p tag) {
    if(tag->spare_req) { rc_dec(tag->spare_req); }
    mem_free(tag->data);
    free(tag);
}


static void test_atomic_reply_cannot_be_larger_than_its_type(void **state) {
    ab_tag_p tag = make_tag();

    (void)state;

    set_reply(tag, AB_CIP_DATA_DINT, 4);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);

    set_reply(tag, AB_CIP_DATA_DINT, 8);
    assert_int_equal(check_read_status(tag), PLCTAG_ERR_BAD_REPLY);
    assert_int_equal(tag->size, 4);

    free_tag(tag);
}


static void test_short_string_may_grow_up_to_256_bytes(void **state) {
    ab_tag_p tag = make_tag();

    (void)state;

    /* a Micro800 SHORT_STRING is packed, so its size follows its text. */
    set_reply(tag, AB_CIP_DATA_SHORT_STRING, 14);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);

    set_reply(tag, AB_CIP_DATA_SHORT_STRING, 256);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);
    assert_int_equal(tag->size, 256);

    set_reply(tag, AB_CIP_DATA_SHORT_STRING, 257);
    assert_int_equal(check_read_status(tag), PLCTAG_ERR_BAD_REPLY);

    free_tag(tag);
}


static void test_structure_has_no_type_limit(void **state) {
    ab_tag_p tag = make_tag();

    (void)state;

    /* the type info is 0xA0 and a 2-byte handle, so 4 bytes; the data follows. */
    set_reply(tag, AB_CIP_DATA_ABREV_STRUCT, 2 + 300);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);
    assert_int_equal(tag->size, 300);

    free_tag(tag);
}


static void test_size_follows_each_reply(void **state) {
    static const int32_t sizes[] = {14, 18, 6, 256, 1, 100, 2};
    ab_tag_p tag = make_tag();

    (void)state;

    /* a packed SHORT_STRING grows and shrinks with its text; the tag takes each reply's size. */
    for(size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        set_reply(tag, AB_CIP_DATA_SHORT_STRING, sizes[i]);
        assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);
        assert_int_equal(tag->size, sizes[i]);
        assert_int_equal(tag->elem_size, sizes[i]);
        assert_int_equal(tag->offset, 0);

        for(int32_t j = 0; j < sizes[i]; j++) { assert_int_equal(tag->data[j], (uint8_t)(j + 1)); }
    }

    free_tag(tag);
}


int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_atomic_reply_cannot_be_larger_than_its_type),
        cmocka_unit_test(test_short_string_may_grow_up_to_256_bytes),
        cmocka_unit_test(test_structure_has_no_type_limit),
        cmocka_unit_test(test_size_follows_each_reply),
    };

    return cmocka_run_group_tests(tests, NULL, NULL);
}
