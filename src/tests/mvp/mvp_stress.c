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
 * The MVP stress tests (docs/MVP_tests.md, X1 to X5), against ab_server, built from the library sources like
 * mvp_white.c so they can read the library's allocation count.  Run as "mvp_stress <test> <port> [<port>...]".
 * A watchdog thread aborts the run if the test has not finished in time: that is how a deadlock or livelock shows.
 * After each test the library is shut down and must hold no allocations.
 */

#include <inttypes.h>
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
#include <utils/native.h>

/* after the library sources, so winsock2.h comes before windows.h */
#ifdef _WIN32
#    include <psapi.h>
#else
#    include <sys/resource.h>
#endif


#define CHECK(cond)                                                                    \
    do {                                                                               \
        if(!(cond)) {                                                                  \
            fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
            exit(EXIT_FAILURE);                                                        \
        }                                                                              \
    } while(0)

/* A27: a second take of the library mutex on one thread; no public call may ever return it */
#define CHECK_RC(rc) CHECK((rc) != PLCTAG_ERR_MUTEX_LOCK)

#define STORM_THREADS (8)
#define STORM_MS (60000)
#define SLOTS (64)
#define X4_SERVERS (10)
#define X4_TAGS_PER_SERVER (100)
#define X4_MS (600000)
#define CREATE_TIMEOUT (15000)

typedef void (*test_fn_t)(void);

typedef enum { STORM_PLAIN, STORM_CALLBACKS, STORM_SHUTDOWNS } storm_kind_t;


static void test_x1(void);
static void test_x2(void);
static void test_x3(void);
static void test_x4(void);
static void test_x5(void);
static void make_attrs(char *buf, size_t size, int32_t p, const char *name);
static uint32_t next_rand(uint32_t *state);
static int32_t slot_get(uint32_t *rnd);
static void storm_call(uint32_t *rnd, bool callbacks);
static void storm_callback(int32_t id, int32_t event, int32_t status, void *userdata);
static void storm(storm_kind_t kind);
static void x4_callback(int32_t id, int32_t event, int32_t status, void *userdata);
static int64_t resident_peak(void);
static void x5_a_callback(int32_t id, int32_t event, int32_t status, void *userdata);
static void x5_c_callback(int32_t id, int32_t event, int32_t status, void *userdata);
static void x5_d_callback(int32_t id, int32_t event, int32_t status, void *userdata);


static const struct {
    const char *name;
    test_fn_t fn;
    int64_t watchdog_ms;
} tests[] = {
    {"X1", test_x1, 180000}, {"X2", test_x2, 180000}, {"X3", test_x3, 180000},
    {"X4", test_x4, X4_MS + 300000}, {"X5", test_x5, 60000},
};

static int32_t ports[X4_SERVERS];
static size_t port_count = 0;
static int64_t watchdog_ms = 0;

static atomic_i32_t slots[SLOTS];
static atomic_i32_t storm_stop;
static atomic_i32_t storm_threads_seed;


THREAD_FUNC(watchdog)
{
    (void)arg;

    sleep_ms(watchdog_ms);
    fprintf(stderr, "FAILED: the watchdog fired after %" PRId64 " ms.\n", watchdog_ms);
    abort();

    THREAD_RETURN;
}


extern int main(int argc, char **argv)
{
    thread_t dog;

    if(argc < 3) {
        fprintf(stderr, "Usage: %s <test> <port> [<port>...]\n", argv[0]);
        return EXIT_FAILURE;
    }

    for(int32_t i = 2; i < argc && port_count < X4_SERVERS; i++) { ports[port_count++] = (int32_t)atoi(argv[i]); }

    for(size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if(strcmp(tests[i].name, argv[1]) == 0) {
            watchdog_ms = tests[i].watchdog_ms;
            CHECK(thread_start(&dog, watchdog, NULL) == PLCTAG_STATUS_OK);

            tests[i].fn();

            CHECK(plc_tag_shutdown() == PLCTAG_STATUS_OK);
            CHECK(atomic_i32_load(&mem_live_count) == 0);
            printf("%s: passed.\n", argv[1]);
            return EXIT_SUCCESS;
        }
    }

    fprintf(stderr, "No test %s.\n", argv[1]);

    return EXIT_FAILURE;
}


static void make_attrs(char *buf, size_t size, int32_t p, const char *name)
{
    snprintf(buf, size, "protocol=ab_eip&plc=ControlLogix&gateway=127.0.0.1:%d&path=1,0&name=%s", (int)p, name);
}


