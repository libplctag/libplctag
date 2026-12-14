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
 * The MVP system tests (docs/MVP_tests.md, S1 to S34): the public API only, against ab_server on 127.0.0.1.
 * One program; run_mvp_tests.py starts ab_server with each test's flags and runs "mvp_system <test> <port> [<port>]".
 * A test starts or stops a server through the runner with server_cmd().  Exits 0 on pass.
 *
 * Threads, the mutex, atomics and time come from utils/native.h, which plctag_static carries, so this builds on Windows.
 */

#ifdef _WIN32
#    include <io.h>
#    define popen _popen
#    define pclose _pclose
#    define dup _dup
#    define dup2 _dup2
#    define close _close
#    define fileno _fileno
#else
#    include <unistd.h>
#endif

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libplctag/lib/libplctag.h>
#include <libplctag/lib/version.h>
#include <utils/native.h>


#define CHECK(cond)                                                                    \
    do {                                                                               \
        if(!(cond)) {                                                                  \
            fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
            exit(EXIT_FAILURE);                                                        \
        }                                                                              \
    } while(0)

#define REC_MAX (4096)
#define TAG_MAX (1024) /* MVP_MAX_TAGS */
#define TIMEOUT (5000)

/* a create on a new connection waits for three replies (register, Forward Open, read), each delayed by --delay-ms */
#define CREATE_TIMEOUT (15000)

#define REQUEST_TIMEOUT_MS (5000) /* MVP_REQUEST_TIMEOUT_MS */
#define RETRY_MS (5000)           /* MVP_RETRY_MS */

typedef struct {
    int32_t id;
    int32_t event;
    int32_t status;
} rec_t;

typedef void (*test_fn_t)(void);


static void test_s1(void);
static void test_s2(void);
static void test_s3(void);
static void test_s4(void);
static void test_s5(void);
static void test_s6(void);
static void test_s7(void);
static void test_s8(void);
static void test_s9(void);
static void test_s10(void);
static void test_s11(void);
static void test_s12(void);
static void test_s13(void);
static void test_s14(void);
static void test_s15(void);
static void test_s16(void);
static void test_s17(void);
static void test_s18(void);
static void test_s19(void);
static void test_s20(void);
static void test_s21(void);
static void test_s22(void);
static void test_s22_child(void);
static void test_s23(void);
static void test_s24(void);
static void test_s25(void);
static void test_s26(void);
static void test_s27(void);
static void test_s28(void);
static void test_s29(void);
static void test_s30(void);
static void test_s31(void);
static void test_s32(void);
static void test_s33(void);
static void test_s34(void);

static const char *attrs(const char *name);
static const char *attrs_on(int32_t p, const char *name);
static void server_cmd(const char *cmd, int32_t n);
static void record(int32_t id, int32_t event, int32_t status, void *userdata);
static size_t rec_count(void);
static rec_t rec_get(size_t i);
static bool rec_wait(int32_t id, int32_t event, int64_t ms, int32_t *status);
static rec_t rec_last(int32_t id);
static size_t rec_count_id(int32_t id);
static int32_t create_sync(const char *name);


static const struct {
    const char *name;
    test_fn_t fn;
} tests[] = {
    {"S1", test_s1},   {"S2", test_s2},   {"S3", test_s3},   {"S4", test_s4},   {"S5", test_s5},
    {"S6", test_s6},   {"S7", test_s7},   {"S8", test_s8},   {"S9", test_s9},   {"S10", test_s10},
    {"S11", test_s11}, {"S12", test_s12}, {"S13", test_s13}, {"S14", test_s14}, {"S15", test_s15},
    {"S16", test_s16}, {"S17", test_s17}, {"S18", test_s18}, {"S19", test_s19}, {"S20", test_s20},
    {"S21", test_s21}, {"S22", test_s22}, {"S22child", test_s22_child}, {"S23", test_s23}, {"S24", test_s24},
    {"S25", test_s25}, {"S26", test_s26}, {"S27", test_s27}, {"S28", test_s28}, {"S29", test_s29},
    {"S30", test_s30}, {"S31", test_s31}, {"S32", test_s32}, {"S33", test_s33}, {"S34", test_s34},
};

static const char *self = NULL;
static int32_t port = 0;
static int32_t port2 = 0;
static char attr_buf[512];

static mutex_t rec_mu = MUTEX_INIT;
static rec_t recs[REC_MAX];
static size_t rec_n = 0;


extern int main(int argc, char **argv)
{
    if(argc < 2) {
        fprintf(stderr, "Usage: %s <test> [port]\n", argv[0]);
        return EXIT_FAILURE;
    }

    self = argv[0];
    port = (argc > 2) ? (int32_t)atoi(argv[2]) : 0;
    port2 = (argc > 3) ? (int32_t)atoi(argv[3]) : 0;

    for(size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if(strcmp(tests[i].name, argv[1]) == 0) {
            tests[i].fn();
            CHECK(plc_tag_shutdown() == PLCTAG_STATUS_OK);
            if(strcmp(argv[1], "S22child") != 0) { printf("%s: passed.\n", argv[1]); }
            return EXIT_SUCCESS;
        }
    }

    fprintf(stderr, "No test %s.\n", argv[1]);

    return EXIT_FAILURE;
}


/*
 * Helpers.
 */

static const char *attrs(const char *name) { return attrs_on(port, name); }


static const char *attrs_on(int32_t p, const char *name)
{
    snprintf(attr_buf, sizeof(attr_buf), "protocol=ab_eip&plc=ControlLogix&gateway=127.0.0.1:%d&path=1,0&name=%s", (int)p,
             name);
    return attr_buf;
}


/* asks run_mvp_tests.py to "start" or "stop" server n and waits for its "ok" */
static void server_cmd(const char *cmd, int32_t n)
{
    char line[16];

    printf("@%s %d\n", cmd, (int)n);
    fflush(stdout);

    CHECK(fgets(line, sizeof(line), stdin) && strcmp(line, "ok\n") == 0);
}


/* the recording callback: appends (id, event, status) under its own mutex */
static void record(int32_t id, int32_t event, int32_t status, void *userdata)
{
    (void)userdata;

    CHECK(mutex_lock(&rec_mu) == PLCTAG_STATUS_OK);
    if(rec_n < REC_MAX) {
        recs[rec_n].id = id;
        recs[rec_n].event = event;
        recs[rec_n].status = status;
        rec_n++;
    }
    mutex_unlock(&rec_mu);
}


static size_t rec_count(void)
{
    size_t n = 0;

    CHECK(mutex_lock(&rec_mu) == PLCTAG_STATUS_OK);
    n = rec_n;
    mutex_unlock(&rec_mu);

    return n;
}


static rec_t rec_get(size_t i)
{
    rec_t r = {0, 0, 0};

    CHECK(mutex_lock(&rec_mu) == PLCTAG_STATUS_OK);
    if(i < rec_n) { r = recs[i]; }
    mutex_unlock(&rec_mu);

    return r;
}


/* waits up to ms for an event of id; its status through status */
static bool rec_wait(int32_t id, int32_t event, int64_t ms, int32_t *status)
{
    int64_t end = time_ms() + ms;

    do {
        for(size_t i = 0; i < rec_count(); i++) {
            rec_t r = rec_get(i);

            if(r.id == id && r.event == event) {
                if(status) { *status = r.status; }
                return true;
            }
        }

        sleep_ms(5);
    } while(time_ms() < end);

    return false;
}


