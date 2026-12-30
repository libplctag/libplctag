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
 * How a Logix PLC sends a UDT definition that does not fit in one packet, and whether the library puts
 * it together correctly.  For real PLCs; it only reads.  On a connection of --conn-size bytes:
 *
 * 1. Read the definition with raw CIP requests, printing the status and size of each reply.
 * 2. Read it with @udt/N.  The bytes must be the same.
 * 3. Read it with @udt/N on a connection of the normal size.  The bytes must be the same.
 *
 * Usage: test_small_connection --tag=<attribs without a name> [--udt=<ID>] [--conn-size=<bytes>]
 */

#include <inttypes.h>
#include <libplctag/lib/libplctag.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRED_VERSION 2, 7, 5

#define DATA_TIMEOUT_MS (30000)
#define TAG_STRING_SIZE (1024)

/* the bounds of conn_max_buffer_size. */
#define MIN_CONN_SIZE (128)
#define MAX_CONN_SIZE (4000)

/* the longest definition whose size fits the 16 bits in the request. */
#define MAX_DEFINITION_SIZE (65535)

/* what the library puts in front of the definition in an @udt/N tag. */
#define UDT_TAG_HEADER_SIZE (14)

#define CIP_GET_ATTRIBUTES_LIST (0x03)
#define CIP_READ_TEMPLATE (0x4C)
#define CIP_REPLY_FLAG (0x80)
#define CIP_STATUS_OK (0x00)
#define CIP_STATUS_PARTIAL (0x06)
#define CIP_REPLY_HEADER_SIZE (4)

/* service, path size, class 0x6C and a 16-bit instance. */
#define TEMPLATE_REQUEST_SIZE (8)

typedef struct {
    uint8_t data[MAX_DEFINITION_SIZE];
    int32_t size;
} definition_t;

static bool get_int_arg(const char *arg, const char *name, int32_t min, int32_t max, int32_t *value);
static void put_template_request(uint8_t *request, uint8_t service, int32_t udt_id);
static bool run_on_small_connection(const char *base, int32_t udt_id, int32_t conn_size);
static int32_t open_tag(const char *base, const char *name);
static bool send_raw(int32_t tag, const uint8_t *request, int32_t request_size, uint8_t *status, int32_t *data_start);
static bool read_definition_size(int32_t tag, int32_t udt_id, int32_t *size);
static bool read_raw(const char *base, int32_t udt_id, definition_t *def);
static bool check_library_read(const char *base, int32_t udt_id, const definition_t *def);

static definition_t definition;


int main(int argc, char **argv) {
    const char *base = NULL;
    int32_t udt_id = 4039;
    int32_t conn_size = 256;
    bool ok = false;

    for(int i = 1; i < argc; i++) {
        if(strncmp(argv[i], "--tag=", 6) == 0) {
            base = argv[i] + 6;
        } else if(!get_int_arg(argv[i], "--udt=", 1, 4095, &udt_id)
                  && !get_int_arg(argv[i], "--conn-size=", MIN_CONN_SIZE, MAX_CONN_SIZE, &conn_size)) {
            fprintf(stderr, "ERROR: bad argument \"%s\"!\n", argv[i]);
            return 1;
        }
    }

    if(!base) {
        fprintf(stderr, "Usage: test_small_connection --tag=<attribs without a name> [--udt=<ID>] [--conn-size=<bytes>]\n");
        return 1;
    }

    if(plc_tag_check_lib_version(REQUIRED_VERSION) != PLCTAG_STATUS_OK) {
        fprintf(stderr, "ERROR: required library version %d.%d.%d not available!\n", REQUIRED_VERSION);
        return 1;
    }

    /* keep the output in order with the library's log. */
    (void)setvbuf(stdout, NULL, _IONBF, 0);
    plc_tag_set_debug_level(PLCTAG_DEBUG_WARN);

    printf("--- UDT %" PRId32 ", connection of %" PRId32 " bytes ---\n", udt_id, conn_size);
    ok = run_on_small_connection(base, udt_id, conn_size);

    if(ok) {
        printf("--- the same UDT, connection of the normal size ---\n");
        ok = check_library_read(base, udt_id, &definition);
    }

    plc_tag_shutdown();

    printf("%s\n", ok ? "SUCCESS!" : "FAILED!");

    return ok ? 0 : 1;
}


bool get_int_arg(const char *arg, const char *name, int32_t min, int32_t max, int32_t *value) {
    size_t name_length = strlen(name);
    char *end = NULL;
    long number = 0;

    if(strncmp(arg, name, name_length) != 0) { return false; }

    number = strtol(arg + name_length, &end, 0);
    if(end == arg + name_length || *end || number < min || number > max) { return false; }

    *value = (int32_t)number;

    return true;
}


