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
 * Create many tags and read them all at once, without waiting on each one.  A callback tells the
 * program when each create and each read is done.
 *
 *     async --tag=<tag string with %d> [--count=N]
 *
 * The %d in the tag string is replaced by 0 to N-1, giving N tags; N is 10 if not given.  For
 * example, to read elements 0 to 9 of a DINT array in ab_server, one tag each:
 *
 *     ab_server --plc=ControlLogix --path=1,0 --tag=TestBigArray:DINT[10]
 *     async '--tag=protocol=ab-eip&gateway=127.0.0.1&path=1,0&plc=ControlLogix&name=TestBigArray[%d]'
 *
 * Other kinds of PLC: name=N7:%d on PLC/5, SLC 500 and MicroLogix, name=hr%d on Modbus.
 * README.txt has full tag strings.
 *
 * Starting every operation before waiting for any lets the library pack requests together and
 * keep several in flight, which is much faster than reading one tag after another.
 *
 * The callback runs on a library thread, with the tag's mutex held.  It must not block or wait
 * for anything, so it only records what happened; main() does the rest.
 */

#include "compat_utils.h"
#include <libplctag/lib/libplctag.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRED_VERSION 2, 4, 0

#define DEFAULT_COUNT (10)
#define MAX_COUNT (1000)
#define DATA_TIMEOUT (5000)
#define MAX_TAG_STRING (1024)


/* what the callback records for one tag.  Set on a library thread, read in main(). */
typedef struct {
    compat_atomic_int32_t create_status;
    compat_atomic_int32_t read_status;
} tag_state_t;

static tag_state_t state[MAX_COUNT];

/* how many creates and reads have ended, well or not. */
static compat_atomic_int32_t creates_done = {0};
static compat_atomic_int32_t reads_done = {0};


static void tag_callback(int32_t tag_id, int event, int status, void *userdata);
static int32_t wait_for(compat_atomic_int32_t *counter, int32_t count, const char *what);
static int32_t make_tag_string(char *buf, size_t buf_size, const char *pattern, int32_t index);