static rec_t rec_last(int32_t id)
{
    rec_t last = {0, 0, 0};

    for(size_t i = 0; i < rec_count(); i++) {
        rec_t r = rec_get(i);

        if(r.id == id) { last = r; }
    }

    return last;
}


static size_t rec_count_id(int32_t id)
{
    size_t n = 0;

    for(size_t i = 0; i < rec_count(); i++) {
        if(rec_get(i).id == id) { n++; }
    }

    return n;
}


static int32_t create_sync(const char *name)
{
    int32_t id = plc_tag_create(attrs(name), CREATE_TIMEOUT);

    CHECK(id > 0);

    return id;
}


/*
 * Tests.
 */

static void test_s1(void)
{
    int32_t id = plc_tag_create(attrs("TestDINT"), TIMEOUT);

    CHECK(id > 0);
    CHECK(plc_tag_status(id) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_size(id) == 4);
    CHECK(plc_tag_read(id, TIMEOUT) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_destroy(id) == PLCTAG_STATUS_OK);
}


static void test_s2(void)
{
    const char *names[] = {"TestSINT", "TestINT", "TestDINT", "TestLINT", "TestREAL", "TestLREAL"};

    for(size_t i = 0; i < 6; i++) {
        int32_t w = create_sync(names[i]);
        int32_t r = create_sync(names[i]);

        switch(i) {
            case 0: CHECK(plc_tag_set_int8(w, 0, -5) == PLCTAG_STATUS_OK); break;
            case 1: CHECK(plc_tag_set_int16(w, 0, -1234) == PLCTAG_STATUS_OK); break;
            case 2: CHECK(plc_tag_set_int32(w, 0, -123456789) == PLCTAG_STATUS_OK); break;
            case 3: CHECK(plc_tag_set_int64(w, 0, -1234567890123LL) == PLCTAG_STATUS_OK); break;
            case 4: CHECK(plc_tag_set_float32(w, 0, 3.5f) == PLCTAG_STATUS_OK); break;
            default: CHECK(plc_tag_set_float64(w, 0, -2.25) == PLCTAG_STATUS_OK); break;
        }

        CHECK(plc_tag_write(w, TIMEOUT) == PLCTAG_STATUS_OK);
        CHECK(plc_tag_read(r, TIMEOUT) == PLCTAG_STATUS_OK);

        switch(i) {
            case 0: CHECK(plc_tag_get_int8(r, 0) == -5); break;
            case 1: CHECK(plc_tag_get_int16(r, 0) == -1234); break;
            case 2: CHECK(plc_tag_get_int32(r, 0) == -123456789); break;
            case 3: CHECK(plc_tag_get_int64(r, 0) == -1234567890123LL); break;
            case 4: CHECK(plc_tag_get_float32(r, 0) == 3.5f); break;
            default: CHECK(plc_tag_get_float64(r, 0) == -2.25); break;
        }
    }
}


/* --delay-ms=200 */
static void test_s3(void)
{
    int32_t id = plc_tag_create_ex(attrs("TestDINT"), record, NULL, 0);
    int32_t status = 0;

    CHECK(id > 0);
    CHECK(plc_tag_status(id) == PLCTAG_STATUS_PENDING);
    CHECK(plc_tag_get_size(id) == 0);
    CHECK(plc_tag_read(id, 0) == PLCTAG_ERR_BUSY);
    CHECK(plc_tag_write(id, 0) == PLCTAG_ERR_BUSY);
    CHECK(rec_wait(id, PLCTAG_EVENT_CREATED, TIMEOUT, &status) && status == PLCTAG_STATUS_OK);
    CHECK(plc_tag_status(id) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_size(id) == 4);
}


static void test_s4(void)
{
    char too_long[5000];
    const struct {
        const char *attrs;
        int32_t rc;
    } cases[] = {
        {"protocol=ab_eip&gateway=127.0.0.1&path=1,0&name=TestDINT", PLCTAG_ERR_BAD_PARAM},        /* no plc */
        {"protocol=ab_eip&plc=plc5&gateway=127.0.0.1&path=1,0&name=TestDINT", PLCTAG_ERR_UNSUPPORTED},
        {"protocol=modbus_tcp&plc=lgx&gateway=127.0.0.1&path=1,0&name=TestDINT", PLCTAG_ERR_UNSUPPORTED},
        {"protocol=ab_eip&plc=lgx&gateway=localhost&path=1,0&name=TestDINT", PLCTAG_ERR_BAD_GATEWAY},
        {"protocol=ab_eip&plc=lgx&gateway=127.0.0.1&path=1,300&name=TestDINT", PLCTAG_ERR_BAD_PARAM},
        {"protocol=ab_eip&plc=lgx&gateway=127.0.0.1&path=1,0&name=TestDINT&color=red", PLCTAG_ERR_UNSUPPORTED},
        {"protocol=ab_eip&plc=lgx&gateway=127.0.0.1&path=1,0&name=Test.5", PLCTAG_ERR_BAD_PARAM},
        {"protocol=ab_eip&plc=lgx&gateway=127.0.0.1&path=1,0&name=TestDINT&elem_count=0", PLCTAG_ERR_BAD_PARAM},
    };

    for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CHECK(plc_tag_create_ex(cases[i].attrs, record, NULL, 1000) == cases[i].rc);
    }

    memset(too_long, 'a', sizeof(too_long) - 1);
    too_long[sizeof(too_long) - 1] = 0;
    CHECK(plc_tag_create_ex(too_long, record, NULL, 1000) == PLCTAG_ERR_TOO_LARGE);
    CHECK(plc_tag_create_ex(attrs("TestDINT"), record, NULL, -1) == PLCTAG_ERR_BAD_PARAM);
    CHECK(plc_tag_create_ex(NULL, record, NULL, 1000) < 0);

    sleep_ms(200);
    CHECK(rec_count() == 0);
}


static void test_s5(void)
{
    int32_t id = 0;
    int32_t status = 0;

    /* sync: an error, no ID, nothing recorded */
    CHECK(plc_tag_create_ex(attrs("NoSuchTag"), record, NULL, 2000) < 0);
    sleep_ms(500);
    CHECK(rec_count() == 0);

    /* async: CREATED carries the error, which is final */
    id = plc_tag_create_ex(attrs("NoSuchTag"), record, NULL, 0);
    CHECK(id > 0);
    CHECK(rec_wait(id, PLCTAG_EVENT_CREATED, TIMEOUT, &status) && status < 0);
    CHECK(plc_tag_status(id) == status);
    CHECK(plc_tag_read(id, TIMEOUT) == status);
    CHECK(plc_tag_write(id, TIMEOUT) == status);
    CHECK(plc_tag_destroy(id) == PLCTAG_STATUS_OK);
    CHECK(rec_last(id).event == PLCTAG_EVENT_DESTROYED);
}


static void test_s6(void) { CHECK(plc_tag_create(attrs("Big&elem_count=2000"), TIMEOUT) == PLCTAG_ERR_TOO_LARGE); }


/* S7, with callbacks: B's CREATED callback destroys C and creates while C's DESTROYED is still queued */
static int32_t s7_c = 0;
static atomic_i32_t s7_rc;
static atomic_i32_t s7_done;

static void s7_callback(int32_t id, int32_t event, int32_t status, void *userdata)
{
    (void)id;
    (void)status;
    (void)userdata;

    if(event == PLCTAG_EVENT_CREATED && !atomic_i32_load(&s7_done)) {
        CHECK(plc_tag_destroy(s7_c) == PLCTAG_STATUS_OK);
        atomic_i32_store(&s7_rc, plc_tag_create(attrs("TestDINT"), 0));
        atomic_i32_store(&s7_done, true);
    }
}

