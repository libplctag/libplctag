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
 * MVP unit tests (docs/MVP_tests.md, U tests).  This file #includes the library sources under test so
 * it can call their static functions.  Each phase of docs/MVP_plan.md adds its tests here.  The first
 * failed check prints its file and line and exits non-zero.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* the sources under test */
#include <utils/native.c>
#include <utils/debug.c>
#include <libplctag/lib/attr.c>
#include <libplctag/protocols/cip/cip.c>

#include <utils/bytes.h>
#include <utils/debug.h>
#include <libplctag/lib/libplctag.h>
#include <libplctag/lib/mvp_limits.h>
#include <libplctag/lib/attr.h>
#include <libplctag/protocols/cip/cip.h>
#include <libplctag/protocols/cip/cip_limits.h>
#include <libplctag/protocols/cip/frame.h>
#include <utils/native.h>


#define CHECK(cond)                                                                    \
    do {                                                                               \
        if(!(cond)) {                                                                  \
            fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
            exit(EXIT_FAILURE);                                                        \
        }                                                                              \
    } while(0)

/* longest line read back from the log capture file */
#define TEST_LINE_MAX (4096)


static void test_u9_attr_check(void);
static void test_u11_name_encoding(void);
static void test_u12_frames(void);
static void test_u22_encoding(void);
static void test_u23_malformed(void);
static void test_u22_attr_get(void);
static void test_u24_bytes(void);
static void test_u25_attr_table(void);
static void test_u26_logging(void);
static void test_u27_critical_block(void);
static void test_u29_frame(void);

static plctag_error_code_t u9_check(const char *attrs);
static uint32_t u25_rand(void);
static size_t u25_spell(char *out, size_t out_size, attr_id_t id, uint32_t form);
static size_t golden_load(const char *name, uint8_t *buf, size_t max);
static bool same_bytes(byte_slice_t used, const uint8_t *expected, size_t n);
static plctag_error_code_t u23_parse(size_t i, uint8_t *data, size_t len);
static FILE *log_capture_start(void);
static size_t log_capture_lines(FILE *f, char lines[][TEST_LINE_MAX], size_t max_lines);
THREAD_FUNC(log_from_io_thread);
THREAD_FUNC(take_lock_and_signal);


extern int main(void)
{
    test_u9_attr_check();
    test_u11_name_encoding();
    test_u12_frames();
    test_u22_attr_get();
    test_u22_encoding();
    test_u23_malformed();
    test_u24_bytes();
    test_u25_attr_table();
    test_u26_logging();
    test_u27_critical_block();
    test_u29_frame();

    printf("mvp_unit: all tests passed.\n");

    return EXIT_SUCCESS;
}


/* U24: bytes_t */
static void test_u24_bytes(void)
{
    int32_t live_at_start = atomic_i32_load(&mem_live_count);
    bytes_t *b = NULL;

    b = bytes_alloc(0);
    CHECK(b && b->len == 0 && b->data[0] == 0);
    bytes_free(b);

    b = bytes_alloc(1);
    CHECK(b && b->len == 1 && b->data[0] == 0 && b->data[1] == 0);
    bytes_free(b);

    /* no size limit of its own: 1 MiB is allocated as asked */
    b = bytes_alloc(1024 * 1024);
    CHECK(b && b->len == 1024 * 1024 && b->data[1024 * 1024] == 0);
    bytes_free(b);

    /* only a length a byte_slice_t cannot view is refused */
    CHECK(bytes_alloc((size_t)INT32_MAX + 1) == NULL);
    CHECK(bytes_alloc(SIZE_MAX) == NULL);

    b = bytes_from_str("abc");
    CHECK(b && b->len == 3 && memcmp(b->data, "abc", 4) == 0);
    bytes_free(b);
    CHECK(bytes_from_str(NULL) == NULL);

    b = bytes_alloc(16);
    CHECK(b);
    CHECK(!bytes_check(b, -1, 1));
    CHECK(!bytes_check(b, 0, -1));
    CHECK(bytes_check(b, 16, 0));
    CHECK(bytes_check(b, 0, 16));
    CHECK(bytes_check(b, 12, 4));
    CHECK(!bytes_check(b, 0, 17));
    CHECK(!bytes_check(b, 13, 4));
    CHECK(!bytes_check(b, INT32_MAX, INT32_MAX));
    CHECK(!bytes_check(b, INT64_MAX / 2, INT64_MAX / 2));
    CHECK(!bytes_check(NULL, 0, 0));
    bytes_free(b);

    CHECK(atomic_i32_load(&mem_live_count) == live_at_start);
}


/* U29: frame_t */
static void test_u29_frame(void)
{
    static frame_t f;
    byte_slice_t space;

    frame_clear(&f);
    CHECK(frame_add(&f, 0) == PLCTAG_STATUS_OK && f.len == 0);

    /* fill the whole frame through frame_space() */
    space = frame_space(&f);
    CHECK(byte_slice_len(space) == MVP_FRAME_MAX);
    memset(byte_slice_get_data(space), 0xAB, MVP_FRAME_MAX);
    CHECK(frame_add(&f, MVP_FRAME_MAX) == PLCTAG_STATUS_OK && f.len == MVP_FRAME_MAX);
    CHECK(byte_slice_len(frame_space(&f)) == 0);

    /* one past the free space fails and changes nothing */
    CHECK(frame_add(&f, 1) == PLCTAG_ERR_TOO_LARGE && f.len == MVP_FRAME_MAX);

    /* consume 0, part, too much, all */
    CHECK(frame_consume(&f, 0) == PLCTAG_STATUS_OK && f.len == MVP_FRAME_MAX);
    f.data[2] = 0x11;
    CHECK(frame_consume(&f, 2) == PLCTAG_STATUS_OK && f.len == MVP_FRAME_MAX - 2);
    CHECK(f.data[0] == 0x11 && f.data[MVP_FRAME_MAX - 3] == 0xAB);
    CHECK(f.data[MVP_FRAME_MAX - 2] == 0 && f.data[MVP_FRAME_MAX - 1] == 0);
    CHECK(frame_consume(&f, f.len + 1) == PLCTAG_ERR_OUT_OF_BOUNDS && f.len == MVP_FRAME_MAX - 2);
    CHECK(frame_consume(&f, f.len) == PLCTAG_STATUS_OK && f.len == 0 && f.data[0] == 0);

    /* a frame and a half: consuming the first frame leaves the half intact at the front */
    space = frame_space(&f);
    for(uint8_t i = 0; i < 15; i++) { byte_slice_get_data(space)[i] = i; }
    CHECK(frame_add(&f, 15) == PLCTAG_STATUS_OK);
    CHECK(frame_consume(&f, 10) == PLCTAG_STATUS_OK && f.len == 5);
    for(uint8_t i = 0; i < 5; i++) { CHECK(f.data[i] == (uint8_t)(10 + i)); }
    CHECK(frame_slice(&f).len == 5);

    frame_clear(&f);
    CHECK(f.len == 0);
    for(size_t i = 0; i < MVP_FRAME_MAX; i++) { CHECK(f.data[i] == 0); }
}


