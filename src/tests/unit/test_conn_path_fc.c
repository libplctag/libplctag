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
 * P1: a Forward Close must carry the session handle and nothing left over from the last packet.
 * P2: the encoded path must fit conn_path_size (8 bits) with every suffix added, here or later.
 * Compiles session.c in to reach the static Forward Close encoder.
 */

#include "mini_mock.h"

#include "../../libplctag/protocols/ab/session.c"

#include <string.h>


static void test_forward_close_header(void **state) {
    static uint8_t path[2] = {0x01, 0x00};
    cip_conn_p session = NULL;
    exchange_t ex = {.state = EX_IDLE};
    eip_forward_close_req_t *fc = NULL;

    (void)state;

    session = (cip_conn_p)calloc(1, sizeof(*session));
    assert_non_null(session);
    mutex_init(&session->session_mutex);

    /* a stale buffer: every header field the encoder leaves alone shows up as 0xAA. */
    memset(session->data, 0xAA, sizeof(session->data));
    session->session_handle = 0x11223344;
    session->targ_connection_id = 1;
    session->conn_path = path;
    session->conn_path_size = (uint8_t)sizeof(path);

    assert_int_equal(session_forward_close(session, &ex), PLCTAG_STATUS_PENDING);

    fc = (eip_forward_close_req_t *)session->data;
    assert_true(le2h32(fc->encap_session_handle) == 0x11223344);
    assert_true(le2h32(fc->encap_status) == 0);
    assert_true(le2h32(fc->encap_options) == 0);
    assert_true(le2h32(fc->interface_handle) == 0);
    assert_int_equal(fc->reserved, 0);

    mutex_destroy(&session->session_mutex);
    free(session);
}


/* the shared counter wraps past 0, which would read as "not set yet". */
static void test_connection_id_skips_zero(void **state) {
    (void)state;
    atomic_set_int32(&connection_id, -2); /* 0xFFFFFFFE */
    assert_true(next_connection_id() == 0xFFFFFFFFu);
    assert_true(next_connection_id() == 1);
}


/* every Forward Open carries a connection ID of its own, reconnects of one session included. */
static void test_fresh_connection_id_per_forward_open(void **state) {
    static uint8_t path[2] = {0x01, 0x00};
    cip_conn_p session = NULL;
    uint32_t first = 0;
    uint32_t second = 0;

    (void)state;

    session = (cip_conn_p)calloc(1, sizeof(*session));
    assert_non_null(session);
    session->conn_path = path;
    session->conn_path_size = (uint8_t)sizeof(path);

    encode_forward_open(session, false);
    first = le2h32(((eip_forward_open_request_t *)session->data)->targ_to_orig_conn_id);

    encode_forward_open(session, false);
    second = le2h32(((eip_forward_open_request_t *)session->data)->targ_to_orig_conn_id);

    assert_true(first != second);
    assert_true(second == session->orig_connection_id);

    free(session);
}


/* n port segments of "1": one byte each. */
static int encode_n(int n, int needs_connection, int *size) {
    static char path[1024];
    static uint8_t buf[MAX_CONN_PATH + MAX_IP_ADDR_SEG_LEN];
    int is_dhp = 0;
    uint16_t dhp_dest = 0;
    int32_t i;

    path[0] = 0;
    for(i = 0; i < n; i++) { strcat(path, i ? ",1" : "1"); }

    *size = (int)sizeof(buf);
    return cip_encode_path(path, &needs_connection, AB_PLC_LGX, buf, size, &is_dhp, &dhp_dest);
}


