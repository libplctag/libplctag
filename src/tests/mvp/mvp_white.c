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
 * The MVP white-box system tests (docs/MVP_tests.md, W1 to W4): as the S tests, against ab_server, but built
 * from the library sources so they can read the library's state.  Run as "mvp_white <test> <port>".
 *
 * The test's own threads come from utils/native.h, as the library's do.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* the library under test */
#include <utils/native.c>
#include <utils/debug.c>
#include <libplctag/lib/attr.c>
#include <libplctag/lib/encoding.c>
#include <libplctag/protocols/cip/cip.c>
#include <libplctag/protocols/cip/cip_ops.c>
#include <libplctag/protocols/cip/io.c>
#include <libplctag/protocols/system/system.c>
#include <libplctag/lib/lib.c>

#include <libplctag/lib/libplctag.h>
#include <libplctag/lib/tag.h>
#include <utils/native.h>


#define CHECK(cond)                                                                    \
    do {                                                                               \
        if(!(cond)) {                                                                  \
            fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
            exit(EXIT_FAILURE);                                                        \
        }                                                                              \
    } while(0)

#define TIMEOUT (5000)

typedef void (*test_fn_t)(void);


static void test_w1(void);
static void test_w2(void);
static void test_w3(void);
static void test_w4(void);
static const char *tag_attrs(const char *gateway, const char *path, const char *name);
static size_t conn_count(void);
static struct conn_t *tag_conn(int32_t id);
static lib_state_t lib_state(void);
static void count_callback(int32_t id, int32_t event, int32_t status, void *userdata);


static const struct {
    const char *name;
    test_fn_t fn;
} tests[] = {{"W1", test_w1}, {"W2", test_w2}, {"W3", test_w3}, {"W4", test_w4}};

static int32_t port = 0;
static char attr_buf[512];
static atomic_i32_t destroyed_count = 0;


extern int main(int argc, char **argv)
{
    if(argc < 3) {
        fprintf(stderr, "Usage: %s <test> <port>\n", argv[0]);
        return EXIT_FAILURE;
    }

    port = (int32_t)atoi(argv[2]);

    for(size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if(strcmp(tests[i].name, argv[1]) == 0) {
            tests[i].fn();
            CHECK(plc_tag_shutdown() == PLCTAG_STATUS_OK);
            printf("%s: passed.\n", argv[1]);
            return EXIT_SUCCESS;
        }
    }

    fprintf(stderr, "No test %s.\n", argv[1]);

    return EXIT_FAILURE;
}


static const char *tag_attrs(const char *gateway, const char *path, const char *name)
{
    snprintf(attr_buf, sizeof(attr_buf), "protocol=ab_eip&plc=ControlLogix&gateway=%s&path=%s&name=%s", gateway, path, name);
    return attr_buf;
}


static size_t conn_count(void)
{
    size_t n = 0;

    critical_block(&lib.mu) {
        for(conn_t *c = conns; c; c = c->next) { n++; }
    }

    return n;
}


static struct conn_t *tag_conn(int32_t id)
{
    struct conn_t *c = NULL;

    critical_block(&lib.mu) {
        tag_t *t = find_locked(id);

        if(t) { c = t->conn; }
    }

    return c;
}


static lib_state_t lib_state(void)
{
    lib_state_t state = LIB_STOPPED;

    critical_block(&lib.mu) {
        state = lib.state;
    }

    return state;
}


static void count_callback(int32_t id, int32_t event, int32_t status, void *userdata)
{
    (void)id;
    (void)status;
    (void)userdata;

    if(event == PLCTAG_EVENT_DESTROYED) { atomic_i32_add(&destroyed_count, 1); }
}


/* W1: sharing and close; the server is on 44818, so "127.0.0.1" and "127.0.0.1:44818" are one key */
static void test_w1(void)
{
    char gw_port[64];
    int32_t a = 0;
    int32_t b = 0;
    int32_t c = 0;

    CHECK(port == CIP_DEFAULT_PORT);
    snprintf(gw_port, sizeof(gw_port), "127.0.0.1:%d", (int)port);

    a = plc_tag_create(tag_attrs("127.0.0.1", "1,0", "TestDINT"), 0);
    b = plc_tag_create(tag_attrs(gw_port, "1,0", "TestDINT"), 0);
    c = plc_tag_create(tag_attrs(gw_port, "1,1", "TestDINT"), 0);
    CHECK(a > 0 && b > 0 && c > 0);
    CHECK(conn_count() == 2);
    CHECK(tag_conn(a) == tag_conn(b) && tag_conn(a) != tag_conn(c));

    CHECK(plc_tag_destroy(a) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_destroy(b) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_destroy(c) == PLCTAG_STATUS_OK);
    sleep_ms(100);
    CHECK(conn_count() == 0);

    /* a create right after the destroy of the only tag on a connection */
    a = plc_tag_create(tag_attrs("127.0.0.1", "1,0", "TestDINT"), 0);
    CHECK(a > 0);
    CHECK(plc_tag_destroy(a) == PLCTAG_STATUS_OK);
    a = plc_tag_create(tag_attrs("127.0.0.1", "1,0", "TestDINT"), TIMEOUT);
    CHECK(a > 0);
    CHECK(plc_tag_read(a, TIMEOUT) == PLCTAG_STATUS_OK);
    sleep_ms(100);
    CHECK(conn_count() == 1);
}


