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
 * plc_tag_set_size() must fail and leave the size and the data alone on a tag whose size is not the
 * application's to choose: a Modbus or system tag has its data buffer inside the tag allocation, @tags
 * and @udt/N are filled by the PLC, and an @connection tag has no data.  Setting the "size" attribute
 * must fail the same way.
 *
 * With --access every other accessor is tried too.  A refused one returns PLCTAG_ERR_UNSUPPORTED, or a number
 * getter's error value, sets the tag's status to PLCTAG_ERR_UNSUPPORTED and leaves the data alone:
 *   read-only       the setters are refused: @identity, and the raw layout of @tags and @udt/N.
 *   raw-bytes-only  the getters are refused as well, except plc_tag_get_raw_bytes(): JSON, and @connection.
 *
 * Usage: test_set_size_fixed --tag=<attribs of one of those tags> [--access=read-only|raw-bytes-only]
 */

#include <float.h>
#include <inttypes.h>
#include <libplctag/lib/libplctag.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#define REQUIRED_VERSION 2, 5, 5
#define DATA_TIMEOUT_MS (5000)


static bool set_size_fails(int32_t tag, int32_t old_size, int32_t new_size);
static bool setters_are_refused(int32_t tag, int32_t size);
static bool getters_are_refused(int32_t tag);
static bool getters_work(int32_t tag);
static bool is_refused(int32_t tag, const char *call, bool result_is_right);
static void clear_status(int32_t tag);


int main(int argc, char **argv) {
    const char *tag_attribs = NULL;
    const char *access = NULL;
    int32_t tag = 0;
    int32_t size = 0;
    bool ok = true;

    for(int32_t i = 1; i < argc; i++) {
        if(strncmp(argv[i], "--tag=", 6) == 0) { tag_attribs = &argv[i][6]; }
        if(strncmp(argv[i], "--access=", 9) == 0) { access = &argv[i][9]; }
    }

    if(!tag_attribs || (access && strcmp(access, "read-only") != 0 && strcmp(access, "raw-bytes-only") != 0)) {
        fprintf(stderr, "Usage: %s --tag=<attribs of a tag of fixed size> [--access=read-only|raw-bytes-only]\n", argv[0]);
        return 1;
    }

    if(plc_tag_check_lib_version(REQUIRED_VERSION) != PLCTAG_STATUS_OK) {
        fprintf(stderr, "Required compatible library version %d.%d.%d not available!\n", REQUIRED_VERSION);
        return 1;
    }

    tag = plc_tag_create(tag_attribs, DATA_TIMEOUT_MS);
    if(tag < 0) {
        fprintf(stderr, "ERROR: create failed: %s\n", plc_tag_decode_error(tag));
        return 1;
    }

    /* @tags has no data before a read.  System and @connection tags may not support one. */
    (void)plc_tag_read(tag, DATA_TIMEOUT_MS);

    size = plc_tag_get_size(tag);
    fprintf(stderr, "Tag size is %" PRId32 " bytes.\n", size);

    if(size <= 0 && !strstr(tag_attribs, "name=@connection")) {
        fprintf(stderr, "FAIL: tag has no data.\n");
        ok = false;
    }

    ok = ok && set_size_fails(tag, size, size + 4096);
    if(size > 1) { ok = ok && set_size_fails(tag, size, size - 1); }

    if(access) {
        ok = setters_are_refused(tag, size) && ok;
        ok = (strcmp(access, "read-only") == 0 ? getters_work(tag) : getters_are_refused(tag)) && ok;
    }

    plc_tag_destroy(tag);
    plc_tag_shutdown();

    fprintf(stderr, "%s\n", ok ? "PASS" : "FAIL");

    return ok ? 0 : 1;
}


static bool set_size_fails(int32_t tag, int32_t old_size, int32_t new_size) {
    for(int32_t use_attr = 0; use_attr < 2; use_attr++) {
        const char *how = use_attr ? "plc_tag_set_int_attribute(\"size\")" : "plc_tag_set_size()";
        int32_t rc = use_attr ? plc_tag_set_int_attribute(tag, "size", new_size) : plc_tag_set_size(tag, new_size);

        fprintf(stderr, "%s with %" PRId32 " returned %s.\n", how, new_size, plc_tag_decode_error(rc));

        if(rc != PLCTAG_ERR_UNSUPPORTED) {
            fprintf(stderr, "FAIL: %s with %" PRId32 " did not return PLCTAG_ERR_UNSUPPORTED.\n", how, new_size);
            return false;
        }

        if(plc_tag_get_size(tag) != old_size) {
            fprintf(stderr, "FAIL: size changed to %" PRId32 ".\n", plc_tag_get_size(tag));
            return false;
        }
    }

    return true;
}


