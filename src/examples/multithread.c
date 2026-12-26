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

#include "compat_utils.h"
#include <libplctag/lib/libplctag.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#define REQUIRED_VERSION 2, 4, 0

#define DATA_TIMEOUT 500

#define DEFAULT_THREADS (4)
#define MAX_THREADS (300)

/*
 * Many threads read, change and write one tag.  A mutex keeps each thread's read, change and
 * write together, so no thread writes back a value another thread has already changed.  Do not
 * take such a mutex in a tag callback: that can deadlock.
 *
 *     multithread --tag=<tag string> [--threads=N] [--seconds=S]
 *
 * N is 4 if not given.  Without --seconds it runs until ^C.  It exits with 1 if any read or write
 * failed.  For example, against a DINT in ab_server:
 *
 *     ab_server --plc=ControlLogix --path=1,0 --tag=TestDINTArray:DINT[10]
 *     multithread '--tag=protocol=ab-eip&gateway=127.0.0.1&path=1,0&plc=ControlLogix&name=TestDINTArray[0]'
 *
 * The tag must be one 2- or 4-byte integer, such as a Logix INT or DINT, a PCCC N7 word or a
 * Modbus holding register.  README.txt has tag strings.  Add read_cache_ms=<ms> to the tag
 * string to see how much a read cache saves when many threads read the same tag.  This WRITES to
 * the PLC.  Keep the thread count low against a real PLC.
 */

static compat_atomic_int32_t done = {0};

/* the number of read or write calls that failed, in all threads. */
static compat_atomic_int32_t failures = {0};

void interrupt_handler(void) { compat_atomic_store_int32(&done, 1); }


/* global to cheat on passing it to threads. */
volatile int32_t tag;

/* held by a thread for its whole read, change and write of the tag. */
static compat_mutex_t tag_mutex;

/* 2 or 4: the size of the tag's integer. */
static int32_t elem_size = 0;


/*
 * Thread function.  Just read until killed.
 */

void *thread_func(void *data) {
    int tid = (int)(intptr_t)data;
    int rc;
    int value;

    while(!compat_atomic_load_int32(&done)) {
        int64_t start;
        int64_t end;

        /* capture the starting time */
        start = compat_time_ms();

        compat_mutex_lock(&tag_mutex);

        rc = plc_tag_read(tag, DATA_TIMEOUT);

        if(rc != PLCTAG_STATUS_OK) {
            value = 1001;
        } else {
            value = (elem_size == 2) ? (int)plc_tag_get_int16(tag, 0) : (int)plc_tag_get_int32(tag, 0);

            /* increment the value */
            value = (value > 500 ? 0 : value + 1);

            // NOLINTNEXTLINE
            fprintf(stderr, "Thread %d setting tag to value %d.\n", tid, value);

            /* yes, we should be checking this return value too... */
            if(elem_size == 2) {
                plc_tag_set_int16(tag, 0, (int16_t)value);
            } else {
                plc_tag_set_int32(tag, 0, (int32_t)value);
            }

            /* write the value */
            rc = plc_tag_write(tag, DATA_TIMEOUT);
        }

        compat_mutex_unlock(&tag_mutex);

        /* give up the CPU */
        compat_sleep_ms(10, NULL);

        end = compat_time_ms();

        if(rc != PLCTAG_STATUS_OK) { compat_atomic_inc_int32(&failures); }

        // NOLINTNEXTLINE
        fprintf(stderr, "Thread %d got result %d with return code %s in %dms\n", tid, value, plc_tag_decode_error(rc),
                (int)(end - start));

        compat_sleep_ms(10, NULL);
    }

    return 0;
}