static void test_s7(void)
{
    static int32_t ids[TAG_MAX];
    int32_t extra = 0;

    for(size_t i = 0; i < TAG_MAX; i++) {
        ids[i] = plc_tag_create(attrs("TestDINT"), 0);
        CHECK(ids[i] > 0);
    }

    CHECK(plc_tag_create(attrs("TestDINT"), 0) == PLCTAG_ERR_NO_RESOURCES);
    CHECK(plc_tag_destroy(ids[0]) == PLCTAG_STATUS_OK);
    ids[0] = plc_tag_create(attrs("TestDINT"), 0);
    CHECK(ids[0] > 0);

    /* make room for C (record) and B (s7_callback); B is the last */
    CHECK(plc_tag_destroy(ids[0]) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_destroy(ids[1]) == PLCTAG_STATUS_OK);
    s7_c = plc_tag_create_ex(attrs("TestDINT"), record, NULL, 0);
    CHECK(s7_c > 0);
    CHECK(plc_tag_create_ex(attrs("TestDINT"), s7_callback, NULL, 0) > 0);

    for(int32_t i = 0; i < 1000 && !atomic_i32_load(&s7_done); i++) { sleep_ms(10); }
    CHECK(atomic_i32_load(&s7_done) && atomic_i32_load(&s7_rc) == PLCTAG_ERR_NO_RESOURCES);

    /* once C's DESTROYED is delivered, there is room */
    CHECK(rec_wait(s7_c, PLCTAG_EVENT_DESTROYED, TIMEOUT, NULL));
    extra = plc_tag_create(attrs("TestDINT"), 0);
    CHECK(extra > 0);
}


/* --delay-ms=1000 */
static void test_s8(void)
{
    CHECK(plc_tag_create_ex(attrs("TestDINT"), record, NULL, 200) == PLCTAG_ERR_TIMEOUT);
    sleep_ms(2000);
    CHECK(rec_count() == 0);
}


/* --delay-ms=200 */
static void test_s9(void)
{
    int32_t id = create_sync("TestDINT");

    CHECK(plc_tag_read(id, 0) == PLCTAG_STATUS_PENDING);
    CHECK(plc_tag_read(id, 0) == PLCTAG_ERR_BUSY);
    CHECK(plc_tag_write(id, 0) == PLCTAG_ERR_BUSY);
    for(int32_t i = 0; i < 500 && plc_tag_status(id) == PLCTAG_STATUS_PENDING; i++) { sleep_ms(10); }
    CHECK(plc_tag_status(id) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_write(id, TIMEOUT) == PLCTAG_STATUS_OK);
}


/* --delay-ms=1000 */
static void test_s10(void)
{
    int32_t id = plc_tag_create_ex(attrs("TestDINT"), record, NULL, CREATE_TIMEOUT);
    int32_t status = 0;

    CHECK(id > 0);
    CHECK(plc_tag_read(id, 200) == PLCTAG_ERR_TIMEOUT);
    CHECK(rec_wait(id, PLCTAG_EVENT_READ_COMPLETED, 1000, &status) && status == PLCTAG_ERR_TIMEOUT);
    CHECK(plc_tag_status(id) != PLCTAG_STATUS_PENDING);
    CHECK(plc_tag_read(id, 3000) == PLCTAG_STATUS_OK);
}


/* --delay-ms=500 */
static void test_s11(void)
{
    int32_t id = plc_tag_create_ex(attrs("TestDINT"), record, NULL, CREATE_TIMEOUT);
    int32_t status = 0;
    size_t started = 0;
    size_t completed = 0;

    CHECK(id > 0);
    CHECK(plc_tag_set_int32(id, 0, 12345) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_read(id, 0) == PLCTAG_STATUS_PENDING);
    CHECK(plc_tag_abort(id) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_status(id) != PLCTAG_STATUS_PENDING);
    sleep_ms(1500);
    CHECK(plc_tag_get_int32(id, 0) == 12345);

    for(size_t i = 0; i < rec_count(); i++) {
        rec_t r = rec_get(i);

        CHECK(r.event != PLCTAG_EVENT_ABORTED);
        if(r.id == id && r.event == PLCTAG_EVENT_READ_STARTED) { started = i + 1; }
        if(r.id == id && r.event == PLCTAG_EVENT_READ_COMPLETED) {
            CHECK(r.status == PLCTAG_ERR_ABORT);
            completed = i + 1;
        }
    }

    CHECK(started > 0 && completed > started);

    /* idle */
    CHECK(plc_tag_abort(id) == PLCTAG_STATUS_OK);

    /* a pending create */
    id = plc_tag_create_ex(attrs("TestDINT"), record, NULL, 0);
    CHECK(id > 0);
    CHECK(plc_tag_abort(id) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_read(id, TIMEOUT) == PLCTAG_ERR_ABORT);
    CHECK(rec_wait(id, PLCTAG_EVENT_CREATED, 1000, &status) && status == PLCTAG_ERR_ABORT);
}


static void test_s12(void)
{
    const int32_t expected[] = {PLCTAG_EVENT_CREATED,      PLCTAG_EVENT_READ_STARTED,    PLCTAG_EVENT_READ_COMPLETED,
                                PLCTAG_EVENT_WRITE_STARTED, PLCTAG_EVENT_WRITE_COMPLETED, PLCTAG_EVENT_DESTROYED};
    int32_t id = plc_tag_create_ex(attrs("TestDINT"), record, NULL, 0);

    CHECK(id > 0);
    CHECK(rec_wait(id, PLCTAG_EVENT_CREATED, TIMEOUT, NULL));
    CHECK(plc_tag_read(id, TIMEOUT) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_write(id, TIMEOUT) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_destroy(id) == PLCTAG_STATUS_OK);

    CHECK(rec_count() == 6);
    for(size_t i = 0; i < 6; i++) {
        rec_t r = rec_get(i);

        CHECK(r.id == id && r.event == expected[i] && r.status == PLCTAG_STATUS_OK);
    }
}


/* the WRITE_STARTED callback changes the data after the commit */
static void s13_callback(int32_t id, int32_t event, int32_t status, void *userdata)
{
    if(event == PLCTAG_EVENT_WRITE_STARTED) { CHECK(plc_tag_set_int32(id, 0, 2) == PLCTAG_STATUS_OK); }

    record(id, event, status, userdata);
}

static void test_s13(void)
{
    int32_t a = plc_tag_create_ex(attrs("TestDINT"), s13_callback, NULL, CREATE_TIMEOUT);
    int32_t b = create_sync("TestDINT");

    CHECK(a > 0);
    CHECK(plc_tag_set_int32(a, 0, 1) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_write(a, TIMEOUT) == PLCTAG_STATUS_OK);
    CHECK(rec_wait(a, PLCTAG_EVENT_WRITE_COMPLETED, TIMEOUT, NULL));
    CHECK(plc_tag_read(b, TIMEOUT) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_int32(b, 0) == 1);

    CHECK(plc_tag_write(a, TIMEOUT) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_read(b, TIMEOUT) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_int32(b, 0) == 2);
}


/* S14: no tearing, for 30 s */
static atomic_i32_t s14_stop;
static int32_t s14_a = 0;
static int32_t s14_b = 0;

