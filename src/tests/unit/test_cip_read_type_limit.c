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
 * of requests, until the 8 MB cap.  An Omron NJ/NX sends no such fragments and has no limit here.
 *
 * The same type gives the least data that an atomic tag can have.  Less, with status OK, would leave old data in
 * the tag, or make it smaller, and look like a good read.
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


static void test_cip_string_is_at_most_85_bytes(void **state) {
    ab_tag_p tag = make_tag();

    (void)state;

    /* Rockwell: always the whole 84-byte CIP STRING. */
    set_reply(tag, AB_CIP_DATA_STRING, 84);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);

    /* the count, all 82 characters and a NUL. */
    set_reply(tag, AB_CIP_DATA_STRING, 85);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);
    assert_int_equal(tag->size, 85);

    set_reply(tag, AB_CIP_DATA_STRING, 86);
    assert_int_equal(check_read_status(tag), PLCTAG_ERR_BAD_REPLY);
    assert_int_equal(tag->size, 85);

    /* the limit is per element. */
    tag->elem_count = 4;
    set_reply(tag, AB_CIP_DATA_STRING, 4 * 85);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);

    set_reply(tag, AB_CIP_DATA_STRING, 4 * 85 + 1);
    assert_int_equal(check_read_status(tag), PLCTAG_ERR_BAD_REPLY);

    free_tag(tag);
}


/* an Omron tag on a connected session; nothing is sent, but the read path asks how much fits. */
static ab_tag_p make_omron_tag(const char *name, bool indexed) {
    ab_tag_p tag = make_tag();
    size_t name_len = strlen(name);
    uint8_t *encoded = tag->encoded_name;

    tag->plc_type = AB_PLC_OMRON_NJNX;
    tag->data_kind = AB_DATA_UNKNOWN; /* asked, so the next reply is the data. */
    tag->size = 0;
    tag->session = (cip_conn_p)calloc(1, sizeof(struct cip_conn_t));
    assert_non_null(tag->session);
    mutex_init(&tag->session->session_mutex);
    tag->session->plc_type = AB_PLC_OMRON_NJNX;
    tag->session->use_connected_msg = true;
    tag->session->max_payload_size = 1994;

    *encoded++ = (uint8_t)((2 + name_len + (name_len & 1) + (indexed ? 2 : 0)) / 2);
    *encoded++ = CIP_SYMBOLIC_SEGMENT;
    *encoded++ = (uint8_t)name_len;
    memcpy(encoded, name, name_len);
    encoded += name_len + (name_len & 1);
    if(indexed) {
        *encoded++ = 0x28;
        *encoded++ = 0;
    }
    tag->encoded_name_size = (int)(encoded - tag->encoded_name);

    return tag;
}


static void free_omron_tag(ab_tag_p tag) {
    free(tag->session);
    tag->session = NULL;
    free_tag(tag);
}


/*
 * An NJ/NX sends the whole array when a variable is read by name, so the reply has nothing to do
 * with the element count, 1.  It sends no fragments, so a reply cannot grow without end either.
 */
static void test_omron_whole_array_is_not_limited(void **state) {
    ab_tag_p tag = make_omron_tag("AlarmList", false);

    (void)state;

    /* 64 BOOLs, packed (issue 466). */
    set_reply(tag, AB_CIP_DATA_BIT, 8);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);
    assert_int_equal(tag->size, 8);
    assert_int_equal(tag->elem_type, AB_TYPE_BOOL_ARRAY);
    free_omron_tag(tag);

    /* 10 DINTs. */
    tag = make_omron_tag("TestDINTArray", false);
    set_reply(tag, AB_CIP_DATA_DINT, 40);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);
    assert_int_equal(tag->size, 40);
    free_omron_tag(tag);
}


