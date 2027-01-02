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
 * Known issue 12: a request builder that fails after it got its request must free it.  Each
 * builder error path runs once here; the request's destructor counts the frees.  The builders'
 * file is compiled in with the three session calls they make replaced, so no session is needed.
 * eip_cip.c, the special tag files and pccc.c cannot share a translation unit, so this file builds
 * three times: test_cip_build_leak for eip_cip.c, test_cip_special_build_leak, with SPECIAL_BUILDERS
 * defined, for special_tags.c and special_udt.c, and test_pccc_write, with PCCC_BUILDERS defined, for
 * the writes in pccc.c and eip_lgx_pccc.c.
 *
 * It also checks that no builder writes past its request's buffer: in the first two for every length
 * of tag name on every size of connection, and in the PCCC writes, whose names are short, for every
 * size of connection and of buffer.  The PLC chooses the connection's size.  And that a bit write
 * never uses a byte past the tag's data, which can be smaller than the bit's element.  The PCCC build also checks the
 * size of a Logix PCCC read reply, which needs the same files.
 */

#include "mini_mock.h"

#include <libplctag/protocols/ab/session.h>
#include <stdlib.h>

#define REQUEST_CAPACITY (600)
#define GUARD_SIZE (1024) /* more than any builder can write past the end here */
#define GUARD_BYTE (0xA5)

static int32_t requests_made = 0;
static int32_t requests_freed = 0;
static int32_t request_capacity = REQUEST_CAPACITY;
static bool guard_changed = false;
static int32_t available_payload = REQUEST_CAPACITY;
static int32_t add_request_rc = PLCTAG_STATUS_OK;

static void test_request_destroy(void *arg) {
    ab_request_p req = (ab_request_p)arg;

    for(int32_t i = 0; i < GUARD_SIZE; i++) {
        if(req->data[req->request_capacity + i] != GUARD_BYTE) { guard_changed = true; }
    }

    requests_freed++;
}

static int test_reuse_request(cip_conn_p session, ab_request_p spare, int tag_id, ab_request_p *req) {
    (void)session;
    (void)spare;

    *req = (ab_request_p)rc_alloc((int)sizeof(struct ab_request_t) + request_capacity + GUARD_SIZE, test_request_destroy);
    if(!*req) { return PLCTAG_ERR_NO_MEM; }

    (*req)->tag_id = tag_id;
    (*req)->data = (uint8_t *)(*req + 1);
    (*req)->request_capacity = request_capacity;
    memset((*req)->data + request_capacity, GUARD_BYTE, GUARD_SIZE);
    requests_made++;

    return PLCTAG_STATUS_OK;
}

static int test_add_request(cip_conn_p session, ab_request_p req) {
    (void)session;
    (void)req;
    return add_request_rc;
}

static int test_available_payload(cip_conn_p session) {
    (void)session;
    return available_payload;
}

#define session_reuse_request(session, spare, tag_id, req) test_reuse_request(session, spare, tag_id, req)
#define session_add_request(session, req) test_add_request(session, req)
#define session_get_available_cip_payload_space(session) test_available_payload(session)

#if defined(SPECIAL_BUILDERS)
#    include "../../libplctag/protocols/ab/special_tags.c"
#    include "../../libplctag/protocols/ab/special_udt.c"
#elif defined(PCCC_BUILDERS)
#    include "../../libplctag/protocols/ab/pccc.c"
#    include "../../libplctag/protocols/ab/eip_lgx_pccc.c"
#else
#    include "../../libplctag/protocols/ab/eip_cip.c"
#endif


static tag_byte_order_t byte_order; /* no string padding */
static uint8_t tag_data[400];


/* a one-DINT Logix tag named "a" with its type known, and no session. */
static ab_tag_p make_tag(void) {
    ab_tag_p tag = (ab_tag_p)calloc(1, sizeof(struct ab_tag_t));

    assert_non_null(tag);
    mutex_init(&tag->api_mutex);

    tag->tag_id = 1;
    tag->plc_type = AB_PLC_LGX;
    tag->encoded_name[0] = 0x91; /* ANSI symbolic segment */
    tag->encoded_name[1] = 1;
    tag->encoded_name[2] = 'a';
    tag->encoded_name[3] = 0;
    tag->encoded_name_size = 4;
    tag->encoded_type_info[0] = 0xC4; /* DINT */
    tag->encoded_type_info[1] = 0;
    tag->encoded_type_info_size = 2;
    tag->elem_count = 1;
    tag->elem_size = 4;
    tag->size = 4;
    tag->data = tag_data;
    tag->byte_order = &byte_order;

    return tag;
}