THREAD_FUNC(s14_writer)
{
    uint8_t buf[40];

    (void)arg;

    for(int32_t i = 0; !atomic_i32_load(&s14_stop); i++) {
        for(size_t e = 0; e < 10; e++) {
            buf[e * 4] = (uint8_t)i;
            buf[e * 4 + 1] = (uint8_t)(i >> 8);
            buf[e * 4 + 2] = (uint8_t)(i >> 16);
            buf[e * 4 + 3] = (uint8_t)(i >> 24);
        }
        CHECK(plc_tag_set_raw_bytes(s14_a, 0, buf, 40) == PLCTAG_STATUS_OK);
        CHECK(plc_tag_write(s14_a, TIMEOUT) == PLCTAG_STATUS_OK);
    }

    THREAD_RETURN;
}

THREAD_FUNC(s14_reader)
{
    (void)arg;

    while(!atomic_i32_load(&s14_stop)) {
        CHECK(plc_tag_read(s14_b, TIMEOUT) == PLCTAG_STATUS_OK);
        for(int32_t e = 1; e < 10; e++) { CHECK(plc_tag_get_int32(s14_b, e * 4) == plc_tag_get_int32(s14_b, 0)); }
    }

    THREAD_RETURN;
}

THREAD_FUNC(s14_raw)
{
    uint8_t buf[40];

    (void)arg;

    while(!atomic_i32_load(&s14_stop)) {
        CHECK(plc_tag_get_raw_bytes(s14_a, 0, buf, 40) == PLCTAG_STATUS_OK);
        for(size_t e = 1; e < 10; e++) { CHECK(memcmp(buf, buf + e * 4, 4) == 0); }
    }

    THREAD_RETURN;
}

static void test_s14(void)
{
    thread_t threads[3];

    s14_a = create_sync("TestArr&elem_count=10");
    s14_b = create_sync("TestArr&elem_count=10");

    CHECK(thread_start(&threads[0], s14_writer, NULL) == PLCTAG_STATUS_OK);
    CHECK(thread_start(&threads[1], s14_reader, NULL) == PLCTAG_STATUS_OK);
    CHECK(thread_start(&threads[2], s14_raw, NULL) == PLCTAG_STATUS_OK);
    sleep_ms(30000);
    atomic_i32_store(&s14_stop, true);

    for(size_t i = 0; i < 3; i++) { CHECK(thread_join(threads[i]) == PLCTAG_STATUS_OK); }
}


/* S15: the first READ_COMPLETED callback calls the API */
static atomic_i32_t s15_in_callback;
static atomic_i32_t s15_done;
static atomic_i32_t s15_destroyed_after;

static void s15_callback(int32_t id, int32_t event, int32_t status, void *userdata)
{
    if(event == PLCTAG_EVENT_DESTROYED) { atomic_i32_store(&s15_destroyed_after, atomic_i32_load(&s15_done) && !atomic_i32_load(&s15_in_callback)); }

    record(id, event, status, userdata);

    if(event != PLCTAG_EVENT_READ_COMPLETED || atomic_i32_load(&s15_done)) { return; }

    atomic_i32_store(&s15_in_callback, true);
    CHECK(plc_tag_status(id) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_int32(id, 0) == 77);
    CHECK(plc_tag_read(id, 0) == PLCTAG_STATUS_PENDING);
    CHECK(plc_tag_read(id, 100) == PLCTAG_ERR_NOT_ALLOWED);
    CHECK(plc_tag_create(attrs("TestDINT"), 100) == PLCTAG_ERR_NOT_ALLOWED);
    CHECK(plc_tag_shutdown() == PLCTAG_ERR_NOT_ALLOWED);
    CHECK(plc_tag_destroy(id) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_status(id) == PLCTAG_ERR_NOT_FOUND);
    atomic_i32_store(&s15_done, true);
    atomic_i32_store(&s15_in_callback, false);
}

static void test_s15(void)
{
    int32_t w = create_sync("TestDINT");
    int32_t id = 0;

    CHECK(plc_tag_set_int32(w, 0, 77) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_write(w, TIMEOUT) == PLCTAG_STATUS_OK);

    id = plc_tag_create_ex(attrs("TestDINT"), s15_callback, NULL, CREATE_TIMEOUT);
    CHECK(id > 0);
    CHECK(plc_tag_read(id, 0) == PLCTAG_STATUS_PENDING);
    CHECK(rec_wait(id, PLCTAG_EVENT_DESTROYED, TIMEOUT, NULL));
    CHECK(atomic_i32_load(&s15_done) && atomic_i32_load(&s15_destroyed_after));
    CHECK(rec_last(id).event == PLCTAG_EVENT_DESTROYED);
    sleep_ms(200);
    CHECK(rec_last(id).event == PLCTAG_EVENT_DESTROYED);
}


/* --delay-ms=2000 */
static atomic_i32_t s16_flag;
static int32_t s16_b_tag = 0;
static int32_t s16_b_rc = 0;
static int64_t s16_b_done_ms = 0;

static void s16_callback(int32_t id, int32_t event, int32_t status, void *userdata)
{
    (void)id;
    (void)status;
    (void)userdata;

    if(event == PLCTAG_EVENT_DESTROYED) { atomic_i32_store(&s16_flag, true); }
}

THREAD_FUNC(s16_reader)
{
    (void)arg;

    s16_b_rc = plc_tag_read(s16_b_tag, 10000);
    s16_b_done_ms = time_ms();

    THREAD_RETURN;
}

static void test_s16(void)
{
    int32_t id = plc_tag_create_ex(attrs("TestDINT"), s16_callback, NULL, CREATE_TIMEOUT);
    thread_t b;
    int64_t destroyed_ms = 0;

    CHECK(id > 0);
    CHECK(plc_tag_destroy(id) == PLCTAG_STATUS_OK);
    CHECK(atomic_i32_load(&s16_flag));
    CHECK(plc_tag_status(id) == PLCTAG_ERR_NOT_FOUND);
    CHECK(plc_tag_destroy(id) == PLCTAG_ERR_NOT_FOUND);

    s16_b_tag = create_sync("TestDINT");
    CHECK(thread_start(&b, s16_reader, NULL) == PLCTAG_STATUS_OK);
    sleep_ms(200);
    destroyed_ms = time_ms();
    CHECK(plc_tag_destroy(s16_b_tag) == PLCTAG_STATUS_OK);
    CHECK(thread_join(b) == PLCTAG_STATUS_OK);
    CHECK(s16_b_rc == PLCTAG_ERR_ABORT);
    CHECK(s16_b_done_ms - destroyed_ms < 500);
}


/* --delay-ms=500 */
static void test_s17(void)
{
    int32_t id = plc_tag_create_ex(attrs("TestDINT"), record, NULL, CREATE_TIMEOUT);

    CHECK(id > 0);
    CHECK(plc_tag_write(id, 0) == PLCTAG_STATUS_PENDING);
    CHECK(plc_tag_destroy(id) == PLCTAG_STATUS_OK);
    sleep_ms(1000);
    CHECK(rec_last(id).event == PLCTAG_EVENT_DESTROYED);
}


/* S18: the callback blocks on its first event, so the ring fills */
static atomic_i32_t s18_release;

static void s18_callback(int32_t id, int32_t event, int32_t status, void *userdata)
{
    record(id, event, status, userdata);

    while(!atomic_i32_load(&s18_release)) { sleep_ms(5); }
}