/* U26: logging */
static void test_u26_logging(void)
{
    static char lines[64][TEST_LINE_MAX];
    char long_msg[10001];
    uint8_t dump[20];
    FILE *f = NULL;
    size_t count = 0;
    thread_t io_thread;

    /* only levels at or below the setting print */
    for(int32_t setting = DEBUG_NONE; setting <= DEBUG_SPEW; setting++) {
        f = log_capture_start();
        CHECK(debug_set_level(setting) == PLCTAG_STATUS_OK);
        pdebug(DEBUG_ERROR, 0, "level %d", 1);
        pdebug(DEBUG_WARN, 0, "level %d", 2);
        pdebug(DEBUG_INFO, 0, "level %d", 3);
        pdebug(DEBUG_DETAIL, 0, "level %d", 4);
        pdebug(DEBUG_SPEW, 0, "level %d", 5);
        count = log_capture_lines(f, lines, 64);
        /* levels above PLCTAG_COMPILE_DEBUG_LEVEL are compiled out */
        CHECK(count == (size_t)(setting < PLCTAG_COMPILE_DEBUG_LEVEL ? setting : PLCTAG_COMPILE_DEBUG_LEVEL));
        fclose(f);
    }

    /* every field of a line, from this thread and from a thread named "io" */
    f = log_capture_start();
    debug_set_thread_name("test");
    pdebug(DEBUG_DETAIL, 42, "hello %s", "world");
    CHECK(thread_start(&io_thread, log_from_io_thread, NULL) == PLCTAG_STATUS_OK);
    CHECK(thread_join(io_thread) == PLCTAG_STATUS_OK);
    count = log_capture_lines(f, lines, 64);
    fclose(f);
    CHECK(count == 2);
    CHECK(strlen(lines[0]) > 27 && lines[0][4] == '-' && lines[0][10] == ' ' && lines[0][19] == '.');
    CHECK(strstr(lines[0], " test tag(42) DETAIL mvp_unit.c:test_u26_logging:") != NULL);
    CHECK(strstr(lines[0], " hello world\n") != NULL);
    CHECK(strstr(lines[1], " io tag(7) INFO mvp_unit.c:log_from_io_thread:") != NULL);
    debug_set_thread_name(NULL);

    /* a message longer than a line is cut and ends with "..." */
    memset(long_msg, 'x', sizeof(long_msg) - 1);
    long_msg[sizeof(long_msg) - 1] = 0;
    f = log_capture_start();
    pdebug(DEBUG_ERROR, 0, "%s", long_msg);
    count = log_capture_lines(f, lines, 64);
    fclose(f);
    CHECK(count == 1);
    CHECK(strlen(lines[0]) == DEBUG_LINE_MAX - 1);
    CHECK(strcmp(lines[0] + DEBUG_LINE_MAX - 5, "...\n") == 0);

    /* text passed as an argument is never a format string */
    f = log_capture_start();
    pdebug(DEBUG_ERROR, 0, "%s", "%s%n");
    count = log_capture_lines(f, lines, 64);
    fclose(f);
    CHECK(count == 1 && strstr(lines[0], " %s%n\n") != NULL);

    /* hex dump: 16 bytes to a line, each line prefixed with its offset */
    for(uint8_t i = 0; i < 20; i++) { dump[i] = i; }
    f = log_capture_start();
    pdebug_dump_bytes(DEBUG_ERROR, 0, byte_slice_make(dump, 20));
    count = log_capture_lines(f, lines, 64);
    fclose(f);
    CHECK(count == 2);
    CHECK(strstr(lines[0], " 00000 00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f\n") != NULL);
    CHECK(strstr(lines[1], " 00016 10 11 12 13\n") != NULL);

    /* bad levels are refused and leave the level unchanged */
    CHECK(debug_set_level(DEBUG_INFO) == PLCTAG_STATUS_OK);
    CHECK(debug_set_level(6) == PLCTAG_ERR_OUT_OF_BOUNDS);
    CHECK(debug_set_level(-1) == PLCTAG_ERR_OUT_OF_BOUNDS);
    CHECK(debug_get_level() == DEBUG_INFO);

    CHECK(debug_set_level(DEBUG_NONE) == PLCTAG_STATUS_OK);
    debug_out = NULL;
}


/* U27: critical_block() and the lock */
static mutex_t test_mu = MUTEX_INIT;
static cond_t test_cv;
static bool test_signalled = false;

static void test_u27_critical_block(void)
{
    bool inner_ran = false;
    bool else_ran = false;
    bool held_after_nested = false;
    bool outer_else_ran = false;
    bool not_taken = false;
    int32_t iterations = 0;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;
    int64_t start = 0;
    thread_t helper;

    CHECK(cond_init(&test_cv) == PLCTAG_STATUS_OK);

    /* break leaves the block and unlocks */
    critical_block(&test_mu) {
        CHECK(lib_lock_held);
        break;
    }
    CHECK(!lib_lock_held);

    /* continue also leaves only the block, and the surrounding loop keeps going */
    for(int32_t i = 0; i < 3; i++) {
        critical_block(&test_mu) {
            iterations++;
            continue;
        }
        CHECK(!lib_lock_held);
    }
    CHECK(iterations == 3 && !lib_lock_held);

    /* a second take on the same thread fails, runs the else, and leaves the outer lock held */
    critical_block(&test_mu) {
        critical_block(&test_mu) {
            inner_ran = true;
        } else {
            else_ran = true;
        }
        held_after_nested = lib_lock_held;
    } else {
        not_taken = true;
    }
    CHECK(!inner_ran && else_ran && held_after_nested && !not_taken && !lib_lock_held);

    /* braced inside an if, an else binds to the outer if */
    if(not_taken) {
        critical_block(&test_mu) {
            inner_ran = true;
        }
    } else {
        outer_else_ran = true;
    }
    CHECK(outer_else_ran && !inner_ran);

    /* a timed wait releases the lock and holds it again on return */
    critical_block(&test_mu) {
        start = time_ms();
        rc = cond_wait_ms(&test_cv, &test_mu, 20);
        CHECK(lib_lock_held);
    }
    CHECK(rc == PLCTAG_ERR_TIMEOUT && time_ms() - start >= 15);

    /* while one thread waits, another can take the lock and wake it */
    critical_block(&test_mu) {
        CHECK(thread_start(&helper, take_lock_and_signal, NULL) == PLCTAG_STATUS_OK);
        start = time_ms();
        while(!test_signalled && time_ms() - start < 2000) { (void)cond_wait_ms(&test_cv, &test_mu, 2000); }
    }
    CHECK(test_signalled);
    CHECK(thread_join(helper) == PLCTAG_STATUS_OK);
}