#define REQUEST_PREFIX_SIZE (44) /* what session_create_request() adds to the payload */


#if !defined(PCCC_BUILDERS)

/* runs one builder on a fresh tag and checks it failed with want_rc and freed its request. */
static void check_freed(const char *what, int (*build)(ab_tag_p tag), void (*setup)(ab_tag_p tag), int want_rc) {
    ab_tag_p tag = make_tag();
    int32_t freed_before = requests_freed;
    int rc = 0;

    printf("%s\n", what);

    if(setup) { setup(tag); }

    rc = build(tag);

    assert_int_equal(rc, want_rc);
    assert_null(tag->req);
    assert_int_equal(requests_freed, freed_before + 1);
    assert_true(!guard_changed);

    available_payload = REQUEST_CAPACITY;
    add_request_rc = PLCTAG_STATUS_OK;
    mutex_destroy(&tag->api_mutex);
    free(tag);
}


static void tiny_payload(ab_tag_p tag) { (void)tag; available_payload = 4; }
static void add_fails(ab_tag_p tag) { (void)tag; add_request_rc = PLCTAG_ERR_BAD_STATUS; }


#define MAX_TEST_PAYLOAD (400)
#define MAX_NAME_SIZE (MAX_TAG_NAME - 1) /* the word count and whole words */

/* one symbolic segment that makes the encoded name size bytes long, which is always odd. */
static void set_name(ab_tag_p tag, int size) {
    int len = (size == MAX_NAME_SIZE) ? size - 4 : size - 3;

    memset(tag->encoded_name, 0, sizeof(tag->encoded_name));
    tag->encoded_name[0] = (uint8_t)((size - 1) / 2);
    tag->encoded_name[1] = 0x91; /* ANSI symbolic segment */
    tag->encoded_name[2] = (uint8_t)len;
    memset(&tag->encoded_name[3], 'a', (size_t)len);
    tag->encoded_name_size = size;
}

static void any_tag(ab_tag_p tag) { (void)tag; }


/*
 * Builds a request for every length of name and every payload.  The buffer is made for buffer_payload, or for the
 * payload itself if that is 0: a new Forward Open can change the payload after the buffer was made.
 */
static void check_stays_in_buffer(const char *what, int (*build)(ab_tag_p tag), void (*setup)(ab_tag_p tag), int buffer_payload) {
    printf("%s\n", what);

    for(int name_size = 5; name_size <= MAX_NAME_SIZE; name_size += 2) {
        int built = 0;

        for(int payload = 0; payload <= MAX_TEST_PAYLOAD; payload++) {
            ab_tag_p tag = make_tag();
            int rc = PLCTAG_STATUS_OK;

            setup(tag);
            set_name(tag, name_size);

            available_payload = payload;
            request_capacity = (buffer_payload ? buffer_payload : payload) + REQUEST_PREFIX_SIZE;

            rc = build(tag);

            if(rc == PLCTAG_STATUS_OK) {
                assert_non_null(tag->req);
                assert_true(tag->req->request_size <= payload);
                built++;
                tag->req = rc_dec(tag->req);
            } else {
                assert_null(tag->req);
            }

            if(guard_changed) {
                printf("  written past the buffer: name of %d bytes, payload of %d bytes\n", name_size, payload);
            }
            assert_true(!guard_changed);

            mutex_destroy(&tag->api_mutex);
            free(tag);
        }

        /* and what fits is still sent: the longest name leaves room for a request here. */
        if(!buffer_payload) { assert_true(built > 0); }
    }

    available_payload = REQUEST_CAPACITY;
    request_capacity = REQUEST_CAPACITY;
}

#endif


#if defined(SPECIAL_BUILDERS)

