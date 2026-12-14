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

#ifdef _WIN32
#    include <winsock2.h>
#    include <ws2tcpip.h>
#else
#    include <netinet/in.h>
#    include <poll.h>
#    include <sys/socket.h>
#endif

#include <float.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* the sources under test */
#include <utils/native.c>
#include <utils/debug.c>
#include <libplctag/lib/attr.c>
#include <libplctag/lib/encoding.c>
#include <libplctag/protocols/cip/cip.c>
#include <libplctag/protocols/cip/cip_ops.c>
#include <libplctag/protocols/system/system.c>
#include <libplctag/lib/lib.c>
#include <libplctag/protocols/cip/io.c>

#include <utils/byte_buf.h>
#include <utils/byte_slice.h>
#include <utils/debug.h>
#include <libplctag/lib/libplctag.h>
#include <libplctag/lib/mvp_limits.h>
#include <libplctag/lib/attr.h>
#include <libplctag/protocols/cip/cip.h>
#include <libplctag/protocols/cip/cip_ops.h>
#include <libplctag/lib/tag.h>
#include <libplctag/lib/version.h>
#include <libplctag/protocols/cip/cip_limits.h>
#include <libplctag/protocols/cip/io.h>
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


static void test_u1_ids(void);
static void test_u2_ops(void);
static void test_u3_wait(void);
static void test_u4_tag_list(void);
static void test_u5_ring_basics(void);
static void test_u6_ring_full(void);
static void test_u7_ring_reserve(void);
static void test_u8_ring_has(void);
static void test_u9_attr_check(void);
static void test_u10_conn_key(void);
static void test_u11_name_encoding(void);
static void test_u12_frames(void);
static void test_u13_complete(void);
static void test_u14_reply_matching(void);
static void test_u15_send_order(void);
static void test_u16_setup(void);
static void test_u17_abort(void);
static void test_u18_destroy(void);
static void test_u19_data(void);
static void test_u20_library_calls(void);
static void test_u22_encoding(void);
static void test_u23_malformed(void);
static void test_u22_attr_get(void);
static void test_u24_bytes(void);
static void test_u25_attr_table(void);
static void test_u26_logging(void);
static void test_u27_critical_block(void);
static void test_u29_frame(void);
static void test_u30_data_encoding(void);
static void test_u31_int_ex(void);

static plctag_error_code_t u9_check(const char *attrs);
static uint32_t u25_rand(void);
static size_t u25_spell(char *out, size_t out_size, attr_id_t id, uint32_t form);
static size_t golden_load(const char *name, uint8_t *buf, size_t max);
static bool same_bytes(byte_slice_t used, const uint8_t *expected, size_t n);
static plctag_error_code_t u23_parse(size_t i, uint8_t *data, size_t len);
static void test_callback(int32_t tag_id, int32_t event, int32_t status, void *userdata);
static tag_t *test_tag(int32_t id, bool with_fn, size_t data_len);
static void ring_clear(void);
static void tags_clear(void);
static void expect_entry(int32_t id, int32_t event, int32_t status);
static plctag_error_code_t u3_wait(cond_t *c, mutex_t *m, int64_t timeout_ms);
static tag_t *io_tag(int32_t id, const char *attrs, conn_t *c, size_t data_len);
static void io_pass(void);
static size_t plc_recv(sock_t fd, uint8_t *buf, size_t max);
static void plc_reply(sock_t fd, const char *golden, conn_t *c);
static sock_t plc_accept(sock_t listener);
static void check_failed(conn_t *c, tag_t *t);
static void pass_until_failed(conn_t *c);
static sock_t setup_to_register(conn_t *c, sock_t listener);
static sock_t setup_all(conn_t *c, sock_t listener);
static FILE *log_capture_start(void);
static size_t log_capture_lines(FILE *f, char lines[][TEST_LINE_MAX], size_t max_lines);
THREAD_FUNC(log_from_io_thread);
THREAD_FUNC(take_lock_and_signal);


extern int main(void)
{
#ifdef _WIN32
    WSADATA wsa;

    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0); /* U16 makes sockets outside the IO thread */
#endif

    test_u1_ids();
    test_u2_ops();
    test_u3_wait();
    test_u4_tag_list();
    test_u5_ring_basics();
    test_u6_ring_full();
    test_u7_ring_reserve();
    test_u8_ring_has();
    test_u9_attr_check();
    test_u10_conn_key();
    test_u11_name_encoding();
    test_u12_frames();
    test_u13_complete();
    test_u14_reply_matching();
    test_u15_send_order();
    test_u16_setup();
    test_u17_abort();
    test_u18_destroy();
    test_u19_data();
    test_u20_library_calls();
    test_u22_attr_get();
    test_u22_encoding();
    test_u23_malformed();
    test_u24_bytes();
    test_u25_attr_table();
    test_u26_logging();
    test_u27_critical_block();
    test_u29_frame();
    test_u30_data_encoding();
    test_u31_int_ex();

    printf("mvp_unit: all tests passed.\n");

    return EXIT_SUCCESS;
}


/* U24: byte_buf_t */
static void test_u24_bytes(void)
{
    int32_t live_at_start = atomic_i32_load(&mem_live_count);
    byte_buf_t *b = NULL;

    b = byte_buf_alloc(0);
    CHECK(b && b->len == 0 && b->data[0] == 0);
    byte_buf_free(b);

    b = byte_buf_alloc(1);
    CHECK(b && b->len == 1 && b->data[0] == 0 && b->data[1] == 0);
    byte_buf_free(b);

    /* no size limit of its own: 1 MiB is allocated as asked */
    b = byte_buf_alloc(1024 * 1024);
    CHECK(b && b->len == 1024 * 1024 && b->data[1024 * 1024] == 0);
    byte_buf_free(b);

    /* only a length a byte_slice_t cannot view is refused */
    CHECK(byte_buf_alloc((size_t)INT32_MAX + 1) == NULL);
    CHECK(byte_buf_alloc(SIZE_MAX) == NULL);

    b = byte_buf_from_str("abc");
    CHECK(b && b->len == 3 && memcmp(b->data, "abc", 4) == 0);
    byte_buf_free(b);
    CHECK(byte_buf_from_str(NULL) == NULL);

    b = byte_buf_alloc(16);
    CHECK(b);
    CHECK(!byte_buf_check(b, -1, 1));
    CHECK(!byte_buf_check(b, 0, -1));
    CHECK(byte_buf_check(b, 16, 0));
    CHECK(byte_buf_check(b, 0, 16));
    CHECK(byte_buf_check(b, 12, 4));
    CHECK(!byte_buf_check(b, 0, 17));
    CHECK(!byte_buf_check(b, 13, 4));
    CHECK(!byte_buf_check(b, INT32_MAX, INT32_MAX));
    CHECK(!byte_buf_check(b, INT64_MAX / 2, INT64_MAX / 2));
    CHECK(!byte_buf_check(NULL, 0, 0));
    byte_buf_free(b);

    CHECK(atomic_i32_load(&mem_live_count) == live_at_start);
}