#define U9_BASE "protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=controllogix&name=MyTag"

typedef struct {
    const char *attrs;
    plctag_error_code_t rc;
} u9_case_t;

static const u9_case_t u9_cases[] = {
    {U9_BASE, PLCTAG_STATUS_OK},
    /* M1 */
    {"protocol=ab-eip&gateway=10.0.0.1&path=1,0&plc=CompactLogix&name=MyTag", PLCTAG_STATUS_OK},
    {"protocol=AB_EIP&gateway=10.0.0.1&path=1,0&plc=lgx&name=MyTag", PLCTAG_STATUS_OK},
    {"protocol=ab_eip&gateway=10.0.0.1&path=1,0&name=MyTag", PLCTAG_ERR_BAD_PARAM},
    {"gateway=10.0.0.1&path=1,0&plc=controllogix&name=MyTag", PLCTAG_ERR_BAD_PARAM},
    {"protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=plc5&name=MyTag", PLCTAG_ERR_UNSUPPORTED},
    {"protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=micrologix&name=MyTag", PLCTAG_ERR_UNSUPPORTED},
    {"protocol=modbus_tcp&gateway=10.0.0.1&path=1,0&plc=controllogix&name=MyTag", PLCTAG_ERR_UNSUPPORTED},
    /* M2 */
    {"protocol=ab_eip&gateway=10.0.0.1:44818&path=1,0&plc=controllogix&name=MyTag", PLCTAG_STATUS_OK},
    {"protocol=ab_eip&gateway=plc.local&path=1,0&plc=controllogix&name=MyTag", PLCTAG_ERR_BAD_GATEWAY},
    {"protocol=ab_eip&gateway=10.0.0&path=1,0&plc=controllogix&name=MyTag", PLCTAG_ERR_BAD_GATEWAY},
    {"protocol=ab_eip&gateway=10.0.0.256&path=1,0&plc=controllogix&name=MyTag", PLCTAG_ERR_BAD_GATEWAY},
    {"protocol=ab_eip&gateway=10.0.0.1.5&path=1,0&plc=controllogix&name=MyTag", PLCTAG_ERR_BAD_GATEWAY},
    {"protocol=ab_eip&gateway=10.0.0.1:&path=1,0&plc=controllogix&name=MyTag", PLCTAG_ERR_BAD_GATEWAY},
    {"protocol=ab_eip&gateway=10.0.0.1:0&path=1,0&plc=controllogix&name=MyTag", PLCTAG_ERR_BAD_GATEWAY},
    {"protocol=ab_eip&gateway=10.0.0.1:65536&path=1,0&plc=controllogix&name=MyTag", PLCTAG_ERR_BAD_GATEWAY},
    {"protocol=ab_eip&gateway=10.0.0.1:abc&path=1,0&plc=controllogix&name=MyTag", PLCTAG_ERR_BAD_GATEWAY},
    {"protocol=ab_eip&gateway=a&path=1,0&plc=controllogix&name=MyTag", PLCTAG_ERR_BAD_GATEWAY},
    {"protocol=ab_eip&path=1,0&plc=controllogix&name=MyTag", PLCTAG_ERR_BAD_PARAM},
    /* M3 */
    {"protocol=ab_eip&gateway=10.0.0.1&plc=controllogix&name=MyTag", PLCTAG_ERR_BAD_PARAM},
    {"protocol=ab_eip&gateway=10.0.0.1&path=1,256&plc=controllogix&name=MyTag", PLCTAG_ERR_BAD_PARAM},
    {"protocol=ab_eip&gateway=10.0.0.1&path=1,&plc=controllogix&name=MyTag", PLCTAG_ERR_BAD_PARAM},
    {"protocol=ab_eip&gateway=10.0.0.1&path=,1&plc=controllogix&name=MyTag", PLCTAG_ERR_BAD_PARAM},
    {"protocol=ab_eip&gateway=10.0.0.1&path=1.0&plc=controllogix&name=MyTag", PLCTAG_ERR_BAD_PARAM},
    /* M7 */
    {U9_BASE "&use_connected_msg=0", PLCTAG_ERR_UNSUPPORTED},
    {U9_BASE "&use_connected_msg=1", PLCTAG_ERR_UNSUPPORTED},
    {U9_BASE "&allow_packing=1", PLCTAG_ERR_UNSUPPORTED},
    {U9_BASE "&size=4", PLCTAG_ERR_UNSUPPORTED},
    {U9_BASE "&version_major=2", PLCTAG_ERR_UNSUPPORTED},
    {U9_BASE "&elem_size=4", PLCTAG_STATUS_OK},
    {U9_BASE "&elem_size=abc", PLCTAG_STATUS_OK},
    /* names: any case, any '_', last duplicate wins */
    {U9_BASE "&Elem_Count=5", PLCTAG_STATUS_OK},
    {U9_BASE "&ELEMCOUNT=5", PLCTAG_STATUS_OK},
    {U9_BASE "&name=Other", PLCTAG_STATUS_OK},
    /* M10 */
    {U9_BASE "&elem_count=abc", PLCTAG_ERR_BAD_PARAM},
    {U9_BASE "&elem_count=0", PLCTAG_ERR_BAD_PARAM},
    {U9_BASE "&elem_count=-1", PLCTAG_ERR_BAD_PARAM},
    {U9_BASE "&elem_count=65536", PLCTAG_ERR_BAD_PARAM},
    {U9_BASE "&elem_count=99999999999", PLCTAG_ERR_BAD_PARAM},
    {U9_BASE "&elem_count=99999999999999999999999", PLCTAG_ERR_BAD_PARAM},
    {U9_BASE "&elem_count=+5", PLCTAG_ERR_BAD_PARAM},
    {U9_BASE "&elem_count=-", PLCTAG_ERR_BAD_PARAM},
    {U9_BASE "&elem_count=", PLCTAG_ERR_BAD_PARAM},
    {U9_BASE "&elem_count", PLCTAG_ERR_BAD_PARAM},
    {U9_BASE "&=5", PLCTAG_ERR_BAD_PARAM},
    {U9_BASE "&&elem_count=5", PLCTAG_ERR_BAD_PARAM},
    {U9_BASE "&", PLCTAG_ERR_BAD_PARAM},
    {"&" U9_BASE, PLCTAG_ERR_BAD_PARAM},
    {"", PLCTAG_ERR_BAD_PARAM},
    {U9_BASE "&debug=5", PLCTAG_STATUS_OK},
    {U9_BASE "&debug=6", PLCTAG_ERR_BAD_PARAM},
    {U9_BASE "&elem_count=1&elem_count=x", PLCTAG_ERR_BAD_PARAM},
    /* tag names */
    {"protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=controllogix&name=Program:Main.arr[1,2,3].b", PLCTAG_STATUS_OK},
    {"protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=controllogix&name=Local:1:I.Data[0]", PLCTAG_STATUS_OK},
    {"protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=controllogix&name=_a1[4294967295]", PLCTAG_STATUS_OK},
    {"protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=controllogix&name=a[4294967296]", PLCTAG_ERR_BAD_PARAM},
    {"protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=controllogix&name=a[1,2,3,4]", PLCTAG_ERR_BAD_PARAM},
    {"protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=controllogix&name=a.5", PLCTAG_ERR_BAD_PARAM},
    {"protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=controllogix&name=1abc", PLCTAG_ERR_BAD_PARAM},
    {"protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=controllogix&name=a[", PLCTAG_ERR_BAD_PARAM},
    {"protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=controllogix&name=a[]", PLCTAG_ERR_BAD_PARAM},
    {"protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=controllogix&name=a[1", PLCTAG_ERR_BAD_PARAM},
    {"protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=controllogix&name=a..b", PLCTAG_ERR_BAD_PARAM},
    {"protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=controllogix&name=a.", PLCTAG_ERR_BAD_PARAM},
    {"protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=controllogix&name=a b", PLCTAG_ERR_BAD_PARAM},
};