/* one BOOL is two bytes on an NJ/NX, and several from an index are one byte each (issue 466). */
static void test_omron_bool_elements(void **state) {
    ab_tag_p tag = make_omron_tag("AlarmList", true);

    (void)state;

    set_reply(tag, AB_CIP_DATA_BIT, 2);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);
    assert_int_equal(tag->size, 2);
    assert_int_equal(tag->elem_type, AB_TYPE_BOOL);
    free_omron_tag(tag);

    tag = make_omron_tag("AlarmList", true);
    tag->elem_count = 64;
    set_reply(tag, AB_CIP_DATA_BIT, 64);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);
    assert_int_equal(tag->size, 64);
    assert_int_equal(tag->elem_size, 1);
    assert_int_equal(tag->elem_type, AB_TYPE_BOOL);
    free_omron_tag(tag);
}


/* a STRING can be declared up to 1986 bytes long. */
static void test_omron_long_string(void **state) {
    ab_tag_p tag = make_omron_tag("Text", false);

    (void)state;

    set_reply(tag, AB_CIP_DATA_STRING, 2 + 255);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);
    assert_int_equal(tag->size, 2 + 255);
    assert_true(max_read_data_size(tag) >= 2 + 1986);
    free_omron_tag(tag);
}


/* attributes as an NJ/NX sends them: size, type, element type, dimension count, pad, dimensions. */
static void check_variable_size(uint8_t type, uint8_t elem_type, uint32_t elem_size, uint32_t d0, uint32_t d1,
                                plctag_error_code_t expected_rc, int64_t expected_size) {
    uint8_t reply[16] = {0};
    uint32_t dims[2] = {d0, d1};
    int64_t size = 0;
    uint8_t num_dims = (uint8_t)((d0 > 0 ? 1 : 0) + (d1 > 0 ? 1 : 0));

    for(int32_t i = 0; i < 4; i++) { reply[i] = (uint8_t)(elem_size >> (8 * i)); }
    reply[4] = type;
    reply[5] = elem_type;
    reply[6] = num_dims;
    for(int32_t d = 0; d < 2; d++) {
        for(int32_t i = 0; i < 4; i++) { reply[8 + (4 * d) + i] = (uint8_t)(dims[d] >> (8 * i)); }
    }

    assert_int_equal(omron_variable_size(reply, reply + 8 + (4 * num_dims), &size), expected_rc);
    if(expected_rc == PLCTAG_STATUS_OK) { assert_int_equal(size, expected_size); }
}


/* a variable read by name is all of it, whatever elem_count says, and a BOOL array is packed in 2-byte words. */
static void test_omron_variable_size(void **state) {
    uint8_t short_reply[11] = {4, 0, 0, 0, 0xA3, 0xC4, 1, 0, 10, 0, 0};
    int64_t size = 0;

    (void)state;

    check_variable_size(0xA2, 0, 400, 0, 0, PLCTAG_STATUS_OK, 400);
    check_variable_size(0xA3, 0xC4, 4, 2000, 0, PLCTAG_STATUS_OK, 8000);
    check_variable_size(0xA3, 0xD2, 2, 4, 10, PLCTAG_STATUS_OK, 80);
    check_variable_size(0xA3, 0xC1, 2, 14, 0, PLCTAG_STATUS_OK, 2);
    check_variable_size(0xA3, 0xC1, 2, 21, 0, PLCTAG_STATUS_OK, 4);
    check_variable_size(0xA3, 0xC1, 2, 33, 0, PLCTAG_STATUS_OK, 6);
    check_variable_size(0xA3, 0xC1, 2, 192, 0, PLCTAG_STATUS_OK, 24);

    /* sizes from the PLC that no tag can have. */
    check_variable_size(0xA3, 0xC4, 4, 0xFFFFFFFF, 0xFFFFFFFF, PLCTAG_ERR_TOO_LARGE, 0);
    check_variable_size(0xA2, 0, 0xFFFFFFFF, 0, 0, PLCTAG_ERR_TOO_LARGE, 0);
    check_variable_size(0xA2, 0, 0, 0, 0, PLCTAG_ERR_TOO_LARGE, 0);

    /* strings cannot be read in segments. */
    check_variable_size(0xD0, 0, 256, 0, 0, PLCTAG_ERR_TOO_LARGE, 0);
    check_variable_size(0xA3, 0xD0, 256, 5, 0, PLCTAG_ERR_TOO_LARGE, 0);

    /* the dimension is cut off. */
    assert_int_equal(omron_variable_size(short_reply, short_reply + sizeof(short_reply), &size), PLCTAG_ERR_TOO_SMALL);
}


