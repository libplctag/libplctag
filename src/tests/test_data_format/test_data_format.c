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
 * data_format on @tags, @udts and @udt/N.
 *
 * Without --expect: create the tag, read it twice, and check that both reads agree on the size,
 * the bytes and elem_count.  It prints the data_format attribute and, for json, the data on one
 * line after "JSON: " for the test runner to parse.  For a json @tags or @udts read, elem_count must
 * be the number of entries.
 *
 * With --expect=<error name>, e.g. --expect=PLCTAG_ERR_BAD_PARAM, the create must fail with
 * that error.  With --expect=PLCTAG_STATUS_OK the create must succeed, and the tag is not read: a
 * tag other than @tags, @udts or @udt/N ignores data_format.
 *
 * Usage: test_data_format --tag=<attribs> [--expect=<error name>]
 */

#include <inttypes.h>
#include <libplctag/lib/libplctag.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#define REQUIRED_VERSION 2, 7, 5

/* @udts asks a Logix PLC about each of 4095 possible UDTs. */
#define DATA_TIMEOUT_MS (120000)
#define FORMAT_NAME_SIZE (16)
#define TAGS_JSON_PREFIX "{\"format\":\"libplctag.tags\""
#define TAGS_JSON_ENTRY "\"instance_id\":"
#define UDTS_JSON_PREFIX "{\"format\":\"libplctag.udts\""
#define UDTS_JSON_ENTRY "{\"format\":\"libplctag.udt\""


static int32_t check_create(const char *tag_attribs, const char *expect);
static int32_t check_reads(const char *tag_attribs);
static bool read_data(int32_t tag, int32_t *size, int32_t *elem_count, uint8_t **data);
static bool check_json(const uint8_t *data, int32_t size, int32_t elem_count);
static bool check_entries(const uint8_t *data, int32_t size, const char *prefix, const char *entry, int32_t elem_count);
static int32_t count_text(const uint8_t *data, int32_t size, const char *text);


int main(int argc, char **argv) {
    const char *tag_attribs = NULL;
    const char *expect = NULL;

    for(int32_t i = 1; i < argc; i++) {
        if(strncmp(argv[i], "--tag=", 6) == 0) { tag_attribs = &argv[i][6]; }
        if(strncmp(argv[i], "--expect=", 9) == 0) { expect = &argv[i][9]; }
    }

    if(!tag_attribs) {
        fprintf(stderr, "Usage: %s --tag=<attribs> [--expect=<error name>]\n", argv[0]);
        return 1;
    }

    if(plc_tag_check_lib_version(REQUIRED_VERSION) != PLCTAG_STATUS_OK) {
        fprintf(stderr, "Required compatible library version %d.%d.%d not available!\n", REQUIRED_VERSION);
        return 1;
    }

    if(expect) { return check_create(tag_attribs, expect); }

    return check_reads(tag_attribs);
}


static int32_t check_create(const char *tag_attribs, const char *expect) {
    int32_t tag = plc_tag_create(tag_attribs, DATA_TIMEOUT_MS);
    const char *result = plc_tag_decode_error(tag < 0 ? tag : PLCTAG_STATUS_OK);
    bool ok = (strcmp(result, expect) == 0);

    fprintf(stderr, "The create returned %s, expected %s.\n", result, expect);

    if(tag >= 0) { plc_tag_destroy(tag); }

    fprintf(stderr, "%s\n", ok ? "PASS" : "FAIL");

    return ok ? 0 : 1;
}