/* attr_check(), then the CIP values, as create runs them */
static plctag_error_code_t u9_check(const char *attrs)
{
    plctag_error_code_t rc = attr_check(attrs);

    if(rc != PLCTAG_STATUS_OK) { return rc; }

    return cip_attr_check(attrs);
}


/* U9: attribute parse */
static void test_u9_attr_check(void)
{
    static char buf[ATTR_STRING_MAX + 2];
    static char lines[16][TEST_LINE_MAX];
    FILE *f = NULL;
    size_t len = 0;

    for(size_t i = 0; i < sizeof(u9_cases) / sizeof(u9_cases[0]); i++) {
        if(u9_check(u9_cases[i].attrs) != u9_cases[i].rc) {
            fprintf(stderr, "U9 case %zu \"%s\": got %d, expected %d\n", i, u9_cases[i].attrs,
                    (int)u9_check(u9_cases[i].attrs), (int)u9_cases[i].rc);
            CHECK(false);
        }
    }

    CHECK(attr_check(NULL) == PLCTAG_ERR_BAD_PARAM);

    /* an attribute name of 1000 bytes, and a tag name and a symbol past their limits */
    len = (size_t)snprintf(buf, sizeof(buf), "%s&", U9_BASE);
    memset(buf + len, 'n', 1000);
    snprintf(buf + len + 1000, sizeof(buf) - len - 1000, "=1");
    CHECK(attr_check(buf) == PLCTAG_ERR_UNSUPPORTED);

    len = (size_t)snprintf(buf, sizeof(buf), "%s&name=", U9_BASE);
    memset(buf + len, 'a', 255);
    buf[len + 255] = 0;
    CHECK(u9_check(buf) == PLCTAG_STATUS_OK);
    buf[len + 255] = 'a';
    buf[len + 256] = 0;
    CHECK(u9_check(buf) == PLCTAG_ERR_BAD_PARAM);

    /* a valid string padded with leading zeros to 4096 bytes, then to 4097 */
    len = (size_t)snprintf(buf, sizeof(buf), "%s&elem_count=", U9_BASE);
    memset(buf + len, '0', ATTR_STRING_MAX - len - 1);
    buf[ATTR_STRING_MAX - 1] = '1';
    buf[ATTR_STRING_MAX] = 0;
    CHECK(strlen(buf) == ATTR_STRING_MAX);
    CHECK(u9_check(buf) == PLCTAG_STATUS_OK);
    buf[ATTR_STRING_MAX - 1] = '0';
    buf[ATTR_STRING_MAX] = '1';
    buf[ATTR_STRING_MAX + 1] = 0;
    CHECK(attr_check(buf) == PLCTAG_ERR_TOO_LARGE);

    /* elem_size is accepted, logged once at WARN, and its value never read */
    CHECK(debug_set_level(DEBUG_WARN) == PLCTAG_STATUS_OK);
    f = log_capture_start();
    CHECK(attr_check(U9_BASE "&elem_size=abc") == PLCTAG_STATUS_OK);
    CHECK(log_capture_lines(f, lines, 16) == 1);
    CHECK(strstr(lines[0], " WARN ") != NULL && strstr(lines[0], "elemsize") != NULL);
    fclose(f);
    debug_out = NULL;
    CHECK(debug_set_level(DEBUG_NONE) == PLCTAG_STATUS_OK);
}