void put_template_request(uint8_t *request, uint8_t service, int32_t udt_id) {
    request[0] = service;
    request[1] = 3; /* path size in 16-bit words */
    request[2] = 0x20;
    request[3] = 0x6C;
    request[4] = 0x25;
    request[5] = 0;
    request[6] = (uint8_t)(udt_id & 0xFF);
    request[7] = (uint8_t)(udt_id >> 8);
}


/* its own group, so that the read on the normal connection does not join it.  The @connection tag keeps it open. */
bool run_on_small_connection(const char *base, int32_t udt_id, int32_t conn_size) {
    char small_base[TAG_STRING_SIZE] = {0};
    int32_t tag = 0;
    int32_t size = 0;
    bool ok = false;

    snprintf(small_base, sizeof(small_base), "%s&connection_group_id=1&conn_max_buffer_size=%" PRId32, base, conn_size);

    tag = open_tag(small_base, "@connection");
    if(tag < 0) { return false; }

    ok = read_raw(small_base, udt_id, &definition) && check_library_read(small_base, udt_id, &definition);
    size = plc_tag_get_int_attribute(tag, "forward_open_size", 0);
    plc_tag_destroy(tag);

    printf("The connection had %" PRId32 " bytes.\n", size);
    if(size < 1 || size > conn_size) {
        fprintf(stderr, "ERROR: that is not the size that was asked for!\n");
        ok = false;
    }

    return ok;
}


int32_t open_tag(const char *base, const char *name) {
    char tag_string[TAG_STRING_SIZE] = {0};
    int32_t tag = 0;

    snprintf(tag_string, sizeof(tag_string), "%s&name=%s", base, name);
    tag = plc_tag_create(tag_string, DATA_TIMEOUT_MS);
    if(tag < 0) { fprintf(stderr, "ERROR: %s creating \"%s\"!\n", plc_tag_decode_error(tag), tag_string); }

    return tag;
}


/* the reply is in the tag, its data from data_start on. */
bool send_raw(int32_t tag, const uint8_t *request, int32_t request_size, uint8_t *status, int32_t *data_start) {
    int32_t size = 0;
    int32_t rc = plc_tag_set_size(tag, request_size);

    if(rc >= 0) { rc = plc_tag_set_raw_bytes(tag, 0, (uint8_t *)request, request_size); }
    if(rc == PLCTAG_STATUS_OK) { rc = plc_tag_write(tag, DATA_TIMEOUT_MS); }

    if(rc != PLCTAG_STATUS_OK) {
        fprintf(stderr, "ERROR: %s sending service 0x%02x!\n", plc_tag_decode_error(rc), request[0]);
        return false;
    }

    size = plc_tag_get_size(tag);
    if(size < CIP_REPLY_HEADER_SIZE || plc_tag_get_uint8(tag, 0) != (request[0] | CIP_REPLY_FLAG)) {
        fprintf(stderr, "ERROR: %" PRId32 " bytes that are no reply to service 0x%02x!\n", size, request[0]);
        return false;
    }

    *status = plc_tag_get_uint8(tag, 2);
    *data_start = CIP_REPLY_HEADER_SIZE + (2 * plc_tag_get_uint8(tag, 3));

    if(*data_start > size) {
        fprintf(stderr, "ERROR: the extended status runs past the %" PRId32 " bytes of the reply!\n", size);
        return false;
    }

    return true;
}


/* attribute 4 is the definition's size in 32-bit words, attribute 2 the number of members. */
bool read_definition_size(int32_t tag, int32_t udt_id, int32_t *size) {
    uint8_t request[TEMPLATE_REQUEST_SIZE + 6] = {0};
    uint8_t status = 0;
    int32_t start = 0;
    uint32_t words = 0;

    put_template_request(request, CIP_GET_ATTRIBUTES_LIST, udt_id);
    request[TEMPLATE_REQUEST_SIZE] = 2;
    request[TEMPLATE_REQUEST_SIZE + 2] = 4;
    request[TEMPLATE_REQUEST_SIZE + 4] = 2;

    if(!send_raw(tag, request, (int32_t)sizeof(request), &status, &start)) { return false; }

    /* the count, then ID, status and value of each. */
    if(status != CIP_STATUS_OK || plc_tag_get_size(tag) != start + 16) {
        fprintf(stderr, "ERROR: no size for UDT %" PRId32 ", CIP status 0x%02x!\n", udt_id, status);
        return false;
    }

    /* Rockwell's formula, rounded up to 4 bytes. */
    words = plc_tag_get_uint32(tag, start + 6);
    if(words < 6 || words > (MAX_DEFINITION_SIZE + 20) / 4) {
        fprintf(stderr, "ERROR: UDT %" PRId32 " has a definition of %" PRIu32 " words!\n", udt_id, words);
        return false;
    }

    *size = (int32_t)(((words * 4) - 23 + 3) & ~(uint32_t)3);
    printf("The PLC says: %" PRIu32 " words, so %" PRId32 " bytes, and %u members.\n", words, *size,
           (unsigned int)plc_tag_get_uint16(tag, start + 14));

    return true;
}