static int32_t check_reads(const char *tag_attribs) {
    int32_t tag = plc_tag_create(tag_attribs, DATA_TIMEOUT_MS);
    char format[FORMAT_NAME_SIZE] = {0};
    int32_t size[2] = {0};
    int32_t elem_count[2] = {0};
    uint8_t *data[2] = {NULL, NULL};
    bool ok = true;

    if(tag < 0) {
        fprintf(stderr, "ERROR: create failed: %s\n", plc_tag_decode_error(tag));
        return 1;
    }

    if(plc_tag_get_byte_array_attribute(tag, "data_format", (uint8_t *)format, (int)sizeof(format) - 1) < 0) {
        fprintf(stderr, "FAIL: the data_format attribute cannot be read.\n");
        ok = false;
    }

    fprintf(stderr, "data_format is \"%s\".\n", format);

    for(int32_t pass = 0; pass < 2 && ok; pass++) {
        ok = read_data(tag, &size[pass], &elem_count[pass], &data[pass]);
        if(ok) {
            fprintf(stderr, "Read %" PRId32 ": size %" PRId32 " bytes, elem_count %" PRId32 ".\n", pass + 1, size[pass],
                    elem_count[pass]);
        }
    }

    if(ok && (size[0] != size[1] || elem_count[0] != elem_count[1] || memcmp(data[0], data[1], (size_t)size[0]) != 0)) {
        fprintf(stderr, "FAIL: the two reads differ.\n");
        ok = false;
    }

    if(ok && strcmp(format, "json") == 0) { ok = check_json(data[0], size[0], elem_count[0]); }

    free(data[0]);
    free(data[1]);
    plc_tag_destroy(tag);

    fprintf(stderr, "%s\n", ok ? "PASS" : "FAIL");

    return ok ? 0 : 1;
}


/* read the tag and copy its data out; the caller frees *data. */
static bool read_data(int32_t tag, int32_t *size, int32_t *elem_count, uint8_t **data) {
    int32_t rc = plc_tag_read(tag, DATA_TIMEOUT_MS);

    if(rc != PLCTAG_STATUS_OK) {
        fprintf(stderr, "ERROR: read failed: %s\n", plc_tag_decode_error(rc));
        return false;
    }

    *size = plc_tag_get_size(tag);
    *elem_count = plc_tag_get_int_attribute(tag, "elem_count", -1);

    if(*size <= 0) {
        fprintf(stderr, "ERROR: the tag is empty (size %" PRId32 ").\n", *size);
        return false;
    }

    *data = (uint8_t *)malloc((size_t)*size);
    if(!*data) {
        fprintf(stderr, "ERROR: out of memory.\n");
        return false;
    }

    rc = plc_tag_get_raw_bytes(tag, 0, *data, *size);
    if(rc != PLCTAG_STATUS_OK) {
        fprintf(stderr, "ERROR: copying the data failed: %s\n", plc_tag_decode_error(rc));
        return false;
    }

    return true;
}


/* print the JSON on one line; it has no zero byte, and a @tags or @udts listing has elem_count entries. */
static bool check_json(const uint8_t *data, int32_t size, int32_t elem_count) {
    fprintf(stderr, "JSON: ");
    fwrite(data, 1, (size_t)size, stderr);
    fprintf(stderr, "\n");

    if(memchr(data, 0, (size_t)size)) {
        fprintf(stderr, "FAIL: the JSON has a zero byte in it.\n");
        return false;
    }

    return check_entries(data, size, TAGS_JSON_PREFIX, TAGS_JSON_ENTRY, elem_count)
           && check_entries(data, size, UDTS_JSON_PREFIX, UDTS_JSON_ENTRY, elem_count);
}


/* JSON that starts with prefix has elem_count entries; any other is not checked. */
static bool check_entries(const uint8_t *data, int32_t size, const char *prefix, const char *entry, int32_t elem_count) {
    int32_t entries = count_text(data, size, entry);

    if(size < (int32_t)strlen(prefix) || memcmp(data, prefix, strlen(prefix)) != 0 || entries == elem_count) { return true; }

    fprintf(stderr, "FAIL: the listing has %" PRId32 " entries but elem_count is %" PRId32 ".\n", entries, elem_count);

    return false;
}


/* how many times text appears in data. */
static int32_t count_text(const uint8_t *data, int32_t size, const char *text) {
    int32_t len = (int32_t)strlen(text);
    int32_t count = 0;

    for(int32_t i = 0; i + len <= size; i++) {
        if(memcmp(data + i, text, (size_t)len) == 0) { count++; }
    }

    return count;
}