/* U11: name encoding */
static void test_u11_name_encoding(void)
{
    static const uint8_t tag[] = {0x91, 3, 'T', 'a', 'g', 0};
    static const uint8_t ab[] = {0x91, 2, 'a', 'b', 0x91, 1, 'c', 0};
    static const uint8_t arr[] = {0x91, 3, 'a', 'r', 'r', 0, 0x28, 1, 0x29, 0, 0x2c, 0x01, 0x2a, 0, 0x70, 0x11, 0x01, 0};
    static const uint8_t prog[] = {0x91, 12, 'P', 'r', 'o', 'g', 'r', 'a', 'm', ':', 'M', 'a', 'i', 'n', 0x91, 1, 'x', 0};
    static const uint8_t path[] = {1, 0, 255};
    uint8_t buf[64];
    byte_slice_t space = byte_slice_make(buf, (int32_t)sizeof(buf));
    byte_slice_t used;
    uint32_t ipv4 = 0;
    uint16_t port = 0;

    used = byte_slice_used(space, cip_encode_tag_name(space, byte_slice_make((uint8_t *)"Tag", 3)));
    CHECK(byte_slice_len(used) == sizeof(tag) && memcmp(buf, tag, sizeof(tag)) == 0);

    used = byte_slice_used(space, cip_encode_tag_name(space, byte_slice_make((uint8_t *)"ab.c", 4)));
    CHECK(byte_slice_len(used) == sizeof(ab) && memcmp(buf, ab, sizeof(ab)) == 0);

    used = byte_slice_used(space, cip_encode_tag_name(space, byte_slice_make((uint8_t *)"arr[1,300,70000]", 16)));
    CHECK(byte_slice_len(used) == sizeof(arr) && memcmp(buf, arr, sizeof(arr)) == 0);

    used = byte_slice_used(space, cip_encode_tag_name(space, byte_slice_make((uint8_t *)"Program:Main.x", 14)));
    CHECK(byte_slice_len(used) == sizeof(prog) && memcmp(buf, prog, sizeof(prog)) == 0);

    /* an output too small is an error, not a short name */
    CHECK(byte_slice_get_error(cip_encode_tag_name(byte_slice_make(buf, 5), byte_slice_make((uint8_t *)"Tag", 3)))
          == PLCTAG_ERR_TOO_SMALL);

    used = byte_slice_used(space, cip_encode_route_path(space, byte_slice_make((uint8_t *)"1,0,255", 7)));
    CHECK(byte_slice_len(used) == sizeof(path) && memcmp(buf, path, sizeof(path)) == 0);

    CHECK(cip_gateway_parse(byte_slice_make((uint8_t *)"10.1.2.3", 8), &ipv4, &port) == PLCTAG_STATUS_OK);
    CHECK(ipv4 == 0x0A010203u && port == CIP_DEFAULT_PORT);
    CHECK(cip_gateway_parse(byte_slice_make((uint8_t *)"10.1.2.3:2222", 13), &ipv4, &port) == PLCTAG_STATUS_OK);
    CHECK(ipv4 == 0x0A010203u && port == 2222);
}


/* U22: attr_get_int(), attr_get_str() */
static void test_u22_attr_get(void)
{
    static char buf[1024];
    int64_t val = 0;
    byte_slice_t str;
    size_t len = 0;

    CHECK(attr_get_int(U9_BASE "&elem_count=7", ATTR_ELEM_COUNT, &val) == PLCTAG_STATUS_OK && val == 7);
    CHECK(attr_get_int(U9_BASE "&ElemCount=8", ATTR_ELEM_COUNT, &val) == PLCTAG_STATUS_OK && val == 8);
    CHECK(attr_get_int(U9_BASE "&ELEM_COUNT=9", ATTR_ELEM_COUNT, &val) == PLCTAG_STATUS_OK && val == 9);
    CHECK(attr_get_int(U9_BASE "&elem_count=2&ELEMCOUNT=3", ATTR_ELEM_COUNT, &val) == PLCTAG_STATUS_OK && val == 3);
    CHECK(attr_get_int(U9_BASE, ATTR_ELEM_COUNT, &val) == PLCTAG_STATUS_OK && val == 1);
    CHECK(attr_get_int(U9_BASE, ATTR_PLC, &val) == PLCTAG_STATUS_OK && val == 0);
    CHECK(attr_get_int(U9_BASE "&elem_count=0", ATTR_ELEM_COUNT, &val) == PLCTAG_ERR_BAD_PARAM && val == 0);
    CHECK(attr_get_int(U9_BASE, ATTR_NAME, &val) == PLCTAG_ERR_BAD_PARAM);
    CHECK(attr_get_int(U9_BASE, ATTR_NONE, &val) == PLCTAG_ERR_BAD_PARAM);
    CHECK(attr_get_int(U9_BASE, ATTR_COUNT, &val) == PLCTAG_ERR_BAD_PARAM);

    CHECK(attr_get_str(U9_BASE "&name=Other", ATTR_NAME, &str) == PLCTAG_STATUS_OK);
    CHECK(byte_slice_len(str) == 5 && memcmp(byte_slice_get_data(str), "Other", 5) == 0);
    CHECK(attr_get_str("protocol=ab_eip", ATTR_NAME, &str) == PLCTAG_ERR_NOT_FOUND);
    CHECK(attr_get_str(U9_BASE, ATTR_ELEM_COUNT, &str) == PLCTAG_ERR_BAD_PARAM);
    CHECK(attr_get_str(NULL, ATTR_NAME, &str) == PLCTAG_ERR_BAD_PARAM);

    /* a value longer than the attribute allows */
    len = (size_t)snprintf(buf, sizeof(buf), "name=");
    memset(buf + len, 'a', 256);
    buf[len + 256] = 0;
    CHECK(attr_get_str(buf, ATTR_NAME, &str) == PLCTAG_ERR_BAD_PARAM && byte_slice_len(str) == 0);
}


/* U25: the attribute table */
static uint32_t u25_rand_state = 12345;

static uint32_t u25_rand(void)
{
    /* xorshift32: the same sequence on every platform */
    u25_rand_state ^= u25_rand_state << 13;
    u25_rand_state ^= u25_rand_state >> 17;
    u25_rand_state ^= u25_rand_state << 5;

    return u25_rand_state;
}


/* the name of id, canonical, uppercase or with '_' after each character */
static size_t u25_spell(char *out, size_t out_size, attr_id_t id, uint32_t form)
{
    const char *name = attr_defs[id].name;
    size_t len = 0;

    for(size_t i = 0; name[i] && len + 3 < out_size; i++) {
        out[len++] = (form == 1) ? (char)(name[i] - 'a' + 'A') : name[i];
        if(form == 2) { out[len++] = '_'; }
    }
    out[len] = 0;

    return len;
}