static void test_s18(void)
{
    int32_t id = plc_tag_create_ex(attrs("TestDINT"), s18_callback, NULL, CREATE_TIMEOUT);
    size_t n = 0;
    size_t lost_at = 0;
    size_t lost = 0;

    CHECK(id > 0);

    for(int32_t i = 0; i < 700; i++) {
        CHECK(plc_tag_read(id, 0) == PLCTAG_STATUS_PENDING);
        while(plc_tag_status(id) == PLCTAG_STATUS_PENDING) { sleep_ms(1); }
    }

    atomic_i32_store(&s18_release, true);
    sleep_ms(500);
    CHECK(plc_tag_destroy(id) == PLCTAG_STATUS_OK);

    n = rec_count();
    for(size_t i = 0; i < n; i++) {
        if(rec_get(i).event == PLCTAG_EVENT_EVENTS_LOST) {
            lost++;
            lost_at = i;
        }
    }

    /* CREATED, then read pairs until the ring was full, then EVENTS_LOST, then the rest */
    CHECK(lost == 1);
    CHECK(rec_get(0).event == PLCTAG_EVENT_CREATED);
    for(size_t i = 1; i < lost_at; i++) {
        CHECK(rec_get(i).event == ((i % 2) ? PLCTAG_EVENT_READ_STARTED : PLCTAG_EVENT_READ_COMPLETED));
    }
    CHECK(lost_at + 1 < n);
    CHECK(rec_get(n - 1).event == PLCTAG_EVENT_DESTROYED);
}


/* --delay-ms=2000 */
static int32_t s19_b_tag = 0;
static int32_t s19_b_rc = 0;

THREAD_FUNC(s19_reader)
{
    (void)arg;

    s19_b_rc = plc_tag_read(s19_b_tag, 10000);

    THREAD_RETURN;
}

static void test_s19(void)
{
    int32_t ids[3];
    int32_t max_id = 0;
    int32_t id = 0;
    thread_t b;

    for(size_t i = 0; i < 3; i++) {
        ids[i] = plc_tag_create_ex(attrs("TestDINT"), record, NULL, 0);
        CHECK(ids[i] > 0);
        if(ids[i] > max_id) { max_id = ids[i]; }
    }

    for(size_t i = 0; i < 3; i++) { CHECK(rec_wait(ids[i], PLCTAG_EVENT_CREATED, 10000, NULL)); }

    s19_b_tag = ids[0];
    CHECK(thread_start(&b, s19_reader, NULL) == PLCTAG_STATUS_OK);
    sleep_ms(200);
    CHECK(plc_tag_shutdown() == PLCTAG_STATUS_OK);
    CHECK(thread_join(b) == PLCTAG_STATUS_OK);
    CHECK(s19_b_rc == PLCTAG_ERR_ABORT);

    for(size_t i = 0; i < 3; i++) {
        CHECK(rec_last(ids[i]).event == PLCTAG_EVENT_DESTROYED);
        CHECK(plc_tag_status(ids[i]) == PLCTAG_ERR_NOT_FOUND);
        CHECK(plc_tag_read(ids[i], 0) == PLCTAG_ERR_NOT_FOUND);
        CHECK(plc_tag_destroy(ids[i]) == PLCTAG_ERR_NOT_FOUND);
    }

    CHECK(plc_tag_shutdown() == PLCTAG_STATUS_OK);

    id = plc_tag_create(attrs("TestDINT"), CREATE_TIMEOUT);
    CHECK(id > max_id);
}


/* --delay-ms=2000 */
static int32_t s20_b_rc = 0;

THREAD_FUNC(s20_creator)
{
    (void)arg;

    s20_b_rc = plc_tag_create_ex(attrs("TestDINT"), record, NULL, 10000);

    THREAD_RETURN;
}

static void test_s20(void)
{
    int32_t id = plc_tag_create_ex(attrs("TestDINT"), record, NULL, 0);
    int32_t status = 0;
    thread_t b;

    CHECK(id > 0);
    CHECK(thread_start(&b, s20_creator, NULL) == PLCTAG_STATUS_OK);
    sleep_ms(200);
    CHECK(plc_tag_shutdown() == PLCTAG_STATUS_OK);
    CHECK(thread_join(b) == PLCTAG_STATUS_OK);

    CHECK(s20_b_rc == PLCTAG_ERR_ABORT);
    CHECK(rec_wait(id, PLCTAG_EVENT_CREATED, 0, &status) && status == PLCTAG_ERR_ABORT);
    CHECK(rec_last(id).event == PLCTAG_EVENT_DESTROYED);
    CHECK(rec_count() == rec_count_id(id)); /* B's callback was never called */
}


/* no server */
static void test_s21(void)
{
    int32_t major = 0;
    int32_t minor = 0;
    int32_t patch = 0;

    CHECK(plc_tag_status(1) == PLCTAG_ERR_NOT_FOUND);
    CHECK(plc_tag_read(1, 0) == PLCTAG_ERR_NOT_FOUND);
    CHECK(plc_tag_write(1, 0) == PLCTAG_ERR_NOT_FOUND);
    CHECK(plc_tag_destroy(1) == PLCTAG_ERR_NOT_FOUND);
    CHECK(plc_tag_destroy(0) == PLCTAG_ERR_NOT_FOUND); /* no callback running is cb_running 0; destroy(0) must not wait on it */
    CHECK(plc_tag_status(-1) == PLCTAG_ERR_NOT_FOUND);
    CHECK(plc_tag_get_int32(-1, 0) == INT32_MIN);
    CHECK(plc_tag_get_int_attribute(-1, "version_major", -7) == -7); /* ID 0 is the library; below 0 is nothing */
    CHECK(plc_tag_set_int_attribute(-1, "debug", 1) == PLCTAG_ERR_NOT_FOUND);
    CHECK(plc_tag_get_int32(1, 0) == INT32_MIN);
    CHECK(plc_tag_set_int32(1, 0, 5) == PLCTAG_ERR_NOT_FOUND);
    CHECK(plc_tag_decode_error(PLCTAG_ERR_NOT_FOUND) != NULL);

    major = plc_tag_get_int_attribute(0, "version_major", -1);
    minor = plc_tag_get_int_attribute(0, "version_minor", -1);
    patch = plc_tag_get_int_attribute(0, "version_patch", -1);
    CHECK(major == LIB_VER_MAJOR && minor == LIB_VER_MINOR && patch == LIB_VER_PATCH);
    CHECK(plc_tag_check_lib_version(major, minor, patch) == PLCTAG_STATUS_OK);

    plc_tag_set_debug_level(PLCTAG_DEBUG_WARN);
    CHECK(plc_tag_get_debug_level() == PLCTAG_DEBUG_WARN);
    plc_tag_set_debug_level(PLCTAG_DEBUG_ERROR);

    CHECK(plc_tag_shutdown() == PLCTAG_STATUS_OK);
}


/* runs S22child twice; each prints the ID of the one tag it made */
static void test_s22(void)
{
    char cmd[1024];
    long ids[2] = {0, 0};

    snprintf(cmd, sizeof(cmd), "%s S22child %d", self, (int)port);

    for(size_t i = 0; i < 2; i++) {
        FILE *p = popen(cmd, "r");

        CHECK(p);
        CHECK(fscanf(p, "%ld", &ids[i]) == 1);
        CHECK(pclose(p) == 0);
        CHECK(ids[i] > 0);
    }

    CHECK(ids[0] != ids[1]);
}


static void test_s22_child(void) { printf("%" PRId32 "\n", create_sync("TestDINT")); }