/* W2: reclaim, after creates, reads, writes, aborts and destroys with operations in flight */
static void test_w2(void)
{
    char gw[64];
    int32_t ids[8];
    int32_t live = 0;
    size_t count = 0;

    snprintf(gw, sizeof(gw), "127.0.0.1:%d", (int)port);

    for(size_t i = 0; i < 8; i++) {
        ids[i] = plc_tag_create_ex(tag_attrs(gw, "1,0", "TestDINT"), count_callback, NULL, TIMEOUT);
        CHECK(ids[i] > 0);
        CHECK(plc_tag_read(ids[i], TIMEOUT) == PLCTAG_STATUS_OK);
        CHECK(plc_tag_set_int32(ids[i], 0, (int32_t)i) == PLCTAG_STATUS_OK);
        CHECK(plc_tag_write(ids[i], TIMEOUT) == PLCTAG_STATUS_OK);
    }

    CHECK(plc_tag_read(ids[0], 0) == PLCTAG_STATUS_PENDING);
    CHECK(plc_tag_abort(ids[0]) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_write(ids[1], 0) == PLCTAG_STATUS_PENDING);
    CHECK(plc_tag_read(ids[2], 0) == PLCTAG_STATUS_PENDING);
    live = plc_tag_create_ex(tag_attrs(gw, "1,0", "TestDINT"), count_callback, NULL, 0);
    CHECK(live > 0);
    CHECK(plc_tag_create(tag_attrs(gw, "1,0", "NoSuchTag"), TIMEOUT) < 0);

    for(size_t i = 0; i < 8; i++) { CHECK(plc_tag_destroy(ids[i]) == PLCTAG_STATUS_OK); }
    CHECK(plc_tag_destroy(live) == PLCTAG_STATUS_OK);
    CHECK(atomic_i32_load(&destroyed_count) == 9);

    /* the next IO pass frees the connection */
    sleep_ms(100);

    critical_block(&lib.mu) {
        count = tag_count_locked();
    }

    CHECK(count == 0);
    CHECK(atomic_i32_load(&mem_live_count) == 0);
}


/* W3: start and stop */
static void test_w3(void)
{
    char gw[64];
    int32_t first = 0;
    int32_t second = 0;

    snprintf(gw, sizeof(gw), "127.0.0.1:%d", (int)port);

    CHECK(lib_state() == LIB_STOPPED);
    first = plc_tag_create(tag_attrs(gw, "1,0", "TestDINT"), TIMEOUT);
    CHECK(first > 0);
    CHECK(lib_state() == LIB_RUNNING);
    CHECK(plc_tag_shutdown() == PLCTAG_STATUS_OK);
    CHECK(lib_state() == LIB_STOPPED);
    second = plc_tag_create(tag_attrs(gw, "1,0", "TestDINT"), TIMEOUT);
    CHECK(lib_state() == LIB_RUNNING);
    CHECK(second == first + 1);
}


/* W4: thread B runs during the 200 ms join of the failed start */
static char w4_attrs[512];
static int32_t w4_create_rc = 0;
static int32_t w4_shutdown_rc = 0;

THREAD_FUNC(w4_thread_b)
{
    (void)arg;

    sleep_ms(50);
    w4_create_rc = plc_tag_create(w4_attrs, 0);
    w4_shutdown_rc = plc_tag_shutdown();

    THREAD_RETURN;
}

static void test_w4(void)
{
    char gw[64];
    thread_t b;
    int32_t id = 0;

    snprintf(gw, sizeof(gw), "127.0.0.1:%d", (int)port);
    snprintf(w4_attrs, sizeof(w4_attrs), "%s", tag_attrs(gw, "1,0", "TestDINT"));

    /* the IO thread fails to start */
    atomic_i32_store(&thread_start_fail_in, 1);
    CHECK(plc_tag_create(w4_attrs, TIMEOUT) == PLCTAG_ERR_THREAD_CREATE);
    CHECK(lib_state() == LIB_STOPPED);
    id = plc_tag_create(w4_attrs, TIMEOUT);
    CHECK(id > 0);
    CHECK(plc_tag_shutdown() == PLCTAG_STATUS_OK);

    /* the callback thread fails to start; the IO thread's join is held 200 ms */
    CHECK(thread_start(&b, w4_thread_b, NULL) == PLCTAG_STATUS_OK); /* before the hook: B's start counts too */
    atomic_i32_store(&thread_start_fail_in, 2);
    atomic_i32_store(&thread_join_delay_ms, 200);
    CHECK(plc_tag_create(w4_attrs, TIMEOUT) == PLCTAG_ERR_THREAD_CREATE);
    CHECK(thread_join(b) == PLCTAG_STATUS_OK);
    atomic_i32_store(&thread_join_delay_ms, 0);

    CHECK(w4_create_rc == PLCTAG_ERR_NOT_ALLOWED);
    CHECK(w4_shutdown_rc == PLCTAG_ERR_BUSY);
    CHECK(lib_state() == LIB_STOPPED);

    id = plc_tag_create(w4_attrs, TIMEOUT);
    CHECK(id > 0);
}
