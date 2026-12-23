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
 * Every plc_tag_read() and plc_tag_write() raises its events by one rule (#699):
 *
 * - An operation that starts raises one STARTED with PLCTAG_STATUS_OK and later one COMPLETED
 *   with its result: OK, an error, PLCTAG_ERR_TIMEOUT, or PLCTAG_ERR_ABORT when the STARTED
 *   callback aborted it.  A read answered from the read cache counts as one that started.
 * - A call refused before anything starts (bad timeout, refused in a callback, the tag's create
 *   failed, another operation in flight) raises one STARTED carrying the error, and no COMPLETED.
 *
 * Automatic reads and writes (auto_sync_read_ms, auto_sync_write_ms) follow the same rule.  An
 * operation aborted by plc_tag_abort() completes with PLCTAG_ERR_ABORT; a read ended by new data
 * for an automatic write completes with PLCTAG_ERR_BUSY.  PLCTAG_EVENT_ABORTED is never raised.
 *
 * CREATED is raised once, when the tag's create ends, and never to a callback registered after
 * that.  A timed create that fails returns only its error and never calls the callback.
 *
 * The four read/write events and ABORTED are always recorded; CREATED and DESTROYED only where a
 * case asks for them.  The system tag cases need no PLC.  With --gateway=host:port, the cases
 * that need a PLC run against an ab_server that delays every reply by 500 ms and has
 * TestDINT:DINT[1].  With --modbus-gateway=host:port, the Modbus cases run against a
 * modbus_server that delays every reply by 500 ms.
 */

#include "compat_utils.h"
#include <libplctag/lib/libplctag.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#define REQUIRED_VERSION 2, 7, 4

#define VERSION_TAG "protocol=system&name=version"
#define DEBUG_TAG "protocol=system&name=debug"
#define CACHED_VERSION_TAG "protocol=system&name=version&read_cache_ms=60000"

#define MAX_EVENTS (32)

/* the ab_server delays every reply by this much. */
#define SERVER_DELAY_MS (500)

/* after the expected events, how long to wait for ones that should not come. */
#define SETTLE_MS (SERVER_DELAY_MS * 2)

#define WAIT_MS (10000)

#define RS PLCTAG_EVENT_READ_STARTED
#define RC PLCTAG_EVENT_READ_COMPLETED
#define WS PLCTAG_EVENT_WRITE_STARTED
#define WC PLCTAG_EVENT_WRITE_COMPLETED
#define CR PLCTAG_EVENT_CREATED
#define DS PLCTAG_EVENT_DESTROYED
#define AB PLCTAG_EVENT_ABORTED


typedef struct {
    int32_t event;
    int32_t status;
} event_t;

typedef struct {
    compat_mutex_t mutex;
    int32_t count;
    event_t events[MAX_EVENTS];

    /* record CREATED and DESTROYED too. */
    bool all_events;

    /* plc_tag_abort() from the callback when this event arrives; 0 for none. */
    int32_t abort_on;

    /* from the READ_STARTED callback, a timed read of this tag; 0 for none. */
    int32_t timed_read_tag;
    compat_atomic_int32_t timed_read_rc;
} recorder_t;


static int failures = 0;
static compat_atomic_int32_t tickler_wakes;

static void check(bool ok, const char *what) {
    printf("  %s: %s\n", ok ? "ok  " : "FAIL", what);
    if(!ok) { failures++; }
}


static void recorder_init(recorder_t *rec) {
    memset(rec, 0, sizeof(*rec));
    compat_mutex_init(&rec->mutex);
}


static void recorder_reset(recorder_t *rec) {
    compat_mutex_lock(&rec->mutex);
    rec->count = 0;
    compat_mutex_unlock(&rec->mutex);
}


static int32_t recorder_count(recorder_t *rec) {
    int32_t count = 0;

    compat_mutex_lock(&rec->mutex);
    count = rec->count;
    compat_mutex_unlock(&rec->mutex);

    return count;
}


static void tag_callback(int32_t tag_id, int event, int status, void *userdata) {
    recorder_t *rec = (recorder_t *)userdata;

    if(event != RS && event != RC && event != WS && event != WC && event != AB && !rec->all_events) { return; }

    compat_mutex_lock(&rec->mutex);
    if(rec->count < MAX_EVENTS) {
        rec->events[rec->count].event = event;
        rec->events[rec->count].status = status;
    }
    rec->count++;
    compat_mutex_unlock(&rec->mutex);

    if(rec->abort_on == event) { plc_tag_abort(tag_id); }

    if(event == RS && rec->timed_read_tag > 0) {
        compat_atomic_store_int32(&rec->timed_read_rc, plc_tag_read(rec->timed_read_tag, 1000));
    }
}


static const char *event_name(int32_t event) {
    switch(event) {
        case RS: return "READ_STARTED";
        case RC: return "READ_COMPLETED";
        case WS: return "WRITE_STARTED";
        case WC: return "WRITE_COMPLETED";
        case CR: return "CREATED";
        case DS: return "DESTROYED";
        case AB: return "ABORTED";
        default: return "?";
    }
}


/* wait for the expected number of events, then a while longer for any that should not come. */
static void wait_events(recorder_t *rec, int32_t expected, int32_t settle_ms) {
    int64_t end = compat_time_ms() + WAIT_MS;

    while(recorder_count(rec) < expected && compat_time_ms() < end) { compat_sleep_ms(5, NULL); }

    if(settle_ms > 0) { compat_sleep_ms((uint32_t)settle_ms, NULL); }
}


/* the events seen are the expected ones, in order: all of them, or with first_only the first ones. */
static void check_events_impl(recorder_t *rec, const event_t *expected, int32_t expected_count, bool first_only,
                              const char *what) {
    bool ok = true;
    char buf[256];

    compat_mutex_lock(&rec->mutex);

    if(first_only ? rec->count < expected_count : rec->count != expected_count) { ok = false; }

    for(int32_t i = 0; ok && i < expected_count; i++) {
        if(rec->events[i].event != expected[i].event || rec->events[i].status != expected[i].status) { ok = false; }
    }

    if(!ok) {
        printf("    expected:");
        for(int32_t i = 0; i < expected_count; i++) {
            printf(" %s(%s)", event_name(expected[i].event), plc_tag_decode_error(expected[i].status));
        }
        printf("\n    got:     ");
        for(int32_t i = 0; i < rec->count && i < MAX_EVENTS; i++) {
            printf(" %s(%s)", event_name(rec->events[i].event), plc_tag_decode_error(rec->events[i].status));
        }
        printf("\n");
    }

    compat_mutex_unlock(&rec->mutex);

    snprintf(buf, sizeof(buf), "events of %s", what);
    check(ok, buf);
}


static void check_events(recorder_t *rec, const event_t *expected, int32_t expected_count, const char *what) {
    check_events_impl(rec, expected, expected_count, false, what);
}


static int32_t create(const char *attrs, recorder_t *rec, int timeout) {
    int32_t tag = plc_tag_create_ex(attrs, tag_callback, rec, timeout);

    if(tag <= 0) {
        printf("  FAIL: create %s returned %s\n", attrs, plc_tag_decode_error(tag));
        failures++;
    }

    return tag;
}


/*************************************************************************************************
 * no PLC
 *************************************************************************************************/

static void test_completed_reads_and_writes(void) {
    recorder_t rec;
    int32_t tag = 0;
    int32_t rc = 0;

    printf("system tags: a read or write raises one STARTED and one COMPLETED\n");

    recorder_init(&rec);

    tag = create(VERSION_TAG, &rec, 1000);
    if(tag <= 0) { return; }

    {
        const event_t expected[] = {{RS, PLCTAG_STATUS_OK}, {RC, PLCTAG_STATUS_OK}};

        recorder_reset(&rec);
        rc = plc_tag_read(tag, 0);
        check(rc == PLCTAG_STATUS_OK, "read with no timeout returns OK");
        wait_events(&rec, 2, 50);
        check_events(&rec, expected, 2, "a read with no timeout");

        recorder_reset(&rec);
        rc = plc_tag_read(tag, 1000);
        check(rc == PLCTAG_STATUS_OK, "read with a timeout returns OK");
        wait_events(&rec, 2, 50);
        check_events(&rec, expected, 2, "a read with a timeout");
    }

    {
        /* the version tag cannot be written: the write starts and completes with the error. */
        const event_t expected[] = {{WS, PLCTAG_STATUS_OK}, {WC, PLCTAG_ERR_NOT_IMPLEMENTED}};

        recorder_reset(&rec);
        rc = plc_tag_write(tag, 0);
        check(rc == PLCTAG_ERR_NOT_IMPLEMENTED, "write of the version tag returns NOT_IMPLEMENTED");
        wait_events(&rec, 2, 50);
        check_events(&rec, expected, 2, "a write that fails in the protocol");
    }

    plc_tag_destroy(tag);

    recorder_init(&rec);

    tag = create(DEBUG_TAG, &rec, 1000);
    if(tag <= 0) { return; }

    {
        const event_t expected[] = {{WS, PLCTAG_STATUS_OK}, {WC, PLCTAG_STATUS_OK}};

        /* write back the debug level the read returned. */
        plc_tag_read(tag, 1000);

        recorder_reset(&rec);
        rc = plc_tag_write(tag, 0);
        check(rc == PLCTAG_STATUS_OK, "write with no timeout returns OK");
        wait_events(&rec, 2, 50);
        check_events(&rec, expected, 2, "a write with no timeout");

        recorder_reset(&rec);
        rc = plc_tag_write(tag, 1000);
        check(rc == PLCTAG_STATUS_OK, "write with a timeout returns OK");
        wait_events(&rec, 2, 50);
        check_events(&rec, expected, 2, "a write with a timeout");
    }

    plc_tag_destroy(tag);
}


static void test_cached_read(void) {
    recorder_t rec;
    int32_t tag = 0;
    int32_t rc = 0;
    const event_t expected[] = {{RS, PLCTAG_STATUS_OK}, {RC, PLCTAG_STATUS_OK}};

    printf("read cache: a read answered from the cache raises STARTED and COMPLETED (#699)\n");

    recorder_init(&rec);

    tag = create(CACHED_VERSION_TAG, &rec, 1000);
    if(tag <= 0) { return; }

    /* fills the cache. */
    check(plc_tag_read(tag, 1000) == PLCTAG_STATUS_OK, "first read fills the cache");

    recorder_reset(&rec);
    rc = plc_tag_read(tag, 0);
    check(rc == PLCTAG_STATUS_OK, "cached read with no timeout returns OK");
    wait_events(&rec, 2, 50);
    check_events(&rec, expected, 2, "a cached read with no timeout");

    recorder_reset(&rec);
    rc = plc_tag_read(tag, 1000);
    check(rc == PLCTAG_STATUS_OK, "cached read with a timeout returns OK");
    wait_events(&rec, 2, 50);
    check_events(&rec, expected, 2, "a cached read with a timeout");

    plc_tag_destroy(tag);
}


static void test_abort_from_started(void) {
    recorder_t rec;
    int32_t tag = 0;
    int32_t rc = 0;

    printf("abort from the STARTED callback: COMPLETED with PLCTAG_ERR_ABORT\n");

    recorder_init(&rec);

    tag = create(DEBUG_TAG, &rec, 1000);
    if(tag <= 0) { return; }

    {
        const event_t expected[] = {{RS, PLCTAG_STATUS_OK}, {RC, PLCTAG_ERR_ABORT}};

        rec.abort_on = RS;
        recorder_reset(&rec);
        rc = plc_tag_read(tag, 0);
        check(rc == PLCTAG_ERR_ABORT, "read aborted from READ_STARTED returns ABORT");
        wait_events(&rec, 2, 50);
        check_events(&rec, expected, 2, "a read aborted from READ_STARTED");
    }

    {
        const event_t expected[] = {{WS, PLCTAG_STATUS_OK}, {WC, PLCTAG_ERR_ABORT}};

        rec.abort_on = WS;
        recorder_reset(&rec);
        rc = plc_tag_write(tag, 0);
        check(rc == PLCTAG_ERR_ABORT, "write aborted from WRITE_STARTED returns ABORT");
        wait_events(&rec, 2, 50);
        check_events(&rec, expected, 2, "a write aborted from WRITE_STARTED");
    }

    plc_tag_destroy(tag);
}


static void test_refusals(void) {
    recorder_t rec;
    recorder_t other_rec;
    int32_t tag = 0;
    int32_t other_tag = 0;

    printf("refusals: one STARTED with the error, no COMPLETED\n");

    recorder_init(&rec);

    tag = create(DEBUG_TAG, &rec, 1000);
    if(tag <= 0) { return; }

    {
        const event_t expected[] = {{RS, PLCTAG_ERR_BAD_PARAM}};

        recorder_reset(&rec);
        check(plc_tag_read(tag, -1) == PLCTAG_ERR_BAD_PARAM, "read with a negative timeout returns BAD_PARAM");
        wait_events(&rec, 1, 50);
        check_events(&rec, expected, 1, "a read with a negative timeout");
    }

    {
        const event_t expected[] = {{WS, PLCTAG_ERR_BAD_PARAM}};

        recorder_reset(&rec);
        check(plc_tag_write(tag, -1) == PLCTAG_ERR_BAD_PARAM, "write with a negative timeout returns BAD_PARAM");
        wait_events(&rec, 1, 50);
        check_events(&rec, expected, 1, "a write with a negative timeout");
    }

    /* a timed read from a callback is refused. */
    recorder_init(&other_rec);
    other_tag = create(VERSION_TAG, &other_rec, 1000);
    if(other_tag > 0) {
        const event_t expected[] = {{RS, PLCTAG_ERR_NOT_ALLOWED}};

        rec.timed_read_tag = other_tag;
        recorder_reset(&other_rec);
        plc_tag_read(tag, 0);
        rec.timed_read_tag = 0;

        check(compat_atomic_load_int32(&rec.timed_read_rc) == PLCTAG_ERR_NOT_ALLOWED,
              "timed read from a callback returns NOT_ALLOWED");
        wait_events(&other_rec, 1, 50);
        check_events(&other_rec, expected, 1, "a timed read refused in a callback");

        plc_tag_destroy(other_tag);
    }

    plc_tag_destroy(tag);
}


/* no CREATED for a callback registered after the create; an idle abort raises nothing; destroy raises DESTROYED. */
static void test_idle_abort_and_late_callback(void) {
    recorder_t rec;
    int32_t tag = 0;
    int32_t rc = 0;

    printf("system tag: a late callback gets no CREATED; an idle abort raises nothing; destroy raises only DESTROYED\n");

    recorder_init(&rec);
    rec.all_events = true;

    tag = plc_tag_create(VERSION_TAG, WAIT_MS);
    check(tag > 0, "create without a callback");
    if(tag <= 0) { return; }

    check(plc_tag_register_callback_ex(tag, tag_callback, &rec) == PLCTAG_STATUS_OK, "register the callback after the create");

    {
        const event_t expected[] = {{RS, PLCTAG_STATUS_OK}, {RC, PLCTAG_STATUS_OK}};

        rc = plc_tag_read(tag, WAIT_MS);
        check(rc == PLCTAG_STATUS_OK, "read returns OK");
        wait_events(&rec, 2, 50);
        check_events(&rec, expected, 2, "the first read after a late registration");
    }

    recorder_reset(&rec);
    rc = plc_tag_abort(tag);
    check(rc == PLCTAG_STATUS_OK, "abort of an idle tag returns OK");
    wait_events(&rec, 0, 50);
    check_events(&rec, NULL, 0, "an abort of an idle tag");

    {
        const event_t expected[] = {{DS, PLCTAG_STATUS_OK}};

        recorder_reset(&rec);
        check(plc_tag_destroy(tag) == PLCTAG_STATUS_OK, "destroy returns OK");
        check_events(&rec, expected, 1, "a destroy of an idle tag");
    }
}


/* Set auto_sync_read_ms and auto_sync_write_ms on a live tag and check what each set returns. */
static void check_auto_sync_set(const char *what, const char *attrs, int32_t read_rc, int32_t write_rc) {
    int32_t tag = plc_tag_create(attrs, 5000);

    check(tag > 0, what);

    if(tag > 0) {
        check(plc_tag_set_int_attribute(tag, "auto_sync_read_ms", 100) == read_rc, "set of auto_sync_read_ms");
        check(plc_tag_set_int_attribute(tag, "auto_sync_write_ms", 100) == write_rc, "set of auto_sync_write_ms");
        plc_tag_destroy(tag);
    }
}


static void count_tickler_wakes(int32_t tag_id, int debug_level, const char *message) {
    (void)tag_id;
    (void)debug_level;

    if(strstr(message, "until next tickler wake up")) { compat_atomic_add_int32(&tickler_wakes, 1); }
}


/* An idle library wakes its tickler thread about 10 times a second; a read time left in the past makes that 100. */
static void check_tickler_idles(void) {
    int old_level = plc_tag_get_int_attribute(0, "debug", PLCTAG_DEBUG_NONE);

    compat_sleep_ms(200, NULL);
    compat_atomic_store_int32(&tickler_wakes, 0);
    plc_tag_register_logger(count_tickler_wakes);
    plc_tag_set_debug_level(PLCTAG_DEBUG_DETAIL);
    compat_sleep_ms(1000, NULL);
    plc_tag_set_debug_level(old_level);
    plc_tag_unregister_logger();

    check(compat_atomic_load_int32(&tickler_wakes) > 0, "the tickler's log line was seen");
    check(compat_atomic_load_int32(&tickler_wakes) < 50, "the tickler thread idles beside the tag");
}


/* Create a tag with both auto-sync attributes and check which of them the create kept. */
static void check_auto_sync_create(const char *what, const char *base, int32_t read_ms, int32_t write_ms) {
    char attrs[256];
    int32_t tag = 0;

    snprintf(attrs, sizeof(attrs), "%s&auto_sync_read_ms=100&auto_sync_write_ms=100", base);
    tag = plc_tag_create(attrs, 5000);

    check(tag > 0, what);

    if(tag > 0) {
        check(plc_tag_get_int_attribute(tag, "auto_sync_read_ms", -1) == read_ms, "auto_sync_read_ms after the create");
        check(plc_tag_get_int_attribute(tag, "auto_sync_write_ms", -1) == write_ms, "auto_sync_write_ms after the create");
        if(read_ms == 0) { check_tickler_idles(); }
        plc_tag_destroy(tag);
    }
}


/* An @connection tag has no data: a create, or a clone, ignores the attributes that describe data. */
static void check_connection_tag_ignores(const char *base) {
    static const char *const ignored[] = {"auto_sync_read_ms=100&auto_sync_write_ms=100", "str_max_capacity=10",
                                          "int32_byte_order=0123", "write_pad_alignment_bytes=4"};
    char attrs[256];

    for(size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) {
        int32_t tag = 0;
        int32_t clone = 0;

        snprintf(attrs, sizeof(attrs), "%s&%s", base, ignored[i]);
        tag = plc_tag_create(attrs, 5000);
        check(tag > 0, attrs);

        snprintf(attrs, sizeof(attrs), "name=@connection&%s", ignored[i]);
        clone = plc_tag_create_from_tag(tag, attrs, NULL, NULL, 5000);
        check(clone > 0, attrs);
        check(plc_tag_get_int_attribute(clone, "auto_sync_read_ms", -1) == 0, "the clone has no automatic reads");
        check(plc_tag_get_int_attribute(clone, "auto_sync_write_ms", -1) == 0, "the clone has no automatic writes");

        if(clone > 0) { plc_tag_destroy(clone); }
        if(tag > 0) { plc_tag_destroy(tag); }
    }
}


static void test_system_auto_sync_refused(void) {
    printf("system tags: auto_sync_read_ms or auto_sync_write_ms fails the create, and the set at runtime\n");

    check(plc_tag_create(VERSION_TAG "&auto_sync_read_ms=100", 1000) == PLCTAG_ERR_UNSUPPORTED,
          "system tag with auto_sync_read_ms returns UNSUPPORTED");
    check(plc_tag_create(DEBUG_TAG "&auto_sync_write_ms=100", 1000) == PLCTAG_ERR_UNSUPPORTED,
          "system tag with auto_sync_write_ms returns UNSUPPORTED");

    check_auto_sync_set("system tag", VERSION_TAG, PLCTAG_ERR_UNSUPPORTED, PLCTAG_ERR_UNSUPPORTED);
}


/* These tags have no PLC data to read, and only @raw can be written. */
static void test_auto_sync_unsupported(const char *gateway) {
    char attrs[256];

    printf("tags that cannot be read or written: a create ignores auto-sync, a set refuses it\n");

    snprintf(attrs, sizeof(attrs), "protocol=ab-eip&gateway=%s&path=1,0&plc=ControlLogix&name=@connection", gateway);
    check_connection_tag_ignores(attrs);
    check_auto_sync_create("AB @connection tag with auto-sync", attrs, 0, 0);
    check_auto_sync_set("AB @connection tag", attrs, PLCTAG_ERR_UNSUPPORTED, PLCTAG_ERR_UNSUPPORTED);

    snprintf(attrs, sizeof(attrs), "protocol=ab-eip&gateway=%s&path=1,0&plc=ControlLogix&name=@raw", gateway);
    check_auto_sync_create("@raw tag with auto-sync", attrs, 0, 100);
    check_auto_sync_set("@raw tag", attrs, PLCTAG_ERR_UNSUPPORTED, PLCTAG_STATUS_OK);

    /* without plc= the kind of tag is known only once the PLC has been identified. */
    snprintf(attrs, sizeof(attrs), "protocol=ab-eip&gateway=%s&path=1,0&name=@raw", gateway);
    check_auto_sync_create("@raw tag with auto-sync, PLC identified", attrs, 0, 100);
}


static void test_modbus_auto_sync_unsupported(const char *gateway) {
    char attrs[256];

    printf("Modbus @connection tag: a create ignores auto-sync, a set refuses it\n");

    snprintf(attrs, sizeof(attrs), "protocol=modbus-tcp&gateway=%s&path=0&name=@connection", gateway);
    check_connection_tag_ignores(attrs);
    check_auto_sync_create("Modbus @connection tag with auto-sync", attrs, 0, 0);
    check_auto_sync_set("Modbus @connection tag", attrs, PLCTAG_ERR_UNSUPPORTED, PLCTAG_ERR_UNSUPPORTED);
}


/*************************************************************************************************
 * slow PLC
 *************************************************************************************************/

static void test_timeouts(const char *gateway) {
    recorder_t rec;
    char attrs[256];
    int32_t tag = 0;
    int32_t rc = 0;

    printf("slow PLC: a timed out read or write completes with PLCTAG_ERR_TIMEOUT, once\n");

    snprintf(attrs, sizeof(attrs), "protocol=ab-eip&gateway=%s&path=1,0&plc=ControlLogix&elem_type=DINT&name=TestDINT",
             gateway);

    recorder_init(&rec);
    tag = create(attrs, &rec, WAIT_MS);
    if(tag <= 0) { return; }

    {
        const event_t expected[] = {{RS, PLCTAG_STATUS_OK}, {RC, PLCTAG_ERR_TIMEOUT}};

        recorder_reset(&rec);
        rc = plc_tag_read(tag, SERVER_DELAY_MS / 5);
        check(rc == PLCTAG_ERR_TIMEOUT, "read shorter than the reply returns TIMEOUT");
        wait_events(&rec, 2, SETTLE_MS);
        check_events(&rec, expected, 2, "a timed out read");
    }

    {
        const event_t expected[] = {{WS, PLCTAG_STATUS_OK}, {WC, PLCTAG_ERR_TIMEOUT}};

        recorder_reset(&rec);
        rc = plc_tag_write(tag, SERVER_DELAY_MS / 5);
        check(rc == PLCTAG_ERR_TIMEOUT, "write shorter than the reply returns TIMEOUT");
        wait_events(&rec, 2, SETTLE_MS);
        check_events(&rec, expected, 2, "a timed out write");
    }

    {
        const event_t expected[] = {{RS, PLCTAG_STATUS_OK}, {RC, PLCTAG_STATUS_OK}};

        recorder_reset(&rec);
        rc = plc_tag_read(tag, WAIT_MS);
        check(rc == PLCTAG_STATUS_OK, "read longer than the reply returns OK");
        wait_events(&rec, 2, SETTLE_MS);
        check_events(&rec, expected, 2, "a timed read");
    }

    {
        const event_t expected[] = {{WS, PLCTAG_STATUS_OK}, {WC, PLCTAG_STATUS_OK}};

        recorder_reset(&rec);
        rc = plc_tag_write(tag, WAIT_MS);
        check(rc == PLCTAG_STATUS_OK, "write longer than the reply returns OK");
        wait_events(&rec, 2, SETTLE_MS);
        check_events(&rec, expected, 2, "a timed write");
    }

    plc_tag_destroy(tag);
}


static void test_failed_create(const char *gateway) {
    recorder_t rec;
    char attrs[256];
    int32_t tag = 0;
    int32_t rc = 0;

    printf("slow PLC: a tag whose create failed refuses reads and writes with the create's error\n");

    /* the PLC has no such tag, so the create read fails. */
    snprintf(attrs, sizeof(attrs), "protocol=ab-eip&gateway=%s&path=1,0&plc=ControlLogix&elem_type=DINT&name=NoSuchTag",
             gateway);

    recorder_init(&rec);
    tag = create(attrs, &rec, 0);
    if(tag <= 0) { return; }

    {
        int64_t end = compat_time_ms() + WAIT_MS;
        int32_t create_rc = PLCTAG_STATUS_PENDING;

        while((create_rc = plc_tag_status(tag)) == PLCTAG_STATUS_PENDING && compat_time_ms() < end) {
            compat_sleep_ms(10, NULL);
        }

        check(create_rc != PLCTAG_STATUS_PENDING && create_rc != PLCTAG_STATUS_OK, "create of a tag the PLC does not have fails");

        if(create_rc != PLCTAG_STATUS_PENDING && create_rc != PLCTAG_STATUS_OK) {
            const event_t expected_read[] = {{RS, create_rc}};
            const event_t expected_write[] = {{WS, create_rc}};

            recorder_reset(&rec);
            rc = plc_tag_read(tag, 0);
            check(rc == create_rc, "read of a failed tag returns the create's error");
            wait_events(&rec, 1, 50);
            check_events(&rec, expected_read, 1, "a read of a tag whose create failed");

            recorder_reset(&rec);
            rc = plc_tag_write(tag, 0);
            check(rc == create_rc, "write of a failed tag returns the create's error");
            wait_events(&rec, 1, 50);
            check_events(&rec, expected_write, 1, "a write of a tag whose create failed");
        }
    }

    plc_tag_destroy(tag);
}


static void test_busy(const char *gateway) {
    recorder_t rec;
    char attrs[256];
    int32_t tag = 0;
    const event_t expected[] = {{RS, PLCTAG_STATUS_OK}, {RS, PLCTAG_ERR_BUSY}, {WS, PLCTAG_ERR_BUSY}, {RC, PLCTAG_STATUS_OK}};

    printf("slow PLC: a read or write refused while a read is in flight does not end that read\n");

    snprintf(attrs, sizeof(attrs), "protocol=ab-eip&gateway=%s&path=1,0&plc=ControlLogix&elem_type=DINT&name=TestDINT",
             gateway);

    recorder_init(&rec);
    tag = create(attrs, &rec, WAIT_MS);
    if(tag <= 0) { return; }

    recorder_reset(&rec);
    check(plc_tag_read(tag, 0) == PLCTAG_STATUS_PENDING, "read with no timeout starts");
    check(plc_tag_read(tag, 0) == PLCTAG_ERR_BUSY, "second read returns BUSY");
    check(plc_tag_write(tag, 0) == PLCTAG_ERR_BUSY, "write during the read returns BUSY");
    wait_events(&rec, 4, SETTLE_MS);
    check_events(&rec, expected, 4, "a read with a refused read and write during it");

    plc_tag_destroy(tag);
}


static void test_cached_plc_read(const char *gateway) {
    recorder_t rec;
    char attrs[256];
    int32_t tag = 0;
    const event_t expected[] = {{RS, PLCTAG_STATUS_OK}, {RC, PLCTAG_STATUS_OK}};

    printf("slow PLC: a cached read of a PLC tag raises STARTED and COMPLETED (#699)\n");

    snprintf(attrs, sizeof(attrs),
             "protocol=ab-eip&gateway=%s&path=1,0&plc=ControlLogix&elem_type=DINT&name=TestDINT&read_cache_ms=60000", gateway);

    recorder_init(&rec);
    tag = create(attrs, &rec, WAIT_MS);
    if(tag <= 0) { return; }

    check(plc_tag_read(tag, WAIT_MS) == PLCTAG_STATUS_OK, "first read fills the cache");

    recorder_reset(&rec);
    check(plc_tag_read(tag, 0) == PLCTAG_STATUS_OK, "cached read with no timeout returns OK");
    wait_events(&rec, 2, 50);
    check_events(&rec, expected, 2, "a cached PLC read with no timeout");

    plc_tag_destroy(tag);
}


static void test_read_during_create(const char *gateway, const char *plc_attr, const char *what) {
    recorder_t rec;
    char attrs[256];
    char buf[256];
    int32_t tag = 0;
    int32_t rc = 0;
    int64_t end = 0;

    printf("slow PLC: a read before the create ends is refused with BUSY and does not fail the create (%s)\n", what);

    snprintf(attrs, sizeof(attrs), "protocol=ab-eip&gateway=%s&path=1,0%s&elem_type=DINT&name=TestDINT", gateway, plc_attr);

    recorder_init(&rec);
    tag = create(attrs, &rec, 0);
    if(tag <= 0) { return; }

    {
        const event_t expected[] = {{RS, PLCTAG_ERR_BUSY}, {WS, PLCTAG_ERR_BUSY}};

        rc = plc_tag_read(tag, 0);
        snprintf(buf, sizeof(buf), "read before the create ends returns BUSY (got %s)", plc_tag_decode_error(rc));
        check(rc == PLCTAG_ERR_BUSY, buf);
        rc = plc_tag_write(tag, 0);
        snprintf(buf, sizeof(buf), "write before the create ends returns BUSY (got %s)", plc_tag_decode_error(rc));
        check(rc == PLCTAG_ERR_BUSY, buf);
        wait_events(&rec, 2, 50);
        check_events(&rec, expected, 2, "a read and write before the create ends");
    }

    end = compat_time_ms() + WAIT_MS;
    while((rc = plc_tag_status(tag)) == PLCTAG_STATUS_PENDING && compat_time_ms() < end) { compat_sleep_ms(10, NULL); }
    snprintf(buf, sizeof(buf), "the create still succeeds (got %s)", plc_tag_decode_error(rc));
    check(rc == PLCTAG_STATUS_OK, buf);

    {
        const event_t expected[] = {{RS, PLCTAG_STATUS_OK}, {RC, PLCTAG_STATUS_OK}};

        recorder_reset(&rec);
        check(plc_tag_read(tag, WAIT_MS) == PLCTAG_STATUS_OK, "read after the create returns OK");
        wait_events(&rec, 2, 50);
        check_events(&rec, expected, 2, "a read after the create");
    }

    plc_tag_destroy(tag);
}


static void test_auto_sync(const char *gateway) {
    recorder_t rec;
    char attrs[256];
    int32_t tag = 0;

    printf("slow PLC: automatic reads and writes raise one STARTED and one COMPLETED\n");

    /* shorter than the reply, so each automatic read starts as soon as the one before ends. */
    snprintf(attrs, sizeof(attrs),
             "protocol=ab-eip&gateway=%s&path=1,0&plc=ControlLogix&elem_type=DINT&name=TestDINT&auto_sync_read_ms=100",
             gateway);

    /* a timed create ends although the protocol status stays PENDING while the reads run back to back. */
    recorder_init(&rec);
    tag = create(attrs, &rec, WAIT_MS);
    if(tag > 0) {
        const event_t expected[] = {{RS, PLCTAG_STATUS_OK}, {RC, PLCTAG_STATUS_OK}, {RS, PLCTAG_STATUS_OK},
                                    {RC, PLCTAG_STATUS_OK}, {RS, PLCTAG_STATUS_OK}, {RC, PLCTAG_STATUS_OK}};

        wait_events(&rec, 6, 0);
        check_events_impl(&rec, expected, 6, true, "automatic reads");

        plc_tag_destroy(tag);
    }

    snprintf(attrs, sizeof(attrs),
             "protocol=ab-eip&gateway=%s&path=1,0&plc=ControlLogix&elem_type=DINT&name=TestDINT&auto_sync_write_ms=50",
             gateway);

    recorder_init(&rec);
    tag = create(attrs, &rec, WAIT_MS);
    if(tag > 0) {
        const event_t expected[] = {{WS, PLCTAG_STATUS_OK}, {WC, PLCTAG_STATUS_OK}};

        recorder_reset(&rec);
        plc_tag_set_int32(tag, 0, 42);
        wait_events(&rec, 2, SETTLE_MS);
        check_events(&rec, expected, 2, "an automatic write");

        plc_tag_destroy(tag);
    }
}


static void test_aborts(const char *gateway) {
    recorder_t rec;
    char attrs[256];
    int32_t tag = 0;

    printf("slow PLC: an aborted read completes with PLCTAG_ERR_ABORT\n");

    snprintf(attrs, sizeof(attrs),
             "protocol=ab-eip&gateway=%s&path=1,0&plc=ControlLogix&elem_type=DINT&name=TestDINT&auto_sync_write_ms=50",
             gateway);

    recorder_init(&rec);
    tag = create(attrs, &rec, WAIT_MS);
    if(tag <= 0) { return; }

    {
        const event_t expected[] = {{RS, PLCTAG_STATUS_OK}, {RC, PLCTAG_ERR_ABORT}};

        /* the tickler and plc_tag_abort() race to end the read; either way it completes once. */
        for(int i = 0; i < 5; i++) {
            recorder_reset(&rec);
            check(plc_tag_read(tag, 0) == PLCTAG_STATUS_PENDING, "read with no timeout starts");
            plc_tag_abort(tag);
            wait_events(&rec, 2, SETTLE_MS);
            check_events(&rec, expected, 2, "a read ended by plc_tag_abort()");
        }
    }

    {
        const event_t expected[] = {{RS, PLCTAG_STATUS_OK}, {RC, PLCTAG_ERR_BUSY},
                                    {WS, PLCTAG_STATUS_OK}, {WC, PLCTAG_STATUS_OK}};

        /* new data while a read is in flight: the read would overwrite it, so it ends with BUSY. */
        recorder_reset(&rec);
        check(plc_tag_read(tag, 0) == PLCTAG_STATUS_PENDING, "read with no timeout starts");
        plc_tag_set_int32(tag, 0, 7);
        wait_events(&rec, 4, SETTLE_MS);
        check_events(&rec, expected, 4, "a read ended by an automatic write");
    }

    plc_tag_destroy(tag);
}


/* a timed create that fails returns only its error: the callback is never called. */
static void test_timed_create_failures(const char *gateway) {
    recorder_t rec;
    char attrs[256];
    int32_t rc = 0;

    printf("slow PLC: a timed create that fails returns its error and calls the callback for nothing\n");

    snprintf(attrs, sizeof(attrs), "protocol=ab-eip&gateway=%s&path=1,0&plc=ControlLogix&elem_type=DINT&name=TestDINT",
             gateway);

    recorder_init(&rec);
    rec.all_events = true;
    rc = plc_tag_create_ex(attrs, tag_callback, &rec, SERVER_DELAY_MS / 5);
    check(rc == PLCTAG_ERR_TIMEOUT, "create shorter than the reply returns TIMEOUT");
    compat_sleep_ms(SETTLE_MS, NULL);
    check_events(&rec, NULL, 0, "a timed out create");

    snprintf(attrs, sizeof(attrs), "protocol=ab-eip&gateway=%s&path=1,0&plc=ControlLogix&elem_type=DINT&name=NoSuchTag",
             gateway);

    recorder_init(&rec);
    rec.all_events = true;
    rc = plc_tag_create_ex(attrs, tag_callback, &rec, WAIT_MS);
    check(rc < 0, "create of a tag the PLC does not have returns an error");
    compat_sleep_ms(SETTLE_MS, NULL);
    check_events(&rec, NULL, 0, "a failed create");

    /* a timed create that succeeds delivers CREATED(OK) before it returns. */
    snprintf(attrs, sizeof(attrs), "protocol=ab-eip&gateway=%s&path=1,0&plc=ControlLogix&elem_type=DINT&name=TestDINT",
             gateway);

    {
        const event_t expected[] = {{CR, PLCTAG_STATUS_OK}};

        recorder_init(&rec);
        rec.all_events = true;
        rc = plc_tag_create_ex(attrs, tag_callback, &rec, WAIT_MS);
        check(rc > 0, "create longer than the reply returns a tag id");
        check_events(&rec, expected, 1, "a timed create, at return");
        if(rc > 0) { plc_tag_destroy(rc); }
    }
}


/* Modbus: new data during a read ends it with BUSY, then the automatic write runs. */
static void test_modbus_new_data(const char *gateway) {
    recorder_t rec;
    char attrs[256];
    int32_t tag = 0;
    const event_t expected[] = {{RS, PLCTAG_STATUS_OK}, {RC, PLCTAG_ERR_BUSY}, {WS, PLCTAG_STATUS_OK}, {WC, PLCTAG_STATUS_OK}};

    printf("slow Modbus PLC: new data during a read ends it with BUSY, then the write runs\n");

    snprintf(attrs, sizeof(attrs), "protocol=modbus-tcp&gateway=%s&path=0&elem_count=1&name=hr10&auto_sync_write_ms=50",
             gateway);

    recorder_init(&rec);
    tag = create(attrs, &rec, WAIT_MS);
    if(tag <= 0) { return; }

    recorder_reset(&rec);
    check(plc_tag_read(tag, 0) == PLCTAG_STATUS_PENDING, "read with no timeout starts");
    plc_tag_set_int16(tag, 0, 7);
    wait_events(&rec, 4, SETTLE_MS);
    check_events(&rec, expected, 4, "a Modbus read ended by an automatic write");

    plc_tag_destroy(tag);
}


int main(int argc, char **argv) {
    const char *gateway = NULL;
    const char *modbus_gateway = NULL;

    if(plc_tag_check_lib_version(REQUIRED_VERSION) != PLCTAG_STATUS_OK) {
        fprintf(stderr, "Required compatible library version %d.%d.%d not available!\n", REQUIRED_VERSION);
        return 1;
    }

    for(int i = 1; i < argc; i++) {
        if(strncmp(argv[i], "--gateway=", 10) == 0) { gateway = argv[i] + 10; }
        if(strncmp(argv[i], "--modbus-gateway=", 17) == 0) { modbus_gateway = argv[i] + 17; }
    }

    test_completed_reads_and_writes();
    test_cached_read();
    test_abort_from_started();
    test_refusals();
    test_system_auto_sync_refused();
    test_idle_abort_and_late_callback();

    if(gateway) {
        test_timed_create_failures(gateway);
        test_timeouts(gateway);
        test_failed_create(gateway);
        test_busy(gateway);
        test_cached_plc_read(gateway);
        test_read_during_create(gateway, "&plc=ControlLogix", "create read in flight");
        test_read_during_create(gateway, "", "PLC not identified yet");
        test_auto_sync(gateway);
        test_auto_sync_unsupported(gateway);
        test_aborts(gateway);
    } else {
        printf("no --gateway=host:port given, skipping the slow PLC cases.\n");
    }

    if(modbus_gateway) {
        test_modbus_new_data(modbus_gateway);
        test_modbus_auto_sync_unsupported(modbus_gateway);
    } else {
        printf("no --modbus-gateway=host:port given, skipping the Modbus cases.\n");
    }

    printf("%s\n", failures ? "FAILED" : "PASSED");

    return failures ? 1 : 0;
}