static void test_s23(void)
{
    uint8_t type[4];
    int32_t id = 0;

    CHECK(plc_tag_get_int_attribute(0, "version_major", -1) == LIB_VER_MAJOR);
    CHECK(plc_tag_get_int_attribute(0, "version_minor", -1) == LIB_VER_MINOR);
    CHECK(plc_tag_get_int_attribute(0, "version_patch", -1) == LIB_VER_PATCH);

    plc_tag_set_debug_level(3);
    CHECK(plc_tag_get_int_attribute(0, "debug", -1) == 3);
    CHECK(plc_tag_set_int_attribute(0, "Debug", 2) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_debug_level() == 2);
    CHECK(plc_tag_set_int_attribute(0, "DEBUG", 1) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_int_attribute(0, "debug", -1) == 1);
    CHECK(plc_tag_set_int_attribute(0, "debug", 6) == PLCTAG_ERR_OUT_OF_BOUNDS);
    CHECK(plc_tag_get_debug_level() == 1);

    id = create_sync("TestArr&elem_count=10");
    CHECK(plc_tag_get_int_attribute(id, "elem_count", -1) == 10);
    CHECK(plc_tag_get_int_attribute(id, "Elem_Count", -1) == 10);
    CHECK(plc_tag_get_int_attribute(id, "size", -1) == 40);
    CHECK(plc_tag_get_int_attribute(id, "elem_size", -1) == 4);
    CHECK(plc_tag_get_int_attribute(id, "no_such_attribute", -7) == -7);
    CHECK(plc_tag_set_int_attribute(id, "elem_count", 5) == PLCTAG_ERR_UNSUPPORTED);

    /* every attribute is 32 bits wide, so the 64-bit getter refuses them all */
    CHECK(plc_tag_get_int64_attribute(id, "elem_count", -1) == -1);
    CHECK(plc_tag_get_int64_attribute(id, "size", -1) == -1);
    CHECK(plc_tag_get_int64_attribute(0, "version_major", -1) == -1);
    CHECK(plc_tag_get_attribute_size(id, "size") == 4);
    CHECK(plc_tag_get_attribute_size(0, "version_major") == 4);
    CHECK(plc_tag_get_attribute_size(id, "no_such_attribute") == PLCTAG_ERR_UNSUPPORTED);
    CHECK(plc_tag_get_attribute_size(id, "") == PLCTAG_ERR_BAD_PARAM);
    CHECK(plc_tag_get_attribute_size(0, "size") == PLCTAG_ERR_UNSUPPORTED);

    /* the DINT type from the create read */
    CHECK(plc_tag_get_attribute_size(id, "raw_tag_type_bytes") == 2);
    CHECK(plc_tag_get_int_attribute(id, "raw_tag_type_bytes.length", -1) == 2);
    CHECK(plc_tag_get_byte_array_attribute(id, "raw_tag_type_bytes", type, (int32_t)sizeof(type)) == 2);
    CHECK(type[0] == 0xC4 && type[1] == 0x00);
    CHECK(plc_tag_get_byte_array_attribute(id, "raw_tag_type_bytes", type, 1) == PLCTAG_ERR_TOO_SMALL);
    CHECK(plc_tag_get_byte_array_attribute(id, "raw_tag_type_bytes", NULL, 4) == PLCTAG_ERR_BAD_PARAM);
    CHECK(plc_tag_get_byte_array_attribute(id, "elem_count", type, (int32_t)sizeof(type)) == PLCTAG_ERR_UNSUPPORTED);

    /* the encoding attributes read back with the protocol's defaults */
    CHECK(plc_tag_get_int_attribute(id, "str_count_word_bytes", -1) == 4);
    CHECK(plc_tag_get_int_attribute(id, "str_max_capacity", -1) == 82);
    CHECK(plc_tag_get_int_attribute(id, "write_pad_alignment_bytes", -1) == 1);
    CHECK(plc_tag_set_int_attribute(id, "str_max_capacity", 5) == PLCTAG_ERR_UNSUPPORTED);

    /* the deprecated spelling of debug, and the library state */
    CHECK(plc_tag_get_int_attribute(0, "debug_level", -1) == 1);
    CHECK(plc_tag_set_int_attribute(0, "Debug_Level", 0) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_debug_level() == 0);
    CHECK(plc_tag_get_int_attribute(0, "library_state", -1) == PLCTAG_LIB_STATE_RUNNING);

    CHECK(plc_tag_destroy(id) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_set_int_attribute(id, "elem_count", 5) == PLCTAG_ERR_NOT_FOUND);
}


static atomic_i32_t s24_events = 0;
static atomic_i32_t s24_lines = 0;
static atomic_i32_t s24_locked = 0;
static int32_t s24_id = 0;

static void s24_callback(int32_t id, int32_t event, int32_t status)
{
    (void)id;
    (void)event;
    (void)status;
    atomic_i32_add(&s24_events, 1);
}

static void s24_logger(int32_t id, int32_t level, const char *message)
{
    (void)id;
    (void)level;
    CHECK(message && message[0]);
    atomic_i32_add(&s24_lines, 1);
}

/* takes the app lock, which the test holds, and records that it got it */
THREAD_FUNC(s24_locker)
{
    (void)arg;
    CHECK(plc_tag_lock(s24_id) == PLCTAG_STATUS_OK);
    atomic_i32_store(&s24_locked, 1);
    CHECK(plc_tag_unlock(s24_id) == PLCTAG_STATUS_OK);
    THREAD_RETURN;
}