/* U29: a stream buffer: byte_buf_t with a data slice */
static void test_u29_frame(void)
{
    byte_buf_t *b = byte_buf_alloc(MVP_FRAME_MAX);
    byte_slice_t data;
    byte_slice_t space;

    CHECK(b != NULL);
    if(!b) { return; }

    data = byte_buf_clear(b);
    CHECK(byte_slice_len(data) == 0);
    data = byte_buf_extend(b, data, byte_buf_space(b, data));
    CHECK(!byte_slice_has_error(data) && byte_slice_len(data) == 0);

    /* fill the whole buffer through byte_buf_space() */
    space = byte_buf_space(b, data);
    CHECK(byte_slice_len(space) == MVP_FRAME_MAX);
    memset(byte_slice_get_data(space), 0xAB, MVP_FRAME_MAX);
    data = byte_buf_extend(b, data, byte_slice_skip(space, MVP_FRAME_MAX));
    CHECK(byte_slice_len(data) == MVP_FRAME_MAX);
    CHECK(byte_slice_len(byte_buf_space(b, data)) == 0);

    /* one past the free space fails */
    CHECK(byte_slice_has_error(byte_slice_skip(byte_buf_space(b, data), 1)));

    /* a remainder from another buffer fails */
    CHECK(byte_slice_has_error(byte_buf_extend(b, data, byte_slice_make(space.data + 1, 0))));

    /* data from another buffer fails */
    CHECK(byte_slice_has_error(byte_buf_extend(b, byte_slice_make(space.data + 1, 0), byte_buf_space(b, data))));

    /* a rest before the end of data fails: data never shrinks */
    CHECK(byte_slice_has_error(byte_buf_extend(b, data, byte_slice_skip(byte_buf_slice(b), 10))));

    /* a rest past the end of b fails */
    space = byte_buf_space(b, data);
    space.start++;
    CHECK(byte_slice_has_error(byte_buf_extend(b, data, space)));

    /* cut 0, part, too much, all */
    CHECK(byte_slice_len(byte_slice_skip(data, 0)) == MVP_FRAME_MAX);
    b->data[2] = 0x11;
    data = byte_slice_skip(data, 2);
    CHECK(byte_slice_len(data) == MVP_FRAME_MAX - 2 && byte_slice_get_data(data)[0] == 0x11);
    CHECK(byte_slice_has_error(byte_slice_skip(data, byte_slice_len(data) + 1)));
    data = byte_slice_skip(data, byte_slice_len(data));
    CHECK(!byte_slice_has_error(data) && byte_slice_len(data) == 0);

    /* a frame and a half: cutting the first frame and compressing leaves the half at the front */
    data = byte_slice_compress(data);
    space = byte_buf_space(b, data);
    for(uint8_t i = 0; i < 15; i++) { byte_slice_get_data(space)[i] = i; }
    data = byte_buf_extend(b, data, byte_slice_skip(space, 15));
    data = byte_slice_compress(byte_slice_skip(data, 10));
    CHECK(byte_slice_len(data) == 5 && byte_slice_get_data(data) == b->data);
    for(uint8_t i = 0; i < 5; i++) { CHECK(b->data[i] == (uint8_t)(10 + i)); }
    CHECK(byte_slice_len(byte_buf_space(b, data)) == MVP_FRAME_MAX - 5);

    data = byte_buf_clear(b);
    CHECK(byte_slice_len(data) == 0);
    for(size_t i = 0; i < MVP_FRAME_MAX; i++) { CHECK(b->data[i] == 0); }

    byte_buf_free(b);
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
        out[len++] = (form == 1 && name[i] >= 'a' && name[i] <= 'z') ? (char)(name[i] - 'a' + 'A') : name[i];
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
        for(size_t c = 0; def->name[c]; c++) {
            CHECK((def->name[c] >= 'a' && def->name[c] <= 'z') || (def->name[c] >= '0' && def->name[c] <= '9')
                  || def->name[c] == '.');
        }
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
            if((attr_defs[i].flags & ATTR_IGNORED) || attr_defs[i].type == ATTR_TYPE_BYTES) { continue; }

            if(attr_defs[i].type == ATTR_TYPE_STR) {
                CHECK(attr_get_str(buf, (attr_id_t)i, &str_val) == PLCTAG_STATUS_OK || !attr_present(buf, (attr_id_t)i));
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
    golden[12] = 1; /* a sender context we did not send */
    CHECK(cip_parse_register_reply(byte_slice_make(golden, (int32_t)n), &session) == PLCTAG_ERR_BAD_REPLY);

    /* Large Forward Open */
    n = golden_load("02_forward_open_request", golden, sizeof(golden));
    used = byte_slice_used(space, cip_encode_forward_open(space, G_SESSION, G_CONTEXT, G_CONN_ID_TO, G_SERIAL, G_TAG));
    CHECK(same_bytes(used, golden, n));
    n = golden_load("02_forward_open_reply", golden, sizeof(golden));
    CHECK(cip_parse_forward_open_reply(byte_slice_make(golden, (int32_t)n), G_SESSION, G_CONTEXT, G_CONN_ID_TO,
                                       &conn_id_ot)
          == PLCTAG_STATUS_OK);
    CHECK(conn_id_ot == G_CONN_ID_OT);
    CHECK(cip_parse_forward_open_reply(byte_slice_make(golden, (int32_t)n), G_SESSION + 1, G_CONTEXT, G_CONN_ID_TO,
                                       &conn_id_ot)
          == PLCTAG_ERR_BAD_REPLY);
    CHECK(cip_parse_forward_open_reply(byte_slice_make(golden, (int32_t)n), G_SESSION, G_CONTEXT, G_CONN_ID_TO + 1,
                                       &conn_id_ot)
          == PLCTAG_ERR_BAD_REPLY);
    CHECK(cip_parse_forward_open_reply(byte_slice_make(golden, (int32_t)n), G_SESSION, G_CONTEXT + 1, G_CONN_ID_TO,
                                       &conn_id_ot)
          == PLCTAG_ERR_BAD_REPLY);
    CHECK(conn_id_ot == 0);

    /* a rejection: general status 0x01, extended 0x0100 */
    memcpy(buf, golden, 40);
    buf[2] = 22;
    buf[3] = 0;
    buf[38] = 6;
    buf[39] = 0;
    memcpy(buf + 40, (const uint8_t[]){0xdb, 0x00, 0x01, 0x01, 0x00, 0x01}, 6);
    CHECK(cip_parse_forward_open_reply(byte_slice_make(buf, 46), G_SESSION, G_CONTEXT, G_CONN_ID_TO, &conn_id_ot)
          == PLCTAG_ERR_REMOTE_ERR);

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
    golden[12] = 1; /* a sender context we did not send */
    CHECK(cip_parse_reply(byte_slice_make(golden, (int32_t)n), G_READ_SESSION, G_READ_CONN_ID_TO, 1, &reply) == PLCTAG_ERR_BAD_REPLY);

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
    byte_buf_t *copy = byte_buf_from_str(G_TAG);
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
    byte_buf_free(copy);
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

    if(i == 1) { return cip_parse_forward_open_reply(frame, G_SESSION, G_CONTEXT, G_CONN_ID_TO, &out); }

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

/* Phase 4 helpers: tags made by hand, as create will make them */
static int32_t test_userdata;

static void test_callback(int32_t tag_id, int32_t event, int32_t status, void *userdata)
{
    (void)tag_id;
    (void)event;
    (void)status;
    (void)userdata;
}


static tag_t *test_tag(int32_t id, bool with_fn, size_t data_len)
{
    tag_t *t = (tag_t *)mem_alloc(sizeof(tag_t));

    CHECK(t);
    t->id = id;
    t->ops = &cip_tag_ops;
    t->attrs = byte_buf_from_str("name=x");
    CHECK(t->attrs);

    if(with_fn) {
        t->fn = test_callback;
        t->userdata = &test_userdata;
    }

    if(data_len > 0) {
        t->data = byte_buf_alloc(data_len);
        t->write_buf = byte_buf_alloc(data_len);
        t->type = byte_buf_alloc(2);
        CHECK(t->data && t->write_buf && t->type);
    }

    link_locked(t);

    return t;
}


static void ring_clear(void)
{
    cb_entry_t e;

    while(ring_pop_locked(&e)) {}
}


static void tags_clear(void)
{
    while(lib.tags) { destroy_locked(lib.tags); }

    ring_clear();
}


/* the next entry in the ring, which must be for id with this event and status */
static void expect_entry(int32_t id, int32_t event, int32_t status)
{
    cb_entry_t e;

    CHECK(ring_pop_locked(&e));
    CHECK(e.id == id && e.event == event && e.status == status && e.fn != NULL);
}


/* U1: IDs */
static void test_u1_ids(void)
{
    int32_t first = 0;
    tag_t *t = NULL;

    CHECK(init_once_locked() == PLCTAG_STATUS_OK);
    first = lib.next_id;
    CHECK(first > 0);
    CHECK(init_once_locked() == PLCTAG_STATUS_OK);
    CHECK(lib.next_id == first);

    lib.next_id = 100;
    CHECK(next_id_locked() == 100 && next_id_locked() == 101 && next_id_locked() == 102);

    lib.next_id = INT32_MAX;
    CHECK(next_id_locked() == INT32_MAX && next_id_locked() == 1);

    t = test_tag(2, false, 0);
    CHECK(next_id_locked() == 3);
    tags_clear();
    (void)t;
}


/* U4: tag list */
static void test_u4_tag_list(void)
{
    tag_t *a = test_tag(1, false, 0);
    tag_t *b = test_tag(2, false, 0);
    tag_t *c = test_tag(3, false, 0);

    CHECK(find_locked(1) == a && find_locked(2) == b && find_locked(3) == c && find_locked(4) == NULL);

    unlink_locked(c); /* the head: the last linked */
    CHECK(find_locked(3) == NULL && find_locked(1) == a && find_locked(2) == b);
    unlink_locked(a); /* the tail */
    CHECK(find_locked(1) == NULL && find_locked(2) == b);
    unlink_locked(b);
    CHECK(find_locked(2) == NULL && lib.tags == NULL);

    tag_free(a);
    tag_free(b);
    tag_free(c);
}


/* U2: tag state, op_start(), op_end() */
static void test_u2_ops(void)
{
    const op_kind_t *ops[3] = {cip_tag_ops.create, cip_tag_ops.read, cip_tag_ops.write};
    tag_t *t = test_tag(10, true, 0);
    uint64_t last_op_id = 0;

    for(size_t i = 0; i < 3; i++) {
        for(size_t pass = 0; pass < 2; pass++) {
            plctag_error_code_t rc = pass == 0 ? PLCTAG_STATUS_OK : PLCTAG_ERR_NOT_FOUND;

            op_start_locked(t, ops[i]);
            CHECK(t->op == ops[i] && t->op_id > last_op_id);
            last_op_id = t->op_id;
            if(ops[i]->started_event) { expect_entry(10, ops[i]->started_event, PLCTAG_STATUS_OK); }
            CHECK(lib.ring_count == 0);

            op_end_locked(t, rc);
            CHECK(t->op == NULL && t->last_rc == rc);
            expect_entry(10, ops[i]->completed_event, rc);
            CHECK(lib.ring_count == 0);
        }
    }

    /* derived state (A7): create failed with no data, then ready once data exists */
    CHECK(t->op == NULL && t->data == NULL);
    t->data = byte_buf_alloc(4);
    CHECK(t->op == NULL && t->data != NULL);

    tags_clear();
}


/* U5: ring basics */
static void test_u5_ring_basics(void)
{
    tag_t *a = test_tag(1, true, 0);
    tag_t *b = test_tag(2, true, 0);
    tag_t *c = test_tag(3, false, 0);

    push_locked(a, PLCTAG_EVENT_READ_STARTED, 0);
    push_locked(b, PLCTAG_EVENT_WRITE_STARTED, 0);
    push_locked(c, PLCTAG_EVENT_READ_STARTED, 0);
    push_locked(a, PLCTAG_EVENT_READ_COMPLETED, PLCTAG_ERR_TIMEOUT);
    CHECK(lib.ring_count == 3);
    expect_entry(1, PLCTAG_EVENT_READ_STARTED, 0);
    expect_entry(2, PLCTAG_EVENT_WRITE_STARTED, 0);
    expect_entry(1, PLCTAG_EVENT_READ_COMPLETED, PLCTAG_ERR_TIMEOUT);
    CHECK(lib.ring_count == 0);

    tags_clear();
}


/* U6: ring full */
static void test_u6_ring_full(void)
{
    tag_t *a = test_tag(1, true, 0);
    cb_entry_t e;

    for(size_t i = 0; i < MVP_RING_SIZE - RING_RESERVE; i++) { push_locked(a, PLCTAG_EVENT_READ_STARTED, 0); }
    CHECK(lib.ring_count == MVP_RING_SIZE - RING_RESERVE && !a->events_lost);

    push_locked(a, PLCTAG_EVENT_READ_COMPLETED, 0);
    CHECK(lib.ring_count == MVP_RING_SIZE - RING_RESERVE && a->events_lost);

    /* one free normal slot: EVENTS_LOST and the event need two */
    CHECK(ring_pop_locked(&e));
    push_locked(a, PLCTAG_EVENT_READ_COMPLETED, 0);
    CHECK(lib.ring_count == MVP_RING_SIZE - RING_RESERVE - 1 && a->events_lost);

    CHECK(ring_pop_locked(&e));
    push_locked(a, PLCTAG_EVENT_READ_COMPLETED, 7);
    CHECK(lib.ring_count == MVP_RING_SIZE - RING_RESERVE && !a->events_lost);
    for(size_t i = 0; i < MVP_RING_SIZE - RING_RESERVE - 2; i++) { expect_entry(1, PLCTAG_EVENT_READ_STARTED, 0); }
    expect_entry(1, PLCTAG_EVENT_EVENTS_LOST, 0);
    expect_entry(1, PLCTAG_EVENT_READ_COMPLETED, 7);

    tags_clear();
}


/* U7: ring reserve */
static void test_u7_ring_reserve(void)
{
    static tag_t many[MVP_MAX_TAGS];
    tag_t *a = test_tag(1, true, 0);

    for(size_t i = 0; i < MVP_RING_SIZE - RING_RESERVE; i++) { push_locked(a, PLCTAG_EVENT_READ_STARTED, (int32_t)i); }

    for(size_t i = 0; i < MVP_MAX_TAGS; i++) {
        many[i].id = (int32_t)(i + 100);
        many[i].fn = test_callback;
        many[i].events_lost = true;
        push_destroyed_locked(&many[i]);
    }

    CHECK(lib.ring_count == MVP_RING_SIZE);
    for(size_t i = 0; i < MVP_RING_SIZE - RING_RESERVE; i++) { expect_entry(1, PLCTAG_EVENT_READ_STARTED, (int32_t)i); }
    for(size_t i = 0; i < MVP_MAX_TAGS; i++) {
        expect_entry((int32_t)(i + 100), PLCTAG_EVENT_EVENTS_LOST, 0);
        expect_entry((int32_t)(i + 100), PLCTAG_EVENT_DESTROYED, 0);
    }

    tags_clear();
}


/* U8: ring_has() */
static void test_u8_ring_has(void)
{
    tag_t *five = test_tag(5, true, 0);
    tag_t *six = test_tag(6, true, 0);
    cb_entry_t e;

    push_locked(five, PLCTAG_EVENT_READ_STARTED, 0);
    push_locked(six, PLCTAG_EVENT_READ_STARTED, 0);
    push_locked(five, PLCTAG_EVENT_READ_COMPLETED, 0);

    CHECK(ring_has_locked(5) && ring_has_locked(6) && !ring_has_locked(7));
    CHECK(ring_pop_locked(&e));
    CHECK(ring_has_locked(5) && ring_has_locked(6));
    CHECK(ring_pop_locked(&e));
    CHECK(ring_has_locked(5) && !ring_has_locked(6));
    CHECK(ring_pop_locked(&e));
    CHECK(!ring_has_locked(5));

    /* the derived tag count: tags on the list plus undelivered DESTROYED entries (A9) */
    CHECK(tag_count_locked() == 2);
    destroy_locked(six);
    CHECK(tag_count_locked() == 2);
    ring_clear();
    CHECK(tag_count_locked() == 1);

    tags_clear();
}


/* U3: wait_op_locked() by ID, with a cond_wait stand-in that does one thing per wake */
static int32_t u3_mode;
static int32_t u3_id;

static plctag_error_code_t u3_wait(cond_t *c, mutex_t *m, int64_t timeout_ms)
{
    tag_t *t = find_locked(u3_id);

    (void)c;
    (void)m;
    (void)timeout_ms;

    if(u3_mode == 1) { op_end_locked(t, PLCTAG_STATUS_OK); }

    if(u3_mode == 2) { destroy_locked(t); }

    if(u3_mode == 3) {
        op_end_locked(t, PLCTAG_ERR_BAD_DATA);
        op_start_locked(t, t->ops->read);
    }

    return PLCTAG_STATUS_OK;
}


static void test_u3_wait(void)
{
    tag_t *t = NULL;
    uint64_t first_op = 0;

    u3_id = 20;

    /* the operation ends OK */
    t = test_tag(u3_id, true, 4);
    op_start_locked(t, t->ops->read);
    u3_mode = 1;
    CHECK(wait_op_locked(u3_id, t->op_id, 1000, u3_wait) == PLCTAG_STATUS_OK);

    /* the tag is destroyed during the wait: freed, and never touched again */
    u3_mode = 2;
    op_start_locked(t, t->ops->read);
    CHECK(wait_op_locked(u3_id, t->op_id, 1000, u3_wait) == PLCTAG_ERR_ABORT);
    CHECK(find_locked(u3_id) == NULL);
    ring_clear();

    /* the operation ends and another starts: the first one's result */
    t = test_tag(u3_id, true, 4);
    op_start_locked(t, t->ops->read);
    first_op = t->op_id;
    u3_mode = 3;
    CHECK(wait_op_locked(u3_id, first_op, 1000, u3_wait) == PLCTAG_ERR_BAD_DATA);
    CHECK(t->op == t->ops->read && t->op_id > first_op);
    op_end_locked(t, PLCTAG_STATUS_OK);
    ring_clear();

    /* nothing happens until the deadline */
    u3_mode = 0;
    op_start_locked(t, t->ops->read);
    expect_entry(u3_id, PLCTAG_EVENT_READ_STARTED, 0);
    CHECK(wait_op_locked(u3_id, t->op_id, 20, u3_wait) == PLCTAG_ERR_TIMEOUT);
    CHECK(t->op == NULL && t->last_rc == PLCTAG_ERR_TIMEOUT);
    expect_entry(u3_id, PLCTAG_EVENT_READ_COMPLETED, PLCTAG_ERR_TIMEOUT);

    tags_clear();
}


/* U13: complete() of each operation, and the status table */
static void test_u13_complete(void)
{
    static uint8_t type[] = {0xc4, 0x00};
    static uint8_t value[] = {1, 2, 3, 4};
    static uint8_t other[] = {9, 9, 9, 9};
    static uint8_t longer[] = {1, 2, 3, 4, 5};
    tag_t *t = test_tag(30, true, 0);
    cip_reply_t reply;

    memset(&reply, 0, sizeof(reply));
    reply.service = CIP_SERVICE_READ | CIP_SERVICE_REPLY;
    reply.type = byte_slice_make(type, 2);
    reply.data = byte_slice_make(value, 4);

    /* create: type, data and write_buf, at the size returned */
    CHECK(t->ops->create->complete(t, &reply) == PLCTAG_STATUS_OK);
    CHECK(t->type && t->type->len == 2 && memcmp(t->type->data, type, 2) == 0);
    CHECK(t->data && t->data->len == 4 && memcmp(t->data->data, value, 4) == 0);
    CHECK(t->write_buf && t->write_buf->len == 4);

    /* read: the right length replaces the data; another length changes nothing */
    reply.data = byte_slice_make(other, 4);
    CHECK(t->ops->read->complete(t, &reply) == PLCTAG_STATUS_OK);
    CHECK(memcmp(t->data->data, other, 4) == 0);
    reply.data = byte_slice_make(longer, 5);
    CHECK(t->ops->read->complete(t, &reply) == PLCTAG_ERR_BAD_REPLY);
    CHECK(memcmp(t->data->data, other, 4) == 0);

    /* a reply to the other service */
    CHECK(t->ops->write->complete(t, &reply) == PLCTAG_ERR_BAD_REPLY);
    reply.service = CIP_SERVICE_WRITE | CIP_SERVICE_REPLY;
    CHECK(t->ops->write->complete(t, &reply) == PLCTAG_STATUS_OK);
    CHECK(t->ops->read->complete(t, &reply) == PLCTAG_ERR_BAD_REPLY);

    /* the status in front of complete() (A14): every row of the table, a partial reply, an unknown status */
    for(size_t i = 0; i < sizeof(cip_statuses) / sizeof(cip_statuses[0]); i++) {
        reply.status = (uint8_t)cip_statuses[i].status;
        reply.ext_status = (uint16_t)(cip_statuses[i].ext_status < 0 ? 0 : cip_statuses[i].ext_status);
        CHECK(cip_status_to_error(&reply) == cip_statuses[i].rc);
    }
    reply.status = CIP_STATUS_PARTIAL;
    CHECK(cip_status_to_error(&reply) == PLCTAG_ERR_TOO_LARGE);
    reply.status = 0x99;
    CHECK(cip_status_to_error(&reply) == PLCTAG_ERR_REMOTE_ERR);

    tags_clear();
}


/* U17: abort_locked() */
static void test_u17_abort(void)
{
    const op_kind_t *ops[3] = {cip_tag_ops.create, cip_tag_ops.read, cip_tag_ops.write};
    tag_t *t = test_tag(40, true, 0);

    CHECK(abort_locked(41) == PLCTAG_ERR_NOT_FOUND);
    CHECK(abort_locked(40) == PLCTAG_STATUS_OK && lib.ring_count == 0);

    for(size_t i = 0; i < 3; i++) {
        op_start_locked(t, ops[i]);
        ring_clear();
        CHECK(abort_locked(40) == PLCTAG_STATUS_OK);
        CHECK(t->op == NULL && t->last_rc == PLCTAG_ERR_ABORT);
        expect_entry(40, ops[i]->completed_event, PLCTAG_ERR_ABORT);
        CHECK(lib.ring_count == 0);
    }

    /* an aborted create is final: no data, no operation */
    CHECK(t->data == NULL && t->op == NULL);

    tags_clear();
}


/* U18: destroy_locked() */
static void test_u18_destroy(void)
{
    int32_t before = 0;
    tag_t *t = NULL;
    conn_t *c_new = NULL;
    conn_t *c = NULL;
    cb_entry_t e;

    /* idle, with fn: freed at once (the tag, its attrs, data, write_buf and type), then DESTROYED */
    t = test_tag(50, true, 8);
    before = atomic_i32_load(&mem_live_count);
    destroy_locked(t);
    CHECK(atomic_i32_load(&mem_live_count) == before - 5);
    CHECK(find_locked(50) == NULL);
    CHECK(ring_pop_locked(&e));
    CHECK(e.id == 50 && e.event == PLCTAG_EVENT_DESTROYED && e.fn == test_callback && e.userdata == &test_userdata);
    CHECK(lib.ring_count == 0);

    /* without fn: no event */
    t = test_tag(51, false, 0);
    before = atomic_i32_load(&mem_live_count);
    destroy_locked(t);
    CHECK(atomic_i32_load(&mem_live_count) == before - 2);
    CHECK(lib.ring_count == 0);

    /* an operation in progress ends first, with ABORT */
    t = test_tag(52, true, 4);
    op_start_locked(t, t->ops->write);
    ring_clear();
    destroy_locked(t);
    expect_entry(52, PLCTAG_EVENT_WRITE_COMPLETED, PLCTAG_ERR_ABORT);
    expect_entry(52, PLCTAG_EVENT_DESTROYED, 0);
    CHECK(lib.ring_count == 0 && lib.tags == NULL);

    /* the only tag on a connection: the connection is untouched and has no tag; the next pass frees it */
    c_new = conn_new();
    CHECK(c_new);
    c = conn_get_locked(G_TAG, &c_new);
    t = io_tag(53, G_TAG, c, 0);
    c->step = 2;
    c->out_op_id = 77;
    c->deadline_ms = time_ms() + 100000;
    op_start_locked(t, t->ops->read);
    destroy_locked(t);
    ring_clear();
    CHECK(conns == c && c->step == 2 && c->out_op_id == 77 && c->sock == SOCK_INVALID);
    CHECK(conn_any_tag(c) == NULL);
    io_pass();
    CHECK(conns == NULL);
}


/* U19: getters, setters, raw bytes */
static void test_u19_data(void)
{
    uint8_t raw[16];
    int32_t widths[4] = {1, 2, 4, 8};

    test_tag(60, false, 16);

    for(size_t w = 0; w < 4; w++) {
        int32_t n = widths[w];
        int32_t offsets[2] = {0, 16 - n};

        for(size_t o = 0; o < 2; o++) {
            int32_t at = offsets[o];

            if(n == 1) {
                CHECK(plc_tag_set_uint8(60, at, 0xfe) == PLCTAG_STATUS_OK && plc_tag_get_uint8(60, at) == 0xfe);
                CHECK(plc_tag_set_int8(60, at, -5) == PLCTAG_STATUS_OK && plc_tag_get_int8(60, at) == -5);
            }

            if(n == 2) {
                CHECK(plc_tag_set_uint16(60, at, 0xfedc) == PLCTAG_STATUS_OK && plc_tag_get_uint16(60, at) == 0xfedc);
                CHECK(plc_tag_set_int16(60, at, -1234) == PLCTAG_STATUS_OK && plc_tag_get_int16(60, at) == -1234);
            }

            if(n == 4) {
                CHECK(plc_tag_set_uint32(60, at, 0xfedcba98u) == PLCTAG_STATUS_OK && plc_tag_get_uint32(60, at) == 0xfedcba98u);
                CHECK(plc_tag_set_int32(60, at, -123456) == PLCTAG_STATUS_OK && plc_tag_get_int32(60, at) == -123456);
                CHECK(plc_tag_set_float32(60, at, 1.5f) == PLCTAG_STATUS_OK && plc_tag_get_float32(60, at) == 1.5f);
            }

            if(n == 8) {
                CHECK(plc_tag_set_uint64(60, at, 0xfedcba9876543210ull) == PLCTAG_STATUS_OK
                      && plc_tag_get_uint64(60, at) == 0xfedcba9876543210ull);
                CHECK(plc_tag_set_int64(60, at, -1234567890123ll) == PLCTAG_STATUS_OK && plc_tag_get_int64(60, at) == -1234567890123ll);
                CHECK(plc_tag_set_float64(60, at, -2.25) == PLCTAG_STATUS_OK && plc_tag_get_float64(60, at) == -2.25);
            }
        }
    }

    /* one past the end: the error value, or PLCTAG_ERR_OUT_OF_BOUNDS */
    CHECK(plc_tag_get_uint8(60, 16) == UINT8_MAX && plc_tag_get_int8(60, 16) == INT8_MIN);
    CHECK(plc_tag_get_uint16(60, 15) == UINT16_MAX && plc_tag_get_int16(60, 15) == INT16_MIN);
    CHECK(plc_tag_get_uint32(60, 13) == UINT32_MAX && plc_tag_get_int32(60, 13) == INT32_MIN);
    CHECK(plc_tag_get_uint64(60, 9) == UINT64_MAX && plc_tag_get_int64(60, 9) == INT64_MIN);
    CHECK(plc_tag_get_float32(60, 13) == FLT_MIN && plc_tag_get_float64(60, 9) == DBL_MIN);
    CHECK(plc_tag_get_int32(60, -1) == INT32_MIN);
    CHECK(plc_tag_set_uint8(60, 16, 1) == PLCTAG_ERR_OUT_OF_BOUNDS && plc_tag_set_uint64(60, 9, 1) == PLCTAG_ERR_OUT_OF_BOUNDS);
    CHECK(plc_tag_set_int32(60, -1, 1) == PLCTAG_ERR_OUT_OF_BOUNDS);
    CHECK(plc_tag_set_int32(61, 0, 1) == PLCTAG_ERR_NOT_FOUND && plc_tag_get_int32(61, 0) == INT32_MIN);

    /* little-endian, as ControlLogix stores it */
    CHECK(plc_tag_set_uint32(60, 0, 0x01020304u) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_raw_bytes(60, 0, raw, 16) == PLCTAG_STATUS_OK);
    CHECK(raw[0] == 4 && raw[1] == 3 && raw[2] == 2 && raw[3] == 1);

    /* raw bytes past the end, with NULL, and a round trip */
    CHECK(plc_tag_get_raw_bytes(60, 1, raw, 16) == PLCTAG_ERR_OUT_OF_BOUNDS);
    CHECK(plc_tag_set_raw_bytes(60, 0, raw, 17) == PLCTAG_ERR_OUT_OF_BOUNDS);
    CHECK(plc_tag_get_raw_bytes(60, 0, raw, -1) == PLCTAG_ERR_OUT_OF_BOUNDS);
    CHECK(plc_tag_get_raw_bytes(60, 0, raw, 0) == PLCTAG_ERR_BAD_PARAM);

    /* every getter sets the status */
    find_locked(60)->last_rc = PLCTAG_STATUS_OK;
    CHECK(plc_tag_status(60) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_uint16(60, 15) == UINT16_MAX && plc_tag_status(60) == PLCTAG_ERR_OUT_OF_BOUNDS);
    CHECK(plc_tag_get_uint8(60, 0) == 4 && plc_tag_status(60) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_bit(60, -1) == PLCTAG_ERR_OUT_OF_BOUNDS && plc_tag_status(60) == PLCTAG_ERR_OUT_OF_BOUNDS);
    CHECK(plc_tag_get_bit(60, 0) == 0 && plc_tag_status(60) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_set_raw_bytes(60, 0, raw, 0) == PLCTAG_ERR_BAD_PARAM);
    CHECK(plc_tag_get_raw_bytes(60, 0, NULL, 4) == PLCTAG_ERR_NULL_PTR);
    CHECK(plc_tag_set_raw_bytes(60, 0, NULL, 4) == PLCTAG_ERR_NULL_PTR);
    memset(raw, 0xab, sizeof(raw));
    CHECK(plc_tag_set_raw_bytes(60, 0, raw, 16) == PLCTAG_STATUS_OK && plc_tag_get_uint64(60, 8) == 0xababababababababull);

    /* a tag whose create has not finished has no data */
    test_tag(62, false, 0);
    CHECK(plc_tag_get_uint8(62, 0) == UINT8_MAX && plc_tag_set_uint8(62, 0, 1) == PLCTAG_ERR_OUT_OF_BOUNDS);

    tags_clear();
}


/* U20: plc_tag_decode_error(), plc_tag_check_lib_version(), the debug level */
static void test_u20_library_calls(void)
{
    static const struct {
        int32_t major, minor, patch;
        int32_t rc;
    } versions[] = {
        {LIB_VER_MAJOR, LIB_VER_MINOR, LIB_VER_PATCH, PLCTAG_STATUS_OK},
        {LIB_VER_MAJOR, LIB_VER_MINOR, 0, PLCTAG_STATUS_OK},
        {LIB_VER_MAJOR, 0, 999, PLCTAG_STATUS_OK},
        {LIB_VER_MAJOR, LIB_VER_MINOR, LIB_VER_PATCH + 1, PLCTAG_ERR_UNSUPPORTED},
        {LIB_VER_MAJOR, LIB_VER_MINOR + 1, 0, PLCTAG_ERR_UNSUPPORTED},
        {LIB_VER_MAJOR - 1, LIB_VER_MINOR, LIB_VER_PATCH, PLCTAG_ERR_UNSUPPORTED},
        {LIB_VER_MAJOR + 1, 0, 0, PLCTAG_ERR_UNSUPPORTED},
        {LIB_VER_MAJOR, -1, 0, PLCTAG_ERR_UNSUPPORTED},
        {LIB_VER_MAJOR, 0, -1, PLCTAG_ERR_UNSUPPORTED},
    };

    for(int32_t code = PLCTAG_ERR_BUSY; code <= PLCTAG_STATUS_PENDING; code++) {
        const char *name = plc_tag_decode_error(code);
        CHECK(name && strncmp(name, "PLCTAG_", 7) == 0);
    }
    CHECK(strcmp(plc_tag_decode_error(PLCTAG_ERR_TIMEOUT), "PLCTAG_ERR_TIMEOUT") == 0);
    CHECK(strcmp(plc_tag_decode_error(INT32_MIN), "Unknown error.") == 0);
    CHECK(strcmp(plc_tag_decode_error(INT32_MAX), "Unknown error.") == 0);
    CHECK(strcmp(plc_tag_decode_error(12345), "Unknown error.") == 0);

    for(size_t i = 0; i < sizeof(versions) / sizeof(versions[0]); i++) {
        CHECK(plc_tag_check_lib_version(versions[i].major, versions[i].minor, versions[i].patch) == versions[i].rc);
    }

    plc_tag_set_debug_level(3);
    CHECK(plc_tag_get_debug_level() == 3);
    plc_tag_set_debug_level(9);
    CHECK(plc_tag_get_debug_level() == 3);
    plc_tag_set_debug_level(0);
    CHECK(plc_tag_get_debug_level() == 0);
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


/* Phase 5 helpers: a tag on a connection, one IO pass with the lock held, and a stand-in PLC on loopback */
static tag_t *io_tag(int32_t id, const char *attrs, conn_t *c, size_t data_len)
{
    tag_t *t = test_tag(id, false, data_len);

    byte_buf_free(t->attrs);
    t->attrs = byte_buf_from_str(attrs);
    CHECK(t->attrs);
    t->conn = c;

    return t;
}


static void io_pass(void)
{
    critical_block(&lib.mu) {
        io_pass_locked(&lib.mu);
    }
}


/* passes until a whole frame from the library has arrived at fd */
static size_t plc_recv(sock_t fd, uint8_t *buf, size_t max)
{
    size_t len = 0;

    for(int32_t i = 0; i < 200; i++) {
        int64_t n = 0;

        struct pollfd p = {fd, POLLIN, 0};

        io_pass();
        if(io_poll(&p, 1, 0) > 0) { n = (int64_t)recv(fd, (char *)buf + len, SOCK_LEN(max - len), 0); }
        if(n > 0) { len += (size_t)n; }
        if(len >= 24 && len >= 24 + (size_t)(buf[2] | (buf[3] << 8))) { return len; }
    }

    return 0;
}


/* a golden reply; with c, given c's session, our connection ID and the sequence number of c's last request */
static void plc_reply(sock_t fd, const char *golden, conn_t *c)
{
    uint8_t buf[MVP_FRAME_MAX];
    size_t n = golden_load(golden, buf, sizeof(buf));

    CHECK(n > 0);

    /* the capture's context is the release library's; the MVP sends conn_id_to, G_CONN_ID_TO here */
    if(strcmp(golden, "02_forward_open_reply") == 0) {
        byte_slice_write_u64_le(byte_slice_make(buf + 12, 8), G_CONN_ID_TO);
    }

    if(c) {
        byte_slice_write_u32_le(byte_slice_make(buf + 4, 4), c->session);
        byte_slice_write_u32_le(byte_slice_make(buf + 36, 4), c->conn_id_to);
        byte_slice_write_u16_le(byte_slice_make(buf + 44, 2), c->seq);
    }

    CHECK(send(fd, (const char *)buf, SOCK_LEN(n), 0) == (int64_t)n);
}


/* passes until the library's connect has reached the listener; the PLC's end of it */
static sock_t plc_accept(sock_t listener)
{
    for(int32_t i = 0; i < 200; i++) {
        struct pollfd p = {listener, POLLIN, 0};

        io_pass();
        if(io_poll(&p, 1, 0) > 0) { return accept(listener, NULL, NULL); }
    }

    return SOCK_INVALID;
}


/* the state conn_fail() leaves (A12), with the tag's operation still in progress */
static void check_failed(conn_t *c, tag_t *t)
{
    int64_t now = time_ms();

    CHECK(c->sock == SOCK_INVALID && c->step == 0 && c->deadline_ms == 0 && c->out_op_id == 0);
    CHECK(byte_slice_len(c->tx_data) == 0 && byte_slice_len(c->rx_data) == 0);
    for(size_t i = 0; i < MVP_FRAME_MAX; i++) { CHECK(c->tx->data[i] == 0 && c->rx->data[i] == 0); }
    CHECK(c->retry_at_ms > now + MVP_RETRY_MS - 1000 && c->retry_at_ms <= now + MVP_RETRY_MS);
    CHECK(t->op != NULL);
}


/* passes until c fails; c->retry_at_ms is 0 until then */
static void pass_until_failed(conn_t *c)
{
    for(int32_t i = 0; i < 200 && c->retry_at_ms == 0; i++) { io_pass(); }

    CHECK(c->retry_at_ms != 0);
}


/* connect and RegisterSession; the PLC's end of the connection */
static sock_t setup_to_register(conn_t *c, sock_t listener)
{
    uint8_t buf[MVP_FRAME_MAX];
    sock_t plc = SOCK_INVALID;

    c->retry_at_ms = 0;
    io_next_conn_id = G_CONN_ID_TO;

    plc = plc_accept(listener);
    CHECK(plc != SOCK_INVALID);
    CHECK(plc_recv(plc, buf, sizeof(buf)) > 0);
    CHECK(c->step == 1);

    return plc;
}


/* every step, as the golden captures did it */
static sock_t setup_all(conn_t *c, sock_t listener)
{
    uint8_t buf[MVP_FRAME_MAX];
    sock_t plc = setup_to_register(c, listener);

    plc_reply(plc, "01_register_session_reply", NULL);
    CHECK(plc_recv(plc, buf, sizeof(buf)) > 0);
    CHECK(c->step == 2 && c->session == G_SESSION);

    plc_reply(plc, "02_forward_open_reply", NULL);
    for(int32_t i = 0; i < 200 && c->step < CONN_STEP_COUNT; i++) { io_pass(); }
    CHECK(c->step == CONN_STEP_COUNT && c->conn_id_ot == G_CONN_ID_OT);

    return plc;
}


/* U10: connection key */
static void test_u10_conn_key(void)
{
    conn_t *c = conn_new();
    conn_t *c_new = conn_new();

    CHECK(c && c_new);
    CHECK(conn_get_locked("protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=controllogix&name=A", &c) != NULL);
    CHECK(c == NULL && conns != NULL);
    c = conns;
    io_tag(80, "protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=controllogix&name=A", c, 0);

    CHECK(conn_matches(c, "name=B&path=1,0&plc=lgx&gateway=10.0.0.1:44818&protocol=ab_eip"));
    CHECK(conn_matches(c, "protocol=ab_eip&Gateway=10.0.0.1:44818&PATH=1,0&plc=controllogix&name=B"));
    CHECK(conn_matches(c, "protocol=ab_eip&GATE_WAY=10.0.0.1&path=1,0&plc=controllogix&name=B"));
    CHECK(!conn_matches(c, "protocol=ab_eip&gateway=10.0.0.1:44819&path=1,0&plc=controllogix&name=B"));
    CHECK(!conn_matches(c, "protocol=ab_eip&gateway=10.0.0.1&path=1,1&plc=controllogix&name=B"));

    /* a match gives the linked connection and leaves c_new; no match links c_new */
    CHECK(conn_get_locked("protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=lgx&name=B", &c_new) == c && c_new);
    CHECK(conn_get_locked("protocol=ab_eip&gateway=10.0.0.2&path=1,0&plc=lgx&name=B", &c_new) == conns && !c_new);

    /* with no tag, nothing matches */
    tags_clear();
    CHECK(!conn_matches(c, "protocol=ab_eip&gateway=10.0.0.1&path=1,0&plc=controllogix&name=A"));

    io_close_all_locked();
}


/* U14: reply matching by out_op_id */
static void test_u14_reply_matching(void)
{
    uint8_t buf[MVP_FRAME_MAX];
    size_t n = golden_load("07_read_tag_reply", buf, sizeof(buf));
    byte_slice_t frame = byte_slice_make(buf, (int32_t)n);
    conn_t *c = conn_new();
    tag_t *t = NULL;

    CHECK(n > 0 && c);
    c->session = G_READ_SESSION;
    c->conn_id_to = G_READ_CONN_ID_TO;
    c->seq = (uint16_t)(buf[44] | (buf[45] << 8));
    t = io_tag(90, G_TAG, c, 0);

    /* the matching operation ends */
    op_start_locked(t, t->ops->create);
    c->out_op_id = t->op_id;
    c->deadline_ms = 1;
    CHECK(handle_reply(c, frame) == PLCTAG_STATUS_OK);
    CHECK(c->out_op_id == 0 && c->deadline_ms == 0);
    CHECK(t->op == NULL && t->last_rc == PLCTAG_STATUS_OK && t->data && t->data->len == 4);

    /* aborted: the reply changes no tag */
    op_start_locked(t, t->ops->read);
    c->out_op_id = t->op_id;
    abort_locked(t->id);
    CHECK(handle_reply(c, frame) == PLCTAG_STATUS_OK);
    CHECK(c->out_op_id == 0 && t->op == NULL && t->last_rc == PLCTAG_ERR_ABORT);

    /* aborted, then a new read: the reply is the old one's, so the new read stays in progress */
    op_start_locked(t, t->ops->read);
    c->out_op_id = t->op_id;
    abort_locked(t->id);
    op_start_locked(t, t->ops->read);
    CHECK(handle_reply(c, frame) == PLCTAG_STATUS_OK);
    CHECK(c->out_op_id == 0 && t->op == t->ops->read);

    /* a wrong sequence number fails the reply, which fails the connection; nothing else changes */
    c->out_op_id = t->op_id;
    c->seq++;
    CHECK(handle_reply(c, frame) == PLCTAG_ERR_BAD_REPLY);
    CHECK(c->out_op_id == t->op_id && t->op == t->ops->read);

    /* and a reply with nothing out */
    c->out_op_id = 0;
    c->seq--;
    CHECK(handle_reply(c, frame) == PLCTAG_ERR_BAD_REPLY);

    tags_clear();
    conn_free(c);
}


/* U15: send order; U21: a write too large for tx ends with PLCTAG_ERR_TOO_LARGE and sends nothing */
static void test_u15_send_order(void)
{
    conn_t *a = conn_new();
    conn_t *b = conn_new();
    uint64_t ids[3] = {7, 3, 9};
    tag_t *picked = NULL;
    tag_t *t = NULL;

    CHECK(a && b);

    for(size_t i = 0; i < 3; i++) {
        t = io_tag((int32_t)(100 + i), G_TAG, a, 4);

        t->op = t->ops->read;
        t->op_id = ids[i];
        if(ids[i] == 3) { picked = t; }
    }

    t = io_tag(103, G_TAG, b, 4); /* older, but on b */
    t->op = t->ops->read;
    t->op_id = 1;
    io_tag(104, G_TAG, a, 4)->op_id = 2; /* older, but no operation */

    send_next_op(a, 1000);
    CHECK(a->out_op_id == 3 && byte_slice_len(a->tx_data) > 0 && a->seq == 1 && a->deadline_ms == 1000 + MVP_REQUEST_TIMEOUT_MS);

    /* U21 */
    a->tx_data = byte_buf_clear(a->tx);
    a->out_op_id = 0;
    a->deadline_ms = 0;
    byte_buf_free(picked->write_buf);
    picked->write_buf = byte_buf_alloc(CIP_CONN_SIZE + 1);
    CHECK(picked->write_buf);
    picked->op = picked->ops->write;
    send_next_op(a, 1000);
    CHECK(picked->op == NULL && picked->last_rc == PLCTAG_ERR_TOO_LARGE);
    CHECK(byte_slice_len(a->tx_data) == 0 && a->out_op_id == 0 && a->deadline_ms == 0);

    tags_clear();
    conn_free(a);
    conn_free(b);
}


/* U16: setup steps and conn_fail(), through the IO pass against a stand-in PLC on loopback; U13 through it */
static void test_u16_setup(void)
{
    uint8_t buf[MVP_FRAME_MAX];
    char attrs[160];
    struct sockaddr_in addr;
    socklen_t addr_len = (socklen_t)sizeof(addr);
    sock_t listener = socket(AF_INET, SOCK_STREAM, 0);
    sock_t plc = SOCK_INVALID;
    conn_t *c_new = conn_new();
    conn_t *c = NULL;
    tag_t *t = NULL;
    debug_level_t level = debug_get_level();

    /* conn_fail() logs at WARN; each failure here is on purpose */
    debug_set_level(DEBUG_ERROR);

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(listener != SOCK_INVALID && c_new);
    CHECK(bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(listener, 4) == 0);
    CHECK(getsockname(listener, (struct sockaddr *)&addr, &addr_len) == 0);
    snprintf(attrs, sizeof(attrs), "protocol=ab_eip&gateway=127.0.0.1:%u&path=1,0&plc=controllogix&name=TestDINT",
             (unsigned)ntohs(addr.sin_port));

    c = conn_get_locked(attrs, &c_new);
    t = io_tag(110, attrs, c, 0);
    op_start_locked(t, t->ops->create);

    /* good replies: up exactly at CONN_STEP_COUNT, then the create's read goes out and completes */
    plc = setup_all(c, listener);
    CHECK(plc_recv(plc, buf, sizeof(buf)) > 0 && c->out_op_id == t->op_id);
    plc_reply(plc, "07_read_tag_reply", c);
    for(int32_t i = 0; i < 200 && t->op; i++) { io_pass(); }
    CHECK(t->op == NULL && t->last_rc == PLCTAG_STATUS_OK && t->data && t->data->len == 4);

    /* a read whose request is out when the PLC closes: it stays in progress */
    op_start_locked(t, t->ops->read);
    CHECK(plc_recv(plc, buf, sizeof(buf)) > 0 && c->out_op_id == t->op_id);
    sock_close(plc);
    c->retry_at_ms = 0;
    pass_until_failed(c);
    check_failed(c, t);

    /* the register step gets the wrong reply */
    plc = setup_to_register(c, listener);
    plc_reply(plc, "02_forward_open_reply", NULL);
    pass_until_failed(c);
    check_failed(c, t);
    sock_close(plc);

    /* the forward open step gets the wrong reply */
    plc = setup_to_register(c, listener);
    plc_reply(plc, "01_register_session_reply", NULL);
    CHECK(plc_recv(plc, buf, sizeof(buf)) > 0 && c->step == 2);
    plc_reply(plc, "01_register_session_reply", NULL);
    pass_until_failed(c);
    check_failed(c, t);
    sock_close(plc);

    /* no reply by the deadline */
    plc = setup_to_register(c, listener);
    c->deadline_ms = 1;
    pass_until_failed(c);
    check_failed(c, t);
    sock_close(plc);

    /* after the reconnect, the read is sent again and completes */
    plc = setup_all(c, listener);
    CHECK(plc_recv(plc, buf, sizeof(buf)) > 0 && c->out_op_id == t->op_id);
    plc_reply(plc, "07_read_tag_reply", c);
    for(int32_t i = 0; i < 200 && t->op; i++) { io_pass(); }
    CHECK(t->op == NULL && t->last_rc == PLCTAG_STATUS_OK);
    sock_close(plc);

    /* the connect itself fails: nothing listens */
    sock_close(listener);
    op_start_locked(t, t->ops->read);
    for(int32_t i = 0; i < 200 && c->sock != SOCK_INVALID; i++) { io_pass(); }
    c->retry_at_ms = 0;
    pass_until_failed(c);
    check_failed(c, t);

    debug_set_level((int32_t)level);
    tags_clear();
    io_close_all_locked();
}


/* U30: byte orders, the encoding checks, strings and write padding (encoding.c, cip_encode_write) */
static void test_u30_data_encoding(void)
{
    static const char *logix = "str_is_counted=1&str_is_fixed_length=1&str_count_word_bytes=4&str_max_capacity=82"
                               "&str_total_length=88&str_pad_bytes=2";
    static uint8_t space[MVP_FRAME_MAX];
    static const uint8_t dint_type[2] = {0xC4, 0x00};
    uint8_t order[ENC_ORDER_MAX];
    uint8_t data[200];
    uint8_t three[3] = {1, 2, 3};
    static const uint8_t swapped[6] = {2, 0, 'b', 'a', 'c', 'd'};
    char buf[100];
    enc_string_t str;
    byte_slice_t d = byte_slice_make(data, (int32_t)sizeof(data));
    byte_slice_t out = byte_slice_make(space, (int32_t)sizeof(space));
    int32_t plain = 0;

    /* identity by default; "3210" is big-endian */
    enc_order("", "", ATTR_INT32_BYTE_ORDER, 4, order);
    CHECK(order[0] == 0 && order[3] == 3);
    enc_write_uint(data, 4, order, 0x01020304);
    CHECK(data[0] == 4 && data[3] == 1 && enc_read_uint(data, 4, order) == 0x01020304);
    enc_order("int32_byte_order=3210", "", ATTR_INT32_BYTE_ORDER, 4, order);
    enc_write_uint(data, 4, order, 0x01020304);
    CHECK(data[0] == 1 && data[3] == 4 && enc_read_uint(data, 4, order) == 0x01020304);
    enc_order("int16_byte_order=10", "", ATTR_INT16_BYTE_ORDER, 2, order);
    enc_write_uint(data, 2, order, 0x0102);
    CHECK(data[0] == 1 && data[1] == 2);

    /* the checks at create; the user's value wins over the protocol's */
    CHECK(enc_check("", logix) == PLCTAG_STATUS_OK);
    CHECK(enc_check("int32_byte_order=3201", "") == PLCTAG_STATUS_OK);
    CHECK(enc_check("int32_byte_order=3200", "") == PLCTAG_ERR_BAD_PARAM);
    CHECK(enc_check("int64_byte_order=01234568", "") == PLCTAG_ERR_BAD_PARAM);
    CHECK(enc_check("write_pad_alignment_bytes=3", "") == PLCTAG_ERR_BAD_PARAM);
    CHECK(enc_check("str_count_word_bytes=3", logix) == PLCTAG_ERR_BAD_PARAM);
    CHECK(enc_check("str_total_length=80", logix) == PLCTAG_ERR_BAD_PARAM);
    CHECK(enc_check("str_is_counted=1", "") == PLCTAG_ERR_BAD_PARAM);
    CHECK(enc_get_int("str_max_capacity=10", logix, ATTR_STR_MAX_CAPACITY) == 10);
    CHECK(enc_get_int("", logix, ATTR_STR_MAX_CAPACITY) == 82);

    /* a Logix STRING: a 4-byte count, 82 characters, 2 pad bytes */
    memset(data, 0xFF, sizeof(data));
    enc_string("", logix, &str);
    CHECK(enc_str_set(&str, d, 0, "abc") == PLCTAG_STATUS_OK);
    CHECK(data[0] == 3 && data[1] == 0 && data[4] == 'a' && data[6] == 'c' && data[7] == 0);
    CHECK(enc_str_length(&str, d, 0) == 3 && enc_str_capacity(&str, d, 0) == 82);
    CHECK(enc_str_total_length(&str, d, 0) == 88);
    CHECK(enc_str_get(&str, d, 0, buf, 3) == PLCTAG_STATUS_OK && strcmp(buf, "ab") == 0);
    CHECK(enc_str_get(&str, d, 150, buf, (int32_t)sizeof(buf)) == PLCTAG_ERR_OUT_OF_BOUNDS);
    data[0] = 200;
    CHECK(enc_str_get(&str, d, 0, buf, (int32_t)sizeof(buf)) == PLCTAG_ERR_BAD_DATA);
    CHECK(enc_str_set(&str, d, 0, "abc") == PLCTAG_STATUS_OK);

    /* a zero-terminated string that is not fixed cannot change length; byte swapped pairs */
    memcpy(data, "hello", 6);
    enc_string("str_is_zero_terminated=1", "", &str);
    CHECK(enc_str_length(&str, d, 0) == 5);
    CHECK(enc_str_set(&str, d, 0, "HELLO") == PLCTAG_STATUS_OK && memcmp(data, "HELLO", 6) == 0);
    CHECK(enc_str_set(&str, d, 0, "hi") == PLCTAG_ERR_NOT_ALLOWED);
    memcpy(data, swapped, sizeof(swapped));
    enc_string("str_is_counted=1&str_count_word_bytes=2&str_is_byte_swapped=1", "", &str);
    CHECK(enc_str_get(&str, d, 0, buf, (int32_t)sizeof(buf)) == PLCTAG_STATUS_OK && strcmp(buf, "ab") == 0);

    /* write padding: 3 data bytes go out as 4 */
    plain = byte_slice_len(byte_slice_used(out, cip_encode_write(out, 1, 2, 3, "name=T", byte_slice_make((uint8_t *)dint_type, 2),
                                                                  byte_slice_make(three, 3))));
    CHECK(plain > 0);
    out = byte_slice_used(out, cip_encode_write(out, 1, 2, 3, "name=T&write_pad_alignment_bytes=4",
                                                 byte_slice_make((uint8_t *)dint_type, 2), byte_slice_make(three, 3)));
    CHECK(byte_slice_len(out) == plain + 1 && byte_slice_get_data(out)[plain] == 0);
}


/* U31: the integer accessors that return a status */
static void test_u31_int_ex(void)
{
    uint8_t raw[8];
    uint64_t u = 0;
    int64_t i = 0;
    tag_t *t = test_tag(70, false, 8);

    byte_buf_free(t->attrs);
    t->attrs = byte_buf_from_str("name=x&int32_byte_order=1032");
    CHECK(t->attrs);

    /* each size, both ways, signed values sign-extended */
    CHECK(plc_tag_set_uint_ex(70, 0, 8, PLCTAG_BYTE_ORDER_TAG, 0xfe) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_uint_ex(70, 0, 8, PLCTAG_BYTE_ORDER_TAG, &u) == PLCTAG_STATUS_OK && u == 0xfe);
    CHECK(plc_tag_get_int_ex(70, 0, 8, PLCTAG_BYTE_ORDER_BIG, &i) == PLCTAG_STATUS_OK && i == -2);
    CHECK(plc_tag_set_int_ex(70, 0, 16, PLCTAG_BYTE_ORDER_BIG, -2) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_raw_bytes(70, 0, raw, 2) == PLCTAG_STATUS_OK && raw[0] == 0xff && raw[1] == 0xfe);
    CHECK(plc_tag_get_uint_ex(70, 0, 16, PLCTAG_BYTE_ORDER_LITTLE, &u) == PLCTAG_STATUS_OK && u == 0xfeff);
    CHECK(plc_tag_get_int_ex(70, 0, 16, PLCTAG_BYTE_ORDER_BIG, &i) == PLCTAG_STATUS_OK && i == -2);
    CHECK(plc_tag_set_uint_ex(70, 0, 64, PLCTAG_BYTE_ORDER_BIG, 0x0102030405060708ull) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_raw_bytes(70, 0, raw, 8) == PLCTAG_STATUS_OK && raw[0] == 1 && raw[7] == 8);
    CHECK(plc_tag_get_uint_ex(70, 0, 64, PLCTAG_BYTE_ORDER_LITTLE, &u) == PLCTAG_STATUS_OK && u == 0x0807060504030201ull);
    CHECK(plc_tag_set_int_ex(70, 0, 64, PLCTAG_BYTE_ORDER_LITTLE, INT64_MIN) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_int_ex(70, 0, 64, PLCTAG_BYTE_ORDER_LITTLE, &i) == PLCTAG_STATUS_OK && i == INT64_MIN);

    /* TAG uses the tag's order: int32_byte_order=1032 */
    CHECK(plc_tag_set_uint_ex(70, 0, 32, PLCTAG_BYTE_ORDER_TAG, 0x01020304u) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_raw_bytes(70, 0, raw, 4) == PLCTAG_STATUS_OK);
    CHECK(raw[0] == 3 && raw[1] == 4 && raw[2] == 1 && raw[3] == 2);
    CHECK(plc_tag_get_uint_ex(70, 0, 32, PLCTAG_BYTE_ORDER_TAG, &u) == PLCTAG_STATUS_OK && u == 0x01020304u);
    CHECK(plc_tag_get_uint32(70, 0) == 0x01020304u);

    /* limits of each size */
    CHECK(plc_tag_set_uint_ex(70, 0, 8, PLCTAG_BYTE_ORDER_TAG, 0x100) == PLCTAG_ERR_TOO_LARGE);
    CHECK(plc_tag_set_int_ex(70, 0, 8, PLCTAG_BYTE_ORDER_TAG, 128) == PLCTAG_ERR_TOO_LARGE);
    CHECK(plc_tag_set_int_ex(70, 0, 8, PLCTAG_BYTE_ORDER_TAG, -129) == PLCTAG_ERR_TOO_LARGE);
    CHECK(plc_tag_set_int_ex(70, 0, 32, PLCTAG_BYTE_ORDER_TAG, INT32_MIN) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_int_ex(70, 0, 32, PLCTAG_BYTE_ORDER_TAG, &i) == PLCTAG_STATUS_OK && i == INT32_MIN);
    CHECK(plc_tag_set_uint_ex(70, 0, 32, PLCTAG_BYTE_ORDER_TAG, 0x100000000ull) == PLCTAG_ERR_TOO_LARGE);
    CHECK(plc_tag_set_uint_ex(70, 0, 64, PLCTAG_BYTE_ORDER_TAG, UINT64_MAX) == PLCTAG_STATUS_OK);

    /* bad arguments; a failure writes nothing to *value */
    u = 7;
    CHECK(plc_tag_get_uint_ex(70, 0, 24, PLCTAG_BYTE_ORDER_TAG, &u) == PLCTAG_ERR_BAD_PARAM && u == 7);
    CHECK(plc_tag_get_uint_ex(70, 0, 8, 3, &u) == PLCTAG_ERR_BAD_PARAM);
    CHECK(plc_tag_set_int_ex(70, 0, 8, -1, 0) == PLCTAG_ERR_BAD_PARAM);
    CHECK(plc_tag_get_int_ex(70, 0, 8, PLCTAG_BYTE_ORDER_TAG, NULL) == PLCTAG_ERR_NULL_PTR);
    CHECK(plc_tag_get_uint_ex(70, 1, 64, PLCTAG_BYTE_ORDER_TAG, &u) == PLCTAG_ERR_OUT_OF_BOUNDS && u == 7);
    CHECK(plc_tag_set_uint_ex(70, -1, 8, PLCTAG_BYTE_ORDER_TAG, 0) == PLCTAG_ERR_OUT_OF_BOUNDS);
    CHECK(plc_tag_get_uint_ex(71, 0, 8, PLCTAG_BYTE_ORDER_TAG, &u) == PLCTAG_ERR_NOT_FOUND);
    CHECK(plc_tag_set_uint_ex(0, 0, 8, PLCTAG_BYTE_ORDER_TAG, 0) == PLCTAG_ERR_NOT_FOUND);

    /* they never touch the tag status */
    t->last_rc = PLCTAG_ERR_TIMEOUT;
    CHECK(plc_tag_get_uint_ex(70, 0, 8, PLCTAG_BYTE_ORDER_TAG, &u) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_get_uint_ex(70, 8, 8, PLCTAG_BYTE_ORDER_TAG, &u) == PLCTAG_ERR_OUT_OF_BOUNDS);
    CHECK(plc_tag_set_uint_ex(70, 0, 8, PLCTAG_BYTE_ORDER_TAG, 1) == PLCTAG_STATUS_OK);
    CHECK(plc_tag_status(70) == PLCTAG_ERR_TIMEOUT);

    /* BUSY while an operation is in flight */
    t->op = t->ops->read;
    CHECK(plc_tag_get_int_ex(70, 0, 8, PLCTAG_BYTE_ORDER_TAG, &i) == PLCTAG_ERR_BUSY);
    CHECK(plc_tag_set_int_ex(70, 0, 8, PLCTAG_BYTE_ORDER_TAG, 0) == PLCTAG_ERR_BUSY);
    t->op = NULL;

    tags_clear();
}