/* what the attributes say a variable is; a reply too short to say it leaves that unknown. */
static void test_omron_variable_kind(void **state) {
    struct {
        uint8_t type;
        uint8_t elem_type;
        ab_data_kind_t expected;
    } cases[] = {
        {0xC1, 0, AB_DATA_ATOMIC},
        {0xD0, 0, AB_DATA_ATOMIC},
        {0x07, 0, AB_DATA_ATOMIC},
        {0xA2, 0, AB_DATA_STRUCT},
        {0x0C, 0, AB_DATA_STRUCT},
        {0xA3, 0xC1, AB_DATA_ATOMIC | AB_DATA_ARRAY},
        {0xA3, 0xA2, AB_DATA_STRUCT | AB_DATA_ARRAY},
    };

    (void)state;

    for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint8_t reply[12] = {2, 0, 0, 0, cases[i].type, cases[i].elem_type, 1, 0, 1, 0, 0, 0};

        assert_int_equal(omron_variable_kind(reply, reply + sizeof(reply)), cases[i].expected);
        assert_int_equal(omron_variable_kind(reply, reply + 7), AB_DATA_UNKNOWN);
    }
}


/* only a name that ends in an index is an element: MyUDTs[2].Flags can be an array itself. */
static void test_name_ends_in_index(void **state) {
    struct {
        const char *name;
        bool expected;
    } cases[] = {
        {"Flag", false},      {"Flags[5]", true},      {"Flags[300]", true},           {"Flags[70000]", true},
        {"Grid[1,2]", true},  {"UDT.Flag", false},     {"UDTs[2].Flags", false},       {"UDTs[2].Flags[5]", true},
    };

    (void)state;

    for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ab_tag_p tag = make_tag();

        assert_int_equal(cip_encode_tag_name(tag, cases[i].name), PLCTAG_STATUS_OK);
        assert_int_equal(name_ends_in_index(tag), cases[i].expected);
        free_tag(tag);
    }
}


/* only a lone BOOL has a status byte; in anything else, and in what the PLC would not describe, that byte is data. */
static void test_omron_single_bool(void **state) {
    ab_tag_p tag = make_omron_tag("Flag", false);

    (void)state;

    tag->encoded_type_info[0] = AB_CIP_DATA_BIT;

    tag->data_kind = AB_DATA_ATOMIC;
    assert_true(is_single_bool(tag));

    tag->data_kind = AB_DATA_ATOMIC | AB_DATA_ARRAY;
    assert_true(!is_single_bool(tag));

    tag->data_kind = AB_DATA_UNKNOWN;
    assert_true(!is_single_bool(tag));

    /* two elements from an index are two BOOLs in two bytes. */
    tag->data_kind = AB_DATA_ATOMIC;
    tag->elem_count = 2;
    assert_true(!is_single_bool(tag));

    tag->elem_count = 1;
    tag->encoded_type_info[0] = AB_CIP_DATA_INT;
    assert_true(!is_single_bool(tag));

    free_omron_tag(tag);
}


/* the reply's struct handle, little-endian after 0xA0 0x02. */
static void set_struct_handle(ab_tag_p tag, uint16_t handle) {
    tag->req->data[sizeof(cip_header) + 1] = 0x02;
    tag->req->data[sizeof(cip_header) + 2] = (uint8_t)(handle & 0xFF);
    tag->req->data[sizeof(cip_header) + 3] = (uint8_t)(handle >> 8);
}