/* the deprecated calls, the logger, module levels, bits and set_size on a CIP tag */
static void test_s24(void)
{
    int32_t id = create_sync("TestDINT");
    int32_t status = 0;
    int32_t n = 0;
    thread_t locker;

    CHECK(plc_tag_create_from_tag(id, "", NULL, NULL, 0) == PLCTAG_ERR_NOT_IMPLEMENTED);

    /* one callback per tag; after unregister it is never called again */
    CHECK(plc_tag_unregister_callback(id) == PLCTAG_ERR_NOT_FOUND);
    CHECK(plc_tag_register_callback(id, s24_callback) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_register_callback_ex(id, record, NULL) == PLCTAG_ERR_DUPLICATE);
    CHECK(plc_tag_read(id, TIMEOUT) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_unregister_callback(id) == PLCTAG_STATUS_OK);
    n = atomic_i32_load(&s24_events);
    CHECK(n <= 2);
    CHECK(plc_tag_read(id, TIMEOUT) == PLCTAG_STATUS_OK);
    sleep_ms(200);
    CHECK(atomic_i32_load(&s24_events) == n);
    CHECK(plc_tag_register_callback_ex(id, record, NULL) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_read(id, TIMEOUT) == PLCTAG_STATUS_OK);
    CHECK(rec_wait(id, PLCTAG_EVENT_READ_COMPLETED, TIMEOUT, &status) && status == PLCTAG_STATUS_OK);

    /* one logger; it gets the lines while registered, and none after */
    CHECK(plc_tag_unregister_logger() == PLCTAG_ERR_NOT_FOUND);
    CHECK(plc_tag_register_logger(s24_logger) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_register_logger(s24_logger) == PLCTAG_ERR_DUPLICATE);
    plc_tag_set_debug_level(4);
    CHECK(plc_tag_read(id, TIMEOUT) == PLCTAG_STATUS_OK);
    plc_tag_set_debug_level(0);
    CHECK(plc_tag_unregister_logger() == PLCTAG_STATUS_OK);
    n = atomic_i32_load(&s24_lines);
    CHECK(n > 0);
    plc_tag_set_debug_level(1);
    plc_tag_set_debug_level(9);
    plc_tag_set_debug_level(0);
    CHECK(atomic_i32_load(&s24_lines) == n);

    CHECK(plc_tag_set_debug_module_level(PLCTAG_MODULE_SYSTEM, 3) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_debug_module_level(PLCTAG_MODULE_SYSTEM) == 3);
    CHECK(plc_tag_set_debug_module_level(PLCTAG_MODULE_SYSTEM, 6) == PLCTAG_ERR_BAD_PARAM);
    CHECK(plc_tag_set_debug_module_level((plctag_debug_module_t)99, 1) == PLCTAG_ERR_BAD_PARAM);
    CHECK(plc_tag_get_debug_module_level((plctag_debug_module_t)-1) == PLCTAG_ERR_BAD_PARAM);

    /* the app lock excludes only other plc_tag_lock() callers */
    s24_id = id;
    CHECK(plc_tag_unlock(id) == PLCTAG_ERR_MUTEX_UNLOCK);
    CHECK(plc_tag_lock(id) == PLCTAG_STATUS_OK);
    CHECK(thread_start(&locker, s24_locker, NULL) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_read(id, TIMEOUT) == PLCTAG_STATUS_OK);
    sleep_ms(200);
    CHECK(atomic_i32_load(&s24_locked) == 0);
    CHECK(plc_tag_unlock(id) == PLCTAG_STATUS_OK);
    CHECK(thread_join(locker) == PLCTAG_STATUS_OK);
    CHECK(atomic_i32_load(&s24_locked) == 1);

    /* bits of the data as stored */
    CHECK(plc_tag_set_int32(id, 0, 0) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_set_bit(id, 9, 1) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_int32(id, 0) == 0x200);
    CHECK(plc_tag_get_bit(id, 9) == 1 && plc_tag_get_bit(id, 8) == 0);
    CHECK(plc_tag_set_bit(id, 9, 0) == PLCTAG_STATUS_OK && plc_tag_get_int32(id, 0) == 0);
    CHECK(plc_tag_get_bit(id, 32) == PLCTAG_ERR_OUT_OF_BOUNDS && plc_tag_get_bit(id, -1) == PLCTAG_ERR_OUT_OF_BOUNDS);
    CHECK(plc_tag_set_bit(id, 32, 1) == PLCTAG_ERR_OUT_OF_BOUNDS);

    /* set_size returns the previous size; the size attribute is the same */
    CHECK(plc_tag_set_size(id, 8) == 4 && plc_tag_get_size(id) == 8);
    CHECK(plc_tag_set_int_attribute(id, "size", 4) == PLCTAG_STATUS_OK && plc_tag_get_size(id) == 4);
    CHECK(plc_tag_set_size(id, -1) == PLCTAG_ERR_BAD_PARAM && plc_tag_get_size(id) == 4);

    CHECK(plc_tag_destroy(id) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_lock(id) == PLCTAG_ERR_NOT_FOUND);
}


/* the server starts 3 s after the create, refusing connections for its first second */
static void test_s25(void)
{
    int64_t start = time_ms();
    int32_t id = plc_tag_create_ex(attrs("TestDINT"), record, NULL, 0);
    int32_t status = PLCTAG_STATUS_PENDING;

    CHECK(id > 0);

    sleep_ms(3000);
    server_cmd("start", 0);

    CHECK(rec_wait(id, PLCTAG_EVENT_CREATED, start + 3000 + RETRY_MS + 2000 - time_ms(), &status));
    CHECK(status == PLCTAG_STATUS_OK);
}


/* the first connected request is the create's read, so the create is the one that loses its reply */
static void test_s26(void)
{
    int32_t id = plc_tag_create(attrs("TestDINT"), REQUEST_TIMEOUT_MS + RETRY_MS + 5000);

    CHECK(id > 0);
    CHECK(plc_tag_read(id, REQUEST_TIMEOUT_MS + 5000) == PLCTAG_STATUS_OK);
}


static void test_s27(void)
{
    int32_t id = create_sync("TestDINT");

    for(size_t i = 0; i < 50; i++) { CHECK(plc_tag_read(id, 15000) == PLCTAG_STATUS_OK); }
}


/* port: --link_offline=2; port2: --out_of_connections=2 */
static void test_s28(void)
{
    CHECK(plc_tag_create(attrs_on(port, "TestDINT"), 15000) > 0);
    CHECK(plc_tag_create(attrs_on(port2, "TestDINT"), 15000) > 0);
}


static void test_s29(void)
{
    int32_t ids[100];
    size_t done = 0;

    for(size_t i = 0; i < 100; i++) {
        ids[i] = plc_tag_create_ex(attrs("TestDINT"), record, NULL, CREATE_TIMEOUT);
        CHECK(ids[i] > 0);
    }

    for(size_t i = 0; i < 100; i++) { CHECK(plc_tag_read(ids[i], 0) == PLCTAG_STATUS_PENDING); }

    CHECK(rec_wait(ids[99], PLCTAG_EVENT_READ_COMPLETED, TIMEOUT, NULL));

    for(size_t i = 0; i < rec_count(); i++) {
        rec_t r = rec_get(i);

        if(r.event != PLCTAG_EVENT_READ_COMPLETED) { continue; }

        CHECK(done < 100 && r.id == ids[done] && r.status == PLCTAG_STATUS_OK);
        done++;
    }

    CHECK(done == 100);
}


static int32_t s30_id = 0;
static atomic_i32_t s30_stop;
static atomic_i32_t s30_reads;

THREAD_FUNC(s30_reader)
{
    (void)arg;

    while(!atomic_i32_load(&s30_stop)) {
        CHECK(plc_tag_read(s30_id, 10000) == PLCTAG_STATUS_OK);
        atomic_i32_add(&s30_reads, 1);
    }

    THREAD_RETURN;
}

/* reads go on while the server is killed and, 2 s later, restarted; every read must succeed */
static void test_s30(void)
{
    thread_t reader;
    int32_t after = 0;
    int64_t end = 0;

    s30_id = create_sync("TestDINT");
    CHECK(thread_start(&reader, s30_reader, NULL) == PLCTAG_STATUS_OK);

    sleep_ms(500);
    server_cmd("stop", 0);
    sleep_ms(2000);
    server_cmd("start", 0);

    after = atomic_i32_load(&s30_reads);
    end = time_ms() + 15000;
    while(atomic_i32_load(&s30_reads) < after + 10 && time_ms() < end) { sleep_ms(10); }

    atomic_i32_store(&s30_stop, true);
    CHECK(thread_join(reader) == PLCTAG_STATUS_OK);
    CHECK(atomic_i32_load(&s30_reads) >= after + 10);
}


/* a dead connection, still trying to reconnect, does not hold up the other */
static void test_s31(void)
{
    int32_t a = plc_tag_create(attrs_on(port, "TestDINT"), CREATE_TIMEOUT);
    int32_t b = plc_tag_create(attrs_on(port2, "TestDINT"), CREATE_TIMEOUT);

    CHECK(a > 0 && b > 0);

    server_cmd("stop", 1);
    CHECK(plc_tag_read(b, 0) == PLCTAG_STATUS_PENDING);

    for(size_t i = 0; i < 20; i++) { CHECK(plc_tag_read(a, 1000) == PLCTAG_STATUS_OK); }
}


