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
 * test_cip_ops
 *
 * Pins down how a CIP operation behaves while it is queued, packed or on the wire, so the
 * move of operation state onto the tag (Phase O) can be checked against it.  Each mode is one
 * scenario:
 *
 *   abort-packed           read --count tags at once, abort one; the others complete with
 *                          good data and the aborted one reads fine afterwards.
 *   destroy-in-flight      read --count tags at once and destroy half of them at varying
 *                          moments; the other half complete with good data.  Run under ASan.
 *   many-tags              create and read --count tags at once, more than fit in one
 *                          Multiple Service Packet; all complete with good data.
 *   callback-holds-mutex   a tag's reply arrives while its own callback is running, and so
 *                          holding the tag's API mutex; the write completes once it returns.
 *   set-size-busy          plc_tag_set_size and the "size" attribute fail with BUSY while a read
 *                          or write is in flight, and work once it ends.  Needs a server delay.
 *   read-cache             an async read fills the read cache, and cache hits do not restart its
 *                          window, so a tag read faster than read_cache_ms still reaches the PLC (#683).
 *   late-set               a set that lands while a fragmented auto write is between its requests
 *                          reaches the PLC through a follow-up write.  Needs a server delay longer
 *                          than LATE_SET_WAIT_MS, and TestBigArray larger than one request.
 *
 * Every tag is an element of TestBigArray, a DINT array the simulator must provide with at
 * least --count elements.  The test writes element i as i * 3 + 1 first, so each read checks
 * its own value.
 *
 * Usage: test_cip_ops --mode=<mode> --base="<tag string without name or elem_count>" [--count=N]
 */

#include "compat_utils.h"
#include <inttypes.h>
#include <libplctag/lib/libplctag.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRED_VERSION 2, 6, 0
#define DATA_TIMEOUT (5000)
#define MANY_TIMEOUT (30000)
#define CALLBACK_SLEEP_MS (500)
#define DESTROY_ROUNDS (20)
#define MAX_TAGS (2000)
#define ATTR_LEN (512)
#define CACHE_MS (500)
#define CACHE_RUN_MS (1600)
#define CACHE_POLL_MS (100)
#define LATE_SET_ELEMS (2000)
#define LATE_SET_WAIT_MS (100)
#define AUTO_WRITE_MS (20)

static int32_t run_abort_packed(const char *base, int32_t count);
static int32_t run_destroy_in_flight(const char *base, int32_t count);
static int32_t run_many_tags(const char *base, int32_t count);
static int32_t run_callback_holds_mutex(const char *base);
static int32_t run_set_size_busy(const char *base);
static int32_t run_read_cache(const char *base);
static int32_t run_late_set(const char *base);
static int32_t write_values(const char *base, int32_t count);
static int32_t create_elem(const char *base, int32_t index, int32_t timeout);
static int32_t wait_not_pending(const int32_t *ids, int32_t count, int32_t timeout_ms);
static int32_t check_value(int32_t id, int32_t index);
static void callback(int32_t tag_id, int event, int status, void *userdata);

static int32_t ids[MAX_TAGS];

static compat_atomic_int32_t callback_armed;
static compat_atomic_int32_t callback_slept;
static compat_atomic_int32_t writes_started;
static compat_atomic_int32_t writes_completed;


static int32_t value_of(int32_t index) { return index * 3 + 1; }


int main(int argc, char **argv) {
    const char *mode = NULL;
    const char *base = NULL;
    int32_t count = 20;
    int32_t failures = 0;

    for(int32_t i = 1; i < argc; i++) {
        if(strncmp(argv[i], "--mode=", 7) == 0) {
            mode = argv[i] + 7;
        } else if(strncmp(argv[i], "--base=", 7) == 0) {
            base = argv[i] + 7;
        } else if(strncmp(argv[i], "--count=", 8) == 0) {
            count = (int32_t)atoi(argv[i] + 8);
        }
    }

    if(!mode || !base || count < 2 || count > MAX_TAGS) {
        printf("Usage: test_cip_ops --mode=<abort-packed|destroy-in-flight|many-tags|callback-holds-mutex|set-size-busy|read-cache|late-set> "
               "--base=\"<tag string>\" [--count=2..%d]\n",
               MAX_TAGS);
        return 1;
    }

    if(plc_tag_check_lib_version(REQUIRED_VERSION) != PLCTAG_STATUS_OK) {
        printf("Required compatible library version %d.%d.%d not available!\n", REQUIRED_VERSION);
        return 1;
    }

    if(write_values(base, count) != PLCTAG_STATUS_OK) { return 1; }

    if(strcmp(mode, "abort-packed") == 0) {
        failures = run_abort_packed(base, count);
    } else if(strcmp(mode, "destroy-in-flight") == 0) {
        failures = run_destroy_in_flight(base, count);
    } else if(strcmp(mode, "many-tags") == 0) {
        failures = run_many_tags(base, count);
    } else if(strcmp(mode, "callback-holds-mutex") == 0) {
        failures = run_callback_holds_mutex(base);
    } else if(strcmp(mode, "set-size-busy") == 0) {
        failures = run_set_size_busy(base);
    } else if(strcmp(mode, "read-cache") == 0) {
        failures = run_read_cache(base);
    } else if(strcmp(mode, "late-set") == 0) {
        failures = run_late_set(base);
    } else {
        printf("Unknown mode \"%s\"!\n", mode);
        return 1;
    }

    plc_tag_shutdown();

    printf("%s: %s with %" PRId32 " failure(s).\n", mode, failures ? "FAILED" : "PASSED", failures);

    return failures ? 1 : 0;
}


static int32_t run_abort_packed(const char *base, int32_t count) {
    int32_t failures = 0;
    int32_t victim = count / 3;
    int32_t rc = PLCTAG_STATUS_OK;

    for(int32_t i = 0; i < count; i++) {
        ids[i] = create_elem(base, i, DATA_TIMEOUT);
        if(ids[i] < 0) { return 1; }
    }

    /* start them all before any can finish, so they queue and pack together. */
    for(int32_t i = 0; i < count; i++) {
        rc = plc_tag_read(ids[i], 0);
        if(rc != PLCTAG_STATUS_PENDING && rc != PLCTAG_STATUS_OK) {
            printf("FAIL: starting the read of element %" PRId32 " returned %s.\n", i, plc_tag_decode_error(rc));
            failures++;
        }
    }

    rc = plc_tag_abort(ids[victim]);
    printf("Aborted element %" PRId32 ": %s.\n", victim, plc_tag_decode_error(rc));

    if(wait_not_pending(ids, count, DATA_TIMEOUT) != PLCTAG_STATUS_OK) { failures++; }

    for(int32_t i = 0; i < count; i++) {
        if(i == victim) { continue; }
        failures += check_value(ids[i], i);
    }

    /* the aborted tag must be usable again. */
    rc = plc_tag_read(ids[victim], DATA_TIMEOUT);
    if(rc != PLCTAG_STATUS_OK) {
        printf("FAIL: reading the aborted element again returned %s.\n", plc_tag_decode_error(rc));
        failures++;
    } else {
        failures += check_value(ids[victim], victim);
    }

    for(int32_t i = 0; i < count; i++) { plc_tag_destroy(ids[i]); }

    return failures;
}


static int32_t run_destroy_in_flight(const char *base, int32_t count) {
    int32_t failures = 0;
    int32_t survivors[MAX_TAGS];
    int32_t survivor_count = 0;

    for(int32_t round = 0; round < DESTROY_ROUNDS; round++) {
        survivor_count = 0;

        for(int32_t i = 0; i < count; i++) {
            ids[i] = create_elem(base, i, DATA_TIMEOUT);
            if(ids[i] < 0) { return failures + 1; }
        }

        for(int32_t i = 0; i < count; i++) { plc_tag_read(ids[i], 0); }

        /* vary the moment, so the destroy lands while queued, on the wire, or as the reply lands. */
        compat_sleep_ms((uint32_t)((round % 5) * 20), NULL);

        for(int32_t i = 0; i < count; i += 2) { plc_tag_destroy(ids[i]); }

        for(int32_t i = 1; i < count; i += 2) { survivors[survivor_count++] = ids[i]; }

        if(wait_not_pending(survivors, survivor_count, DATA_TIMEOUT) != PLCTAG_STATUS_OK) { failures++; }

        for(int32_t i = 1; i < count; i += 2) {
            failures += check_value(ids[i], i);
            plc_tag_destroy(ids[i]);
        }
    }

    printf("%d rounds of destroy while reading done.\n", DESTROY_ROUNDS);

    return failures;
}


static int32_t run_many_tags(const char *base, int32_t count) {
    int32_t failures = 0;
    int32_t rc = PLCTAG_STATUS_OK;
    int64_t start = 0;

    start = compat_time_ms();

    for(int32_t i = 0; i < count; i++) {
        ids[i] = create_elem(base, i, 0);
        if(ids[i] < 0) { return 1; }
    }

    if(wait_not_pending(ids, count, MANY_TIMEOUT) != PLCTAG_STATUS_OK) { return 1; }

    for(int32_t i = 0; i < count; i++) {
        rc = plc_tag_status(ids[i]);
        if(rc != PLCTAG_STATUS_OK) {
            printf("FAIL: creating element %" PRId32 " ended with %s.\n", i, plc_tag_decode_error(rc));
            return 1;
        }
    }

    printf("Created %" PRId32 " tags in %" PRId64 "ms.\n", count, compat_time_ms() - start);

    start = compat_time_ms();

    for(int32_t i = 0; i < count; i++) { plc_tag_read(ids[i], 0); }

    if(wait_not_pending(ids, count, MANY_TIMEOUT) != PLCTAG_STATUS_OK) { failures++; }

    printf("Read %" PRId32 " tags at once in %" PRId64 "ms.\n", count, compat_time_ms() - start);

    for(int32_t i = 0; i < count; i++) {
        failures += check_value(ids[i], i);
        plc_tag_destroy(ids[i]);
    }

    return failures;
}


static int32_t run_callback_holds_mutex(const char *base) {
    char attrs[ATTR_LEN];
    int32_t failures = 0;
    int32_t index = 5;
    int32_t id = 0;
    int32_t rc = PLCTAG_STATUS_OK;
    int64_t start = 0;

    /* the cache lets a read finish at once while a write is still out. */
    compat_snprintf(attrs, sizeof(attrs), "%s&elem_count=1&read_cache_ms=600000&name=TestBigArray[%" PRId32 "]", base, index);

    id = plc_tag_create_ex(attrs, callback, NULL, DATA_TIMEOUT);
    if(id < 0) {
        printf("FAIL: unable to create the tag, %s.\n", plc_tag_decode_error(id));
        return 1;
    }

    rc = plc_tag_read(id, DATA_TIMEOUT);
    if(rc != PLCTAG_STATUS_OK) {
        printf("FAIL: the first read returned %s.\n", plc_tag_decode_error(rc));
        plc_tag_destroy(id);
        return 1;
    }

    compat_atomic_store_int32(&writes_completed, 0);

    /* the value it already holds, so the element still checks afterwards. */
    rc = plc_tag_write(id, 0);
    if(rc != PLCTAG_STATUS_PENDING) {
        printf("FAIL: the write returned %s, not PENDING.\n", plc_tag_decode_error(rc));
        failures++;
    }

    /*
     * A cached read while the write is out raises READ_STARTED and runs the callback inside the
     * tag's API mutex.  The callback sleeps there, so the write's reply arrives while the mutex
     * is held.
     */
    start = compat_time_ms();
    compat_atomic_store_int32(&callback_armed, 1);

    rc = plc_tag_read(id, 0);
    if(rc != PLCTAG_STATUS_OK) {
        printf("FAIL: the cached read returned %s, not OK.\n", plc_tag_decode_error(rc));
        failures++;
    }

    if(!compat_atomic_load_int32(&callback_slept)) {
        printf("FAIL: the callback never held the mutex, so nothing was tested.\n");
        plc_tag_destroy(id);
        return failures + 1;
    }

    if(wait_not_pending(&id, 1, DATA_TIMEOUT) != PLCTAG_STATUS_OK) { failures++; }

    failures += check_value(id, index);

    /* the completion event is raised by a library thread; give it the same budget. */
    while(compat_atomic_load_int32(&writes_completed) < 1 && compat_time_ms() - start < DATA_TIMEOUT) {
        compat_sleep_ms(10, NULL);
    }

    if(compat_atomic_load_int32(&writes_completed) != 1) {
        printf("FAIL: WRITE_COMPLETED fired %" PRId32 " times, expected 1.\n", compat_atomic_load_int32(&writes_completed));
        failures++;
    }

    printf("The write completed %" PRId64 "ms after the callback took the mutex.\n", compat_time_ms() - start);

    plc_tag_destroy(id);

    return failures;
}


static void callback(int32_t tag_id, int event, int status, void *userdata) {
    (void)tag_id;
    (void)status;
    (void)userdata;

    if(event == PLCTAG_EVENT_READ_STARTED && compat_atomic_load_int32(&callback_armed)) {
        compat_atomic_store_int32(&callback_armed, 0);
        compat_sleep_ms(CALLBACK_SLEEP_MS, NULL);
        compat_atomic_store_int32(&callback_slept, 1);
    }

    if(event == PLCTAG_EVENT_WRITE_STARTED) { compat_atomic_add_int32(&writes_started, 1); }
    if(event == PLCTAG_EVENT_WRITE_COMPLETED) { compat_atomic_add_int32(&writes_completed, 1); }
}


static int32_t write_values(const char *base, int32_t count) {
    char attrs[ATTR_LEN];
    int32_t id = 0;
    int32_t rc = PLCTAG_STATUS_OK;

    compat_snprintf(attrs, sizeof(attrs), "%s&elem_count=%" PRId32 "&name=TestBigArray", base, count);

    id = plc_tag_create(attrs, DATA_TIMEOUT);
    if(id < 0) {
        printf("FAIL: unable to create the array tag, %s.\n", plc_tag_decode_error(id));
        return id;
    }

    for(int32_t i = 0; i < count; i++) { plc_tag_set_int32(id, i * 4, value_of(i)); }

    rc = plc_tag_write(id, DATA_TIMEOUT);
    if(rc != PLCTAG_STATUS_OK) { printf("FAIL: unable to write the array, %s.\n", plc_tag_decode_error(rc)); }

    plc_tag_destroy(id);

    return rc;
}


static int32_t create_elem(const char *base, int32_t index, int32_t timeout) {
    char attrs[ATTR_LEN];
    int32_t id = 0;

    compat_snprintf(attrs, sizeof(attrs), "%s&elem_count=1&name=TestBigArray[%" PRId32 "]", base, index);

    id = plc_tag_create(attrs, timeout);
    if(id < 0) { printf("FAIL: unable to create element %" PRId32 ", %s.\n", index, plc_tag_decode_error(id)); }

    return id;
}


static int32_t wait_not_pending(const int32_t *tag_ids, int32_t count, int32_t timeout_ms) {
    int64_t end = compat_time_ms() + timeout_ms;

    for(int32_t i = 0; i < count; i++) {
        while(plc_tag_status(tag_ids[i]) == PLCTAG_STATUS_PENDING) {
            if(compat_time_ms() > end) {
                printf("FAIL: tag %" PRId32 " still PENDING after %" PRId32 "ms.\n", tag_ids[i], timeout_ms);
                return PLCTAG_ERR_TIMEOUT;
            }

            compat_sleep_ms(5, NULL);
        }
    }

    return PLCTAG_STATUS_OK;
}


static int32_t check_value(int32_t id, int32_t index) {
    int32_t rc = plc_tag_status(id);
    int32_t value = 0;

    if(rc != PLCTAG_STATUS_OK) {
        printf("FAIL: element %" PRId32 " ended with %s.\n", index, plc_tag_decode_error(rc));
        return 1;
    }

    value = plc_tag_get_int32(id, 0);
    if(value != value_of(index)) {
        printf("FAIL: element %" PRId32 " read %" PRId32 ", expected %" PRId32 ".\n", index, value, value_of(index));
        return 1;
    }

    return 0;
}


static int32_t run_set_size_busy(const char *base) {
    int32_t failures = 0;
    int32_t id = create_elem(base, 7, DATA_TIMEOUT);
    int32_t rc = PLCTAG_STATUS_OK;
    int32_t is_write = 0;

    if(id < 0) { return 1; }

    for(is_write = 0; is_write < 2; is_write++) {
        const char *op = is_write ? "write" : "read";

        rc = is_write ? plc_tag_write(id, 0) : plc_tag_read(id, 0);
        if(rc != PLCTAG_STATUS_PENDING) {
            printf("FAIL: the %s returned %s, not PENDING, so nothing was tested.\n", op, plc_tag_decode_error(rc));
            failures++;
            continue;
        }

        rc = plc_tag_set_size(id, 8);
        if(rc != PLCTAG_ERR_BUSY) {
            printf("FAIL: plc_tag_set_size during a %s returned %s, not BUSY.\n", op, plc_tag_decode_error(rc));
            failures++;
        }

        rc = plc_tag_set_int_attribute(id, "size", 8);
        if(rc != PLCTAG_ERR_BUSY) {
            printf("FAIL: setting \"size\" during a %s returned %s, not BUSY.\n", op, plc_tag_decode_error(rc));
            failures++;
        }

        if(wait_not_pending(&id, 1, DATA_TIMEOUT) != PLCTAG_STATUS_OK) { failures++; }
    }

    rc = plc_tag_set_size(id, 8);
    if(rc < 0) {
        printf("FAIL: plc_tag_set_size on an idle tag returned %s.\n", plc_tag_decode_error(rc));
        failures++;
    }

    /* the attribute runs the same code: it resizes, reads back, and refuses a negative size. */
    rc = plc_tag_set_int_attribute(id, "size", 12);
    if(rc != PLCTAG_STATUS_OK) {
        printf("FAIL: setting \"size\" on an idle tag returned %s.\n", plc_tag_decode_error(rc));
        failures++;
    } else if(plc_tag_get_int_attribute(id, "size", -1) != 12 || plc_tag_get_size(id) != 12) {
        printf("FAIL: after setting \"size\" to 12 the attribute reads %d and plc_tag_get_size() %d.\n",
               plc_tag_get_int_attribute(id, "size", -1), plc_tag_get_size(id));
        failures++;
    }

    rc = plc_tag_set_int_attribute(id, "size", -1);
    if(rc != PLCTAG_ERR_BAD_PARAM || plc_tag_get_size(id) != 12) {
        printf("FAIL: setting \"size\" to -1 returned %s and left the size %d.\n", plc_tag_decode_error(rc),
               plc_tag_get_size(id));
        failures++;
    }

    plc_tag_destroy(id);

    return failures;
}


static int32_t run_read_cache(const char *base) {
    char attrs[ATTR_LEN];
    int32_t failures = 0;
    int32_t id = 0;
    int32_t conn_id = 0;
    int32_t rc = PLCTAG_STATUS_OK;
    int32_t calls = 0;
    int64_t real_reads = 0;
    int64_t end = 0;

    compat_snprintf(attrs, sizeof(attrs), "%s&elem_count=1&read_cache_ms=%d&name=TestBigArray[1]", base, CACHE_MS);

    id = plc_tag_create_ex(attrs, callback, NULL, DATA_TIMEOUT);
    if(id < 0) {
        printf("FAIL: unable to create the tag, %s.\n", plc_tag_decode_error(id));
        return 1;
    }

    compat_snprintf(attrs, sizeof(attrs), "%s&name=@connection", base);

    conn_id = plc_tag_create(attrs, DATA_TIMEOUT);
    if(conn_id < 0) {
        printf("FAIL: unable to create the @connection tag, %s.\n", plc_tag_decode_error(conn_id));
        plc_tag_destroy(id);
        return 1;
    }

    /* let the create's read fall out of the cache. */
    compat_sleep_ms(CACHE_MS + CACHE_POLL_MS, NULL);

    /* an async read fills the cache, so the next read is a hit. */
    rc = plc_tag_read(id, 0);
    if(rc != PLCTAG_STATUS_PENDING) {
        printf("FAIL: the async read returned %s, not PENDING.\n", plc_tag_decode_error(rc));
        failures++;
    }

    if(wait_not_pending(&id, 1, DATA_TIMEOUT) != PLCTAG_STATUS_OK) { failures++; }
    failures += check_value(id, 1);

    rc = plc_tag_read(id, 0);
    if(rc != PLCTAG_STATUS_OK) {
        printf("FAIL: the read after an async read returned %s, not a cache hit.\n", plc_tag_decode_error(rc));
        failures++;
        wait_not_pending(&id, 1, DATA_TIMEOUT);
    }

    /* blocking reads more often than the window: the hits must not keep it open. */
    compat_sleep_ms(CACHE_MS + CACHE_POLL_MS, NULL);

    /* a cache hit raises READ_COMPLETED too, so count the requests the connection sent. */
    real_reads = -plc_tag_get_int64_attribute(conn_id, "requests_sent", 0);

    end = compat_time_ms() + CACHE_RUN_MS;
    while(compat_time_ms() < end) {
        rc = plc_tag_read(id, DATA_TIMEOUT);
        if(rc != PLCTAG_STATUS_OK) {
            printf("FAIL: a read returned %s.\n", plc_tag_decode_error(rc));
            failures++;
            break;
        }

        calls++;
        compat_sleep_ms(CACHE_POLL_MS, NULL);
    }

    real_reads += plc_tag_get_int64_attribute(conn_id, "requests_sent", 0);

    printf("%" PRId32 " reads in %dms with a %dms cache reached the PLC %" PRId64 " time(s).\n", calls, CACHE_RUN_MS, CACHE_MS,
           real_reads);

    /* about one real read per window: more than one proves the window ends, fewer than half the calls that it works. */
    if(real_reads < 2 || real_reads * 2 > calls) {
        printf("FAIL: expected between 2 and %" PRId32 " reads to reach the PLC.\n", calls / 2);
        failures++;
    }

    failures += check_value(id, 1);

    plc_tag_destroy(conn_id);
    plc_tag_destroy(id);

    return failures;
}


/* The whole of TestBigArray needs more than one write request.  Every element is set, the auto
 * write starts, and once its first request is on the wire (the server holds the reply) element 0
 * is set again.  That set must reach the PLC through a follow-up write. */
static int32_t run_late_set(const char *base) {
    char attrs[ATTR_LEN];
    int32_t write_id = 0;
    int32_t read_id = 0;
    int32_t rc = PLCTAG_STATUS_OK;
    int32_t failures = 1;
    int32_t started_target = 0;
    int32_t bad = 0;
    int64_t deadline = 0;
    const int32_t new_value = 5;
    const int32_t late_value = 9;

    compat_snprintf(attrs, sizeof(attrs), "%s&elem_count=%d&name=TestBigArray&auto_sync_write_ms=%d", base, LATE_SET_ELEMS,
                    AUTO_WRITE_MS);
    write_id = plc_tag_create_ex(attrs, callback, NULL, DATA_TIMEOUT);
    compat_snprintf(attrs, sizeof(attrs), "%s&elem_count=%d&name=TestBigArray", base, LATE_SET_ELEMS);
    read_id = plc_tag_create(attrs, DATA_TIMEOUT);
    if(write_id < 0 || read_id < 0) {
        printf("ERROR: creating the late-set tags: %s / %s\n", plc_tag_decode_error(write_id), plc_tag_decode_error(read_id));
        goto done;
    }

    started_target = compat_atomic_load_int32(&writes_started) + 1;
    for(int32_t i = 0; i < LATE_SET_ELEMS; i++) { plc_tag_set_int32(write_id, i * 4, new_value); }

    deadline = compat_time_ms() + DATA_TIMEOUT;
    while(compat_atomic_load_int32(&writes_started) < started_target) {
        if(compat_time_ms() > deadline) {
            printf("ERROR: the auto write never started.\n");
            goto done;
        }
        compat_sleep_ms(5, NULL);
    }

    /* STARTED comes when the write is queued; give the first request time to go out. */
    compat_sleep_ms(LATE_SET_WAIT_MS, NULL);
    plc_tag_set_int32(write_id, 0, late_value);

    /* the follow-up write is not in flight when the first completes, so poll the PLC. */
    deadline = compat_time_ms() + MANY_TIMEOUT;
    do {
        rc = plc_tag_read(read_id, DATA_TIMEOUT);
        if(rc != PLCTAG_STATUS_OK) {
            printf("ERROR: reading TestBigArray back: %s\n", plc_tag_decode_error(rc));
            goto done;
        }
        bad = (plc_tag_get_int32(read_id, 0) != late_value);
        for(int32_t i = 1; i < LATE_SET_ELEMS; i++) { bad += (plc_tag_get_int32(read_id, i * 4) != new_value); }
    } while(bad && compat_time_ms() < deadline);

    if(bad) {
        printf("FAIL: %" PRId32 " element(s) wrong; element 0 holds %" PRId32 ", set to %" PRId32
               " after the write's first request went out.\n",
               bad, plc_tag_get_int32(read_id, 0), late_value);
    } else {
        printf("OK: the late set of element 0 reached the PLC, with %" PRId32 " write(s) started.\n",
               compat_atomic_load_int32(&writes_started));
        failures = 0;
    }

done:
    if(write_id >= 0) { plc_tag_destroy(write_id); }
    if(read_id >= 0) { plc_tag_destroy(read_id); }
    return failures;
}