/* an IP address port segment: port 18, length, the address as text, a pad to an even length. */
static void test_ip_addr_segment(void **state) {
    static const uint8_t want[] = {0x01, 0x00, 0x12, 0x09, '1', '0', '.', '1', '.', '2', '.', '3', '4', 0x00, 0x01, 0x00};
    uint8_t buf[MAX_CONN_PATH + MAX_IP_ADDR_SEG_LEN];
    int needs_connection = 1;
    int is_dhp = 0;
    uint16_t dhp_dest = 0;
    int size = (int)sizeof(buf);

    (void)state;

    assert_int_equal(cip_encode_path("1,0,18,10.1.2.34,1,0", &needs_connection, AB_PLC_LGX, buf, &size, &is_dhp, &dhp_dest),
                     PLCTAG_STATUS_OK);
    /* a connected path then gets the Message Router, which test_path_fits_8_bits covers. */
    assert_true(size >= (int)sizeof(want));
    assert_int_equal(memcmp(buf, want, sizeof(want)), 0);

    /* an octet over 255, a missing octet, and a run of digits long enough to overflow an int. */
    size = (int)sizeof(buf);
    assert_int_equal(cip_encode_path("18,10.1.2.256", &needs_connection, AB_PLC_LGX, buf, &size, &is_dhp, &dhp_dest),
                     PLCTAG_ERR_BAD_PARAM);
    size = (int)sizeof(buf);
    assert_int_equal(cip_encode_path("18,10..2.3", &needs_connection, AB_PLC_LGX, buf, &size, &is_dhp, &dhp_dest),
                     PLCTAG_ERR_BAD_PARAM);
    size = (int)sizeof(buf);
    assert_int_equal(cip_encode_path("18,99999999999999.1.2.3", &needs_connection, AB_PLC_LGX, buf, &size, &is_dhp, &dhp_dest),
                     PLCTAG_ERR_BAD_PARAM);
}


/* a path can cross several IP networks, one IP address port segment for each. */
static void test_several_ip_hops(void **state) {
    static const uint8_t want[] = {0x12, 0x08, '1', '0', '.', '1', '.', '1', '.', '1', 0x01, 0x00,
                                   0x13, 0x0F, '1', '9', '2', '.', '1', '6', '8', '.', '1', '0', '0', '.', '1', '0', '0', 0x00,
                                   0x01, 0x00,
                                   0x12, 0x08, '1', '0', '.', '1', '.', '1', '.', '2', 0x01, 0x03};
    uint8_t buf[MAX_CONN_PATH + MAX_IP_ADDR_SEG_LEN];
    int needs_connection = 0;
    int is_dhp = 0;
    uint16_t dhp_dest = 0;
    int size = (int)sizeof(buf);

    (void)state;

    assert_int_equal(cip_encode_path("18,10.1.1.1,1,0,19,192.168.100.100,1,0,18,10.1.1.2,1,3", &needs_connection, AB_PLC_LGX, buf,
                                     &size, &is_dhp, &dhp_dest),
                     PLCTAG_STATUS_OK);
    assert_int_equal(size, (int)sizeof(want));
    assert_int_equal(memcmp(buf, want, sizeof(want)), 0);
}


/* an IP address is at most 15 characters; the digits after that must not turn into another hop. */
static void test_ip_addr_too_long(void **state) {
    static const char *const bad[] = {"18,192.168.100.1001", "18,192.168.100.1001,1,0", "18,192.168.100.10018,10.1.1.1",
                                      "18,000192.168.100.1"};
    uint8_t buf[MAX_CONN_PATH + MAX_IP_ADDR_SEG_LEN];

    (void)state;

    for(size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        int needs_connection = 0;
        int is_dhp = 0;
        uint16_t dhp_dest = 0;
        int size = (int)sizeof(buf);

        assert_int_equal(cip_encode_path(bad[i], &needs_connection, AB_PLC_LGX, buf, &size, &is_dhp, &dhp_dest),
                         PLCTAG_ERR_BAD_PARAM);
    }
}


