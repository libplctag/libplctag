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
 * The parts of native.h that are more than a few lines, and the definitions of its two shared variables.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#if defined(_WIN32)
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
#    include <windows.h> /* bcrypt.h needs its types */
#    include <bcrypt.h>
#elif defined(__linux__)
#    include <sys/random.h>
#endif

#include <utils/native.h>
#include <libplctag/lib/libplctag.h>


THREAD_LOCAL bool lib_lock_held = false;
atomic_i32_t mem_live_count = 0;
atomic_i32_t thread_start_fail_in = 0;
atomic_i32_t thread_join_delay_ms = 0;


/*
 * Waits use a monotonic clock, so a change of the wall clock cannot stretch or cut a timeout.  Linux and BSD
 * set CLOCK_MONOTONIC on the condition variable; macOS has no such attribute and waits for a relative time
 * instead; Windows waits for a relative time.
 */
extern plctag_error_code_t cond_init(cond_t *c)
{
#if defined(_WIN32)
    InitializeConditionVariable(c);
    return PLCTAG_STATUS_OK;
#elif defined(__APPLE__)
    if(pthread_cond_init(c, NULL) != 0) { return PLCTAG_ERR_CREATE; }
    return PLCTAG_STATUS_OK;
#else
    pthread_condattr_t attr;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    if(pthread_condattr_init(&attr) != 0) { return PLCTAG_ERR_CREATE; }

    if(pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) != 0 || pthread_cond_init(c, &attr) != 0) {
        rc = PLCTAG_ERR_CREATE;
    }

    pthread_condattr_destroy(&attr);

    return rc;
#endif
}


/* PLCTAG_STATUS_OK when woken (or spuriously), PLCTAG_ERR_TIMEOUT when timeout_ms passed */
extern plctag_error_code_t cond_wait_ms(cond_t *c, mutex_t *m, int64_t timeout_ms)
{
    if(timeout_ms < 0) { timeout_ms = 0; }

#if defined(_WIN32)
    if(SleepConditionVariableSRW(c, m, (DWORD)timeout_ms, 0)) { return PLCTAG_STATUS_OK; }
    if(GetLastError() == ERROR_TIMEOUT) { return PLCTAG_ERR_TIMEOUT; }
    return PLCTAG_ERR_MUTEX_LOCK;
#else
    struct timespec ts;
    int rc;

#    if defined(__APPLE__)
    ts.tv_sec = (time_t)(timeout_ms / 1000);
    ts.tv_nsec = (long)((timeout_ms % 1000) * 1000000);
    rc = pthread_cond_timedwait_relative_np(c, m, &ts);
#    else
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += (time_t)(timeout_ms / 1000);
    ts.tv_nsec += (long)((timeout_ms % 1000) * 1000000);
    if(ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    rc = pthread_cond_timedwait(c, m, &ts);
#    endif

    if(rc == 0) { return PLCTAG_STATUS_OK; }
    if(rc == ETIMEDOUT) { return PLCTAG_ERR_TIMEOUT; }
    return PLCTAG_ERR_MUTEX_LOCK;
#endif
}


extern void cond_broadcast(cond_t *c)
{
#ifdef _WIN32
    WakeAllConditionVariable(c);
#else
    pthread_cond_broadcast(c);
#endif
}


extern plctag_error_code_t thread_start(thread_t *t, thread_func_t func, void *arg)
{
    if(atomic_i32_load(&thread_start_fail_in) > 0) {
        atomic_i32_add(&thread_start_fail_in, -1);
        if(atomic_i32_load(&thread_start_fail_in) == 0) { return PLCTAG_ERR_THREAD_CREATE; }
    }

#ifdef _WIN32
    *t = CreateThread(NULL, 0, func, arg, 0, NULL);
    if(*t == NULL) { return PLCTAG_ERR_THREAD_CREATE; }
#else
    if(pthread_create(t, NULL, func, arg) != 0) { return PLCTAG_ERR_THREAD_CREATE; }
#endif

    return PLCTAG_STATUS_OK;
}


extern plctag_error_code_t thread_join(thread_t t)
{
    sleep_ms(atomic_i32_load(&thread_join_delay_ms));

#ifdef _WIN32
    DWORD rc = WaitForSingleObject(t, INFINITE);

    CloseHandle(t);
    if(rc != WAIT_OBJECT_0) { return PLCTAG_ERR_THREAD_JOIN; }
#else
    if(pthread_join(t, NULL) != 0) { return PLCTAG_ERR_THREAD_JOIN; }
#endif

    return PLCTAG_STATUS_OK;
}


/* monotonic milliseconds from an arbitrary start */
extern int64_t time_ms(void)
{
#ifdef _WIN32
    return (int64_t)GetTickCount64();
#else
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);

    return ((int64_t)ts.tv_sec * 1000) + ((int64_t)ts.tv_nsec / 1000000);
#endif
}


extern void sleep_ms(int64_t ms)
{
    if(ms <= 0) { return; }

#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts;

    ts.tv_sec = (time_t)(ms / 1000);
    ts.tv_nsec = (long)((ms % 1000) * 1000000);
    while(nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
#endif
}


/*
 * A random value in [0, upper_bound), from the OS's 64-bit random source; 0 when upper_bound is 0.  If the source
 * fails (Linux before its pool is ready, a BCrypt error), the clock mixed by a 64-bit hash is used instead.
 */
extern uint64_t random_u64(uint64_t upper_bound)
{
    uint64_t value = 0;
    bool ok = false;

    if(upper_bound == 0) { return 0; }

#if defined(_WIN32)
    ok = (BCryptGenRandom(NULL, (PUCHAR)&value, sizeof(value), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0);
#elif defined(__linux__)
    ok = (getrandom(&value, sizeof(value), GRND_NONBLOCK) == (int64_t)sizeof(value));
#else
    arc4random_buf(&value, sizeof(value));
    ok = true;
#endif

    if(!ok) {
        /* splitmix64 finalizer */
        value = (uint64_t)time_ms() + UINT64_C(0x9E3779B97F4A7C15);
        value = (value ^ (value >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
        value = (value ^ (value >> 27)) * UINT64_C(0x94D049BB133111EB);
        value = value ^ (value >> 31);
    }

    return value % upper_bound;
}
