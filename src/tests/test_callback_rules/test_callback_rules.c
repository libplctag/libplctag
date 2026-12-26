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
 * What the library refuses from inside a callback, so that a callback cannot hang it.
 *
 * 1. plc_tag_shutdown() from a tag callback returns PLCTAG_ERR_NOT_ALLOWED.  Checked from a
 *    callback on the application thread (a system tag read) and from one on a library thread
 *    (the connection status events of an @connection tag that cannot connect).  Shutdown joins the library's
 *    threads, and a thread cannot wait for itself.
 *
 * 2. A logger callback that calls the library while another thread unregisters the logger.
 *    Unregister holds the logger lock while it waits for callbacks in flight to return; the
 *    library call logs, and a log line takes that lock.  Without the fix the two wait on
 *    each other for ever.  The callback also checks that unregister, register and shutdown
 *    are refused from inside it.
 *
 * 3. Anything that would wait is refused in a callback with PLCTAG_ERR_NOT_ALLOWED: a create,
 *    read or write with a timeout, and plc_tag_lock().  The same calls with no timeout work.
 *
 * 4. A negative timeout to create, create_ex, read or write returns PLCTAG_ERR_BAD_PARAM.
 *
 * A deadlock shows up as the watchdog firing, not as a hung test.  Nothing here needs a PLC.
 */

#include "compat_utils.h"
#include <libplctag/lib/libplctag.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#define REQUIRED_VERSION 2, 7, 4

#define SYSTEM_TAG "protocol=system&name=version"

/* cannot connect: the tag tickler thread delivers its connection status events. */
#define UNREACHABLE_CONN_TAG "protocol=ab-eip&gateway=127.0.0.1:1&path=1,0&plc=ControlLogix&name=@connection"

#define WAIT_MS (10000)


static int failures = 0;

static void check(bool ok, const char *what) {
    printf("  %s: %s\n", ok ? "ok  " : "FAIL", what);
    if(!ok) { failures++; }
}


/* wait for *flag to become non-zero, or give up after WAIT_MS. */
static bool wait_for(compat_atomic_int32_t *flag) {
    int64_t end = compat_time_ms() + WAIT_MS;

    while(compat_atomic_load_int32(flag) == 0) {
        if(compat_time_ms() > end) { return false; }
        compat_sleep_ms(5, NULL);
    }

    return true;
}


/*************************************************************************************************
 * 1. shutdown from a tag callback
 *************************************************************************************************/

static compat_atomic_int32_t main_in_api = {0};
static compat_atomic_int32_t shutdown_tried = {0};
static compat_atomic_int32_t shutdown_rc = {0};


static void shutdown_callback(int32_t tag_id, int event, int status, void *userdata) {
    (void)tag_id;
    (void)status;
    bool want_library_thread = (userdata != NULL);

    if(event == PLCTAG_EVENT_DESTROYED) { return; }

    /* the library-thread case skips the events the main thread's own create delivers. */
    if(want_library_thread && compat_atomic_load_int32(&main_in_api)) { return; }

    if(compat_atomic_load_int32(&shutdown_tried)) { return; }

    compat_atomic_store_int32(&shutdown_rc, plc_tag_shutdown());
    compat_atomic_store_int32(&shutdown_tried, 1);
}


static void test_shutdown_from_app_thread_callback(void) {
    int32_t tag = 0;

    printf("shutdown from a tag callback on the application thread\n");

    compat_atomic_store_int32(&shutdown_tried, 0);
    compat_atomic_store_int32(&shutdown_rc, PLCTAG_STATUS_OK);

    tag = plc_tag_create_ex(SYSTEM_TAG, shutdown_callback, NULL, 1000);
    check(tag > 0, "system tag created");
    if(tag <= 0) { return; }

    /* the read's events are delivered on this thread. */
    plc_tag_read(tag, 1000);

    check(compat_atomic_load_int32(&shutdown_tried) != 0, "the callback ran");
    check(compat_atomic_load_int32(&shutdown_rc) == PLCTAG_ERR_NOT_ALLOWED, "plc_tag_shutdown() refused with PLCTAG_ERR_NOT_ALLOWED");
    check(plc_tag_status(tag) != PLCTAG_ERR_NOT_FOUND, "the tag is still there");

    plc_tag_destroy(tag);
}