/* xorshift32; each thread has its own state */
static uint32_t next_rand(uint32_t *state)
{
    uint32_t x = *state;

    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;

    return x;
}


/* an ID from the shared array: live, destroyed, or a random integer */
static int32_t slot_get(uint32_t *rnd)
{
    if(next_rand(rnd) % 16 == 0) { return (int32_t)next_rand(rnd); }

    return atomic_i32_load(&slots[next_rand(rnd) % SLOTS]);
}


/*
 * X1 and X2.
 */

static void storm_call(uint32_t *rnd, bool callbacks)
{
    static const char *names[] = {"TestDINT", "TestArr&elem_count=10", "NoSuchTag"};
    int32_t id = slot_get(rnd);
    int32_t timeout = (next_rand(rnd) % 2) ? 50 : 0;
    uint8_t buf[8];
    char attrs[256];
    size_t slot = 0;

    switch(next_rand(rnd) % 10) {
        case 0:
            slot = next_rand(rnd) % SLOTS;
            CHECK_RC(plc_tag_destroy(atomic_i32_load(&slots[slot])));
            make_attrs(attrs, sizeof(attrs), ports[0], names[next_rand(rnd) % 3]);
            id = callbacks ? plc_tag_create_ex(attrs, storm_callback, NULL, 0) : plc_tag_create(attrs, 0);
            CHECK_RC(id);
            atomic_i32_store(&slots[slot], id);
            break;
        case 1: CHECK_RC(plc_tag_read(id, timeout)); break;
        case 2: CHECK_RC(plc_tag_write(id, timeout)); break;
        case 3:
            (void)plc_tag_get_int32(id, 0);
            (void)plc_tag_get_float32(id, 4);
            CHECK_RC(plc_tag_get_raw_bytes(id, 0, buf, (int)sizeof(buf)));
            CHECK_RC(plc_tag_get_size(id));
            CHECK_RC(plc_tag_get_int_attribute(id, "elem_count", -1));
            break;
        case 4:
            CHECK_RC(plc_tag_set_int32(id, 0, (int32_t)next_rand(rnd)));
            CHECK_RC(plc_tag_set_float32(id, 4, 1.5f));
            CHECK_RC(plc_tag_set_int_attribute(id, "elem_count", 3));
            break;
        case 5: CHECK_RC(plc_tag_abort(id)); break;
        case 6:
        case 7: CHECK_RC(plc_tag_status(id)); break;
        default: CHECK_RC(plc_tag_destroy(id)); break;
    }
}


/* X2: on the callback thread, the calls a callback may make, on its own tag */
static void storm_callback(int32_t id, int32_t event, int32_t status, void *userdata)
{
    uint32_t rnd = (uint32_t)id * 2654435761u + (uint32_t)event + 1u;

    (void)status;
    (void)userdata;

    switch(next_rand(&rnd) % 6) {
        case 0: CHECK_RC(plc_tag_status(id)); break;
        case 1: (void)plc_tag_get_int32(id, 0); break;
        case 2: CHECK_RC(plc_tag_read(id, 0)); break;
        case 3: CHECK_RC(plc_tag_abort(id)); break;
        case 4: CHECK_RC(plc_tag_destroy(id)); break;
        default: CHECK(plc_tag_read(id, 50) == PLCTAG_ERR_NOT_ALLOWED || plc_tag_status(id) == PLCTAG_ERR_NOT_FOUND); break;
    }
}


THREAD_FUNC(storm_thread)
{
    bool callbacks = (arg != NULL);
    uint32_t rnd = (uint32_t)time_ms() * 2654435761u + (uint32_t)atomic_i32_load(&storm_threads_seed) * 40503u + 1u;

    atomic_i32_add(&storm_threads_seed, 1);

    while(!atomic_i32_load(&storm_stop)) { storm_call(&rnd, callbacks); }

    THREAD_RETURN;
}


/* X3: a shutdown every 2 s while the storm goes on */
THREAD_FUNC(shutdown_thread)
{
    (void)arg;

    while(!atomic_i32_load(&storm_stop)) {
        int32_t rc = 0;

        sleep_ms(2000);
        rc = plc_tag_shutdown();
        CHECK(rc == PLCTAG_STATUS_OK || rc == PLCTAG_ERR_BUSY);
    }

    THREAD_RETURN;
}