/* the DH+ port is a letter, of either case, or its number: 2 is A and 3 is B. */
static void test_dhp_port_forms(void **state) {
    static const struct {
        const char *path;
        uint8_t port;
    } good[] = {{"1,2,A:1:7", 1}, {"1,2,a:1:7", 1}, {"1,2,2:1:7", 1}, {"1,2,2 : 1 : 7", 1},
                {"1,2,B:1:7", 2}, {"1,2,b:1:7", 2}, {"1,2,3:1:7", 2}};
    uint8_t buf[MAX_CONN_PATH + MAX_IP_ADDR_SEG_LEN];
    int needs_connection = 0;
    int is_dhp = 0;
    uint16_t dhp_dest = 0;
    int size = 0;

    (void)state;

    for(size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        const uint8_t want[] = {0x01, 0x02, 0x20, 0xA6, 0x24, good[i].port, 0x2C, 0x01};

        needs_connection = 0;
        dhp_dest = 0;
        size = (int)sizeof(buf);
        assert_int_equal(cip_encode_path(good[i].path, &needs_connection, AB_PLC_PLC5, buf, &size, &is_dhp, &dhp_dest),
                         PLCTAG_STATUS_OK);
        assert_int_equal(size, (int)sizeof(want));
        assert_int_equal(memcmp(buf, want, sizeof(want)), 0);
        assert_int_equal(is_dhp, 1);
        assert_int_equal(needs_connection, 1);
        assert_int_equal(dhp_dest, 7);
    }

    /* without the colons, 2 and 3 are plain hops. */
    needs_connection = 0;
    size = (int)sizeof(buf);
    assert_int_equal(cip_encode_path("2,3", &needs_connection, AB_PLC_PLC5, buf, &size, &is_dhp, &dhp_dest), PLCTAG_STATUS_OK);
    assert_int_equal(size, 2);
    assert_int_equal(buf[0], 2);
    assert_int_equal(buf[1], 3);
    assert_int_equal(is_dhp, 0);

    /* a DH+ hop must be the last one. */
    size = (int)sizeof(buf);
    assert_int_equal(cip_encode_path("2:1:7,1", &needs_connection, AB_PLC_PLC5, buf, &size, &is_dhp, &dhp_dest),
                     PLCTAG_ERR_BAD_PARAM);
}


/* encode the path into a buffer of every size: it fits, or it fails without a write past the end. */
static void check_every_buffer_size(const char *path, plc_type_t plc_type) {
    uint8_t buf[2 * (MAX_CONN_PATH + MAX_IP_ADDR_SEG_LEN)];

    for(size_t capacity = 0; capacity <= sizeof(buf) / 2; capacity++) {
        int needs_connection = 1;
        int is_dhp = 0;
        uint16_t dhp_dest = 0;
        int size = (int)capacity;
        int rc = PLCTAG_STATUS_OK;

        memset(buf, 0xAA, sizeof(buf));
        rc = cip_encode_path(path, &needs_connection, plc_type, buf, &size, &is_dhp, &dhp_dest);

        for(size_t i = capacity; i < sizeof(buf); i++) { assert_int_equal(buf[i], 0xAA); }

        if(rc == PLCTAG_STATUS_OK) {
            assert_true((size_t)size <= capacity);
        } else {
            assert_int_equal(rc, PLCTAG_ERR_TOO_LARGE);
        }
    }
}


static void test_path_stays_in_buffer(void **state) {
    char path[1024];

    (void)state;

    check_every_buffer_size("1,0,18,192.168.100.100,1,0,19,10.1.1.1,1,0,18,192.168.100.101,1,0", AB_PLC_LGX);
    check_every_buffer_size("1,0,18,192.168.100.100,1,0,A:1:2", AB_PLC_PLC5);

    /* IP hops alone, more than any buffer here holds. */
    path[0] = 0;
    for(size_t i = 0; i < 20; i++) { strcat(path, "18,192.168.100.100,"); }
    check_every_buffer_size(path, AB_PLC_LGX);

    /* one IP hop after n one-byte hops, so that it ends at, before and past the end of the buffer. */
    for(size_t n = 240; n < 280; n++) {
        path[0] = 0;
        for(size_t i = 0; i < n; i++) { strcat(path, "1,"); }
        strcat(path, "18,192.168.100.100");
        check_every_buffer_size(path, AB_PLC_LGX);
    }
}


static void test_path_fits_8_bits(void **state) {
    int size = 0;

    (void)state;

    /* the longest route leaves room for a pad byte and the 6-byte DH+ suffix. */
    assert_int_equal(encode_n(248, 1, &size), PLCTAG_STATUS_OK);
    assert_int_equal(size, 248 + 4);

    /* without a connection the Message Router is added after identify; it must still fit. */
    assert_int_equal(encode_n(248, 0, &size), PLCTAG_STATUS_OK);
    assert_true(size + (int)sizeof(cip_router_path) <= 255);

    /* one byte longer would wrap an 8-bit size once a suffix is added. */
    assert_int_equal(encode_n(249, 1, &size), PLCTAG_ERR_TOO_LARGE);
    assert_int_equal(encode_n(255, 1, &size), PLCTAG_ERR_TOO_LARGE);
}


