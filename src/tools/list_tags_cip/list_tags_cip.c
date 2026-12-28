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
 * list_tags_cip: every tag and UDT in a Logix, Micro800 or Omron NJ/NX PLC as one JSON document.
 *
 *     list_tags_cip --tag="protocol=ab-eip&gateway=10.1.2.3&path=1,0"
 *
 * The tag string needs only the gateway and path; the library identifies the PLC.  The tool reads
 * @tags and then @udts, every UDT in the PLC whether a tag uses it or not, both with data_format=json,
 * and prints
 *
 *     {"format":"libplctag.listing","version":1,"tags":{...@tags...},"udts":[{...@udt/N...},...]}
 *
 * If the UDTs cannot be read, "udts" is empty and a warning goes to stderr; some Micro800s cannot list them.
 */

#include "compat_utils.h"
#include <libplctag/lib/libplctag.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRED_VERSION 2, 7, 5
#define CREATE_TIMEOUT_MS (20000)

/* a Rockwell PLC that does not list its UDTs is asked about each of 4095 possible ones. */
#define READ_TIMEOUT_MS (300000)
#define TAG_STRING_SIZE (512)

/* the member of the @udts JSON that has the UDTs, up to the end of the document. */
#define UDTS_MARKER "\"udts\":"

static void usage(void);
static const char *tag_arg(int argc, char **argv);
static bool has_attribute(const char *tag_string, const char *name);
static char *read_json(const char *base, const char *name, int32_t *rc_out);


int main(int argc, char **argv) {
    int32_t rc = PLCTAG_STATUS_OK;
    const char *base = tag_arg(argc, argv);
    char *tags_json = NULL;
    char *udts_json = NULL;
    const char *udts = NULL;

    if(plc_tag_check_lib_version(REQUIRED_VERSION) != PLCTAG_STATUS_OK) {
        fprintf(stderr, "ERROR: library version 2.7.5 or later is required!\n");
        return 1;
    }

    if(!base) { usage(); }

    if(has_attribute(base, "name") || has_attribute(base, "data_format")) {
        fprintf(stderr, "ERROR: the tag string must not have name or data_format; list_tags_cip sets them.\n");
        usage();
    }

    tags_json = read_json(base, "@tags", &rc);
    if(!tags_json) {
        fprintf(stderr, "ERROR: unable to read @tags, error %s!\n", plc_tag_decode_error(rc));
        return 1;
    }

    udts_json = read_json(base, "@udts", &rc);
    if(udts_json) { udts = strstr(udts_json, UDTS_MARKER); }

    if(!udts) {
        fprintf(stderr, "WARN: unable to read @udts, error %s; the UDTs are left out.\n", plc_tag_decode_error(rc));
        udts = UDTS_MARKER "[]}";
    }

    /* the end of the @udts document ends this one too. */
    printf("{\"format\":\"libplctag.listing\",\"version\":1,\"tags\":%s,%s\n", tags_json, udts);

    free(tags_json);
    free(udts_json);

    return 0;
}


static void usage(void) {
    fprintf(stderr,
            "Usage: list_tags_cip --tag=\"protocol=ab-eip&gateway=<host>[:<port>]&path=<path>\"\n"
            "Prints every tag and UDT in a Logix, Micro800 or Omron NJ/NX PLC as JSON.\n"
            "Leave out name and data_format; the PLC type is optional.\n");
    exit(1);
}


/* the value of --tag=, or NULL. */
static const char *tag_arg(int argc, char **argv) {
    for(int i = 1; i < argc; i++) {
        if(strncmp(argv[i], "--tag=", 6) == 0) { return argv[i] + 6; }
    }

    return NULL;
}


/* whether the attribute string sets the named attribute; the library ignores case and '_' in names. */
static bool has_attribute(const char *tag_string, const char *name) {
    const char *cur = tag_string;

    while(*cur) {
        char key[64];
        int32_t len = 0;

        while(*cur && *cur != '=' && *cur != '&') {
            if(*cur != '_' && len < (int32_t)sizeof(key) - 1) { key[len++] = *cur; }
            cur++;
        }

        key[len] = '\0';

        if(compat_strcasecmp(key, name) == 0) { return true; }

        while(*cur && *cur != '&') { cur++; }
        while(*cur == '&') { cur++; }
    }

    return false;
}


/* read base&data_format=json&name=<name>; the JSON text, which the caller frees, or NULL with *rc_out set. */
static char *read_json(const char *base, const char *name, int32_t *rc_out) {
    char tag_string[TAG_STRING_SIZE];
    int32_t tag = 0;
    int32_t size = 0;
    char *json = NULL;

    compat_snprintf(tag_string, sizeof(tag_string), "%s&data_format=json&name=%s", base, name);

    tag = plc_tag_create(tag_string, CREATE_TIMEOUT_MS);
    if(tag < 0) {
        *rc_out = tag;
        return NULL;
    }

    *rc_out = plc_tag_read(tag, READ_TIMEOUT_MS);
    size = plc_tag_get_size(tag);

    if(*rc_out == PLCTAG_STATUS_OK && size > 0) { json = (char *)calloc((size_t)size + 1, 1); }

    if(json) { *rc_out = plc_tag_get_raw_bytes(tag, 0, (uint8_t *)json, size); }

    if(json && *rc_out != PLCTAG_STATUS_OK) {
        free(json);
        json = NULL;
    }

    if(!json && *rc_out == PLCTAG_STATUS_OK) { *rc_out = PLCTAG_ERR_NO_DATA; }

    plc_tag_destroy(tag);

    return json;
}