static void storm(storm_kind_t kind)
{
    thread_t threads[STORM_THREADS];
    thread_t stopper;
    void *arg = (kind == STORM_CALLBACKS) ? (void *)&storm_stop : NULL;

    for(size_t i = 0; i < SLOTS; i++) { atomic_i32_store(&slots[i], (int32_t)(i * 7919)); }

    for(size_t i = 0; i < STORM_THREADS; i++) { CHECK(thread_start(&threads[i], storm_thread, arg) == PLCTAG_STATUS_OK); }
    if(kind == STORM_SHUTDOWNS) { CHECK(thread_start(&stopper, shutdown_thread, NULL) == PLCTAG_STATUS_OK); }

    sleep_ms(STORM_MS);
    atomic_i32_store(&storm_stop, 1);

    for(size_t i = 0; i < STORM_THREADS; i++) { CHECK(thread_join(threads[i]) == PLCTAG_STATUS_OK); }
    if(kind == STORM_SHUTDOWNS) { CHECK(thread_join(stopper) == PLCTAG_STATUS_OK); }
}


static void test_x1(void) { storm(STORM_PLAIN); }


static void test_x2(void) { storm(STORM_CALLBACKS); }


static atomic_i32_t x3_rc[2];

THREAD_FUNC(x3_shutdown)
{
    atomic_i32_store((atomic_i32_t *)arg, plc_tag_shutdown());

    THREAD_RETURN;
}

/* then two shutdowns together: with each join held 200 ms, the second must find the first under way */
static void test_x3(void)
{
    thread_t a;
    thread_t b;
    char attrs[256];
    int32_t ok = 0;
    int32_t busy = 0;

    storm(STORM_SHUTDOWNS);

    make_attrs(attrs, sizeof(attrs), ports[0], "TestDINT");
    CHECK(plc_tag_create(attrs, CREATE_TIMEOUT) > 0);

    atomic_i32_store(&thread_join_delay_ms, 200);
    CHECK(thread_start(&a, x3_shutdown, (void *)&x3_rc[0]) == PLCTAG_STATUS_OK);
    CHECK(thread_start(&b, x3_shutdown, (void *)&x3_rc[1]) == PLCTAG_STATUS_OK);
    CHECK(thread_join(a) == PLCTAG_STATUS_OK);
    CHECK(thread_join(b) == PLCTAG_STATUS_OK);
    atomic_i32_store(&thread_join_delay_ms, 0);

    for(size_t i = 0; i < 2; i++) {
        int32_t rc = atomic_i32_load(&x3_rc[i]);

        ok += (rc == PLCTAG_STATUS_OK);
        busy += (rc == PLCTAG_ERR_BUSY);
    }

    CHECK(ok == 1 && busy == 1);
}


/*
 * X4.
 */

static atomic_i32_t x4_errors;
static atomic_i32_t x4_reads;

/* each tag reads again as soon as its read completes, until storm_stop */
static void x4_callback(int32_t id, int32_t event, int32_t status, void *userdata)
{
    (void)userdata;

    if(event != PLCTAG_EVENT_READ_COMPLETED) { return; }

    if(status != PLCTAG_STATUS_OK) {
        atomic_i32_add(&x4_errors, 1);
        fprintf(stderr, "Tag %d read failed: %s.\n", (int)id, plc_tag_decode_error(status));
    }

    atomic_i32_add(&x4_reads, 1);

    if(!atomic_i32_load(&storm_stop)) { CHECK(plc_tag_read(id, 0) == PLCTAG_STATUS_PENDING); }
}


/* peak resident memory: growth shows as a higher peak; the units differ by platform, but only a ratio is used */
static int64_t resident_peak(void)
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc;

    CHECK(GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)));

    return (int64_t)pmc.PeakWorkingSetSize;
#else
    struct rusage ru;

    CHECK(getrusage(RUSAGE_SELF, &ru) == 0);

    return (int64_t)ru.ru_maxrss;
#endif
}