int main(int argc, char **argv) {
    int rc = PLCTAG_STATUS_OK;
    compat_thread_t thread[MAX_THREADS];
    int num_threads = DEFAULT_THREADS;
    int thread_id = 0;
    const char *tag_string = NULL;
    int64_t end_time = INT64_MAX;

    /* Set up the signal handler */
    compat_set_interrupt_handler(interrupt_handler);

    // NOLINTNEXTLINE
    fprintf(stderr, "Hit ^C to terminate the test.\n");

    /* check the library version. */
    if(plc_tag_check_lib_version(REQUIRED_VERSION) != PLCTAG_STATUS_OK) {
        // NOLINTNEXTLINE
        fprintf(stderr, "Required compatible library version %d.%d.%d not available!", REQUIRED_VERSION);
        exit(1);
    }

    for(int i = 1; i < argc; i++) {
        if(strncmp(argv[i], "--tag=", 6) == 0) {
            tag_string = argv[i] + 6;
        } else if(strncmp(argv[i], "--threads=", 10) == 0) {
            num_threads = (int)strtol(argv[i] + 10, NULL, 10);
        } else if(strncmp(argv[i], "--seconds=", 10) == 0) {
            end_time = compat_time_ms() + 1000 * (int64_t)strtol(argv[i] + 10, NULL, 10);
        } else {
            tag_string = NULL;
            break;
        }
    }

    if(!tag_string) {
        // NOLINTNEXTLINE
        fprintf(stderr, "Usage: %s --tag=<tag string> [--threads=N] [--seconds=S]\n", argv[0]);
        return 1;
    }

    if(num_threads < 1 || num_threads > MAX_THREADS) {
        // NOLINTNEXTLINE
        fprintf(stderr, "ERROR: the number of threads must be between 1 and %d!\n", MAX_THREADS);
        return 1;
    }

    /* create the tag */
    tag = plc_tag_create(tag_string, DATA_TIMEOUT);

    /* everything OK? */
    if(tag < 0) {
        // NOLINTNEXTLINE
        fprintf(stderr, "ERROR %s: Could not create tag!\n", plc_tag_decode_error(tag));
        return 1;
    }

    if((rc = plc_tag_status(tag)) != PLCTAG_STATUS_OK) {
        // NOLINTNEXTLINE
        fprintf(stderr, "Error setting up tag internal state. %s\n", plc_tag_decode_error(rc));
        plc_tag_destroy(tag);
        return 1;
    }

    /* read once to learn the size of the integer: some PLCs only give the type in a reply. */
    if((rc = plc_tag_read(tag, DATA_TIMEOUT)) != PLCTAG_STATUS_OK) {
        // NOLINTNEXTLINE
        fprintf(stderr, "ERROR %s: could not read the tag!\n", plc_tag_decode_error(rc));
        plc_tag_destroy(tag);
        return 1;
    }

    elem_size = plc_tag_get_int_attribute(tag, "elem_size", 0);
    if(elem_size != 2 && elem_size != 4) {
        // NOLINTNEXTLINE
        fprintf(stderr, "ERROR: the tag holds %d-byte elements; this example needs a 2- or 4-byte integer.\n", elem_size);
        plc_tag_destroy(tag);
        return 1;
    }

    if(compat_mutex_init(&tag_mutex) != 0) {
        // NOLINTNEXTLINE
        fprintf(stderr, "ERROR: could not create the mutex!\n");
        plc_tag_destroy(tag);
        return 1;
    }

    /* create the read threads */
    // NOLINTNEXTLINE
    fprintf(stderr, "Creating %d threads.\n", num_threads);

    for(thread_id = 0; thread_id < num_threads; thread_id++) {
        compat_thread_create(&thread[thread_id], thread_func, (void *)(intptr_t)thread_id);
    }

    /* wait until ^C or the end of --seconds. */
    while(!compat_atomic_load_int32(&done) && compat_time_ms() < end_time) { compat_sleep_ms(100, NULL); }

    compat_atomic_store_int32(&done, 1);

    for(thread_id = 0; thread_id < num_threads; thread_id++) { compat_thread_join(thread[thread_id], NULL); }

    compat_mutex_destroy(&tag_mutex);
    plc_tag_destroy(tag);

    // NOLINTNEXTLINE
    fprintf(stderr, "%d operations failed.\n", (int)compat_atomic_load_int32(&failures));

    return (compat_atomic_load_int32(&failures) == 0) ? 0 : 1;
}