static void test_shutdown_from_library_thread_callback(void) {
    int32_t tag = 0;

    printf("shutdown from a tag callback on a library thread\n");

    compat_atomic_store_int32(&shutdown_tried, 0);
    compat_atomic_store_int32(&shutdown_rc, PLCTAG_STATUS_OK);

    compat_atomic_store_int32(&main_in_api, 1);
    tag = plc_tag_create_ex(UNREACHABLE_CONN_TAG, shutdown_callback, (void *)1, 0);
    compat_atomic_store_int32(&main_in_api, 0);

    check(tag > 0, "@connection tag to an unreachable gateway created");
    if(tag <= 0) { return; }

    /* this thread now only sleeps, so any callback from here on is on a library thread. */
    check(wait_for(&shutdown_tried), "a callback ran on a library thread, and plc_tag_shutdown() in it returned");
    check(compat_atomic_load_int32(&shutdown_rc) == PLCTAG_ERR_NOT_ALLOWED, "plc_tag_shutdown() refused with PLCTAG_ERR_NOT_ALLOWED");
    check(plc_tag_status(tag) != PLCTAG_ERR_NOT_FOUND, "the tag is still there");

    plc_tag_destroy(tag);
}


/*************************************************************************************************
 * 3. waiting calls from a tag callback
 *************************************************************************************************/

static int32_t other_tag = 0;
static compat_atomic_int32_t waits_tried = {0};
static compat_atomic_int32_t rc_read_wait = {0};
static compat_atomic_int32_t rc_write_wait = {0};
static compat_atomic_int32_t rc_create_wait = {0};
static compat_atomic_int32_t rc_lock = {0};
static compat_atomic_int32_t rc_read_nowait = {0};
static compat_atomic_int32_t id_create_nowait = {0};


static void waiting_calls_callback(int32_t tag_id, int event, int status, void *userdata) {
    (void)tag_id;
    (void)status;
    (void)userdata;

    if(event != PLCTAG_EVENT_READ_COMPLETED || compat_atomic_load_int32(&waits_tried)) { return; }

    compat_atomic_store_int32(&rc_read_wait, plc_tag_read(other_tag, 1000));
    compat_atomic_store_int32(&rc_write_wait, plc_tag_write(other_tag, 1000));
    compat_atomic_store_int32(&rc_create_wait, plc_tag_create(SYSTEM_TAG, 1000));
    compat_atomic_store_int32(&rc_lock, plc_tag_lock(other_tag));
    compat_atomic_store_int32(&rc_read_nowait, plc_tag_read(other_tag, 0));
    compat_atomic_store_int32(&id_create_nowait, plc_tag_create(SYSTEM_TAG, 0));

    compat_atomic_store_int32(&waits_tried, 1);
}