static int build_listing(ab_tag_p tag) { return listing_tag_build_read_request(tag); }
static int build_udt(ab_tag_p tag) { return udt_tag_build_read_metadata_request(tag); }

static void test_listing_too_large(void **state) {
    (void)state;
    check_freed("tag listing: the request does not fit the payload", build_listing, tiny_payload, PLCTAG_ERR_TOO_LARGE);
}

static void test_listing_add_fails(void **state) {
    (void)state;
    check_freed("tag listing: the session refuses the request", build_listing, add_fails, PLCTAG_ERR_BAD_STATUS);
}

static void test_udt_too_large(void **state) {
    (void)state;
    check_freed("UDT metadata: the request does not fit the payload", build_udt, tiny_payload, PLCTAG_ERR_TOO_LARGE);
}

static void test_udt_add_fails(void **state) {
    (void)state;
    check_freed("UDT metadata: the session refuses the request", build_udt, add_fails, PLCTAG_ERR_BAD_STATUS);
}

static void test_listing_stays_in_buffer(void **state) {
    (void)state;
    check_stays_in_buffer("tag listing of a program, any name on any connection", build_listing, any_tag, 0);
    check_stays_in_buffer("tag listing of a program, and the connection grows from 100 bytes", build_listing, any_tag, 100);
    check_stays_in_buffer("UDT metadata, any connection", build_udt, any_tag, 0);
}

/* the longest program name needs exactly this much: one byte less is refused, and this much is not. */
static void test_listing_exact_fit(void **state) {
    const int listing = 2 + (MAX_NAME_SIZE - 1) + 6 + 10; /* service and path size, name, class and instance, attributes */

    (void)state;

    for(int payload = listing - 1; payload <= listing; payload++) {
        ab_tag_p tag = make_tag();

        set_name(tag, MAX_NAME_SIZE);
        available_payload = payload;
        request_capacity = payload + REQUEST_PREFIX_SIZE;

        assert_int_equal(build_listing(tag), (payload < listing) ? PLCTAG_ERR_TOO_LARGE : PLCTAG_STATUS_OK);

        if(tag->req) { tag->req = rc_dec(tag->req); }
        mutex_destroy(&tag->api_mutex);
        free(tag);
    }

    assert_true(!guard_changed);
    available_payload = REQUEST_CAPACITY;
    request_capacity = REQUEST_CAPACITY;
}


int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_listing_too_large), cmocka_unit_test(test_listing_add_fails),
        cmocka_unit_test(test_udt_too_large),     cmocka_unit_test(test_udt_add_fails),
        cmocka_unit_test(test_listing_stays_in_buffer), cmocka_unit_test(test_listing_exact_fit),
    };

    return cmocka_run_group_tests(tests, NULL, NULL);
}

#elif defined(PCCC_BUILDERS)

/* bit 15 of a 2-byte element, as in B3:0/15.  The tag's data is one byte short, then whole. */
static void test_plc5_bit_past_the_data(void **state) {
    (void)state;

    for(int size = 0; size <= 2; size++) {
        struct cip_conn_t *session = (struct cip_conn_t *)calloc(1, sizeof(struct cip_conn_t));
        ab_tag_p tag = make_tag();

        assert_non_null(session);
        mutex_init(&session->session_mutex);

        tag->session = session;
        tag->plc_type = AB_PLC_PLC5;
        tag->is_bit = 1;
        tag->bit = 15;
        tag->elem_size = 2;
        tag->size = size;

        assert_int_equal(plc5_tag_write_bit_start_unsafe(tag), (size < 2) ? PLCTAG_ERR_OUT_OF_BOUNDS : PLCTAG_STATUS_PENDING);
        assert_true((tag->req != NULL) == (size == 2));
        assert_int_equal(tag->write_in_progress, (size == 2));

        if(tag->req) { tag->req = rc_dec(tag->req); }
        mutex_destroy(&session->session_mutex);
        mutex_destroy(&tag->api_mutex);
        free(tag);
        free(session);
    }

    assert_int_equal(requests_freed, 1);
    assert_true(!guard_changed);
}


#define PCCC_MAX_PAYLOAD (244)
#define PCCC_ROOM_FOR_DATA (92) /* the smallest size a PCCC connection steps down to */