static void test_u25_attr_table(void)
{
    static char buf[ATTR_STRING_MAX + 1];
    char name[ATTR_NAME_MAX * 2];
    char value[32];
    int64_t int_val = 0;
    byte_slice_t str_val;
    size_t passed = 0;
    size_t len = 0;

    for(size_t i = 0; i < ATTR_COUNT; i++) {
        const attr_def_t *def = &attr_defs[i];

        CHECK(def->name && def->name[0]);
        CHECK(strlen(def->name) < ATTR_NAME_MAX);
        for(size_t c = 0; def->name[c]; c++) { CHECK(def->name[c] >= 'a' && def->name[c] <= 'z'); }
        for(size_t j = 0; j < i; j++) { CHECK(strcmp(def->name, attr_defs[j].name) != 0); }

        CHECK(!(def->flags & ATTR_REQUIRED) || (def->flags & ATTR_IN_STRING));
        CHECK(!(def->flags & ATTR_RUNTIME) || (def->flags & ATTR_READABLE));
        CHECK(!(def->flags & ATTR_IGNORED) || ((def->flags & ATTR_IN_STRING) && !(def->flags & ATTR_REQUIRED)));
        CHECK(def->type != ATTR_TYPE_INT || (def->min <= def->def && def->def <= def->max));
        CHECK(def->type != ATTR_TYPE_CHOICE || (def->choices && def->choices[0]));
        CHECK(def->type != ATTR_TYPE_STR || (def->min >= 1 && def->min <= def->max));

        for(uint32_t form = 0; form < 3; form++) {
            len = u25_spell(name, sizeof(name), (attr_id_t)i, form);
            CHECK(attr_find(byte_slice_make((uint8_t *)name, (int32_t)len)) == (attr_id_t)i);
        }

        if(def->type == ATTR_TYPE_INT) {
            int64_t edges[4] = {def->min - 1, def->min, def->max, def->max + 1};
            for(size_t e = 0; e < 4; e++) {
                len = (size_t)snprintf(value, sizeof(value), "%lld", (long long)edges[e]);
                CHECK(attr_parse((attr_id_t)i, byte_slice_make((uint8_t *)value, (int32_t)len), &int_val, &str_val)
                      == ((e == 1 || e == 2) ? PLCTAG_STATUS_OK : PLCTAG_ERR_BAD_PARAM));
            }
        }
    }

    CHECK(attr_find(byte_slice_make((uint8_t *)"nosuchname", 10)) == ATTR_NONE);

    /* random strings: any string attr_check() passes, every getter reads */
    for(size_t n = 0; n < 1000; n++) {
        len = (size_t)snprintf(buf, sizeof(buf), "protocol=ab_eip&plc=lgx&gateway=10.0.0.1&path=1,0&name=t");

        for(uint32_t pairs = u25_rand() % 6; pairs > 0; pairs--) {
            attr_id_t id = (attr_id_t)(u25_rand() % ATTR_COUNT);
            const attr_def_t *def = &attr_defs[id];
            uint32_t pick = u25_rand() % 4;

            u25_spell(name, sizeof(name), id, u25_rand() % 3);

            if(def->type == ATTR_TYPE_INT) {
                int64_t vals[4] = {def->min, def->max, def->min - 1, def->max + 1};
                snprintf(value, sizeof(value), "%lld", (long long)vals[pick]);
            } else if(def->type == ATTR_TYPE_CHOICE) {
                snprintf(value, sizeof(value), "%s", pick < 3 ? def->choices[0] : "bogus");
            } else {
                memset(value, 'a', sizeof(value));
                value[pick < 3 ? def->min : 0] = 0;
            }

            len += (size_t)snprintf(buf + len, sizeof(buf) - len, "&%s=%s", name, value);
        }

        if(attr_check(buf) != PLCTAG_STATUS_OK) { continue; }

        passed++;
        for(size_t i = 0; i < ATTR_COUNT; i++) {
            if(attr_defs[i].flags & ATTR_IGNORED) { continue; }

            if(attr_defs[i].type == ATTR_TYPE_STR) {
                CHECK(attr_get_str(buf, (attr_id_t)i, &str_val) == PLCTAG_STATUS_OK);
            } else {
                CHECK(attr_get_int(buf, (attr_id_t)i, &int_val) == PLCTAG_STATUS_OK);
            }
        }
    }

    /* both outcomes were exercised */
    CHECK(passed > 100 && passed < 1000);
}

/* the golden vectors (src/tests/unit/golden/README.md): one packet per file, as hex bytes */
static size_t golden_load(const char *name, uint8_t *buf, size_t max)
{
    char path[1024];
    FILE *f = NULL;
    unsigned int byte = 0;
    size_t n = 0;

    snprintf(path, sizeof(path), "%s/%s.hex", MVP_GOLDEN_DIR, name);
    f = fopen(path, "r");
    CHECK(f);
    while(n < max && fscanf(f, "%2x", &byte) == 1) { buf[n++] = (uint8_t)byte; }
    fclose(f);

    CHECK(n > 0);

    return n;
}


static bool same_bytes(byte_slice_t used, const uint8_t *expected, size_t n)
{
    return !byte_slice_has_error(used) && (size_t)byte_slice_len(used) == n && memcmp(byte_slice_get_data(used), expected, n) == 0;
}


/* the values in the captured packets */
#define G_SESSION (0x2fc5ea66u)
#define G_CONTEXT (0xe186d29cull)
#define G_CONN_ID_TO (0xe3e3b020u)
#define G_CONN_ID_OT (0xb0a336f1u)
#define G_SERIAL (0xb73b)
#define G_READ_SESSION (0xe351e5ddu)
#define G_READ_CONN_ID_OT (0xddb1c0ceu)
#define G_READ_CONN_ID_TO (0x9af62465u)
#define G_TAG "protocol=ab_eip&gateway=127.0.0.1:45125&path=1,0&plc=controllogix&name=TestDINT"