static void test_waiting_calls_from_callback(void) {
    int32_t tag = 0;
    int32_t created = 0;

    printf("calls that wait, from a tag callback\n");

    other_tag = plc_tag_create(SYSTEM_TAG, 1000);
    tag = plc_tag_create_ex(SYSTEM_TAG, waiting_calls_callback, NULL, 1000);
    check(other_tag > 0 && tag > 0, "system tags created");
    if(other_tag <= 0 || tag <= 0) { return; }

    plc_tag_read(tag, 1000);

    check(compat_atomic_load_int32(&waits_tried) != 0, "the callback ran");
    check(compat_atomic_load_int32(&rc_read_wait) == PLCTAG_ERR_NOT_ALLOWED, "plc_tag_read() with a timeout refused");
    check(compat_atomic_load_int32(&rc_write_wait) == PLCTAG_ERR_NOT_ALLOWED, "plc_tag_write() with a timeout refused");
    check(compat_atomic_load_int32(&rc_create_wait) == PLCTAG_ERR_NOT_ALLOWED, "plc_tag_create() with a timeout refused");
    check(compat_atomic_load_int32(&rc_lock) == PLCTAG_ERR_NOT_ALLOWED, "plc_tag_lock() refused");
    check(compat_atomic_load_int32(&rc_read_nowait) != PLCTAG_ERR_NOT_ALLOWED, "plc_tag_read() with no timeout allowed");

    created = compat_atomic_load_int32(&id_create_nowait);
    check(created > 0, "plc_tag_create() with no timeout allowed");
    if(created > 0) { plc_tag_destroy(created); }

    /* outside the callback the same calls wait as usual. */
    check(plc_tag_read(other_tag, 1000) == PLCTAG_STATUS_OK, "plc_tag_read() with a timeout works outside the callback");
    check(plc_tag_lock(other_tag) == PLCTAG_STATUS_OK && plc_tag_unlock(other_tag) == PLCTAG_STATUS_OK,
          "plc_tag_lock() works outside the callback");

    plc_tag_destroy(tag);
    plc_tag_destroy(other_tag);
}


/*************************************************************************************************
 * 2. a logger callback that calls the library while the logger is unregistered
 *************************************************************************************************/

static compat_atomic_int32_t logger_armed = {0};       /* 1: the next log line is the one to hold */
static compat_atomic_int32_t logger_claims = {0};      /* log lines since then; the first one is held */
static compat_atomic_int32_t logger_holding = {0};     /* the callback is in flight and waiting */
static compat_atomic_int32_t unregister_started = {0}; /* another thread has called unregister */
static compat_atomic_int32_t logger_done = {0};        /* the callback returned */
static compat_atomic_int32_t unregister_done = {0};
static compat_atomic_int32_t unregister_rc = {0};
static compat_atomic_int32_t inner_unregister_rc = {0};
static compat_atomic_int32_t inner_register_rc = {0};
static compat_atomic_int32_t inner_shutdown_rc = {0};
static compat_atomic_int32_t inner_read_rc = {0};


static void hold_logger(int32_t tag_id, int debug_level, const char *message) {
    (void)tag_id;
    (void)debug_level;
    (void)message;

    /* the first line after arming claims the hold (the add returns the old value). */
    if(!compat_atomic_load_int32(&logger_armed) || compat_atomic_add_int32(&logger_claims, 1) != 0) { return; }

    compat_atomic_store_int32(&logger_holding, 1);

    /* give the unregister time to take the lock and start waiting for this callback. */
    wait_for(&unregister_started);
    compat_sleep_ms(200, NULL);

    /* library calls that log: each log line would wait on the lock unregister holds. */
    compat_atomic_store_int32(&inner_unregister_rc, plc_tag_unregister_logger());
    compat_atomic_store_int32(&inner_register_rc, plc_tag_register_logger(hold_logger));
    compat_atomic_store_int32(&inner_shutdown_rc, plc_tag_shutdown());
    compat_atomic_store_int32(&inner_read_rc, plc_tag_read(1, 1000));
    (void)plc_tag_get_int_attribute(0, "version_major", 0);

    compat_atomic_store_int32(&logger_done, 1);
}


static void *logging_thread(void *arg) {
    (void)arg;

    /* an unknown attribute logs a WARN line, which release builds keep (they compile out SPEW);
       the first line lands in hold_logger(). */
    compat_atomic_store_int32(&logger_armed, 1);
    (void)plc_tag_get_int_attribute(0, "no_such_attribute", 0);

    return NULL;
}


static void *unregister_thread(void *arg) {
    (void)arg;

    compat_atomic_store_int32(&unregister_started, 1);
    compat_atomic_store_int32(&unregister_rc, plc_tag_unregister_logger());
    compat_atomic_store_int32(&unregister_done, 1);

    return NULL;
}