/*
 * Builds a write for every payload and every buffer.  They differ if a new Forward Open changes the payload between
 * the two.  The data does not fit in one request, except for a bit.
 */
static void check_pccc_write(const char *what, plc_type_t plc_type, bool is_dhp, bool is_bit) {
    struct cip_conn_t *session = (struct cip_conn_t *)calloc(1, sizeof(struct cip_conn_t));

    printf("%s\n", what);

    assert_non_null(session);
    mutex_init(&session->session_mutex);
    session->is_dhp = is_dhp;

    for(int payload = 0; payload <= PCCC_MAX_PAYLOAD; payload++) {
        for(int buffer_payload = 0; buffer_payload <= PCCC_MAX_PAYLOAD; buffer_payload++) {
            ab_tag_p tag = make_tag();
            pccc_addr_t address = {.file_type = PCCC_FILE_INT, .file = 1000, .element = 1000, .sub_element = -1};
            int rc = PLCTAG_STATUS_OK;

            tag->session = session;
            tag->plc_type = plc_type;
            tag->pccc_addr = address; /* the longest name: every number takes three bytes */
            tag->elem_size = is_bit ? 4 : 2;
            tag->size = is_bit ? tag->elem_size : (int)sizeof(tag_data);

            available_payload = payload;
            request_capacity = buffer_payload + REQUEST_PREFIX_SIZE;

            if(plc_type == AB_PLC_LGX_PCCC) {
                tag->size = 100; /* it cannot split */
                assert_int_equal(plc5_encode_address(tag->encoded_name, &tag->encoded_name_size, MAX_TAG_NAME, &address), 0);
                rc = tag_write_start_unsafe((plc_tag_p)tag);
            } else {
                tag->is_bit = is_bit;
                if(is_bit && plc_type == AB_PLC_SLC) { tag->size = tag->elem_size = 2; }
                assert_int_equal(pccc_encode_fragment_name(tag, tag->encoded_name, &tag->encoded_name_size), PLCTAG_STATUS_OK);
                rc = pccc_tag_write_start_unsafe((plc_tag_p)tag);
            }

            if(tag->req) {
                assert_int_equal(rc, PLCTAG_STATUS_PENDING);
                assert_true(is_bit || tag->req->request_size <= payload);
                tag->req = rc_dec(tag->req);
            } else {
                assert_int_equal(rc, PLCTAG_ERR_TOO_LARGE);
                assert_int_equal(tag->write_in_progress, 0);

                /* a smaller buffer makes a smaller request, not an error. */
                assert_true(plc_type == AB_PLC_LGX_PCCC || payload < PCCC_ROOM_FOR_DATA);
            }

            if(guard_changed) {
                printf("  written past the buffer: payload of %d bytes, buffer for %d bytes\n", payload, buffer_payload);
            }
            assert_true(!guard_changed);
            assert_int_equal(requests_freed, requests_made);

            mutex_destroy(&tag->api_mutex);
            free(tag);
        }
    }

    available_payload = REQUEST_CAPACITY;
    request_capacity = REQUEST_CAPACITY;
    mutex_destroy(&session->session_mutex);
    free(session);
}

static void test_plc5_write(void **state) {
    (void)state;
    check_pccc_write("PLC/5 write", AB_PLC_PLC5, false, false);
    check_pccc_write("PLC/5 write through DH+", AB_PLC_PLC5, true, false);
}

static void test_slc_write(void **state) {
    (void)state;
    check_pccc_write("SLC write", AB_PLC_SLC, false, false);
    check_pccc_write("SLC write through DH+", AB_PLC_SLC, true, false);
}

static void test_pccc_bit_writes(void **state) {
    (void)state;
    check_pccc_write("PLC/5 bit write", AB_PLC_PLC5, false, true);
    check_pccc_write("SLC bit write", AB_PLC_SLC, false, true);
}

static void test_lgx_pccc_write(void **state) {
    (void)state;
    check_pccc_write("Logix PCCC write", AB_PLC_LGX_PCCC, false, false);
}


