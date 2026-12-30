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
 * Unit test for review defect R4: the UDT member description size comes from the PLC in
 * 32-bit words, and 4 * words - 23 underflowed for words < 6, asking for about 65,000 bytes.
 * Also the checks on the raw Get_Attributes_List and Read Template replies.
 *
 * udt_fields_size() is static, so the file is compiled in here.  Its other symbols then come
 * from this object, and the archive's copy of special_udt.o is never pulled in.
 */

#include "mini_mock.h"

#include "../../libplctag/protocols/ab/special_udt.c"

#include <string.h>


static void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}


static void put32(uint8_t *p, uint32_t v) {
    for(int32_t i = 0; i < 4; i++) { p[i] = (uint8_t)(v >> (8 * i)); }
}


/* a good Get_Attributes_List reply: attributes 4, 5, 2 and 1. */
static void make_metadata(uint8_t *p, uint32_t words, uint16_t num_members) {
    memset(p, 0, UDT_METADATA_REPLY_SIZE);
    put16(p, 4);
    put16(p + 2, 4);
    put32(p + 6, words);
    put16(p + 10, 5);
    put32(p + 14, 24);
    put16(p + 18, 2);
    put16(p + 22, num_members);
    put16(p + 24, 1);
    put16(p + 28, 0x1234);
}


/* one member description and the names after them; returns the size. */
static int32_t make_definition(uint8_t *p, const char *const *names, int32_t num_names, int32_t num_members) {
    int32_t size = num_members * UDT_MEMBER_SIZE;

    memset(p, 0, (size_t)size);

    for(int32_t i = 0; i < num_names; i++) {
        int32_t len = (int32_t)strlen(names[i]) + 1;

        memcpy(p + size, names[i], (size_t)len);
        size += len;
    }

    return size;
}


static void test_too_few_words_is_refused(void **state) {
    (void)state;

    for(uint32_t words = 0; words < 6; words++) { assert_int_equal(udt_fields_size(words), 0); }
}


static void test_size_rounds_up_to_a_word(void **state) {
    (void)state;

    assert_int_equal(udt_fields_size(6), 4);    /* 1 byte */
    assert_int_equal(udt_fields_size(7), 8);    /* 5 bytes */
    assert_int_equal(udt_fields_size(100), 380); /* 377 bytes */
}


static void test_size_past_16_bits_is_refused(void **state) {
    (void)state;

    assert_int_equal(udt_fields_size(16388), 65532);
    assert_int_equal(udt_fields_size(16389), 0);
    assert_int_equal(udt_fields_size(UINT32_MAX), 0);
}


static void test_metadata_reply_is_checked(void **state) {
    uint8_t p[UDT_METADATA_REPLY_SIZE + 2] = {0};

    (void)state;

    make_metadata(p, 100, 2);
    assert_int_equal(check_udt_metadata(1, p, UDT_METADATA_REPLY_SIZE), PLCTAG_STATUS_OK);

    /* wrong length either way. */
    assert_int_equal(check_udt_metadata(1, p, UDT_METADATA_REPLY_SIZE - 1), PLCTAG_ERR_BAD_REPLY);
    assert_int_equal(check_udt_metadata(1, p, UDT_METADATA_REPLY_SIZE + 2), PLCTAG_ERR_BAD_REPLY);

    /* wrong attribute count. */
    put16(p, 3);
    assert_int_equal(check_udt_metadata(1, p, UDT_METADATA_REPLY_SIZE), PLCTAG_ERR_BAD_REPLY);

    /* an attribute out of order. */
    make_metadata(p, 100, 2);
    put16(p + 18, 1);
    assert_int_equal(check_udt_metadata(1, p, UDT_METADATA_REPLY_SIZE), PLCTAG_ERR_BAD_REPLY);

    /* an attribute with a bad status. */
    make_metadata(p, 100, 2);
    put16(p + 20, 0x14);
    assert_int_equal(check_udt_metadata(1, p, UDT_METADATA_REPLY_SIZE), PLCTAG_ERR_BAD_REPLY);
}


