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
 * A tag destroyed while one thread holds its plc_tag_lock() and another waits for it.
 *
 * The holder can no longer unlock it: plc_tag_unlock() does not find the tag.  The waiter
 * must not wait for ever; it returns PLCTAG_ERR_NOT_FOUND once the tag is gone.  Checked with
 * the destroy coming from plc_tag_destroy() on a third thread, and from plc_tag_shutdown().
 *
 * Before that: the lock is recursive, only its owner can unlock it, and it passes to the waiter
 * at the last unlock.
 *
 * A waiter still stuck after WAIT_MS is reported and the test stops.  Nothing here needs a PLC.
 */

#include "compat_utils.h"
#include <libplctag/lib/libplctag.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>


#define REQUIRED_VERSION 2, 7, 4

#define SYSTEM_TAG "protocol=system&name=version"

#define WAIT_MS (10000)


static int failures = 0;

static void check(bool ok, const char *what) {
    printf("  %s: %s\n", ok ? "ok  " : "FAIL", what);
    if(!ok) { failures++; }
}


static int32_t the_tag = 0;
static compat_atomic_int32_t waiter_started = {0};
static compat_atomic_int32_t waiter_done = {0};
static compat_atomic_int32_t waiter_rc = {0};


static void *waiter(void *arg) {
    (void)arg;

    compat_atomic_store_int32(&waiter_started, 1);
    compat_atomic_store_int32(&waiter_rc, plc_tag_lock(the_tag));
    compat_atomic_store_int32(&waiter_done, 1);

    return NULL;
}


static void *destroyer(void *arg) {
    (void)arg;

    plc_tag_destroy(the_tag);

    return NULL;
}


/* unlocks a tag another thread holds, locks it once that thread is done, and unlocks it. */
static void *next_owner(void *arg) {
    (void)arg;

    check(plc_tag_unlock(the_tag) == PLCTAG_ERR_MUTEX_UNLOCK, "another thread cannot unlock it");
    compat_atomic_store_int32(&waiter_started, 1);
    compat_atomic_store_int32(&waiter_rc, plc_tag_lock(the_tag));
    compat_atomic_store_int32(&waiter_done, 1);
    check(plc_tag_unlock(the_tag) == PLCTAG_STATUS_OK, "the new owner unlocks it");

    return NULL;
}


static void test_owner(void) {
    compat_thread_t thread;

    printf("a lock taken twice passes to the waiting thread at the second unlock\n");

    the_tag = plc_tag_create(SYSTEM_TAG, 1000);
    check(the_tag > 0, "system tag created");
    if(the_tag <= 0) { return; }

    check(plc_tag_unlock(the_tag) == PLCTAG_ERR_MUTEX_UNLOCK, "a tag that is not locked cannot be unlocked");
    check(plc_tag_lock(the_tag) == PLCTAG_STATUS_OK, "this thread locks it");
    check(plc_tag_lock(the_tag) == PLCTAG_STATUS_OK, "this thread locks it again");

    compat_thread_create(&thread, next_owner, NULL);
    while(!compat_atomic_load_int32(&waiter_started)) { compat_sleep_ms(1, NULL); }

    check(plc_tag_unlock(the_tag) == PLCTAG_STATUS_OK, "the first unlock");
    compat_sleep_ms(100, NULL);
    check(!compat_atomic_load_int32(&waiter_done), "the other thread still waits");
    check(plc_tag_unlock(the_tag) == PLCTAG_STATUS_OK, "the second unlock");

    compat_thread_join(thread, NULL);
    check(compat_atomic_load_int32(&waiter_rc) == PLCTAG_STATUS_OK, "the other thread got the lock");
    check(plc_tag_unlock(the_tag) == PLCTAG_ERR_MUTEX_UNLOCK, "this thread no longer holds it");

    plc_tag_destroy(the_tag);
}


static void run(bool by_shutdown) {
    compat_thread_t wait_thread;
    compat_thread_t destroy_thread;
    int64_t end = 0;

    printf("locked tag destroyed by %s while another thread waits to lock it\n", by_shutdown ? "plc_tag_shutdown()" : "plc_tag_destroy() on a third thread");

    compat_atomic_store_int32(&waiter_started, 0);
    compat_atomic_store_int32(&waiter_done, 0);
    compat_atomic_store_int32(&waiter_rc, PLCTAG_STATUS_OK);

    the_tag = plc_tag_create(SYSTEM_TAG, 1000);
    check(the_tag > 0, "system tag created");
    if(the_tag <= 0) { return; }

    check(plc_tag_lock(the_tag) == PLCTAG_STATUS_OK, "this thread locks it");

    compat_thread_create(&wait_thread, waiter, NULL);
    while(!compat_atomic_load_int32(&waiter_started)) { compat_sleep_ms(1, NULL); }

    /* let the waiter get into its retry loop. */
    compat_sleep_ms(100, NULL);
    check(!compat_atomic_load_int32(&waiter_done), "the other thread waits for the lock");

    if(by_shutdown) {
        check(plc_tag_shutdown() == PLCTAG_STATUS_OK, "plc_tag_shutdown()");
    } else {
        compat_thread_create(&destroy_thread, destroyer, NULL);
        compat_thread_join(destroy_thread, NULL);
    }

    end = compat_time_ms() + WAIT_MS;
    while(!compat_atomic_load_int32(&waiter_done) && compat_time_ms() < end) { compat_sleep_ms(5, NULL); }

    if(!compat_atomic_load_int32(&waiter_done)) {
        printf("  FAIL: the waiting plc_tag_lock() still has not returned after %d ms\n", WAIT_MS);
        fflush(stdout);
        _Exit(1); /* the waiter cannot be joined, and exit() would run the library's at-exit shutdown. */
    }

    compat_thread_join(wait_thread, NULL);

    check(compat_atomic_load_int32(&waiter_rc) == PLCTAG_ERR_NOT_FOUND, "the waiting plc_tag_lock() returned PLCTAG_ERR_NOT_FOUND");
    check(plc_tag_unlock(the_tag) == PLCTAG_ERR_NOT_FOUND, "this thread's plc_tag_unlock() returns PLCTAG_ERR_NOT_FOUND");
}


int main(void) {
    if(plc_tag_check_lib_version(REQUIRED_VERSION) != PLCTAG_STATUS_OK) {
        fprintf(stderr, "Required compatible library version %d.%d.%d not available!\n", REQUIRED_VERSION);
        return 1;
    }

    test_owner();
    run(false);
    run(true);

    printf("%s\n", failures ? "FAILED" : "PASSED");

    return failures ? 1 : 0;
}
