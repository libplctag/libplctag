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
 * Tags on one array of packed (variable-length) strings, as on a Micro800 or an Omron NJ/NX.
 * The writer sets new strings, which changes the array's size, and writes them.  The readers,
 * separate tags, then read the array: their size must follow the change, up and down, and their
 * strings and bytes must match what the writer wrote.  A reader that kept its old size would
 * show stale bytes at its end after the array shrinks.
 *
 * The readers read at the same time, so on an Omron their requests are packed.  An Omron fails a
 * read whose reply does not fit in the packed reply, so strings that grew must not overfill it.
 *
 * Usage: test_string_size_change --tag=<attribs of a packed string array, with elem_count>
 * The writer gets &allow_field_resize=1 added; the readers use the attributes as given.
 */

#include "compat_utils.h"
#include <inttypes.h>
#include <libplctag/lib/libplctag.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#define REQUIRED_VERSION 2, 5, 5
#define DATA_TIMEOUT_MS (5000)
#define MAX_ELEMS (16)
#define NUM_READERS (32)
#define MAX_STR (64)
#define MAX_TAG_BYTES (2048)
#define MAX_ATTRIBS (1024)


/* the string lengths each round writes: they grow, shrink, empty out and grow again. */
static const int rounds[][4] = {{1, 2, 3, 4}, {20, 0, 5, 30}, {0, 0, 0, 0}, {40, 40, 40, 40}, {3, 1, 0, 2}, {1, 2, 3, 4}};

static int failures = 0;


static int string_offset(int32_t tag, int index) {
    int offset = 0;

    for(int i = 0; i < index; i++) {
        int total = plc_tag_get_string_total_length(tag, offset);

        if(total < 0) { return total; }

        offset += total;
    }

    return offset;
}


/* element i of round r: length rounds[r][i] of one letter, different in every round and element. */
static void expected_string(int round, int index, char *buf) {
    int len = rounds[round][index];

    memset(buf, 'A' + ((round * 4 + index) % 26), (size_t)len);
    buf[len] = 0;
}


/* wait for the reader's read to end, then compare its data with the writer's. */
static void check_reader(int32_t writer, int32_t reader, int elems, int round) {
    char want[MAX_STR + 1];
    char got[MAX_STR + 1] = {0};
    uint8_t writer_bytes[MAX_TAG_BYTES];
    uint8_t reader_bytes[MAX_TAG_BYTES];
    int64_t end_time = compat_time_ms() + DATA_TIMEOUT_MS;
    int rc = plc_tag_status(reader);
    int writer_size = 0;
    int reader_size = 0;

    while(rc == PLCTAG_STATUS_PENDING && compat_time_ms() < end_time) {
        compat_sleep_ms(1, NULL);
        rc = plc_tag_status(reader);
    }

    if(rc != PLCTAG_STATUS_OK) {
        printf("FAIL: round %d: read returned %s.\n", round, plc_tag_decode_error(rc));
        failures++;
        return;
    }

    writer_size = plc_tag_get_size(writer);
    reader_size = plc_tag_get_size(reader);

    if(writer_size != reader_size || writer_size > MAX_TAG_BYTES) {
        printf("FAIL: round %d: the reader has %d bytes, the writer %d.\n", round, reader_size, writer_size);
        failures++;
        return;
    }

    for(int i = 0; i < elems; i++) {
        int offset = string_offset(reader, i);

        expected_string(round, i % 4, want);
        rc = (offset < 0) ? offset : plc_tag_get_string(reader, offset, got, (int)sizeof(got));
        if(rc != PLCTAG_STATUS_OK || strcmp(got, want) != 0) {
            printf("FAIL: round %d: element %d reads \"%s\" (%s), not \"%s\".\n", round, i, got, plc_tag_decode_error(rc), want);
            failures++;
        }
    }

    if(plc_tag_get_raw_bytes(writer, 0, writer_bytes, writer_size) != PLCTAG_STATUS_OK
       || plc_tag_get_raw_bytes(reader, 0, reader_bytes, reader_size) != PLCTAG_STATUS_OK
       || memcmp(writer_bytes, reader_bytes, (size_t)writer_size) != 0) {
        printf("FAIL: round %d: the reader's bytes differ from the writer's.\n", round);
        failures++;
    }
}


static void run_round(int32_t writer, int32_t *readers, int elems, int round) {
    char want[MAX_STR + 1];
    int rc = PLCTAG_STATUS_OK;

    /* set the elements in order: each set moves the ones after it. */
    for(int i = 0; i < elems; i++) {
        int offset = string_offset(writer, i);

        expected_string(round, i % 4, want);
        rc = (offset < 0) ? offset : plc_tag_set_string(writer, offset, want);
        if(rc != PLCTAG_STATUS_OK) {
            printf("FAIL: round %d: setting element %d returned %s.\n", round, i, plc_tag_decode_error(rc));
            failures++;
            return;
        }
    }

    rc = plc_tag_write(writer, DATA_TIMEOUT_MS);
    if(rc != PLCTAG_STATUS_OK) {
        printf("FAIL: round %d: write returned %s.\n", round, plc_tag_decode_error(rc));
        failures++;
        return;
    }

    for(int i = 0; i < NUM_READERS; i++) { plc_tag_read(readers[i], 0); }
    for(int i = 0; i < NUM_READERS; i++) { check_reader(writer, readers[i], elems, round); }
}


int main(int argc, char **argv) {
    const char *tag_attribs = NULL;
    char writer_attribs[MAX_ATTRIBS];
    int32_t writer = 0;
    int32_t readers[NUM_READERS] = {0};
    int elems = 0;

    for(int i = 1; i < argc; i++) {
        if(strncmp(argv[i], "--tag=", 6) == 0) { tag_attribs = &argv[i][6]; }
    }

    if(!tag_attribs) {
        fprintf(stderr, "Usage: %s --tag=<attribs of a packed string array, with elem_count>\n", argv[0]);
        return 1;
    }

    if(plc_tag_check_lib_version(REQUIRED_VERSION) != PLCTAG_STATUS_OK) {
        fprintf(stderr, "Required compatible library version %d.%d.%d not available!\n", REQUIRED_VERSION);
        return 1;
    }

    snprintf(writer_attribs, sizeof(writer_attribs), "%s&allow_field_resize=1", tag_attribs);

    writer = plc_tag_create(writer_attribs, DATA_TIMEOUT_MS);
    if(writer < 0) {
        fprintf(stderr, "ERROR: create of the writer failed: %s.\n", plc_tag_decode_error(writer));
        return 1;
    }

    for(int i = 0; i < NUM_READERS; i++) {
        readers[i] = plc_tag_create(tag_attribs, DATA_TIMEOUT_MS);
        if(readers[i] < 0) {
            fprintf(stderr, "ERROR: create of reader %d failed: %s.\n", i, plc_tag_decode_error(readers[i]));
            return 1;
        }
    }

    elems = plc_tag_get_int_attribute(writer, "elem_count", 0);
    if(elems < 1 || elems > MAX_ELEMS) {
        fprintf(stderr, "ERROR: elem_count %d is not 1 to %d.\n", elems, MAX_ELEMS);
        return 1;
    }

    for(int round = 0; round < (int)(sizeof(rounds) / sizeof(rounds[0])); round++) { run_round(writer, readers, elems, round); }

    plc_tag_destroy(writer);
    for(int i = 0; i < NUM_READERS; i++) { plc_tag_destroy(readers[i]); }
    plc_tag_shutdown();

    printf("%s: %d failure(s).\n", failures ? "FAILED" : "PASSED", failures);

    return failures ? 1 : 0;
}