static void test_metadata_members_must_fit_the_definition(void **state) {
    uint8_t p[UDT_METADATA_REPLY_SIZE] = {0};

    (void)state;

    /* 7 words is 8 bytes: no room for a member and the names. */
    make_metadata(p, 7, 1);
    assert_int_equal(check_udt_metadata(1, p, UDT_METADATA_REPLY_SIZE), PLCTAG_ERR_BAD_REPLY);

    /* 9 words is 16 bytes: room for one member, its name and the UDT name. */
    make_metadata(p, 9, 1);
    assert_int_equal(check_udt_metadata(1, p, UDT_METADATA_REPLY_SIZE), PLCTAG_STATUS_OK);

    /* a member count no definition can hold. */
    make_metadata(p, 16388, UINT16_MAX);
    assert_int_equal(check_udt_metadata(1, p, UDT_METADATA_REPLY_SIZE), PLCTAG_ERR_BAD_REPLY);

    /* a definition size the read cannot ask for. */
    make_metadata(p, 3, 0);
    assert_int_equal(check_udt_metadata(1, p, UDT_METADATA_REPLY_SIZE), PLCTAG_ERR_BAD_REPLY);
}


static void test_definition_is_checked(void **state) {
    uint8_t p[1024] = {0};
    const char *names[] = {"Thing;n", "x", "flag"};
    int32_t size = 0;

    (void)state;

    size = make_definition(p, names, 3, 2);
    assert_int_equal(check_udt_definition(1, p, size, 2), PLCTAG_STATUS_OK);

    /* padding after the last name. */
    assert_int_equal(check_udt_definition(1, p, size + 3, 2), PLCTAG_STATUS_OK);

    /* the last name is not terminated. */
    assert_int_equal(check_udt_definition(1, p, size - 1, 2), PLCTAG_ERR_BAD_REPLY);

    /* a member name missing. */
    size = make_definition(p, names, 2, 2);
    assert_int_equal(check_udt_definition(1, p, size, 2), PLCTAG_ERR_BAD_REPLY);

    /* too short for the member descriptions. */
    assert_int_equal(check_udt_definition(1, p, 15, 2), PLCTAG_ERR_BAD_REPLY);
}


static void test_definition_names_are_at_most_255_bytes(void **state) {
    uint8_t p[1024] = {0};
    char long_name[257] = {0};
    const char *names[] = {"Thing;n", long_name};
    int32_t size = 0;

    (void)state;

    memset(long_name, 'a', 255);
    size = make_definition(p, names, 2, 1);
    assert_int_equal(check_udt_definition(1, p, size, 1), PLCTAG_STATUS_OK);

    long_name[255] = 'a';
    size = make_definition(p, names, 2, 1);
    assert_int_equal(check_udt_definition(1, p, size, 1), PLCTAG_ERR_BAD_REPLY);

    /* the UDT's own name too. */
    names[0] = long_name;
    names[1] = "x";
    size = make_definition(p, names, 2, 1);
    assert_int_equal(check_udt_definition(1, p, size, 1), PLCTAG_ERR_BAD_REPLY);
}


/* the UDT's own name ends at the first ';'.  1756-PM020 allows any number of characters between that and the nul. */
static void test_definition_name_ends_at_semicolon(void **state) {
    uint8_t p[2048] = {0};
    char long_name[1400] = {0};
    const char *names[] = {long_name, "x"};
    int32_t size = 0;

    (void)state;

    memset(long_name, 'a', 1312);
    long_name[12] = ';';
    size = make_definition(p, names, 2, 1);
    assert_int_equal(check_udt_definition(1, p, size, 1), PLCTAG_STATUS_OK);

    /* all of it must be terminated. */
    assert_int_equal(check_udt_definition(1, p, UDT_MEMBER_SIZE + 1000, 1), PLCTAG_ERR_BAD_REPLY);

    long_name[12] = 'a';
    long_name[255] = ';';
    size = make_definition(p, names, 2, 1);
    assert_int_equal(check_udt_definition(1, p, size, 1), PLCTAG_STATUS_OK);

    long_name[255] = 'a';
    long_name[256] = ';';
    size = make_definition(p, names, 2, 1);
    assert_int_equal(check_udt_definition(1, p, size, 1), PLCTAG_ERR_BAD_REPLY);

    /* a ';' does not end a member's name. */
    long_name[12] = ';';
    names[0] = "Thing;n";
    names[1] = long_name;
    size = make_definition(p, names, 2, 1);
    assert_int_equal(check_udt_definition(1, p, size, 1), PLCTAG_ERR_BAD_REPLY);
}


int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_too_few_words_is_refused),
        cmocka_unit_test(test_size_rounds_up_to_a_word),
        cmocka_unit_test(test_size_past_16_bits_is_refused),
        cmocka_unit_test(test_metadata_reply_is_checked),
        cmocka_unit_test(test_metadata_members_must_fit_the_definition),
        cmocka_unit_test(test_definition_is_checked),
        cmocka_unit_test(test_definition_names_are_at_most_255_bytes),
        cmocka_unit_test(test_definition_name_ends_at_semicolon),
    };

    return cmocka_run_group_tests(tests, NULL, NULL);
}