/* each call sets the status itself, so clear what the call before it left. */
#define SET_IS_REFUSED(call) \
    clear_status(tag);       \
    ok = is_refused(tag, #call, (call) == PLCTAG_ERR_UNSUPPORTED) && ok

#define GET_IS_REFUSED(call, error_value) \
    clear_status(tag);                    \
    ok = is_refused(tag, #call, (call) == (error_value)) && ok


static bool setters_are_refused(int32_t tag, int32_t size) {
    uint8_t *before = (uint8_t *)calloc(1, (size_t)size + 1);
    uint8_t *after = (uint8_t *)calloc(1, (size_t)size + 1);
    uint8_t bytes[2] = {0xA5, 0x5A};
    bool ok = (before && after);

    if(ok && size > 0) { ok = (plc_tag_get_raw_bytes(tag, 0, before, size) == PLCTAG_STATUS_OK); }

    SET_IS_REFUSED(plc_tag_set_bit(tag, 0, 1));
    SET_IS_REFUSED(plc_tag_set_bit(tag, 1, 0));
    SET_IS_REFUSED(plc_tag_set_uint8(tag, 0, 0xA5));
    SET_IS_REFUSED(plc_tag_set_int8(tag, 0, 0x5A));
    SET_IS_REFUSED(plc_tag_set_uint16(tag, 0, 0xA5A5));
    SET_IS_REFUSED(plc_tag_set_int16(tag, 0, 0x5A5A));
    SET_IS_REFUSED(plc_tag_set_uint32(tag, 0, 0xA5A5A5A5));
    SET_IS_REFUSED(plc_tag_set_int32(tag, 0, 0x5A5A5A5A));
    SET_IS_REFUSED(plc_tag_set_uint64(tag, 0, 0xA5A5A5A5));
    SET_IS_REFUSED(plc_tag_set_int64(tag, 0, 0x5A5A5A5A));
    SET_IS_REFUSED(plc_tag_set_float32(tag, 0, 1.5f));
    SET_IS_REFUSED(plc_tag_set_float64(tag, 0, 1.5));
    SET_IS_REFUSED(plc_tag_set_string(tag, 0, "x"));
    SET_IS_REFUSED(plc_tag_set_raw_bytes(tag, 0, bytes, (int)sizeof(bytes)));

    if(ok && size > 0) { ok = (plc_tag_get_raw_bytes(tag, 0, after, size) == PLCTAG_STATUS_OK); }

    if(before && after && memcmp(before, after, (size_t)size) != 0) {
        fprintf(stderr, "FAIL: a setter changed the data.\n");
        ok = false;
    }

    free(before);
    free(after);

    return ok;
}


static bool getters_are_refused(int32_t tag) {
    char text[16] = {0};
    bool ok = true;

    GET_IS_REFUSED(plc_tag_get_bit(tag, 0), PLCTAG_ERR_UNSUPPORTED);
    GET_IS_REFUSED(plc_tag_get_uint8(tag, 0), UINT8_MAX);
    GET_IS_REFUSED(plc_tag_get_int8(tag, 0), INT8_MIN);
    GET_IS_REFUSED(plc_tag_get_uint16(tag, 0), UINT16_MAX);
    GET_IS_REFUSED(plc_tag_get_int16(tag, 0), INT16_MIN);
    GET_IS_REFUSED(plc_tag_get_uint32(tag, 0), UINT32_MAX);
    GET_IS_REFUSED(plc_tag_get_int32(tag, 0), INT32_MIN);
    GET_IS_REFUSED(plc_tag_get_uint64(tag, 0), UINT64_MAX);
    GET_IS_REFUSED(plc_tag_get_int64(tag, 0), INT64_MIN);
    GET_IS_REFUSED(plc_tag_get_float32(tag, 0), FLT_MIN);
    GET_IS_REFUSED(plc_tag_get_float64(tag, 0), DBL_MIN);
    GET_IS_REFUSED(plc_tag_get_string(tag, 0, text, (int)sizeof(text)), PLCTAG_ERR_UNSUPPORTED);
    GET_IS_REFUSED(plc_tag_get_string_length(tag, 0), PLCTAG_ERR_UNSUPPORTED);
    GET_IS_REFUSED(plc_tag_get_string_capacity(tag, 0), PLCTAG_ERR_UNSUPPORTED);
    GET_IS_REFUSED(plc_tag_get_string_total_length(tag, 0), PLCTAG_ERR_UNSUPPORTED);

    return ok;
}


/* programs decode the raw layout with these. */
static bool getters_work(int32_t tag) {
    uint8_t bytes[4] = {0};
    bool ok = (plc_tag_get_raw_bytes(tag, 0, bytes, (int)sizeof(bytes)) == PLCTAG_STATUS_OK);

    ok = ok && plc_tag_get_uint8(tag, 0) == bytes[0] && plc_tag_status(tag) == PLCTAG_STATUS_OK;
    ok = ok && plc_tag_get_uint16(tag, 2) == (uint16_t)(bytes[2] | (bytes[3] << 8)) && plc_tag_status(tag) == PLCTAG_STATUS_OK;
    ok = ok && plc_tag_get_bit(tag, 0) == (bytes[0] & 1) && plc_tag_status(tag) == PLCTAG_STATUS_OK;

    if(!ok) { fprintf(stderr, "FAIL: a getter does not read the data.\n"); }

    return ok;
}


static bool is_refused(int32_t tag, const char *call, bool result_is_right) {
    int32_t status = plc_tag_status(tag);

    if(result_is_right && status == PLCTAG_ERR_UNSUPPORTED) { return true; }

    fprintf(stderr, "FAIL: %s was not refused: %s, status %s.\n", call, result_is_right ? "right result" : "wrong result",
            plc_tag_decode_error(status));

    return false;
}


/* OK, or PLCTAG_ERR_NO_DATA on a tag without data. */
static void clear_status(int32_t tag) {
    uint8_t byte = 0;

    (void)plc_tag_get_raw_bytes(tag, 0, &byte, 1);
}
