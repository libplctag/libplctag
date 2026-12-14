#pragma once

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
 * Direct OS calls for the MVP (docs/MVP_architecture.md A26): mutex, condition variable, thread,
 * thread-local storage, memory, time and a 32-bit atomic.  No platform layer.  Also critical_block()
 * (A31) and the per-thread lock flag that catches a second take of the one library mutex (A27).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#ifdef _WIN32
/* keeps windows.h from pulling in winsock.h, which conflicts with the winsock2.h that io.c needs */
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
#    include <windows.h>
#else
#    include <pthread.h>
#    include <stdatomic.h>
#    include <time.h>
#endif

#include <libplctag/lib/libplctag.h>


/* MinGW gcc ignores __declspec(thread) and would share the variable; it has _Thread_local */
#ifdef _MSC_VER
#    define THREAD_LOCAL __declspec(thread)
#else
#    define THREAD_LOCAL _Thread_local
#endif

#define NATIVE_CAT_(a, b) a##b
#define NATIVE_CAT(a, b) NATIVE_CAT_(a, b)
#define LINE_ID(base) NATIVE_CAT(base, __LINE__)


/*
 * critical_block(&m) { ... } else { ... }
 *
 * The first block runs with m locked and unlocks on exit, including by break or continue.  The else block runs
 * if mutex_lock() failed.  Never return or goto out of the first block: that skips the unlock.  Inside an
 * unbraced if, put braces around the whole construct, or an else of the outer if binds to this one.
 */
#define critical_block(m)                                                                                 \
    if(mutex_lock(m) == PLCTAG_STATUS_OK)                                                                 \
        for(bool LINE_ID(cb_held_) = true; LINE_ID(cb_held_); LINE_ID(cb_held_) = false, mutex_unlock(m)) \
            for(bool LINE_ID(cb_body_) = true; LINE_ID(cb_body_); LINE_ID(cb_body_) = false)


#ifdef _WIN32
typedef SRWLOCK mutex_t;
#    define MUTEX_INIT SRWLOCK_INIT

typedef CONDITION_VARIABLE cond_t;

typedef HANDLE thread_t;
typedef LPTHREAD_START_ROUTINE thread_func_t;
#    define THREAD_FUNC(name) static DWORD WINAPI name(LPVOID arg)
#    define THREAD_RETURN return 0

typedef volatile LONG atomic_i32_t;
#else
typedef pthread_mutex_t mutex_t;
#    define MUTEX_INIT PTHREAD_MUTEX_INITIALIZER

typedef pthread_cond_t cond_t;

typedef pthread_t thread_t;
typedef void *(*thread_func_t)(void *arg);
#    define THREAD_FUNC(name) static void *name(void *arg)
#    define THREAD_RETURN return NULL

typedef _Atomic int32_t atomic_i32_t;
#endif


/* true while this thread holds the library mutex; the library has one mutex (A2), so one flag (A27) */
extern THREAD_LOCAL bool lib_lock_held;

/* live allocations made by mem_alloc() and not yet freed; tests read it to find leaks */
extern atomic_i32_t mem_live_count;

/* test hooks (W4): the thread_start() call that counts this down to 0 fails; thread_join() sleeps this long first */
extern atomic_i32_t thread_start_fail_in;
extern atomic_i32_t thread_join_delay_ms;


extern plctag_error_code_t cond_init(cond_t *c);
extern plctag_error_code_t cond_wait_ms(cond_t *c, mutex_t *m, int64_t timeout_ms);
extern void cond_broadcast(cond_t *c);

extern plctag_error_code_t thread_start(thread_t *t, thread_func_t func, void *arg);
extern plctag_error_code_t thread_join(thread_t t);

extern int64_t time_ms(void);
extern void sleep_ms(int64_t ms);

extern uint64_t random_u64(uint64_t upper_bound);


static inline int32_t atomic_i32_load(atomic_i32_t *a)
{
#ifdef _WIN32
    return (int32_t)InterlockedCompareExchange(a, 0, 0);
#else
    return atomic_load(a);
#endif
}

static inline void atomic_i32_store(atomic_i32_t *a, int32_t value)
{
#ifdef _WIN32
    InterlockedExchange(a, (LONG)value);
#else
    atomic_store(a, value);
#endif
}

static inline void atomic_i32_add(atomic_i32_t *a, int32_t delta)
{
#ifdef _WIN32
    InterlockedExchangeAdd(a, (LONG)delta);
#else
    atomic_fetch_add(a, delta);
#endif
}

/* sets *a to desired if it holds expected; true when it did */
static inline bool atomic_i32_cas(atomic_i32_t *a, int32_t expected, int32_t desired)
{
#ifdef _WIN32
    return InterlockedCompareExchange(a, (LONG)desired, (LONG)expected) == (LONG)expected;
#else
    return atomic_compare_exchange_strong(a, &expected, desired);
#endif
}


/* a second take by the same thread returns PLCTAG_ERR_MUTEX_LOCK instead of deadlocking (A27) */
static inline plctag_error_code_t mutex_lock(mutex_t *m)
{
    if(lib_lock_held) { return PLCTAG_ERR_MUTEX_LOCK; }

#ifdef _WIN32
    AcquireSRWLockExclusive(m);
#else
    if(pthread_mutex_lock(m) != 0) { return PLCTAG_ERR_MUTEX_LOCK; }
#endif

    lib_lock_held = true;

    return PLCTAG_STATUS_OK;
}

static inline void mutex_unlock(mutex_t *m)
{
    lib_lock_held = false;

#ifdef _WIN32
    ReleaseSRWLockExclusive(m);
#else
    pthread_mutex_unlock(m);
#endif
}


/* zeroed memory; NULL on failure */
static inline void *mem_alloc(size_t size)
{
    void *p = calloc(1, size);

    if(p) { atomic_i32_add(&mem_live_count, 1); }

    return p;
}

static inline void mem_free(void *p)
{
    if(!p) { return; }

    atomic_i32_add(&mem_live_count, -1);
    free(p);
}

