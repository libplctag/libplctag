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
 * Unit tests for str_to_int() in the platform shim.
 *
 * It calls strtol() and then tests errno for ERANGE. strtol() sets
 * errno on failure but never clears it on success, so without an explicit
 * errno = 0 first, a stale ERANGE left by any earlier call is read back as this
 * conversion's own failure. The tests below poison errno the way a real earlier
 * failure would, then check the conversion still succeeds.
 *
 * No mocking here, so this test gets none of the -D redirection that test_init.c
 * needs -- it links the real library and calls the real functions.
 */

#include "mini_mock.h"

#include <errno.h>
#include <platform.h>
#include <stdint.h>
#include <string.h>


/* A stale ERANGE must not turn a valid integer conversion into a failure. */
static void test_str_to_int_ignores_stale_errno(void **state) {
    (void)state;

    int val = 0;

    errno = ERANGE;

    assert_int_equal(str_to_int("42", &val), 0);
    assert_int_equal(val, 42);
}


/* Clearing errno must not stop a real out-of-range value being reported. */
static void test_str_to_int_still_detects_overflow(void **state) {
    (void)state;

    int val = 0;

    errno = 0;

    assert_int_equal(str_to_int("999999999999999999999999", &val), -1);
}


/*
 * A value that fits in a long but not in an int must be reported, not truncated.  On LP64
 * "4294967296" casts to zero, which a caller cannot tell from a real zero -- and callers do
 * divide by what they get back.
 */
static void test_str_to_int_rejects_values_wider_than_int(void **state) {
    (void)state;

    int val = 12345;

    errno = 0;

    assert_int_equal(str_to_int("4294967296", &val), -1);
    assert_int_equal(val, 12345); /* unchanged on failure. */

    errno = 0;

    assert_int_equal(str_to_int("-4294967296", &val), -1);
    assert_int_equal(val, 12345);

    /* the boundary values themselves must still convert. */
    errno = 0;

    assert_int_equal(str_to_int("2147483647", &val), 0);
    assert_int_equal(val, 2147483647);

    errno = 0;

    assert_int_equal(str_to_int("-2147483648", &val), 0);
    assert_int_equal(val, -2147483647 - 1);
}


/* A leading zero does not make a number octal.  Only 0x changes the base. */
static void test_str_to_int_leading_zero_is_decimal(void **state) {
    (void)state;

    const struct {
        const char *str;
        int32_t expected;
    } cases[] = {
        {"0", 0},      {"000", 0},     {"010", 10},     {"08", 8},       {"00100", 100},   {"-010", -10},
        {"0x10", 16},  {"0X1f", 31},   {"-0x10", -16},  {" 0x10", 16},   {"0xFFFF", 65535},
    };

    for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int val = 12345;

        assert_int_equal(str_to_int(cases[i].str, &val), 0);
        assert_int_equal(val, cases[i].expected);
    }
}


/* A string with no digits at all is still an error. */
static void test_str_to_int_rejects_non_numeric(void **state) {
    (void)state;

    int val = 0;

    errno = 0;

    assert_int_equal(str_to_int("notanumber", &val), -1);
}


/* the bytes past the old size are zero whatever the block held there, and the bytes in use are kept. */
static void test_mem_realloc_zeroes_new_bytes(void **state) {
    uint8_t *data = (uint8_t *)mem_alloc(64);

    (void)state;

    assert_non_null(data);
    memset(data, 0xFF, 64);

    data = (uint8_t *)mem_realloc(data, 16, 4096);
    assert_non_null(data);
    for(size_t i = 0; i < 4096; i++) { assert_int_equal(data[i], i < 16 ? 0xFF : 0); }

    data = (uint8_t *)mem_realloc(data, 4096, 8);
    assert_non_null(data);
    for(size_t i = 0; i < 8; i++) { assert_int_equal(data[i], 0xFF); }
    mem_free(data);

    data = (uint8_t *)mem_realloc(NULL, 0, 32);
    assert_non_null(data);
    for(size_t i = 0; i < 32; i++) { assert_int_equal(data[i], 0); }

    /* a refused size leaves the block as it was. */
    assert_true(mem_realloc(data, 32, 0) == NULL);
    assert_true(mem_realloc(data, -1, 32) == NULL);
    mem_free(data);
}


int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_str_to_int_ignores_stale_errno),
        cmocka_unit_test(test_str_to_int_still_detects_overflow),
        cmocka_unit_test(test_str_to_int_rejects_values_wider_than_int),
        cmocka_unit_test(test_str_to_int_leading_zero_is_decimal),
        cmocka_unit_test(test_str_to_int_rejects_non_numeric),
        cmocka_unit_test(test_mem_realloc_zeroes_new_bytes),
    };

    return cmocka_run_group_tests(tests, NULL, NULL);
}