/* U12: frames */
static void test_u12_frames(void)
{
    static uint8_t golden[MVP_FRAME_MAX];
    static uint8_t buf[MVP_FRAME_MAX];
    static uint8_t big[CIP_CONN_SIZE];
    static const uint8_t dint_type[] = {0xc4, 0x00};
    static const uint8_t dint_1234[] = {0xd2, 0x04, 0x00, 0x00};
    static const uint8_t odd_route_tail[] = {0xa3, 0x04, 0x01, 0x00, 0x02, 0x00, 0x20, 0x02, 0x24, 0x01};
    byte_slice_t space = byte_slice_make(buf, (int32_t)sizeof(buf));
    byte_slice_t used;
    byte_slice_t frame;
    cip_reply_t reply;
    uint32_t session = 0;
    uint32_t conn_id_ot = 0;
    size_t n = 0;
    size_t n2 = 0;
    size_t frames = 0;

    /* RegisterSession */
    n = golden_load("01_register_session_request", golden, sizeof(golden));
    CHECK(same_bytes(byte_slice_used(space, cip_encode_register(space)), golden, n));
    n = golden_load("01_register_session_reply", golden, sizeof(golden));
    CHECK(cip_parse_register_reply(byte_slice_make(golden, (int32_t)n), &session) == PLCTAG_STATUS_OK);
    CHECK(session == G_SESSION);

    /* Large Forward Open */
    n = golden_load("02_forward_open_request", golden, sizeof(golden));
    used = byte_slice_used(space, cip_encode_forward_open(space, G_SESSION, G_CONTEXT, G_CONN_ID_TO, G_SERIAL, G_TAG));
    CHECK(same_bytes(used, golden, n));
    n = golden_load("02_forward_open_reply", golden, sizeof(golden));
    CHECK(cip_parse_forward_open_reply(byte_slice_make(golden, (int32_t)n), G_SESSION, G_CONN_ID_TO, &conn_id_ot)
          == PLCTAG_STATUS_OK);
    CHECK(conn_id_ot == G_CONN_ID_OT);
    CHECK(cip_parse_forward_open_reply(byte_slice_make(golden, (int32_t)n), G_SESSION + 1, G_CONN_ID_TO, &conn_id_ot)
          == PLCTAG_ERR_BAD_REPLY);
    CHECK(cip_parse_forward_open_reply(byte_slice_make(golden, (int32_t)n), G_SESSION, G_CONN_ID_TO + 1, &conn_id_ot)
          == PLCTAG_ERR_BAD_REPLY);
    CHECK(conn_id_ot == 0);

    /* a rejection: general status 0x01, extended 0x0100 */
    memcpy(buf, golden, 40);
    buf[2] = 22;
    buf[3] = 0;
    buf[38] = 6;
    buf[39] = 0;
    memcpy(buf + 40, (const uint8_t[]){0xdb, 0x00, 0x01, 0x01, 0x00, 0x01}, 6);
    CHECK(cip_parse_forward_open_reply(byte_slice_make(buf, 46), G_SESSION, G_CONN_ID_TO, &conn_id_ot) == PLCTAG_ERR_REMOTE_ERR);

    /* an odd route path gets a pad byte before the Message Router path */
    used = byte_slice_used(space, cip_encode_forward_open(space, 1, 0, 2, 3, "path=1,0,2"));
    CHECK(!byte_slice_has_error(used));
    CHECK(memcmp(byte_slice_get_data(used) + byte_slice_len(used) - sizeof(odd_route_tail), odd_route_tail,
                 sizeof(odd_route_tail)) == 0);

    /* Write Tag */
    n = golden_load("05_write_tag_request", golden, sizeof(golden));
    used = byte_slice_used(space, cip_encode_write(space, G_SESSION, G_CONN_ID_OT, 3, G_TAG, byte_slice_make((uint8_t *)dint_type, 2),
                                                   byte_slice_make((uint8_t *)dint_1234, 4)));
    CHECK(same_bytes(used, golden, n));
    n = golden_load("05_write_tag_reply", golden, sizeof(golden));
    CHECK(cip_parse_reply(byte_slice_make(golden, (int32_t)n), G_SESSION, G_CONN_ID_TO, 3, &reply) == PLCTAG_STATUS_OK);
    CHECK(reply.service == (CIP_SERVICE_WRITE | CIP_SERVICE_REPLY) && reply.status == 0 && cip_status_to_error(&reply) == PLCTAG_STATUS_OK);

    /* a write that does not fit in the connection (M4) */
    used = cip_encode_write(space, 1, 2, 3, G_TAG, byte_slice_make((uint8_t *)dint_type, 2), byte_slice_make(big, (int32_t)sizeof(big)));
    CHECK(byte_slice_get_error(used) == PLCTAG_ERR_TOO_LARGE);

    /* Read Tag */
    n = golden_load("07_read_tag_request", golden, sizeof(golden));
    used = byte_slice_used(space, cip_encode_read(space, G_READ_SESSION, G_READ_CONN_ID_OT, 1, G_TAG));
    CHECK(same_bytes(used, golden, n));
    n = golden_load("07_read_tag_reply", golden, sizeof(golden));
    CHECK(cip_parse_reply(byte_slice_make(golden, (int32_t)n), G_READ_SESSION, G_READ_CONN_ID_TO, 1, &reply) == PLCTAG_STATUS_OK);
    CHECK(reply.service == (CIP_SERVICE_READ | CIP_SERVICE_REPLY) && reply.status == 0);
    CHECK(same_bytes(reply.type, dint_type, 2));
    CHECK(same_bytes(reply.data, (const uint8_t[]){0, 0, 0, 0}, 4));

    /* the splitter: half a header, half a body, then two frames */
    n2 = golden_load("05_write_tag_reply", golden + n, sizeof(golden) - n);
    CHECK(cip_frame_split(byte_slice_make(golden, 12), &frame) == PLCTAG_STATUS_PENDING);
    CHECK(cip_frame_split(byte_slice_make(golden, 30), &frame) == PLCTAG_STATUS_PENDING);
    used = byte_slice_make(golden, (int32_t)(n + n2));
    while(cip_frame_split(used, &frame) == PLCTAG_STATUS_OK) {
        frames++;
        used = byte_slice_skip(used, byte_slice_len(frame));
    }
    CHECK(frames == 2 && byte_slice_len(used) == 0);
    memcpy(buf, golden, 24);
    buf[2] = 0xff;
    buf[3] = 0xff;
    CHECK(cip_frame_split(byte_slice_make(buf, 24), &frame) == PLCTAG_ERR_TOO_LARGE);

    /* the status table */
    reply.ext_status = 0;
    reply.status = 0x04;
    CHECK(cip_status_to_error(&reply) == PLCTAG_ERR_NOT_FOUND);
    reply.status = CIP_STATUS_PARTIAL;
    CHECK(cip_status_to_error(&reply) == PLCTAG_ERR_TOO_LARGE);
    reply.status = 0xff;
    reply.ext_status = 0x2105;
    CHECK(cip_status_to_error(&reply) == PLCTAG_ERR_OUT_OF_BOUNDS);
    reply.ext_status = 0x1234;
    CHECK(cip_status_to_error(&reply) == PLCTAG_ERR_REMOTE_ERR);
    reply.status = 0x01;
    CHECK(cip_status_to_error(&reply) == PLCTAG_ERR_REMOTE_ERR);
}


/* U22, encoding: derived again from the string each time, and the string is not changed */
static void test_u22_encoding(void)
{
    static uint8_t a[MVP_FRAME_MAX];
    static uint8_t b[MVP_FRAME_MAX];
    static uint8_t c[MVP_FRAME_MAX];
    bytes_t *copy = bytes_from_str(G_TAG);
    byte_slice_t sa = byte_slice_make(a, (int32_t)sizeof(a));
    byte_slice_t sb = byte_slice_make(b, (int32_t)sizeof(b));
    byte_slice_t sc = byte_slice_make(c, (int32_t)sizeof(c));

    CHECK(copy);
    sa = byte_slice_used(sa, cip_encode_read(sa, 1, 2, 3, G_TAG));
    sb = byte_slice_used(sb, cip_encode_read(sb, 1, 2, 3, G_TAG));
    sc = byte_slice_used(sc, cip_encode_read(sc, 1, 2, 3, (const char *)copy->data));
    CHECK(!byte_slice_has_error(sa) && byte_slice_len(sa) > 0);
    CHECK(same_bytes(sb, a, (size_t)byte_slice_len(sa)));
    CHECK(same_bytes(sc, a, (size_t)byte_slice_len(sa)));
    CHECK(copy->len == strlen(G_TAG) && memcmp(copy->data, G_TAG, copy->len) == 0);
    bytes_free(copy);
}


