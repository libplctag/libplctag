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

#include <utils/bytes.h>
#include <utils/debug.h>
#include <libplctag/lib/libplctag.h>
#include <libplctag/lib/mvp_limits.h>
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


static void test_u24_bytes(void);
static void test_u26_logging(void);
static void test_u27_critical_block(void);
static void test_u29_frame(void);

static FILE *log_capture_start(void);
static size_t log_capture_lines(FILE *f, char lines[][TEST_LINE_MAX], size_t max_lines);
THREAD_FUNC(log_from_io_thread);
THREAD_FUNC(take_lock_and_signal);


extern int main(void)
{
    test_u24_bytes();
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