static void test_logix_string_is_at_most_88_bytes(void **state) {
    ab_tag_p tag = make_tag();

    (void)state;

    tag->plc_type = AB_PLC_LGX;

    set_reply(tag, AB_CIP_DATA_ABREV_STRUCT, 2 + 88);
    set_struct_handle(tag, 0x0FCE);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);
    assert_int_equal(tag->size, 88);

    set_reply(tag, AB_CIP_DATA_ABREV_STRUCT, 2 + 89);
    assert_int_equal(check_read_status(tag), PLCTAG_ERR_BAD_REPLY);
    assert_int_equal(tag->size, 88);

    /* the limit is per element. */
    tag->elem_count = 3;
    set_reply(tag, AB_CIP_DATA_ABREV_STRUCT, 2 + 3 * 88);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);

    set_reply(tag, AB_CIP_DATA_ABREV_STRUCT, 2 + 3 * 88 + 1);
    assert_int_equal(check_read_status(tag), PLCTAG_ERR_BAD_REPLY);

    free_tag(tag);
}


static void test_logix_string_handle_only_on_logix(void **state) {
    ab_tag_p tag = make_tag();

    (void)state;

    /* the handle is only fixed on Logix; elsewhere 0x0FCE is just some structure. */
    set_reply(tag, AB_CIP_DATA_ABREV_STRUCT, 2 + 300);
    set_struct_handle(tag, 0x0FCE);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);
    assert_int_equal(tag->size, 300);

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


/* what an NJ/NX says when it refuses a request (issues 381, 434, 466, 539 and manual W506, 7-6); each has its own text. */
static void test_omron_statuses(void **state) {
    struct {
        uint8_t status[6];
        int expected_rc;
        const char *expected_text;
    } cases[] = {
        {{0x1F, 0x01, 0x07, 0x80, 0, 0}, PLCTAG_ERR_NOT_ALLOWED, "Variable cannot be accessed."},
        {{0x1F, 0x02, 0x02, 0x01, 0x03, 0x10}, PLCTAG_ERR_NOT_ALLOWED, "I/O variable cannot be read, or variable is read-only."},
        {{0x1F, 0x01, 0x04, 0x21, 0, 0}, PLCTAG_ERR_NOT_ALLOWED, "I/O variable cannot be read."},
        {{0x1F, 0x01, 0x03, 0x21, 0, 0}, PLCTAG_ERR_NOT_ALLOWED, "Variable is a constant or read-only."},
        {{0x1F, 0x01, 0x03, 0x11, 0, 0}, PLCTAG_ERR_OUT_OF_BOUNDS, "Address or size is past the end of the segment area."},
        {{0x1F, 0x00, 0, 0, 0, 0}, PLCTAG_ERR_REMOTE_ERR, "Vendor specific error."},
        {{0x20, 0x01, 0x17, 0x80, 0, 0}, PLCTAG_ERR_BAD_PARAM, "More than one element of a variable read or written by name."},
        {{0x20, 0x01, 0x18, 0x80, 0, 0}, PLCTAG_ERR_BAD_PARAM, "No elements, or elements past the end of the array."},
        {{0x20, 0x00, 0, 0, 0, 0}, PLCTAG_ERR_BAD_PARAM, "Invalid parameter."},
    };

    (void)state;

    for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        size_t size = 2 + (2 * (size_t)cases[i].status[1]);

        assert_int_equal(decode_cip_error_code(cases[i].status, size), cases[i].expected_rc);
        assert_int_equal(strcmp(decode_cip_error_short(cases[i].status, size), cases[i].expected_text), 0);
    }

    assert_int_equal(cip_extended_status(cases[0].status, 4), 0x8007);
    assert_int_equal(cip_extended_status(cases[0].status, 3), 0);
    assert_int_equal(cip_extended_status(cases[5].status, 2), 0);
}


