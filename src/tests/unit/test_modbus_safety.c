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
 * Modbus create and destroy safety (review M1, M2, plan step 1.8), register numbers, and the size of read replies.  modbus.c is
 * compiled in so the test can fail vector_create() on demand and call the static functions.
 */

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <utils/vector.h>

static bool fail_vector_create = false;

static vector_p test_vector_create(int capacity, int max_inc) {
    return fail_vector_create ? NULL : vector_create(capacity, max_inc);
}

#define vector_create(capacity, max_inc) test_vector_create(capacity, max_inc)

#include "../../libplctag/protocols/mb/modbus.c"

#define check(cond, what)                                                              \
    do {                                                                               \
        if(!(cond)) {                                                                  \
            fprintf(stderr, "FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, what, #cond); \
            failures++;                                                                \
        }                                                                              \
    } while(0)

static int32_t failures = 0;


/* M1: a failed allocation fails the create; a later step must not overwrite the error. */
static void test_create_fails_on_no_mem(void) {
    attr attribs = attr_create_from_str("protocol=modbus-tcp&gateway=127.0.0.1:1&path=1&name=hr0");
    modbus_plc_p plc = NULL;
    int32_t rc = 0;

    printf("M1: a failed tag vector create fails the PLC create.\n");

    fail_vector_create = true;
    rc = find_or_create_plc(attribs, &plc, NULL);
    fail_vector_create = false;

    check(rc == PLCTAG_ERR_NO_MEM, "M1: create returns PLCTAG_ERR_NO_MEM");
    check(plc == NULL, "M1: no PLC returned");

    if(plc) { rc_dec(plc); }
    attr_destroy(attribs);
}


/* M2: a NULL pointer is reported, not dereferenced, with logging on. */
static void test_destructors_null(void) {
    printf("M2: the Modbus destructors accept NULL with logging on.\n");

    modbus_tag_destructor(NULL);
    modbus_plc_destructor(NULL);
}


/* a tag must stay in registers 0 to 65535, and its name must be a number up to the end. */
static void test_register_range(void) {
    const struct {
        const char *name;
        int32_t elem_count;
        int32_t expected; /* the first register, or -1 if the create has to fail */
    } cases[] = {
        {"hr0", 1, 0},        {"hr0", 65536, 0},  {"hr65535", 1, 65535}, {"hr65500", 36, 65500}, {"co65535", 1, 65535},
        {"IR0100", 1, 100},   {"di0x10", 1, 16},  {"hr0XfFfF", 1, 65535},
        {"hr65536", 1, -1},   {"hr65536", 0, -1}, {"hr70000", 1, -1},    {"hr0x10000", 1, -1},
        {"hr65535", 2, -1},   {"hr65500", 37, -1}, {"hr1", 65536, -1},   {"co65500", 200, -1},
        {"hr99999999999999999999", 1, -1},
        {"hr-5", 1, -1},      {"hr+5", 1, -1},    {"hr 5", 1, -1},       {"hr10x7", 1, -1},      {"hr10.3", 1, -1},
        {"hr10a", 1, -1},     {"hr0x", 1, -1},    {"hr0x-5", 1, -1},     {"hr0x1g", 1, -1},      {"hrx", 1, -1},
    };

    printf("register numbers.\n");

    for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        attr attribs = attr_create();
        modbus_tag_p tag = NULL;
        int32_t rc = PLCTAG_STATUS_OK;

        check(attribs && attr_set_str(attribs, "name", cases[i].name) == 0, cases[i].name);
        check(attr_set_int(attribs, "elem_count", cases[i].elem_count) == 0, cases[i].name);

        rc = create_tag_object(attribs, &tag);

        if(cases[i].expected >= 0) {
            check(rc == PLCTAG_STATUS_OK, cases[i].name);
            check(tag && tag->reg_base == cases[i].expected, cases[i].name);
        } else {
            check(rc == PLCTAG_ERR_BAD_PARAM, cases[i].name);
            check(tag == NULL, cases[i].name);
        }

        if(tag) { rc_dec(tag); }
        attr_destroy(attribs);
    }
}


/* one read reply: the byte count it claims, the data bytes that follow, and what the read has to do then. */
typedef struct {
    int32_t claimed;
    int32_t sent;
    int32_t expected_rc;
} read_reply_t;


/* reads elem_count registers or coils with the replies given; a tag that ends OK has every byte from the server. */
static void check_read_replies(const char *what, modbus_reg_type_t reg_type, int32_t elem_count, int32_t elem_bits,
                               read_reply_t *replies, size_t num_replies) {
    const int32_t spare = 300; /* more than one reply holds */
    modbus_plc_p plc = (modbus_plc_p)calloc(1, sizeof(struct modbus_plc_t));
    modbus_tag_p tag = (modbus_tag_p)calloc(1, sizeof(struct modbus_tag_t));
    int32_t rc = PLCTAG_STATUS_PENDING;

    printf("read reply: %s.\n", what);

    if(!plc || !tag) {
        check(false, "out of memory");
        free(plc);
        free(tag);
        return;
    }

    tag->reg_type = reg_type;
    tag->elem_count = elem_count;
    tag->elem_size = elem_bits;
    tag->size = ((elem_count * elem_bits) + 7) / 8;
    tag->data = (uint8_t *)malloc((size_t)(tag->size + spare));

    if(tag->data) {
        /* the replies hold 0x55, so 0xAA is a byte that nobody sent. */
        memset(tag->data, 0xAA, (size_t)(tag->size + spare));

        for(size_t i = 0; i < num_replies; i++) {
            check(rc == PLCTAG_STATUS_PENDING, what);
            check(create_read_request(plc, tag) == PLCTAG_STATUS_OK, what);

            memset(plc->read_data, 0x55, sizeof(plc->read_data));
            plc->read_data[0] = (uint8_t)(tag->seq_id >> 8);
            plc->read_data[1] = (uint8_t)(tag->seq_id & 0xFF);
            plc->read_data[7] = tag->req_fn_code;
            plc->read_data[8] = (uint8_t)replies[i].claimed;
            plc->read_data_len = MODBUS_MIN_RESPONSE_SIZE + replies[i].sent;

            rc = check_read_response(plc, tag);
            check(rc == replies[i].expected_rc, what);
        }

        if(rc == PLCTAG_STATUS_OK) { check(memchr(tag->data, 0xAA, (size_t)tag->size) == NULL, what); }

        if(rc != PLCTAG_STATUS_PENDING) {
            check(tag->read_complete == 1, what);
            check(tag->request_num == 0, what);
        }

        for(int32_t i = 0; i < spare; i++) { check(tag->data[tag->size + i] == 0xAA, "written past the tag's data"); }
    } else {
        check(false, "out of memory");
    }

    free(tag->data);
    free(tag);
    free(plc);
}


/* a reply with less than was asked for is an error, not a good read with old data in it. */
static void test_read_reply_size(void) {
    read_reply_t split_ok[] = {{250, 250, PLCTAG_STATUS_PENDING}, {150, 150, PLCTAG_STATUS_OK}};
    read_reply_t split_first_short[] = {{2, 2, PLCTAG_ERR_BAD_DATA}};
    read_reply_t split_last_short[] = {{250, 250, PLCTAG_STATUS_PENDING}, {148, 148, PLCTAG_ERR_BAD_DATA}};
    read_reply_t whole[] = {{20, 20, PLCTAG_STATUS_OK}};
    read_reply_t one_register_short[] = {{18, 18, PLCTAG_ERR_BAD_DATA}};
    read_reply_t empty[] = {{0, 0, PLCTAG_ERR_BAD_DATA}};
    read_reply_t cut_off[] = {{20, 18, PLCTAG_ERR_BAD_DATA}};
    read_reply_t claims_less[] = {{18, 20, PLCTAG_ERR_BAD_DATA}};
    read_reply_t too_long[] = {{22, 22, PLCTAG_STATUS_OK}};
    read_reply_t coils_ok[] = {{2, 2, PLCTAG_STATUS_OK}};
    read_reply_t coils_short[] = {{1, 1, PLCTAG_ERR_BAD_DATA}};
    read_reply_t coils_split[] = {{250, 250, PLCTAG_STATUS_PENDING}, {1, 1, PLCTAG_STATUS_OK}};

    check_read_replies("200 registers in two replies", MB_REG_HOLDING_REGISTER, 200, 16, split_ok, 2);
    check_read_replies("200 registers, first reply short", MB_REG_HOLDING_REGISTER, 200, 16, split_first_short, 1);
    check_read_replies("200 registers, last reply short", MB_REG_HOLDING_REGISTER, 200, 16, split_last_short, 2);
    check_read_replies("10 registers", MB_REG_INPUT_REGISTER, 10, 16, whole, 1);
    check_read_replies("10 registers, 9 sent", MB_REG_INPUT_REGISTER, 10, 16, one_register_short, 1);
    check_read_replies("10 registers, none sent", MB_REG_HOLDING_REGISTER, 10, 16, empty, 1);
    check_read_replies("10 registers, reply cut off", MB_REG_HOLDING_REGISTER, 10, 16, cut_off, 1);
    check_read_replies("10 registers, byte count says 9", MB_REG_HOLDING_REGISTER, 10, 16, claims_less, 1);
    check_read_replies("10 registers, 11 sent", MB_REG_HOLDING_REGISTER, 10, 16, too_long, 1);
    check_read_replies("13 coils", MB_REG_COIL, 13, 1, coils_ok, 1);
    check_read_replies("13 coils, one byte sent", MB_REG_DISCRETE_INPUT, 13, 1, coils_short, 1);
    check_read_replies("2001 coils in two replies", MB_REG_COIL, 2001, 1, coils_split, 2);
}


int main(void) {
    int32_t id = 0;

    plc_tag_set_debug_level(PLCTAG_DEBUG_DETAIL);

    /* any create starts the library, and with it this module. */
    id = plc_tag_create("protocol=system&name=version", 0);
    check(id > 0, "library start");

    test_create_fails_on_no_mem();
    test_destructors_null();
    test_register_range();
    test_read_reply_size();

    plc_tag_destroy(id);
    plc_tag_shutdown();

    /* step 1.8: a PLC destructor that runs after shutdown, from a held reference, still finds it. */
    printf("1.8: the Modbus list lock outlives plc_tag_shutdown().\n");
    check(mb_mutex.initialized, "1.8: mb_mutex still initialized after shutdown");

    printf("%s: %" PRId32 " failure(s).\n", failures ? "FAILED" : "PASSED", failures);

    return failures ? 1 : 0;
}