static void test_logger_calls_library_during_unregister(void) {
    compat_thread_t logger_thread;
    compat_thread_t unreg_thread;

    printf("logger callback calls the library while another thread unregisters the logger\n");

    plc_tag_set_debug_level(PLCTAG_DEBUG_SPEW);

    if(plc_tag_register_logger(hold_logger) != PLCTAG_STATUS_OK) {
        check(false, "logger registered");
        return;
    }

    compat_thread_create(&logger_thread, logging_thread, NULL);

    if(!wait_for(&logger_holding)) {
        check(false, "the logger callback was called");
        plc_tag_set_debug_level(PLCTAG_DEBUG_NONE);
        return;
    }

    compat_thread_create(&unreg_thread, unregister_thread, NULL);

    /* a deadlock leaves both threads stuck: report it and stop, they cannot be joined. */
    if(!wait_for(&logger_done) || !wait_for(&unregister_done)) {
        printf("  FAIL: deadlock: logger callback %s, unregister %s after %d ms\n",
               compat_atomic_load_int32(&logger_done) ? "returned" : "stuck",
               compat_atomic_load_int32(&unregister_done) ? "returned" : "stuck", WAIT_MS);
        fflush(stdout);
        _Exit(1); /* exit() would run the library's at-exit shutdown, which waits on the stuck threads. */
    }

    plc_tag_set_debug_level(PLCTAG_DEBUG_NONE);

    compat_thread_join(logger_thread, NULL);
    compat_thread_join(unreg_thread, NULL);

    check(true, "no deadlock");
    check(compat_atomic_load_int32(&unregister_rc) == PLCTAG_STATUS_OK, "the other thread's unregister succeeded");
    check(compat_atomic_load_int32(&inner_unregister_rc) == PLCTAG_ERR_NOT_ALLOWED, "unregister from the logger callback refused");
    check(compat_atomic_load_int32(&inner_register_rc) == PLCTAG_ERR_NOT_ALLOWED, "register from the logger callback refused");
    check(compat_atomic_load_int32(&inner_shutdown_rc) == PLCTAG_ERR_NOT_ALLOWED, "shutdown from the logger callback refused");
    check(compat_atomic_load_int32(&inner_read_rc) == PLCTAG_ERR_NOT_ALLOWED, "read with a timeout from the logger callback refused");
}


/*************************************************************************************************
 * 4. negative timeouts
 *************************************************************************************************/

static void test_timeout_contract(void) {
    int32_t tag = 0;

    printf("timeouts: a negative timeout is an error\n");

    check(plc_tag_create(SYSTEM_TAG, -1) == PLCTAG_ERR_BAD_PARAM, "plc_tag_create() with a negative timeout");
    check(plc_tag_create_ex(SYSTEM_TAG, NULL, NULL, -1) == PLCTAG_ERR_BAD_PARAM, "plc_tag_create_ex() with a negative timeout");

    /* a valid handle, so the read and write fail on the timeout alone. */
    tag = plc_tag_create(SYSTEM_TAG, 0);
    if(tag <= 0) {
        check(false, "plc_tag_create() of the system tag");
        return;
    }

    check(plc_tag_read(tag, -1) == PLCTAG_ERR_BAD_PARAM, "plc_tag_read() with a negative timeout");
    check(plc_tag_write(tag, -1) == PLCTAG_ERR_BAD_PARAM, "plc_tag_write() with a negative timeout");

    plc_tag_destroy(tag);
}


int main(void) {
    if(plc_tag_check_lib_version(REQUIRED_VERSION) != PLCTAG_STATUS_OK) {
        fprintf(stderr, "Required compatible library version %d.%d.%d not available!\n", REQUIRED_VERSION);
        return 1;
    }

    test_shutdown_from_app_thread_callback();
    test_shutdown_from_library_thread_callback();
    test_waiting_calls_from_callback();
    test_timeout_contract();
    test_logger_calls_library_during_unregister();

    check(plc_tag_shutdown() == PLCTAG_STATUS_OK, "plc_tag_shutdown() from the application works");

    printf("%s\n", failures ? "FAILED" : "PASSED");

    return failures ? 1 : 0;
}