/* N7:0, 10 elements: a read reply holds exactly the tag's data.  Less, with status OK, would leave old data in the tag. */
static void test_lgx_pccc_read_size(void **state) {
    struct cip_conn_t *session = (struct cip_conn_t *)calloc(1, sizeof(struct cip_conn_t));

    (void)state;

    assert_non_null(session);
    mutex_init(&session->session_mutex);

    for(int32_t size = 0; size <= 22; size++) {
        ab_tag_p tag = make_tag();
        ab_request_p req = NULL;
        pccc_resp *reply = NULL;

        tag->session = session;
        tag->plc_type = AB_PLC_LGX_PCCC;
        tag->elem_count = 10;
        tag->elem_size = 2;
        tag->size = 20;
        tag->req_pccc_seq_num = 0x1234;
        tag->read_in_progress = 1;
        memset(tag_data, 0xAA, sizeof(tag_data));

        assert_int_equal(test_reuse_request(session, NULL, 1, &req), PLCTAG_STATUS_OK);
        reply = (pccc_resp *)req->data;
        mem_set(reply, 0, (int32_t)sizeof(*reply));
        reply->reply_code = AB_EIP_CMD_PCCC_EXECUTE | AB_EIP_CMD_CIP_OK;
        reply->request_id_size = 7;
        reply->vendor_id = h2le16(AB_EIP_VENDOR_ID);
        reply->vendor_serial_number = h2le32(AB_EIP_VENDOR_SN);
        reply->pccc_seq_num = h2le16(0x1234);

        /* an array, its size in the next byte, of 2-byte integers. */
        req->data[sizeof(*reply)] = 0x99;
        req->data[sizeof(*reply) + 1] = 0x09;
        req->data[sizeof(*reply) + 2] = (uint8_t)(1 + size);
        req->data[sizeof(*reply) + 3] = (AB_PCCC_DATA_INT << 4) | 2;
        memset(req->data + sizeof(*reply) + 4, 0x55, (size_t)size);
        req->request_size = (int32_t)sizeof(*reply) + 4 + size;
        tag->req = req;

        assert_int_equal(check_read_status(tag), (size == 20) ? PLCTAG_STATUS_OK : PLCTAG_ERR_BAD_DATA);
        assert_int_equal(tag->read_in_progress, 0);

        /* a refused reply changes nothing. */
        assert_int_equal(tag_data[0], (size == 20) ? 0x55 : 0xAA);
        assert_int_equal(tag_data[19], (size == 20) ? 0x55 : 0xAA);
        assert_int_equal(tag_data[20], 0xAA);

        /* the tag keeps the request for its next one. */
        assert_non_null(tag->spare_req);
        REQUEST_SPARE_UNPOISON(tag->spare_req);
        tag->spare_req = rc_dec(tag->spare_req);
        mutex_destroy(&tag->api_mutex);
        free(tag);
    }

    assert_int_equal(requests_freed, requests_made);
    mutex_destroy(&session->session_mutex);
    free(session);
}


int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_plc5_bit_past_the_data), cmocka_unit_test(test_plc5_write),
        cmocka_unit_test(test_slc_write),              cmocka_unit_test(test_pccc_bit_writes),
        cmocka_unit_test(test_lgx_pccc_write),         cmocka_unit_test(test_lgx_pccc_read_size),
    };

    return cmocka_run_group_tests(tests, NULL, NULL);
}

#else

static int build_read(ab_tag_p tag) { return build_read_request(tag, 0); }
static int build_write(ab_tag_p tag) { return build_write_request(tag, 0); }
static void no_type(ab_tag_p tag) { tag->encoded_type_info_size = 0; }
static void bit_tiny_payload(ab_tag_p tag) { tag->is_bit = 1; tiny_payload(tag); }
static void bit_add_fails(ab_tag_p tag) { tag->is_bit = 1; add_fails(tag); }
static void big_bit_tag(ab_tag_p tag) { tag->is_bit = 1; tag->size = 400; tag->elem_size = 400; }


static void test_read_too_large(void **state) {
    (void)state;
    check_freed("read: the request does not fit the payload", build_read, tiny_payload, PLCTAG_ERR_TOO_LARGE);
}

static void test_read_add_fails(void **state) {
    (void)state;
    check_freed("read: the session refuses the request", build_read, add_fails, PLCTAG_ERR_BAD_STATUS);
}

