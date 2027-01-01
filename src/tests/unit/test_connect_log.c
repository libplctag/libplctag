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
 * The log names the address of each connect.  Every connection has its own thread, so the text must not be in a
 * buffer that the threads share, as inet_ntoa() has on macOS.  platform.c is compiled in because the release
 * builds leave out the DETAIL lines that this checks.
 */

#undef PLCTAG_COMPILE_DEBUG_LEVEL

#ifdef _WIN32
#    include "../../platform/windows/platform.c"
#else
#    include "../../platform/posix/platform.c"
#endif

#include "mini_mock.h"

#include <stdint.h>
#include <string.h>
#include <utils/atomic_utils.h>
#include <utils/debug.h>

#define NUM_THREADS (4)
#define NUM_CONNECTS (1000)
#define ADDR_PREFIX "127.0.0."

static const char *const addrs[NUM_THREADS] = {"127.0.0.1", "127.0.0.2", "127.0.0.3", "127.0.0.4"};

static atomic_int32_t num_lines;
static atomic_int32_t num_wrong;

static THREAD_LOCAL const char *my_addr = NULL;


/* runs on the thread that logs, so the address must be that thread's. */
static void check_line(int32_t tag_id, int debug_level, const char *message) {
    const char *found = my_addr ? strstr(message, "onnect") : NULL;

    (void)tag_id;
    (void)debug_level;

    found = found ? strstr(found, ADDR_PREFIX) : NULL;

    if(found) {
        atomic_add_int32(&num_lines, 1);

        if(strncmp(found, my_addr, strlen(my_addr)) != 0) {
            if(atomic_add_int32(&num_wrong, 1) < 3) { printf("    %s logged: %s", my_addr, message); }
        }
    }
}


static THREAD_FUNC(connect_thread) {
    sock_p sock = NULL;

    my_addr = (const char *)arg;

    if(socket_create(&sock) == PLCTAG_STATUS_OK) {
        /* nothing has to answer: the address is logged when the connect starts. */
        for(int32_t i = 0; i < NUM_CONNECTS; i++) {
            socket_connect_tcp_start(sock, my_addr, 9);
            socket_close(sock);
        }

        socket_destroy(&sock);
    }

    THREAD_RETURN(0);
}


static void test_each_thread_logs_its_own_address(void **state) {
    thread_p threads[NUM_THREADS] = {0};

    (void)state;

    atomic_init_int32(&num_lines, 0);
    atomic_init_int32(&num_wrong, 0);

    set_debug_level(DEBUG_DETAIL);
    assert_int_equal(debug_register_logger(check_line), PLCTAG_STATUS_OK);

    for(size_t i = 0; i < NUM_THREADS; i++) {
        assert_int_equal(thread_create(&threads[i], connect_thread, 32768, (void *)addrs[i]), PLCTAG_STATUS_OK);
    }

    for(size_t i = 0; i < NUM_THREADS; i++) {
        thread_join(threads[i]);
        thread_destroy(&threads[i]);
    }

    assert_int_equal(debug_unregister_logger(), PLCTAG_STATUS_OK);

    printf("    %d lines with an address, %d with the address of another thread.\n", (int)atomic_get_int32(&num_lines),
           (int)atomic_get_int32(&num_wrong));

    assert_int_equal(atomic_get_int32(&num_lines) >= NUM_THREADS * NUM_CONNECTS, 1);
    assert_int_equal(atomic_get_int32(&num_wrong), 0);
}


int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_each_thread_logs_its_own_address),
    };

    return cmocka_run_group_tests(tests, NULL, NULL);
}
