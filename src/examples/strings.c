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
 * Print every string in a string tag.  With --write, give each one a new value, write the tag and
 * print the strings again.
 *
 *     strings --tag=<tag string> [--write]
 *
 * For example, against a STRING array in ab_server:
 *
 *     ab_server --plc=ControlLogix --path=1,0 --tag=TestSTRINGArray:STRING[4]
 *     strings '--tag=protocol=ab-eip&gateway=127.0.0.1&path=1,0&plc=ControlLogix&elem_count=4&name=TestSTRINGArray' --write
 *
 * The library knows the standard string type of each PLC: STRING on Logix, Micro800 and Omron,
 * the ST file on PLC/5, SLC 500 and MicroLogix.  For anything else, such as a Logix UDT used as
 * a shorter string, the tag string must describe the layout with the str_* attributes, or the
 * library reads and writes the wrong bytes.  README.txt has an example.
 *
 * Strings can differ in size, so the loops step through the buffer with
 * plc_tag_get_string_total_length() rather than a fixed element size.  A Micro800 sends its
 * strings packed at their length, so writing a string of a new length changes the size of the
 * tag's buffer: add allow_field_resize=1 to the tag string, or the write is refused.
 */

#include "compat_utils.h"
#include <libplctag/lib/libplctag.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRED_VERSION 2, 4, 0

#define DATA_TIMEOUT (5000)
#define MAX_TEXT (256)


static int32_t print_strings(int32_t tag);
static int32_t set_strings(int32_t tag);


int main(int argc, char **argv) {
    const char *tag_string = NULL;
    bool write = false;
    int32_t tag = 0;
    int32_t rc = PLCTAG_STATUS_OK;

    if(plc_tag_check_lib_version(REQUIRED_VERSION) != PLCTAG_STATUS_OK) {
        fprintf(stderr, "Required compatible library version %d.%d.%d not available!\n", REQUIRED_VERSION);
        return 1;
    }

    for(int32_t i = 1; i < argc; i++) {
        if(strncmp(argv[i], "--tag=", 6) == 0) {
            tag_string = argv[i] + 6;
        } else if(strcmp(argv[i], "--write") == 0) {
            write = true;
        } else {
            tag_string = NULL;
            break;
        }
    }

    if(!tag_string) {
        fprintf(stderr, "Usage: %s --tag=<tag string> [--write]\n", argv[0]);
        return 1;
    }

    tag = plc_tag_create(tag_string, DATA_TIMEOUT);
    if(tag < 0) {
        fprintf(stderr, "ERROR %s: could not create the tag!\n", plc_tag_decode_error(tag));
        return 1;
    }

    do {
        rc = plc_tag_read(tag, DATA_TIMEOUT);
        if(rc != PLCTAG_STATUS_OK) {
            fprintf(stderr, "ERROR %s: could not read the tag!\n", plc_tag_decode_error(rc));
            break;
        }

        if((rc = print_strings(tag)) != PLCTAG_STATUS_OK || !write) { break; }

        if((rc = set_strings(tag)) != PLCTAG_STATUS_OK) { break; }

        /* the whole tag goes to the PLC: every string in it. */
        rc = plc_tag_write(tag, DATA_TIMEOUT);
        if(rc != PLCTAG_STATUS_OK) {
            fprintf(stderr, "ERROR %s: could not write the tag!\n", plc_tag_decode_error(rc));
            break;
        }

        rc = plc_tag_read(tag, DATA_TIMEOUT);
        if(rc != PLCTAG_STATUS_OK) {
            fprintf(stderr, "ERROR %s: could not read the tag again!\n", plc_tag_decode_error(rc));
            break;
        }

        printf("After the write:\n");
        rc = print_strings(tag);
    } while(0);

    plc_tag_destroy(tag);

    return (rc == PLCTAG_STATUS_OK) ? 0 : 1;
}


int32_t print_strings(int32_t tag) {
    int32_t size = plc_tag_get_size(tag);
    int32_t offset = 0;

    for(int32_t num = 0; offset < size; num++) {
        /* +1 for the C string's nul, which the PLC's string does not have. */
        int32_t buf_size = plc_tag_get_string_length(tag, offset) + 1;
        /* the count word, the characters and any padding: where the next string starts. */
        int32_t total_length = plc_tag_get_string_total_length(tag, offset);
        char *buf = NULL;
        int32_t rc = PLCTAG_STATUS_OK;

        if(buf_size < 1) {
            fprintf(stderr, "ERROR %s: could not get the length of string %d!\n", plc_tag_decode_error(buf_size - 1), (int)num);
            return buf_size - 1;
        }

        if(total_length < 0) {
            fprintf(stderr, "ERROR %s: could not get the size of string %d!\n", plc_tag_decode_error(total_length), (int)num);
            return total_length;
        }

        if(!(buf = (char *)malloc((size_t)buf_size))) {
            fprintf(stderr, "ERROR: out of memory for string %d!\n", (int)num);
            return PLCTAG_ERR_NO_MEM;
        }

        rc = plc_tag_get_string(tag, offset, buf, buf_size);
        if(rc == PLCTAG_STATUS_OK) {
            printf("  string %d (%d of %d characters): \"%s\"\n", (int)num, (int)(buf_size - 1),
                   (int)plc_tag_get_string_capacity(tag, offset), buf);
        } else {
            fprintf(stderr, "ERROR %s: could not get string %d!\n", plc_tag_decode_error(rc), (int)num);
        }

        free(buf);

        if(rc != PLCTAG_STATUS_OK) { return rc; }

        offset += total_length;
    }

    return PLCTAG_STATUS_OK;
}


int32_t set_strings(int32_t tag) {
    int32_t offset = 0;
    int64_t now = compat_time_ms();
    bool fixed = (plc_tag_get_int_attribute(tag, "str_is_fixed_length", 1) != 0);

    /* setting a packed string to a new length resizes the buffer, so ask for the size each time. */
    for(int32_t num = 0; offset < plc_tag_get_size(tag); num++) {
        char text[MAX_TEXT] = {0};
        int32_t capacity = plc_tag_get_string_capacity(tag, offset);
        int32_t total_length = 0;
        int32_t rc = PLCTAG_STATUS_OK;

        if(capacity < 0) {
            fprintf(stderr, "ERROR %s: could not get the capacity of string %d!\n", plc_tag_decode_error(capacity), (int)num);
            return capacity;
        }

        /*
         * A fixed-size string longer than its capacity is refused, so cut it to fit.  A packed
         * string reports its current length as its capacity; it can grow if the tag string has
         * allow_field_resize=1, and the PLC sets the real limit.
         */
        compat_snprintf(text, sizeof(text), "string %d at %lld ms", (int)num, (long long)(now % 100000));
        if(fixed && capacity < MAX_TEXT) { text[capacity] = 0; }

        rc = plc_tag_set_string(tag, offset, text);
        if(rc != PLCTAG_STATUS_OK) {
            fprintf(stderr, "ERROR %s: could not set string %d!\n", plc_tag_decode_error(rc), (int)num);
            return rc;
        }

        total_length = plc_tag_get_string_total_length(tag, offset);
        if(total_length < 0) {
            fprintf(stderr, "ERROR %s: could not get the size of string %d!\n", plc_tag_decode_error(total_length), (int)num);
            return total_length;
        }

        offset += total_length;
    }

    return PLCTAG_STATUS_OK;
}