static void test_write_too_large(void **state) {
    (void)state;
    check_freed("write: no room for any data", build_write, tiny_payload, PLCTAG_ERR_TOO_LARGE);
}

static void test_write_no_type(void **state) {
    (void)state;
    check_freed("write: the type is not known", build_write, no_type, PLCTAG_ERR_UNSUPPORTED);
}

static void test_write_add_fails(void **state) {
    (void)state;
    check_freed("write: the session refuses the request", build_write, add_fails, PLCTAG_ERR_BAD_STATUS);
}

static void test_bit_write_too_large(void **state) {
    (void)state;
    check_freed("bit write: no room for any data", build_write, bit_tiny_payload, PLCTAG_ERR_TOO_LARGE);
}

static void test_bit_write_too_small(void **state) {
    (void)state;
    check_freed("bit write: no room for the masks", build_write, big_bit_tag, PLCTAG_ERR_TOO_SMALL);
}

static void test_bit_write_add_fails(void **state) {
    (void)state;
    check_freed("bit write: the session refuses the request", build_write, bit_add_fails, PLCTAG_ERR_BAD_STATUS);
}


static void bit_tag(ab_tag_p tag) { tag->is_bit = 1; }
static void big_tag(ab_tag_p tag) { tag->elem_count = 100; tag->size = 400; }
static void omron_tag(ab_tag_p tag) { tag->plc_type = AB_PLC_OMRON_NJNX; tag->data_kind = AB_DATA_ATOMIC; }
static void omron_big_tag(ab_tag_p tag) { omron_tag(tag); big_tag(tag); }
static void omron_new_tag(ab_tag_p tag) { omron_tag(tag); tag->data_kind = AB_DATA_NOT_ASKED; }


static void test_name_stays_in_buffer(void **state) {
    (void)state;
    check_stays_in_buffer("read, any name on any connection", build_read, any_tag, 0);
    check_stays_in_buffer("read of many elements", build_read, big_tag, 0);
    check_stays_in_buffer("Omron read", build_read, omron_tag, 0);
    check_stays_in_buffer("Omron read in segments", build_read, omron_big_tag, 0);
    check_stays_in_buffer("Omron Get Attributes All", build_read, omron_new_tag, 0);
    check_stays_in_buffer("write", build_write, any_tag, 0);
    check_stays_in_buffer("write in fragments", build_write, big_tag, 0);
    check_stays_in_buffer("Omron write in segments", build_write, omron_big_tag, 0);
    check_stays_in_buffer("bit write", build_write, bit_tag, 0);
}


static void test_payload_grows_after_buffer(void **state) {
    (void)state;
    check_stays_in_buffer("read, and the connection grows from 100 bytes", build_read, any_tag, 100);
    check_stays_in_buffer("Omron read in segments, and it grows", build_read, omron_big_tag, 100);
    check_stays_in_buffer("write, and it grows", build_write, any_tag, 100);
    check_stays_in_buffer("write in fragments, and it grows", build_write, big_tag, 100);
    check_stays_in_buffer("bit write, and it grows", build_write, bit_tag, 100);
}


static int start_fails(plc_tag_p tag) {
    ((ab_tag_p)tag)->read_in_progress = 0;
    ((ab_tag_p)tag)->write_in_progress = 0;

    return PLCTAG_ERR_NO_MEM;
}


/*
 * The connection failed, and the automatic write or the read of a create cannot start again: the operation ends with that
 * error.  If it stayed in flight, the tag would refuse every later operation.
 */