/* 10 servers, 100 tags each, every tag in a read loop for 10 minutes; memory must not grow after the first minute */
static void test_x4(void)
{
    char attrs[256];
    int64_t at_1_min = 0;
    int64_t at_end = 0;
    int32_t ids[X4_SERVERS * X4_TAGS_PER_SERVER];
    size_t n = 0;

    CHECK(port_count == X4_SERVERS);

    for(size_t s = 0; s < X4_SERVERS; s++) {
        make_attrs(attrs, sizeof(attrs), ports[s], "TestDINT");
        for(size_t t = 0; t < X4_TAGS_PER_SERVER; t++) {
            ids[n] = plc_tag_create_ex(attrs, x4_callback, NULL, CREATE_TIMEOUT);
            CHECK(ids[n] > 0);
            n++;
        }
    }

    for(size_t i = 0; i < n; i++) { CHECK(plc_tag_read(ids[i], 0) == PLCTAG_STATUS_PENDING); }

    sleep_ms(60000);
    at_1_min = resident_peak();
    sleep_ms(X4_MS - 60000);
    at_end = resident_peak();

    atomic_i32_store(&storm_stop, 1);

    printf("X4: %d reads, %d errors; peak resident %" PRId64 " at 1 minute, %" PRId64 " at the end.\n",
           (int)atomic_i32_load(&x4_reads), (int)atomic_i32_load(&x4_errors), at_1_min, at_end);

    CHECK(atomic_i32_load(&x4_errors) == 0);
    CHECK(at_end * 100 <= at_1_min * 105);
}


/*
 * X5.
 */

static atomic_i32_t x5_a_in_callback;
static atomic_i32_t x5_a_returned;
static atomic_i32_t x5_d_freed;
static int32_t x5_a = 0;
static int32_t x5_d = 0;

/* reads its userdata for 500 ms, once */
static void x5_a_callback(int32_t id, int32_t event, int32_t status, void *userdata)
{
    volatile int32_t *data = (volatile int32_t *)userdata;
    int64_t end = time_ms() + 500;
    int32_t sum = 0;

    (void)id;
    (void)status;

    if(event != PLCTAG_EVENT_READ_COMPLETED || atomic_i32_load(&x5_a_in_callback)) { return; }

    atomic_i32_store(&x5_a_in_callback, 1);
    while(time_ms() < end) { sum += data[0] + data[63]; }
    CHECK(sum == 0);
    atomic_i32_store(&x5_a_returned, 1);
}


THREAD_FUNC(x5_thread_b)
{
    int64_t start = 0;
    int64_t took = 0;

    while(!atomic_i32_load(&x5_a_in_callback)) { sleep_ms(1); }

    sleep_ms(100);
    start = time_ms();
    CHECK(plc_tag_destroy(x5_a) == PLCTAG_STATUS_OK);
    took = time_ms() - start;
    CHECK(atomic_i32_load(&x5_a_returned));
    CHECK(took > 350); /* about 400: the callback had 400 ms left; x5_a_returned is the real check */
    free(arg);

    THREAD_RETURN;
}


static void x5_c_callback(int32_t id, int32_t event, int32_t status, void *userdata)
{
    (void)id;
    (void)status;
    (void)userdata;

    if(event == PLCTAG_EVENT_READ_COMPLETED) { CHECK(plc_tag_destroy(x5_d) == PLCTAG_STATUS_OK); }
}


/* touches its userdata on every event; frees it on DESTROYED, so a later event would be a use after free */
static void x5_d_callback(int32_t id, int32_t event, int32_t status, void *userdata)
{
    int32_t *data = (int32_t *)userdata;

    (void)id;
    (void)status;

    data[0]++;

    if(event == PLCTAG_EVENT_DESTROYED) {
        free(data);
        atomic_i32_store(&x5_d_freed, 1);
    }
}


static void test_x5(void)
{
    char attrs[256];
    int32_t *a_data = calloc(64, sizeof(int32_t));
    int32_t *d_data = calloc(1, sizeof(int32_t));
    int32_t c = 0;
    thread_t b;

    CHECK(a_data && d_data);

    make_attrs(attrs, sizeof(attrs), ports[0], "TestDINT");
    x5_a = plc_tag_create_ex(attrs, x5_a_callback, a_data, CREATE_TIMEOUT);
    c = plc_tag_create_ex(attrs, x5_c_callback, NULL, CREATE_TIMEOUT);
    x5_d = plc_tag_create_ex(attrs, x5_d_callback, d_data, CREATE_TIMEOUT);
    CHECK(x5_a > 0 && c > 0 && x5_d > 0);

    CHECK(thread_start(&b, x5_thread_b, a_data) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_read(x5_a, 0) == PLCTAG_STATUS_PENDING);
    CHECK(thread_join(b) == PLCTAG_STATUS_OK);

    CHECK(plc_tag_read(c, 0) == PLCTAG_STATUS_PENDING);
    for(int32_t i = 0; i < 500 && !atomic_i32_load(&x5_d_freed); i++) { sleep_ms(10); }
    CHECK(atomic_i32_load(&x5_d_freed));
    CHECK(plc_tag_status(x5_d) == PLCTAG_ERR_NOT_FOUND);
}