/* a DH+ route forces connected messaging, so a second tag with the PLC's unconnected default shares it. */
static void test_dhp_shares_connection(void **state) {
    cip_conn_p session = NULL;

    (void)state;

    session = (cip_conn_p)calloc(1, sizeof(*session));
    assert_non_null(session);
    mutex_init(&session->session_mutex);

    session->plc_type = AB_PLC_PLC5;
    session->use_connected_msg = 1;
    session->is_dhp = 1;
    assert_true(!session_connected_conflicts(session, 0));

    /* without DH+ the two really differ. */
    session->is_dhp = 0;
    assert_true(session_connected_conflicts(session, 0));

    mutex_destroy(&session->session_mutex);
    free(session);
}


/*
 * Step 1.8: the session list lock lives for the process, so a session destructor that runs after
 * plc_tag_shutdown(), from a reference held across it, still finds the lock.
 */
static void test_session_lock_outlives_shutdown(void **state) {
    int32_t id = plc_tag_create("protocol=system&name=version", 0);

    (void)state;

    assert_true(id > 0);
    plc_tag_destroy(id);
    plc_tag_shutdown();

    assert_true(session_mutex.initialized);
}


/* a connection that messages one way does not match a tag that asks for the other; DH+ matches either.
 * lgx-pccc tags and connections match only each other. */
static void test_find_matches_messaging(void **state) {
    static char host[] = "10.1.2.3";
    static char path[] = "1,0";
    cip_conn_p conn = NULL;
    cip_conn_p found = NULL;

    (void)state;

    conn = (cip_conn_p)rc_alloc((int)sizeof(*conn), NULL);
    assert_non_null(conn);
    mutex_init(&conn->session_mutex);
    conn->host = host;
    conn->path = path;
    conn->use_connected_msg = 1;
    sessions = conn;

    found = find_session_by_host_unsafe(host, path, 0, 1, AB_PLC_NONE);
    assert_true(found == conn);
    rc_dec(found);

    assert_null(find_session_by_host_unsafe(host, path, 0, 0, AB_PLC_NONE));

    /* a tag that names no PLC matches either. */
    found = find_session_by_host_unsafe(host, path, 0, -1, AB_PLC_NONE);
    assert_true(found == conn);
    rc_dec(found);

    conn->is_dhp = 1;
    found = find_session_by_host_unsafe(host, path, 0, 0, AB_PLC_NONE);
    assert_true(found == conn);
    rc_dec(found);

    /* lgx-pccc shares only with lgx-pccc, whatever the messaging. */
    conn->is_dhp = 0;
    conn->use_connected_msg = 0;
    conn->plc_type = AB_PLC_LGX_PCCC;
    found = find_session_by_host_unsafe(host, path, 0, 0, AB_PLC_LGX_PCCC);
    assert_true(found == conn);
    rc_dec(found);
    assert_null(find_session_by_host_unsafe(host, path, 0, -1, AB_PLC_NONE));
    assert_null(find_session_by_host_unsafe(host, path, 0, 0, AB_PLC_LGX));

    conn->plc_type = AB_PLC_LGX;
    assert_null(find_session_by_host_unsafe(host, path, 0, 0, AB_PLC_LGX_PCCC));

    sessions = NULL;
    mutex_destroy(&conn->session_mutex);
    rc_dec(conn);
}


int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_forward_close_header),
        cmocka_unit_test(test_fresh_connection_id_per_forward_open),
        cmocka_unit_test(test_connection_id_skips_zero),
        cmocka_unit_test(test_path_fits_8_bits),
        cmocka_unit_test(test_ip_addr_segment),
        cmocka_unit_test(test_several_ip_hops),
        cmocka_unit_test(test_ip_addr_too_long),
        cmocka_unit_test(test_dhp_port_forms),
        cmocka_unit_test(test_path_stays_in_buffer),
        cmocka_unit_test(test_dhp_shares_connection),
        cmocka_unit_test(test_find_matches_messaging),
        cmocka_unit_test(test_session_lock_outlives_shutdown),
    };

    return cmocka_run_group_tests(tests, NULL, NULL);
}