/* ask for all that is left each time, as the library does, and go on while the PLC says that there is more. */
bool read_raw(const char *base, int32_t udt_id, definition_t *def) {
    int32_t tag = open_tag(base, "@raw");
    int32_t total = 0;
    int32_t requests = 0;
    uint8_t status = CIP_STATUS_PARTIAL;
    bool ok = false;

    if(tag < 0) { return false; }

    def->size = 0;
    ok = read_definition_size(tag, udt_id, &total);

    while(ok && status == CIP_STATUS_PARTIAL) {
        uint8_t request[TEMPLATE_REQUEST_SIZE + 6] = {0};
        int32_t left = total - def->size;
        int32_t start = 0;
        int32_t received = 0;

        put_template_request(request, CIP_READ_TEMPLATE, udt_id);
        for(size_t i = 0; i < 4; i++) { request[TEMPLATE_REQUEST_SIZE + i] = (uint8_t)(def->size >> (8 * i)); }
        for(size_t i = 0; i < 2; i++) { request[TEMPLATE_REQUEST_SIZE + 4 + i] = (uint8_t)(left >> (8 * i)); }

        ok = send_raw(tag, request, (int32_t)sizeof(request), &status, &start);
        if(!ok) { break; }

        received = plc_tag_get_size(tag) - start;
        requests++;
        printf("Request %3" PRId32 ": offset %5" PRId32 ", asked for %5" PRId32 ": CIP status 0x%02x, %" PRId32 " bytes\n",
               requests, def->size, left, status, received);

        if((status != CIP_STATUS_OK && status != CIP_STATUS_PARTIAL) || received > left
           || (status == CIP_STATUS_PARTIAL && received == 0)) {
            fprintf(stderr, "ERROR: the transfer cannot go on after this reply!\n");
            ok = false;
        } else if(received > 0) {
            ok = (plc_tag_get_raw_bytes(tag, start, def->data + def->size, received) == PLCTAG_STATUS_OK);
            def->size += received;
        }
    }

    plc_tag_destroy(tag);

    if(ok && def->size != total) {
        fprintf(stderr, "ERROR: the PLC ended the transfer after %" PRId32 " of %" PRId32 " bytes!\n", def->size, total);
        ok = false;
    }

    if(ok) { printf("Raw: %" PRId32 " bytes in %" PRId32 " replies.\n", def->size, requests); }

    return ok;
}


bool check_library_read(const char *base, int32_t udt_id, const definition_t *def) {
    char name[32] = {0};
    int32_t tag = 0;
    int32_t size = 0;
    int32_t different = 0;
    int32_t rc = PLCTAG_STATUS_OK;

    snprintf(name, sizeof(name), "@udt/%" PRId32, udt_id);
    tag = open_tag(base, name);
    if(tag < 0) { return false; }

    rc = plc_tag_read(tag, DATA_TIMEOUT_MS);
    size = plc_tag_get_size(tag) - UDT_TAG_HEADER_SIZE;

    if(rc == PLCTAG_STATUS_OK && size == def->size) {
        for(int32_t i = 0; i < size; i++) { different += (plc_tag_get_uint8(tag, UDT_TAG_HEADER_SIZE + i) != def->data[i]); }
    }

    plc_tag_destroy(tag);

    if(rc != PLCTAG_STATUS_OK) {
        fprintf(stderr, "ERROR: %s reading %s!\n", plc_tag_decode_error(rc), name);
        return false;
    }

    if(size != def->size || different) {
        fprintf(stderr, "ERROR: %s gave %" PRId32 " bytes, not %" PRId32 ", and %" PRId32 " are different!\n", name, size,
                def->size, different);
        return false;
    }

    printf("Library: %s gave the same %" PRId32 " bytes.\n", name, size);

    return true;
}