/* U23: malformed network input */
typedef struct {
    const char *file;
    size_t u16_fields[6]; /* offsets of length, count and sequence fields; 0 ends the list */
    size_t u8_fields[2];  /* offsets of size bytes; 0 ends the list */
} u23_reply_t;

static const u23_reply_t u23_replies[] = {
    {"01_register_session_reply", {2}, {0}},
    {"02_forward_open_reply", {2, 30, 34, 38}, {43, 68}},
    {"05_write_tag_reply", {2, 30, 34, 42, 44}, {49}},
    {"07_read_tag_reply", {2, 30, 34, 42, 44}, {49}},
};


/* the parser for golden reply i, with the values of its capture */
static plctag_error_code_t u23_parse(size_t i, uint8_t *data, size_t len)
{
    byte_slice_t frame = byte_slice_make(data, (int32_t)len);
    uint32_t out = 0;
    cip_reply_t reply;

    if(i == 0) { return cip_parse_register_reply(frame, &out); }

    if(i == 1) { return cip_parse_forward_open_reply(frame, G_SESSION, G_CONN_ID_TO, &out); }

    if(i == 2) { return cip_parse_reply(frame, G_SESSION, G_CONN_ID_TO, 3, &reply); }

    return cip_parse_reply(frame, G_READ_SESSION, G_READ_CONN_ID_TO, 1, &reply);
}


static void test_u23_malformed(void)
{
    static uint8_t golden[MVP_FRAME_MAX];
    static uint8_t buf[MVP_FRAME_MAX];
    byte_slice_t frame;
    size_t n = 0;
    size_t len = 0;

    for(size_t i = 0; i < sizeof(u23_replies) / sizeof(u23_replies[0]); i++) {
        n = golden_load(u23_replies[i].file, golden, sizeof(golden));
        memcpy(buf, golden, n);
        CHECK(u23_parse(i, buf, n) == PLCTAG_STATUS_OK);

        /* truncated at every byte */
        for(size_t cut = 0; cut < n; cut++) {
            CHECK(u23_parse(i, buf, cut) != PLCTAG_STATUS_OK);
            CHECK(cip_frame_split(byte_slice_make(buf, (int32_t)cut), &frame) == PLCTAG_STATUS_PENDING);
        }

        /* each length, count and sequence field at 0, one less, one more and all ones */
        for(size_t f = 0; f < 6 && u23_replies[i].u16_fields[f]; f++) {
            size_t at = u23_replies[i].u16_fields[f];
            uint16_t v = (uint16_t)(golden[at] | (golden[at + 1] << 8));
            uint16_t tries[4] = {0, (uint16_t)(v - 1), (uint16_t)(v + 1), 0xffff};

            for(size_t t = 0; t < 4; t++) {
                if(tries[t] == v) { continue; }
                memcpy(buf, golden, n);
                buf[at] = (uint8_t)(tries[t] & 0xff);
                buf[at + 1] = (uint8_t)(tries[t] >> 8);
                CHECK(u23_parse(i, buf, n) != PLCTAG_STATUS_OK);
            }
        }

        for(size_t f = 0; f < 2 && u23_replies[i].u8_fields[f]; f++) {
            size_t at = u23_replies[i].u8_fields[f];
            uint8_t v = golden[at];
            uint8_t tries[4] = {0, (uint8_t)(v - 1), (uint8_t)(v + 1), 0xff};

            for(size_t t = 0; t < 4; t++) {
                if(tries[t] == v) { continue; }
                memcpy(buf, golden, n);
                buf[at] = tries[t];
                CHECK(u23_parse(i, buf, n) != PLCTAG_STATUS_OK);
            }
        }
    }

    /* a wrong connection ID or sequence number */
    n = golden_load("07_read_tag_reply", golden, sizeof(golden));
    CHECK(cip_parse_reply(byte_slice_make(golden, (int32_t)n), G_READ_SESSION, G_READ_CONN_ID_TO + 1, 1, &(cip_reply_t){0})
          == PLCTAG_ERR_BAD_REPLY);
    CHECK(cip_parse_reply(byte_slice_make(golden, (int32_t)n), G_READ_SESSION, G_READ_CONN_ID_TO, 2, &(cip_reply_t){0})
          == PLCTAG_ERR_BAD_REPLY);

    /* 100000 random frames, half with a real command and a consistent length so they reach the parsers' bodies */
    for(size_t r = 0; r < 100000; r++) {
        static const uint8_t commands[] = {0x65, 0x6f, 0x70};

        len = u25_rand() % 128;
        for(size_t k = 0; k < len; k++) { buf[k] = (uint8_t)u25_rand(); }

        if(len >= 24 && (u25_rand() & 1)) {
            buf[0] = commands[u25_rand() % 3];
            buf[1] = 0;
            buf[2] = (uint8_t)(len - 24);
            buf[3] = 0;
            memset(buf + 8, 0, 4);
        }

        (void)cip_frame_split(byte_slice_make(buf, (int32_t)len), &frame);
        for(size_t i = 0; i < sizeof(u23_replies) / sizeof(u23_replies[0]); i++) { CHECK(u23_parse(i, buf, len) != PLCTAG_STATUS_OK); }
    }
}

static FILE *log_capture_start(void)
{
    FILE *f = tmpfile();

    CHECK(f);
    debug_out = f;

    return f;
}


static size_t log_capture_lines(FILE *f, char lines[][TEST_LINE_MAX], size_t max_lines)
{
    size_t count = 0;

    rewind(f);
    while(count < max_lines && fgets(lines[count], TEST_LINE_MAX, f)) { count++; }

    return count;
}


THREAD_FUNC(log_from_io_thread)
{
    (void)arg;

    debug_set_thread_name("io");
    pdebug(DEBUG_INFO, 7, "from the io thread");

    THREAD_RETURN;
}


THREAD_FUNC(take_lock_and_signal)
{
    (void)arg;

    critical_block(&test_mu) {
        test_signalled = true;
        cond_broadcast(&test_cv);
    }

    THREAD_RETURN;
}
