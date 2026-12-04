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
 * Read an integer tag, add one to every element, write it back and read it again.
 *
 *     simple --tag=<tag string>
 *
 * For example, against a DINT array in ab_server:
 *
 *     ab_server --plc=ControlLogix --path=1,0 --tag=TestBigArray:DINT[10]
 *     simple '--tag=protocol=ab-eip&gateway=127.0.0.1&path=1,0&plc=ControlLogix&elem_count=10&name=TestBigArray'
 *
 * README.txt has a tag string for each kind of PLC, Modbus included.  The elements must be
 * integers of 1, 2, 4 or 8 bytes.  This WRITES to the PLC: do not point it at a tag that
 * controls anything.
 */

#include <libplctag/lib/libplctag.h>
#include <stdio.h>
#include <string.h>

#define REQUIRED_VERSION 2, 4, 0

#define DATA_TIMEOUT (5000)


static int64_t get_elem(int32_t tag, int32_t offset, int32_t elem_size);
static int32_t set_elem(int32_t tag, int32_t offset, int32_t elem_size, int64_t value);
static void print_elems(int32_t tag, int32_t elem_size, int32_t elem_count);


int main(int argc, char **argv) {
    const char *tag_string = NULL;
    int32_t tag = 0;
    int32_t rc = PLCTAG_STATUS_OK;
    int32_t elem_size = 0;
    int32_t elem_count = 0;

    if(plc_tag_check_lib_version(REQUIRED_VERSION) != PLCTAG_STATUS_OK) {
        fprintf(stderr, "Required compatible library version %d.%d.%d not available!\n", REQUIRED_VERSION);
        return 1;
    }

    for(int32_t i = 1; i < argc; i++) {
        if(strncmp(argv[i], "--tag=", 6) == 0) {
            tag_string = argv[i] + 6;
        } else {
            tag_string = NULL;
            break;
        }
    }

    if(!tag_string) {
        fprintf(stderr, "Usage: %s --tag=<tag string>\n", argv[0]);
        return 1;
    }

    /* create the tag and wait up to DATA_TIMEOUT for it to connect.  A negative return is an error code. */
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

        /* read these after the first read: some PLCs only tell the library the type in the reply. */
        elem_size = plc_tag_get_int_attribute(tag, "elem_size", 0);
        elem_count = plc_tag_get_int_attribute(tag, "elem_count", 0);

        printf("The tag has %d elements of %d bytes.\n", (int)elem_count, (int)elem_size);

        if(elem_size != 1 && elem_size != 2 && elem_size != 4 && elem_size != 8) {
            fprintf(stderr, "ERROR: this example handles integers of 1, 2, 4 or 8 bytes only.\n");
            rc = PLCTAG_ERR_UNSUPPORTED;
            break;
        }

        print_elems(tag, elem_size, elem_count);

        /* change the tag's copy of the data, then send all of it to the PLC. */
        for(int32_t i = 0; i < elem_count && rc == PLCTAG_STATUS_OK; i++) {
            int32_t offset = i * elem_size;

            rc = set_elem(tag, offset, elem_size, get_elem(tag, offset, elem_size) + 1);
        }

        if(rc != PLCTAG_STATUS_OK) {
            fprintf(stderr, "ERROR %s: could not set the data!\n", plc_tag_decode_error(rc));
            break;
        }

        rc = plc_tag_write(tag, DATA_TIMEOUT);
        if(rc != PLCTAG_STATUS_OK) {
            fprintf(stderr, "ERROR %s: could not write the tag!\n", plc_tag_decode_error(rc));
            break;
        }

        /* read it back to see what the PLC holds now. */
        rc = plc_tag_read(tag, DATA_TIMEOUT);
        if(rc != PLCTAG_STATUS_OK) {
            fprintf(stderr, "ERROR %s: could not read the tag again!\n", plc_tag_decode_error(rc));
            break;
        }

        printf("After adding one:\n");
        print_elems(tag, elem_size, elem_count);
    } while(0);

    plc_tag_destroy(tag);

    return (rc == PLCTAG_STATUS_OK) ? 0 : 1;
}


/* the data accessors are per size; pick the one that matches the element. */
int64_t get_elem(int32_t tag, int32_t offset, int32_t elem_size) {
    switch(elem_size) {
        case 1: return plc_tag_get_int8(tag, offset);
        case 2: return plc_tag_get_int16(tag, offset);
        case 4: return plc_tag_get_int32(tag, offset);
        default: return plc_tag_get_int64(tag, offset);
    }
}


/* the value wraps at the element's size. */
int32_t set_elem(int32_t tag, int32_t offset, int32_t elem_size, int64_t value) {
    switch(elem_size) {
        case 1: return plc_tag_set_int8(tag, offset, (int8_t)value);
        case 2: return plc_tag_set_int16(tag, offset, (int16_t)value);
        case 4: return plc_tag_set_int32(tag, offset, (int32_t)value);
        default: return plc_tag_set_int64(tag, offset, value);
    }
}


void print_elems(int32_t tag, int32_t elem_size, int32_t elem_count) {
    for(int32_t i = 0; i < elem_count; i++) {
        printf("  data[%d] = %lld\n", (int)i, (long long)get_elem(tag, i * elem_size, elem_size));
    }
}
