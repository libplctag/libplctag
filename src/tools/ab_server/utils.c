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

#include "utils.h"
#include <utils/byte_slice.h>
#include "compat.h"
#include "err.h"
#include "plc.h"
#include "log.h"
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>


#if IS_WINDOWS
#    include <windows.h>
#    include <bcrypt.h>
#elif defined(__linux__)
#    include <sys/random.h>
#    include <sys/time.h>
#    include <unistd.h>
#else
#    include <sys/time.h>
#    include <unistd.h>
#endif


/*
 * This contains the utilities used by the test harness.
 */


/*
 * util_sleep_us
 *
 * Sleep for about <us> microseconds and return how long it actually took, on a monotonic
 * clock.  Short sleeps overshoot (macOS nanosleep, the Windows timer tick), so callers that
 * report a delay report the return value, not the request.
 */

#if IS_WINDOWS

int64_t util_sleep_us(int64_t us) {
    LARGE_INTEGER freq;
    LARGE_INTEGER start;
    LARGE_INTEGER end;

    if(us <= 0) { return 0; }

    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);

    /* ponytail: Sleep() has millisecond granularity at best, so round up. */
    Sleep((DWORD)((us + 999) / 1000));

    QueryPerformanceCounter(&end);

    return ((end.QuadPart - start.QuadPart) * 1000000) / freq.QuadPart;
}

#else

int64_t util_sleep_us(int64_t us) {
    struct timespec req;
    struct timespec start;
    struct timespec end;

    if(us <= 0) { return 0; }

    req.tv_sec = (time_t)(us / 1000000);
    req.tv_nsec = (long)((us % 1000000) * 1000);

    clock_gettime(CLOCK_MONOTONIC, &start);

    /* restart after a signal so the delay is not cut short. */
    while(nanosleep(&req, &req) == -1 && errno == EINTR) {}

    clock_gettime(CLOCK_MONOTONIC, &end);

    return ((int64_t)(end.tv_sec - start.tv_sec) * 1000000) + ((int64_t)(end.tv_nsec - start.tv_nsec) / 1000);
}

#endif


/*
 * time_ms
 *
 * Return the current epoch time in milliseconds.
 */

#if IS_WINDOWS
int64_t util_time_us(void) {
    FILETIME ft;
    int64_t res;

    GetSystemTimeAsFileTime(&ft);

    /* calculate time as 100ns increments since Jan 1, 1601. */
    res = (int64_t)(ft.dwLowDateTime) + ((int64_t)(ft.dwHighDateTime) << 32);

    /* get time in microseconds */
    res = res / 10;

    return res;
}

#else


int64_t util_time_us(void) {
    struct timeval tv;

    gettimeofday(&tv, NULL);

    return ((int64_t)tv.tv_sec * 1000000) + (int64_t)tv.tv_usec;
}

#endif

#if IS_WINDOWS
void system_yield(void) { SwitchToThread(); }
#else
#    include <sched.h>
void system_yield(void) { sched_yield(); }
#endif

#define COLUMNS (size_t)(10)

/* hex rows; each row starts with its offset in the parent buffer */
void log_byte_slice_impl_func(const char *func, int32_t line, log_level_t lvl, byte_slice_t s) {
    const uint8_t *data = byte_slice_get_data(s);
    int32_t len = byte_slice_len(s);
    char row_buf[300]; /* MAGIC */

    if(byte_slice_has_error(s)) {
        log_impl(func, line, lvl, "Slice has error %d at offset %d", byte_slice_get_error(s), s.start);
        return;
    }

    for(int32_t row = 0; row < len; row += (int32_t)COLUMNS) {
        size_t used = (size_t)snprintf(row_buf, sizeof(row_buf), "%05d", s.start + row);

        for(int32_t column = row; column < len && column < row + (int32_t)COLUMNS; column++) {
            used += (size_t)snprintf(&row_buf[used], sizeof(row_buf) - used, " %02x", data[column]);
        }

        /* use the caller's function and line number */
        log_impl(func, line, lvl, "%s", row_buf);
    }
}


/* a random value in [0, upper_bound) from the OS's 64-bit source; the clock, hashed, if that source fails */
uint64_t random_u64(uint64_t upper_bound)
{
    uint64_t value = 0;
    bool ok = false;

    if(upper_bound == 0) { return 0; }

#if IS_WINDOWS
    ok = (BCryptGenRandom(NULL, (PUCHAR)&value, sizeof(value), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0);
#elif defined(__linux__)
    ok = (getrandom(&value, sizeof(value), GRND_NONBLOCK) == (int64_t)sizeof(value));
#else
    arc4random_buf(&value, sizeof(value));
    ok = true;
#endif

    if(!ok) {
        value = (uint64_t)util_time_us() + UINT64_C(0x9E3779B97F4A7C15);
        value = (value ^ (value >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
        value = (value ^ (value >> 27)) * UINT64_C(0x94D049BB133111EB);
        value = value ^ (value >> 31);
    }

    return value % upper_bound;
}