/* status OK says that this is all of the data, so a reply without any is wrong for every type and PLC. */
static void test_reply_without_data(void **state) {
    (void)state;

    for(int32_t size = -2; size <= 0; size += 2) { /* only the CIP header, then the header and the type */
        ab_tag_p tag = make_tag();

        /* the first read. */
        set_reply(tag, AB_CIP_DATA_DINT, size);
        assert_int_equal(check_read_status(tag), PLCTAG_ERR_BAD_REPLY);

        /* and one after a good read, which would leave the old data in the tag. */
        set_reply(tag, AB_CIP_DATA_DINT, 4);
        assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);
        set_reply(tag, AB_CIP_DATA_DINT, size);
        assert_int_equal(check_read_status(tag), PLCTAG_ERR_BAD_REPLY);
        assert_int_equal(tag->size, 4);
        free_tag(tag);

        tag = make_tag();
        set_reply(tag, AB_CIP_DATA_SHORT_STRING, size);
        assert_int_equal(check_read_status(tag), PLCTAG_ERR_BAD_REPLY);
        free_tag(tag);

        tag = make_omron_tag("Count", false);
        set_reply(tag, AB_CIP_DATA_DINT, size);
        assert_int_equal(check_read_status(tag), PLCTAG_ERR_BAD_REPLY);
        free_omron_tag(tag);
    }
}


/* 1756-PM020: data that does not all fit comes with status 0x06, so status OK means every element. */
static void test_atomic_reply_cannot_be_short(void **state) {
    const struct {
        uint8_t type;
        int32_t size;
    } cases[] = {
        {AB_CIP_DATA_SINT, 1},  {AB_CIP_DATA_INT, 2},  {AB_CIP_DATA_DINT, 4},  {AB_CIP_DATA_LINT, 8},
        {AB_CIP_DATA_USINT, 1}, {AB_CIP_DATA_UINT, 2}, {AB_CIP_DATA_UDINT, 4}, {AB_CIP_DATA_ULINT, 8},
        {AB_CIP_DATA_BYTE, 1},  {AB_CIP_DATA_WORD, 2}, {AB_CIP_DATA_DWORD, 4}, {AB_CIP_DATA_LWORD, 8},
        {AB_CIP_DATA_REAL, 4},  {AB_CIP_DATA_LREAL, 8}, {AB_CIP_DATA_STIME, 8},
    };
    const plc_type_t plc_types[] = {AB_PLC_LGX, AB_PLC_MICRO800};

    (void)state;

    for(size_t p = 0; p < sizeof(plc_types) / sizeof(plc_types[0]); p++) {
        for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            ab_tag_p tag = make_tag();
            int32_t whole = 10 * cases[i].size;

            tag->plc_type = plc_types[p];
            tag->elem_count = 10;

            set_reply(tag, cases[i].type, whole);
            assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);
            assert_int_equal(tag->size, whole);

            set_reply(tag, cases[i].type, whole - 1);
            assert_int_equal(check_read_status(tag), PLCTAG_ERR_BAD_REPLY);
            set_reply(tag, cases[i].type, cases[i].size);
            assert_int_equal(check_read_status(tag), PLCTAG_ERR_BAD_REPLY);

            /* the tag keeps its size, and the next good reply is read as before. */
            assert_int_equal(tag->size, whole);
            assert_int_equal(tag->elem_size, cases[i].size);
            set_reply(tag, cases[i].type, whole);
            assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);

            free_tag(tag);
        }
    }
}