/* bytes the library writes to stderr during a create, read and destroy at the given debug level */
static int64_t s32_stderr_bytes(int32_t level)
{
    FILE *f = tmpfile();
    int32_t saved = 0;
    int32_t id = 0;
    int64_t size = 0;

    CHECK(f);

    fflush(stderr);
    saved = (int32_t)dup(2);
    CHECK(saved >= 0 && dup2(fileno(f), 2) >= 0);

    plc_tag_set_debug_level(level);
    id = plc_tag_create(attrs("TestDINT"), CREATE_TIMEOUT);
    CHECK(id > 0);
    CHECK(plc_tag_read(id, TIMEOUT) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_destroy(id) == PLCTAG_STATUS_OK);
    plc_tag_set_debug_level(0);

    fflush(stderr);
    CHECK(dup2(saved, 2) >= 0);
    close(saved);

    CHECK(fseek(f, 0, SEEK_END) == 0);
    size = (int64_t)ftell(f);
    fclose(f);

    return size;
}

static void test_s32(void)
{
    CHECK(s32_stderr_bytes(0) == 0);
    CHECK(s32_stderr_bytes(4) > 0);
}


/* no server: the system tags */
static void test_s33(void)
{
    char buf[32];
    int32_t version = plc_tag_create("protocol=system&name=version", TIMEOUT);
    int32_t debug = plc_tag_create_ex("PROTOCOL=system&Name=Debug", record, NULL, 0);
    int32_t status = 0;

    CHECK(version > 0 && debug > 0);
    CHECK(rec_wait(debug, PLCTAG_EVENT_CREATED, TIMEOUT, &status) && status == PLCTAG_STATUS_OK);
    CHECK(plc_tag_status(debug) == PLCTAG_STATUS_OK);

    /* the version string, as a C string */
    CHECK(plc_tag_get_size(version) == (int32_t)sizeof(LIB_VER_STRING));
    CHECK(plc_tag_get_string(version, 0, buf, (int32_t)sizeof(buf)) == PLCTAG_STATUS_OK);
    CHECK(strcmp(buf, LIB_VER_STRING) == 0);
    CHECK(plc_tag_get_string_length(version, 0) == (int32_t)strlen(LIB_VER_STRING));
    CHECK(plc_tag_get_int_attribute(version, "str_is_zero_terminated", -1) == 1);
    CHECK(plc_tag_write(version, TIMEOUT) == PLCTAG_ERR_NOT_IMPLEMENTED);
    CHECK(plc_tag_set_size(version, 64) == PLCTAG_ERR_UNSUPPORTED);
    CHECK(plc_tag_get_size(version) == (int32_t)sizeof(LIB_VER_STRING));

    /* the debug level: a read gets it, a write sets it */
    plc_tag_set_debug_level(2);
    CHECK(plc_tag_read(debug, TIMEOUT) == PLCTAG_STATUS_OK && plc_tag_get_int32(debug, 0) == 2);
    CHECK(plc_tag_set_int32(debug, 0, 1) == PLCTAG_STATUS_OK && plc_tag_write(debug, TIMEOUT) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_debug_level() == 1);
    CHECK(plc_tag_set_int32(debug, 0, 9) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_write(debug, TIMEOUT) == PLCTAG_ERR_OUT_OF_BOUNDS && plc_tag_get_debug_level() == 1);
    CHECK(rec_wait(debug, PLCTAG_EVENT_WRITE_COMPLETED, TIMEOUT, &status));
    plc_tag_set_debug_level(0);

    CHECK(plc_tag_create("protocol=system&name=bogus", TIMEOUT) == PLCTAG_ERR_BAD_PARAM);
    CHECK(plc_tag_create("protocol=system", TIMEOUT) == PLCTAG_ERR_BAD_PARAM);

    CHECK(plc_tag_destroy(version) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_destroy(debug) == PLCTAG_STATUS_OK);
    CHECK(rec_last(debug).event == PLCTAG_EVENT_DESTROYED);
}


/* --tag=TestSTRING:STRING[2]: Logix strings, byte orders, the encoding checks and the old spellings */
static void test_s34(void)
{
    char buf[100];
    char long_str[84];
    uint8_t raw[4];
    int32_t str = create_sync("TestSTRING&elem_count=2");
    int32_t be = create_sync("TestDINT&int32_byte_order=3210");
    int32_t le = create_sync("TestDINT");
    int32_t old = 0;

    /* two 88-byte STRINGs */
    CHECK(plc_tag_get_size(str) == 176);
    CHECK(plc_tag_get_string_capacity(str, 0) == 82);
    CHECK(plc_tag_get_string_total_length(str, 0) == 88);
    CHECK(plc_tag_set_string(str, 0, "hello") == PLCTAG_STATUS_OK);
    CHECK(plc_tag_set_string(str, 88, "world!") == PLCTAG_STATUS_OK);
    CHECK(plc_tag_write(str, TIMEOUT) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_set_string(str, 0, "") == PLCTAG_STATUS_OK && plc_tag_get_string_length(str, 0) == 0);
    CHECK(plc_tag_read(str, TIMEOUT) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_string_length(str, 0) == 5);
    CHECK(plc_tag_get_string(str, 0, buf, (int32_t)sizeof(buf)) == PLCTAG_STATUS_OK && strcmp(buf, "hello") == 0);
    CHECK(plc_tag_get_string(str, 88, buf, 4) == PLCTAG_STATUS_OK && strcmp(buf, "wor") == 0);
    memset(long_str, 'x', sizeof(long_str) - 1);
    long_str[sizeof(long_str) - 1] = 0;
    CHECK(plc_tag_set_string(str, 0, long_str) == PLCTAG_ERR_TOO_LARGE);
    CHECK(plc_tag_get_string(str, 170, buf, (int32_t)sizeof(buf)) == PLCTAG_ERR_OUT_OF_BOUNDS);
    CHECK(plc_tag_get_string(str, 0, NULL, 4) == PLCTAG_ERR_NULL_PTR);

    /* a big-endian view of a DINT */
    CHECK(plc_tag_set_int32(be, 0, 0x01020304) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_raw_bytes(be, 0, raw, 4) == PLCTAG_STATUS_OK && raw[0] == 1 && raw[3] == 4);
    CHECK(plc_tag_get_int32(be, 0) == 0x01020304);
    CHECK(plc_tag_set_raw_bytes(le, 0, raw, 4) == PLCTAG_STATUS_OK && plc_tag_get_int32(le, 0) == 0x04030201);

    /* bad encoding attributes fail the create */
    CHECK(plc_tag_create(attrs("TestDINT&int32_byte_order=3211"), TIMEOUT) == PLCTAG_ERR_BAD_PARAM);
    CHECK(plc_tag_create(attrs("TestDINT&int16_byte_order=012"), TIMEOUT) == PLCTAG_ERR_BAD_PARAM);
    CHECK(plc_tag_create(attrs("TestDINT&write_pad_alignment_bytes=3"), TIMEOUT) == PLCTAG_ERR_BAD_PARAM);
    CHECK(plc_tag_create(attrs("TestDINT&str_count_word_bytes=0"), TIMEOUT) == PLCTAG_ERR_BAD_PARAM);

    /* the old spellings: cpu, elem_type, share_session */
    snprintf(attr_buf, sizeof(attr_buf),
             "protocol=ab_eip&cpu=lgx&gateway=127.0.0.1:%d&path=1,0&name=TestDINT&elem_type=DINT&share_session=0", (int)port);
    old = plc_tag_create(attr_buf, CREATE_TIMEOUT);
    CHECK(old > 0 && plc_tag_read(old, TIMEOUT) == PLCTAG_STATUS_OK);

    CHECK(plc_tag_destroy(old) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_destroy(str) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_destroy(be) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_destroy(le) == PLCTAG_STATUS_OK);
}