static void test_restart_fails(void **state) {
    struct tag_vtable_t vtable = {.read = start_fails, .write = start_fails};

    (void)state;

    for(int32_t is_write = 0; is_write < 2; is_write++) {
        ab_tag_p tag = make_tag();
        ab_request_p req = NULL;

        assert_int_equal(test_reuse_request(NULL, NULL, 1, &req), PLCTAG_STATUS_OK);
        req->status = PLCTAG_ERR_BAD_CONNECTION;
        req->conn_failed = true;
        req->resp_received = 1;

        tag->req = req;
        tag->vtable = &vtable;
        tag->status = PLCTAG_STATUS_PENDING;
        tag->create_done = (is_write != 0);
        if(is_write) {
            tag->write_in_flight = 1;
            tag->write_is_automatic = 1;
            tag->write_in_progress = 1;
        } else {
            tag->read_in_flight = 1;
            tag->read_in_progress = 1;
        }

        assert_int_equal(check_request_status_unsafe(tag), PLCTAG_ERR_NO_MEM);
        assert_int_equal(tag->status, PLCTAG_ERR_NO_MEM);
        assert_int_equal(tag->read_complete, !is_write);
        assert_int_equal(tag->write_complete, is_write);

        if(tag->spare_req) {
            REQUEST_SPARE_UNPOISON(tag->spare_req);
            tag->spare_req = rc_dec(tag->spare_req);
        }
        mutex_destroy(&tag->api_mutex);
        free(tag);
    }
}


/* the longest name needs exactly this much: one byte less is refused, and this much is not. */
static void test_exact_fit(void **state) {
    const int fragmented_read = 1 + MAX_NAME_SIZE + 2 + 4; /* service, name, element count, offset */

    (void)state;

    for(int payload = fragmented_read - 1; payload <= fragmented_read; payload++) {
        ab_tag_p tag = make_tag();

        set_name(tag, MAX_NAME_SIZE);
        available_payload = payload;
        request_capacity = payload + REQUEST_PREFIX_SIZE;

        assert_int_equal(build_read(tag), (payload < fragmented_read) ? PLCTAG_ERR_TOO_LARGE : PLCTAG_STATUS_OK);

        if(tag->req) { tag->req = rc_dec(tag->req); }
        mutex_destroy(&tag->api_mutex);
        free(tag);
    }

    assert_true(!guard_changed);
    available_payload = REQUEST_CAPACITY;
    request_capacity = REQUEST_CAPACITY;
}


/*
 * Bit 31 of a DINT, and the tag's data made smaller, by plc_tag_set_size() or by a shorter reply.  Only a tag that still has
 * the bit's byte can be written.
 */
static void test_bit_past_the_data(void **state) {
    (void)state;

    for(int size = 0; size <= 4; size++) {
        ab_tag_p tag = make_tag();

        tag->is_bit = 1;
        tag->bit = 31;
        tag->size = size;

        assert_int_equal(build_write(tag), (size < 4) ? PLCTAG_ERR_OUT_OF_BOUNDS : PLCTAG_STATUS_OK);
        assert_true((tag->req != NULL) == (size == 4));

        if(tag->req) { tag->req = rc_dec(tag->req); }
        mutex_destroy(&tag->api_mutex);
        free(tag);
    }
}


/* the two masks are as long as the element, whatever the tag's data was made. */
static void test_bit_masks_stay_in_buffer(void **state) {
    ab_tag_p tag = make_tag();

    (void)state;

    tag->is_bit = 1;
    tag->elem_size = 400;
    tag->size = 1;
    available_payload = 100;
    request_capacity = 100 + REQUEST_PREFIX_SIZE;

    assert_int_equal(build_write(tag), PLCTAG_ERR_TOO_SMALL);
    assert_null(tag->req);
    assert_true(!guard_changed);

    available_payload = REQUEST_CAPACITY;
    request_capacity = REQUEST_CAPACITY;
    mutex_destroy(&tag->api_mutex);
    free(tag);
}


int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_read_too_large),      cmocka_unit_test(test_read_add_fails),
        cmocka_unit_test(test_write_too_large),     cmocka_unit_test(test_write_no_type),
        cmocka_unit_test(test_write_add_fails),     cmocka_unit_test(test_bit_write_too_large),
        cmocka_unit_test(test_bit_write_too_small), cmocka_unit_test(test_bit_write_add_fails),
        cmocka_unit_test(test_name_stays_in_buffer), cmocka_unit_test(test_payload_grows_after_buffer),
        cmocka_unit_test(test_exact_fit),           cmocka_unit_test(test_bit_past_the_data),
        cmocka_unit_test(test_bit_masks_stay_in_buffer), cmocka_unit_test(test_restart_fails),
    };

    return cmocka_run_group_tests(tests, NULL, NULL);
}

#endif