/* the last of several replies: what counts is all of the data, not what is in this reply. */
static void test_last_fragment_completes_the_data(void **state) {
    const struct {
        int32_t offset;
        int32_t size;
        int32_t expected;
    } cases[] = {
        {36, 4, PLCTAG_STATUS_OK},      {36, 3, PLCTAG_ERR_BAD_REPLY}, {36, 0, PLCTAG_ERR_BAD_REPLY},
        {36, -2, PLCTAG_ERR_BAD_REPLY}, {40, 0, PLCTAG_STATUS_OK},     {40, -2, PLCTAG_STATUS_OK},
    };

    (void)state;

    for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ab_tag_p tag = make_tag();

        tag->elem_count = 10;
        set_reply(tag, AB_CIP_DATA_DINT, 40);
        assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);

        tag->offset = cases[i].offset;
        set_reply(tag, AB_CIP_DATA_DINT, cases[i].size);
        assert_int_equal(check_read_status(tag), cases[i].expected);
        assert_int_equal(tag->size, 40);
        assert_int_equal(tag->offset, 0);

        free_tag(tag);
    }
}


/* types that do not say how much data there has to be. */
static void test_replies_that_may_be_smaller(void **state) {
    ab_tag_p tag = make_tag();

    (void)state;

    /* a structure, 300 bytes and then 100. */
    set_reply(tag, AB_CIP_DATA_ABREV_STRUCT, 2 + 300);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);
    set_reply(tag, AB_CIP_DATA_ABREV_STRUCT, 2 + 100);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);
    assert_int_equal(tag->size, 100);
    free_tag(tag);

    /* 6 bytes: 4 for the time and 2 for the date. */
    tag = make_tag();
    tag->size = 0;
    set_reply(tag, AB_CIP_DATA_DATE_AND_TIME, 6);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);
    assert_int_equal(tag->size, 6);
    free_tag(tag);

    /* 16 BOOLs, if they are packed. */
    tag = make_tag();
    tag->elem_count = 16;
    set_reply(tag, AB_CIP_DATA_BIT, 2);
    assert_int_equal(check_read_status(tag), PLCTAG_STATUS_OK);
    free_tag(tag);
}


/* the read before a first write only wants the type, so the first fragment is enough. */
static void test_read_before_write_may_be_partial(void **state) {
    ab_tag_p tag = make_omron_tag("Counts", false);

    (void)state;

    tag->plc_type = AB_PLC_LGX;
    tag->elem_count = 1000;
    tag->pre_write_read = 1;
    set_reply(tag, AB_CIP_DATA_DINT, 40);
    ((cip_header *)tag->req->data)->status = AB_CIP_STATUS_FRAG;
    assert_true(check_read_status(tag) != PLCTAG_ERR_BAD_REPLY);
    assert_int_equal(tag->pre_write_read, 0);

    if(tag->req) { tag->req = rc_dec(tag->req); }
    free_omron_tag(tag);
}


int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_reply_without_data),
        cmocka_unit_test(test_atomic_reply_cannot_be_short),
        cmocka_unit_test(test_last_fragment_completes_the_data),
        cmocka_unit_test(test_replies_that_may_be_smaller),
        cmocka_unit_test(test_read_before_write_may_be_partial),
        cmocka_unit_test(test_atomic_reply_cannot_be_larger_than_its_type),
        cmocka_unit_test(test_short_string_may_grow_up_to_256_bytes),
        cmocka_unit_test(test_cip_string_is_at_most_85_bytes),
        cmocka_unit_test(test_omron_whole_array_is_not_limited),
        cmocka_unit_test(test_omron_bool_elements),
        cmocka_unit_test(test_omron_long_string),
        cmocka_unit_test(test_omron_variable_size),
        cmocka_unit_test(test_omron_variable_kind),
        cmocka_unit_test(test_name_ends_in_index),
        cmocka_unit_test(test_omron_single_bool),
        cmocka_unit_test(test_logix_string_is_at_most_88_bytes),
        cmocka_unit_test(test_logix_string_handle_only_on_logix),
        cmocka_unit_test(test_structure_has_no_type_limit),
        cmocka_unit_test(test_size_follows_each_reply),
        cmocka_unit_test(test_omron_statuses),
    };

    return cmocka_run_group_tests(tests, NULL, NULL);
}