int main(int argc, char **argv) {
    const char *pattern = NULL;
    int32_t count = DEFAULT_COUNT;
    int32_t tags[MAX_COUNT] = {0};
    int32_t rc = PLCTAG_STATUS_OK;
    int64_t start = 0;

    if(plc_tag_check_lib_version(REQUIRED_VERSION) != PLCTAG_STATUS_OK) {
        fprintf(stderr, "Required compatible library version %d.%d.%d not available!\n", REQUIRED_VERSION);
        return 1;
    }

    for(int32_t i = 1; i < argc; i++) {
        if(strncmp(argv[i], "--tag=", 6) == 0) {
            pattern = argv[i] + 6;
        } else if(strncmp(argv[i], "--count=", 8) == 0) {
            count = (int32_t)strtol(argv[i] + 8, NULL, 10);
        } else {
            pattern = NULL;
            break;
        }
    }

    if(!pattern) {
        fprintf(stderr, "Usage: %s --tag=<tag string with %%d> [--count=N]\n", argv[0]);
        return 1;
    }

    if(count < 1 || count > MAX_COUNT || !strstr(pattern, "%d")) {
        fprintf(stderr, "ERROR: the count must be 1 to %d and the tag string must contain %%d.\n", MAX_COUNT);
        return 1;
    }

    start = compat_time_ms();

    do {
        /*
         * Timeout 0: each create returns its handle at once and the library connects in the
         * background.  The index goes in as the user data, so the callback knows which tag it is.
         */
        for(int32_t i = 0; i < count; i++) {
            char tag_string[MAX_TAG_STRING] = {0};

            if((rc = make_tag_string(tag_string, sizeof(tag_string), pattern, i)) != PLCTAG_STATUS_OK) { break; }

            compat_atomic_store_int32(&state[i].create_status, PLCTAG_STATUS_PENDING);
            compat_atomic_store_int32(&state[i].read_status, PLCTAG_STATUS_PENDING);

            tags[i] = plc_tag_create_ex(tag_string, tag_callback, (void *)(intptr_t)i, 0);
            if(tags[i] < 0) {
                fprintf(stderr, "ERROR %s: could not create tag %d!\n", plc_tag_decode_error(tags[i]), (int)i);
                rc = tags[i];
                tags[i] = 0;
                break;
            }
        }

        if(rc != PLCTAG_STATUS_OK) { break; }

        if((rc = wait_for(&creates_done, count, "creates")) != PLCTAG_STATUS_OK) { break; }

        for(int32_t i = 0; i < count; i++) {
            if((rc = compat_atomic_load_int32(&state[i].create_status)) != PLCTAG_STATUS_OK) {
                fprintf(stderr, "ERROR %s: tag %d was not created!\n", plc_tag_decode_error(rc), (int)i);
                break;
            }
        }

        if(rc != PLCTAG_STATUS_OK) { break; }

        printf("Created %d tags in %lld ms.\n", (int)count, (long long)(compat_time_ms() - start));

        /* start every read, then wait for the callbacks.  PENDING means the read is under way. */
        start = compat_time_ms();

        for(int32_t i = 0; i < count; i++) {
            rc = plc_tag_read(tags[i], 0);

            if(rc != PLCTAG_STATUS_OK && rc != PLCTAG_STATUS_PENDING) {
                fprintf(stderr, "ERROR %s: could not start the read of tag %d!\n", plc_tag_decode_error(rc), (int)i);
                break;
            }

            rc = PLCTAG_STATUS_OK;
        }

        if(rc != PLCTAG_STATUS_OK) { break; }

        if((rc = wait_for(&reads_done, count, "reads")) != PLCTAG_STATUS_OK) { break; }

        printf("Read %d tags in %lld ms.\n", (int)count, (long long)(compat_time_ms() - start));

        /* the reads are over, so the data is safe to use. */
        for(int32_t i = 0; i < count; i++) {
            int32_t status = compat_atomic_load_int32(&state[i].read_status);

            if(status != PLCTAG_STATUS_OK) {
                printf("  tag %d: %s\n", (int)i, plc_tag_decode_error(status));
                rc = status;
            } else if(plc_tag_get_size(tags[i]) >= 4) {
                printf("  tag %d: %d\n", (int)i, (int)plc_tag_get_int32(tags[i], 0));
            } else {
                printf("  tag %d: %d\n", (int)i, (int)plc_tag_get_int16(tags[i], 0));
            }
        }
    } while(0);

    for(int32_t i = 0; i < count; i++) {
        if(tags[i] > 0) { plc_tag_destroy(tags[i]); }
    }

    return (rc == PLCTAG_STATUS_OK) ? 0 : 1;
}


/* record the end of a create or a read.  Nothing here blocks. */
void tag_callback(int32_t tag_id, int event, int status, void *userdata) {
    int32_t i = (int32_t)(intptr_t)userdata;

    (void)tag_id;

    switch(event) {
        case PLCTAG_EVENT_CREATED:
            compat_atomic_store_int32(&state[i].create_status, (int32_t)status);
            compat_atomic_inc_int32(&creates_done);
            break;

        case PLCTAG_EVENT_READ_COMPLETED:
            compat_atomic_store_int32(&state[i].read_status, (int32_t)status);
            compat_atomic_inc_int32(&reads_done);
            break;

        default: break;
    }
}


/* wait until the callbacks have counted every tag. */
int32_t wait_for(compat_atomic_int32_t *counter, int32_t count, const char *what) {
    int64_t end_time = compat_time_ms() + DATA_TIMEOUT;

    while(compat_atomic_load_int32(counter) < count) {
        if(compat_time_ms() > end_time) {
            fprintf(stderr, "ERROR: only %d of %d %s finished in time!\n", (int)compat_atomic_load_int32(counter), (int)count, what);
            return PLCTAG_ERR_TIMEOUT;
        }

        compat_sleep_ms(1, NULL);
    }

    return PLCTAG_STATUS_OK;
}


/* the pattern with its first %d replaced by the index.  The pattern is never used as a format. */
int32_t make_tag_string(char *buf, size_t buf_size, const char *pattern, int32_t index) {
    const char *mark = strstr(pattern, "%d");
    int32_t len = compat_snprintf(buf, buf_size, "%.*s%d%s", (int)(mark - pattern), pattern, (int)index, mark + 2);

    if(len < 0 || (size_t)len >= buf_size) {
        fprintf(stderr, "ERROR: the tag string is too long!\n");
        return PLCTAG_ERR_TOO_LARGE;
    }

    return PLCTAG_STATUS_OK;
}
