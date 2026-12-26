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
 * Shows find_or_create_tag=1 and destroy_tag_after_idle_sec together.
 *
 * Two parts of a program, A and B, each keep their own handle to the same PLC tag.  Both create
 * their handle from one tag string with find_or_create_tag=1, so the library makes one tag and
 * hands both of them its handle.  The tag also has destroy_tag_after_idle_sec, so neither part
 * has to decide when the other is done with it: the library destroys the tag once nobody has
 * read or written it for that long.
 *
 * The program waits out the idle time to show what a holder sees after the destroy, and how it
 * gets the tag back.  It takes about 15 seconds.
 *
 *     shared_tag --tag=<tag string>
 *
 * The tag must be a 4-byte integer.  The program adds find_or_create_tag=1 and
 * destroy_tag_after_idle_sec to the tag string.  For example, against ab_server:
 *
 *     ab_server --plc=ControlLogix --path=1,0 --tag=TestBigArray:DINT[10]
 *     shared_tag '--tag=protocol=ab-eip&gateway=127.0.0.1&path=1,0&plc=ControlLogix&name=TestBigArray[0]'
 */

#include "compat_utils.h"
#include <libplctag/lib/libplctag.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRED_VERSION 2, 7, 3

/* the library's minimum.  Choose a time longer than the gap between your reads and writes. */
#define IDLE_SEC (10)

/* a stringified copy of IDLE_SEC for the tag string. */
#define IDLE_SEC_STR "10"

#define SHARE_ATTRIBUTES "&find_or_create_tag=1&destroy_tag_after_idle_sec=" IDLE_SEC_STR

#define DATA_TIMEOUT (5000)
#define MAX_TAG_STRING (1024)

/*
 * Every holder creates its handle from this one string.  find_or_create_tag=1 must be in it, and
 * the strings must match: attribute names may differ in case and '_', but values and the order of
 * the attributes must be exactly the same.  Keep the string in one place.
 */
static char tag_string[MAX_TAG_STRING];


static int32_t read_shared_tag(const char *who, int32_t *tag);


int main(int argc, char **argv) {
    int32_t tag_a = 0; /* the handle part A holds; 0 until A first creates it. */
    int32_t tag_b = 0; /* the handle part B holds. */
    int32_t rc = PLCTAG_STATUS_OK;
    int32_t len = 0;

    if(plc_tag_check_lib_version(REQUIRED_VERSION) != PLCTAG_STATUS_OK) {
        fprintf(stderr, "Required compatible library version %d.%d.%d not available!\n", REQUIRED_VERSION);
        return 1;
    }

    if(argc != 2 || strncmp(argv[1], "--tag=", 6) != 0) {
        fprintf(stderr, "Usage: %s --tag=<tag string>\n", argv[0]);
        return 1;
    }

    len = compat_snprintf(tag_string, sizeof(tag_string), "%s%s", argv[1] + 6, SHARE_ATTRIBUTES);
    if(len < 0 || (size_t)len >= sizeof(tag_string)) {
        fprintf(stderr, "ERROR: the tag string is too long!\n");
        return 1;
    }

    printf("Tag string: %s\n", tag_string);

    /*
     * A's create makes the tag and connects to the PLC.  B's create finds it: B gets the same
     * handle, and there is one tag in the library, not two.
     */
    if((rc = read_shared_tag("A", &tag_a)) != PLCTAG_STATUS_OK) { return 1; }
    if((rc = read_shared_tag("B", &tag_b)) != PLCTAG_STATUS_OK) { return 1; }

    printf("A and B %s the same tag.\n", (tag_a == tag_b) ? "share" : "do NOT share");

    /*
     * Neither part touches the tag for longer than the idle time, so the library destroys it.
     * Both handles stop working at once: they are one tag.  The end of each read or write
     * restarts the idle count, so a tag in regular use is never destroyed this way.
     */
    printf("Waiting %d seconds without using the tag...\n", IDLE_SEC + 3);
    compat_sleep_ms((uint32_t)(IDLE_SEC + 3) * 1000, NULL);

    printf("Status of handle %d: %s\n", tag_a, plc_tag_decode_error(plc_tag_status(tag_a)));

    /*
     * The old handle never works again.  A's next read sees PLCTAG_ERR_NOT_FOUND and creates
     * the tag again, with a new handle.  B's next read does the same and finds the tag A just
     * made, so they share again.
     */
    if((rc = read_shared_tag("A", &tag_a)) != PLCTAG_STATUS_OK) { return 1; }
    if((rc = read_shared_tag("B", &tag_b)) != PLCTAG_STATUS_OK) { return 1; }

    printf("A and B %s the same tag.\n", (tag_a == tag_b) ? "share" : "do NOT share");

    /*
     * A destroy by one holder destroys the tag for every holder: B's handle is gone too.  With
     * destroy_tag_after_idle_sec the program could also leave the tag for the library to destroy.
     */
    plc_tag_destroy(tag_a);

    printf("After A's destroy, status of B's handle %d: %s\n", tag_b, plc_tag_decode_error(plc_tag_status(tag_b)));

    return 0;
}


/*
 * Read the shared tag for one holder.  *tag is that holder's handle, 0 before its first call; it
 * is updated when the tag has to be created again.  If holders run on different threads, they
 * share one data buffer: put a mutex around each sequence of calls, as multithread.c does.
 */
int32_t read_shared_tag(const char *who, int32_t *tag) {
    int32_t rc = PLCTAG_STATUS_OK;

    /*
     * The holder has no handle yet, or the tag it had was destroyed.  Create one: this makes the
     * tag, or finds the live tag another holder made from the same string.
     */
    if(*tag <= 0 || plc_tag_status(*tag) == PLCTAG_ERR_NOT_FOUND) {
        *tag = plc_tag_create(tag_string, DATA_TIMEOUT);

        /* a negative return is an error code, not a handle. */
        if(*tag < 0) {
            fprintf(stderr, "%s: ERROR %s: could not create the tag!\n", who, plc_tag_decode_error(*tag));
            return *tag;
        }
    }

    rc = plc_tag_read(*tag, DATA_TIMEOUT);
    if(rc != PLCTAG_STATUS_OK) {
        fprintf(stderr, "%s: ERROR %s: could not read the tag!\n", who, plc_tag_decode_error(rc));
        return rc;
    }

    printf("%s: handle %d, value %d\n", who, *tag, plc_tag_get_int32(*tag, 0));

    return PLCTAG_STATUS_OK;
}
