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
 * The string calls and the calls that set a tag's size take offsets, lengths and strings from the
 * application, which can be hostile.  A call that is refused must change nothing: not the tag's
 * data, not its size and not the application's buffer.  The tag's data sits between guard bytes,
 * so a write in front of it or behind it shows up without a sanitizer.  Tag strings and attribute
 * names have a longest length.  Strings without a nul fill their whole allocation, so ASan catches a
 * read past them.  lib.c is compiled in to reach the tag
 * behind the handle.
 */

/* the release builds cap pdebug() at INFO; one check here looks for a DETAIL line. */
#undef PLCTAG_COMPILE_DEBUG_LEVEL

#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../libplctag/lib/lib.c"

#define SYSTEM_TAG "protocol=system&name=version"
#define TAG_LIMIT (8 * 1024 * 1024)
#define TAG_STRING_LIMIT (65536)
#define ATTRIB_NAME_LIMIT (256)
#define GUARD_SIZE (128)
#define GUARD_BYTE (0xA5)
#define FILL_BYTE (5)
#define BUFFER_BYTE ('Z')
#define LOGIX_CAPACITY (82)
#define LOGIX_SIZE (88)

#define check(cond, what)                                                                             \
    do {                                                                                              \
        if(!(cond)) {                                                                                 \
            fprintf(stderr, "FAIL %s:%d: %s: %s (%s)\n", __FILE__, __LINE__, case_name, what, #cond); \
            failures++;                                                                               \
        }                                                                                             \
    } while(0)

#define NUMBER_ORDERS                                                                                \
    .int16_order = {0, 1}, .int32_order = {0, 1, 2, 3}, .int64_order = {0, 1, 2, 3, 4, 5, 6, 7},     \
    .float32_order = {0, 1, 2, 3}, .float64_order = {0, 1, 2, 3, 4, 5, 6, 7}

static void logger(int32_t tag_id, int debug_level, const char *message);
static char *make_string(size_t length);
static void use_layout(tag_byte_order_t *order, bool allow_resize);
static void use_guarded_data(int32_t size);
static void use_heap_data(int32_t size);
static void drop_heap_data(void);
static void check_unchanged(int32_t size);
static void test_get_string_needs_room_for_nul(void);
static void test_get_string_all_capacities(void);
static void test_get_string_refused_leaves_buffer(void);
static void test_offsets(void);
static void test_set_string_fits_exactly(void);
static void test_set_string_without_nul(void);
static void test_set_string_refused_changes_nothing(void);
static void test_set_string_on_fixed_data(void);
static void test_size_limit(void);
static void check_attrib_name_refused(const char *name, int32_t expected);
static void test_attrib_name_limit(void);
static void test_tag_string_limit(void);

static int32_t failures = 0;
static const char *case_name = "";
static bool saw_text = false;

static int32_t id = 0;
static plc_tag_p tag = NULL;
static uint8_t guarded[GUARD_SIZE + 512 + GUARD_SIZE];

/* a Logix STRING: a DINT count, 82 characters and 2 bytes of padding. */
static tag_byte_order_t logix_order = {.str_is_defined = 1,
                                       .str_is_counted = 1,
                                       .str_is_fixed_length = 1,
                                       .str_count_word_bytes = 4,
                                       .str_max_capacity = LOGIX_CAPACITY,
                                       .str_total_length = LOGIX_SIZE,
                                       .str_pad_bytes = 2,
                                       NUMBER_ORDERS};

/* one count byte, then the characters, packed, with no limit but the count. */
static tag_byte_order_t packed_order = {.str_is_defined = 1, .str_is_counted = 1, .str_count_word_bytes = 1, NUMBER_ORDERS};

/* one count byte in front of more characters than it can count. */
static tag_byte_order_t small_count_order = {.str_is_defined = 1,
                                             .str_is_counted = 1,
                                             .str_is_fixed_length = 1,
                                             .str_count_word_bytes = 1,
                                             .str_max_capacity = 400,
                                             .str_total_length = 401,
                                             NUMBER_ORDERS};

/* the characters of a pair are swapped, so 21 of them need 22 bytes. */
static tag_byte_order_t swapped_order = {.str_is_defined = 1,
                                         .str_is_counted = 1,
                                         .str_is_fixed_length = 1,
                                         .str_is_byte_swapped = 1,
                                         .str_count_word_bytes = 2,
                                         .str_max_capacity = 21,
                                         .str_total_length = 23,
                                         NUMBER_ORDERS};

static tag_byte_order_t c_string_order = {.str_is_defined = 1, .str_is_zero_terminated = 1, NUMBER_ORDERS};


int main(void) {
    tag_byte_order_t *old_order = NULL;
    uint8_t *old_data = NULL;
    int32_t old_size = 0;

    id = plc_tag_create(SYSTEM_TAG, 0);
    tag = lookup_tag(id);

    if(!tag) {
        fprintf(stderr, "FAIL: unable to create the system tag.\n");
        return 1;
    }

    old_order = tag->byte_order;
    old_data = tag->data;
    old_size = tag->size;

    test_get_string_needs_room_for_nul();
    test_get_string_all_capacities();
    test_get_string_refused_leaves_buffer();
    test_offsets();
    test_set_string_fits_exactly();
    test_set_string_refused_changes_nothing();
    test_set_string_on_fixed_data();
    test_size_limit();

    /* last: without the length checks ASan ends the run here. */
    test_set_string_without_nul();
    test_attrib_name_limit();
    test_tag_string_limit();

    critical_block(&tag->api_mutex) {
        tag->data = old_data;
        tag->size = old_size;
        tag->byte_order = old_order;
        tag->allow_field_resize = 0;
        tag->data_is_fixed = true;
    }

    rc_dec(tag);
    plc_tag_destroy(id);
    plc_tag_shutdown();

    printf("%s: %" PRId32 " failure(s).\n", failures ? "FAILED" : "PASSED", failures);

    return failures ? 1 : 0;
}


void logger(int32_t tag_id, int debug_level, const char *message) {
    (void)tag_id;
    (void)debug_level;

    if(strstr(message, "xxxxxxxx")) { saw_text = true; }
}


/* length times 'x' and a nul. */
char *make_string(size_t length) {
    char *text = malloc(length + 1);

    if(!text) {
        fprintf(stderr, "FAIL: out of memory.\n");
        exit(1);
    }

    memset(text, 'x', length);
    text[length] = 0;

    return text;
}


void use_layout(tag_byte_order_t *order, bool allow_resize) {
    critical_block(&tag->api_mutex) {
        tag->byte_order = order;
        tag->allow_field_resize = allow_resize ? 1 : 0;
        tag->status = PLCTAG_STATUS_OK;
    }
}


/* data that cannot be resized, with guard bytes on both sides.  Every count word in it is valid. */
void use_guarded_data(int32_t size) {
    critical_block(&tag->api_mutex) {
        memset(guarded, GUARD_BYTE, sizeof(guarded));
        memset(guarded + GUARD_SIZE, 0, (size_t)size);
        tag->data = guarded + GUARD_SIZE;
        tag->size = size;
        tag->data_is_fixed = true;
    }
}


/* data that can be resized, filled with FILL_BYTE. */
void use_heap_data(int32_t size) {
    critical_block(&tag->api_mutex) {
        tag->data = mem_alloc(size);
        tag->size = size;
        tag->data_is_fixed = false;
        if(tag->data) { memset(tag->data, FILL_BYTE, (size_t)size); }
    }

    if(!tag->data) {
        fprintf(stderr, "FAIL: out of memory.\n");
        exit(1);
    }
}


void drop_heap_data(void) {
    critical_block(&tag->api_mutex) {
        mem_free(tag->data);
        tag->data = NULL;
        tag->size = 0;
        tag->data_is_fixed = true;
    }
}


/* the tag still has size bytes, all as use_heap_data() left them. */
void check_unchanged(int32_t size) {
    int32_t changed = 0;

    check(plc_tag_get_size(id) == size, "the size is unchanged");

    for(int32_t i = 0; i < size && i < tag->size; i++) { changed += (tag->data[i] != FILL_BYTE); }
    check(changed == 0, "the data is unchanged");
}


void test_get_string_needs_room_for_nul(void) {
    char *text = make_string(LOGIX_CAPACITY);
    char buffer[LOGIX_SIZE] = {0};
    int32_t lengths[] = {0, 1, LOGIX_CAPACITY - 1, LOGIX_CAPACITY, LOGIX_CAPACITY + 1, LOGIX_CAPACITY + 2};
    int32_t rc = PLCTAG_STATUS_OK;

    case_name = "get_string, 82 characters";
    use_layout(&logix_order, false);
    use_guarded_data(LOGIX_SIZE);
    check(plc_tag_set_string(id, 0, text) == PLCTAG_STATUS_OK, "set a full string");

    for(size_t j = 0; j < sizeof(lengths) / sizeof(lengths[0]); j++) {
        int32_t length = lengths[j];
        size_t written = 0;

        memset(buffer, BUFFER_BYTE, sizeof(buffer));
        rc = plc_tag_get_string(id, 0, buffer, length);

        if(length > LOGIX_CAPACITY) {
            check(rc == PLCTAG_STATUS_OK, "a buffer with room for the nul");
            check(memcmp(buffer, text, LOGIX_CAPACITY + 1) == 0, "the string and its nul");
            continue;
        }

        for(size_t i = 0; i < sizeof(buffer); i++) { written += (buffer[i] != BUFFER_BYTE); }
        check(rc == PLCTAG_ERR_TOO_SMALL, "a buffer without room for the nul");
        check(written == 0, "the buffer is untouched");
        check(tag->status == PLCTAG_STATUS_OK, "nothing is wrong with the tag");
    }

    free(text);
}


/* custom string types can be shorter or longer than 82 characters. */
void test_get_string_all_capacities(void) {
    int32_t capacities[] = {1, 20, LOGIX_CAPACITY, 200, 1000, MAX_STR_SIZE_PARAM - 4};

    case_name = "string types of other sizes";

    for(size_t i = 0; i < sizeof(capacities) / sizeof(capacities[0]); i++) {
        int32_t capacity = capacities[i];
        char *text = make_string((size_t)capacity + 1);
        char *buffer = make_string((size_t)capacity);
        tag_byte_order_t order = logix_order;

        order.str_max_capacity = (unsigned int)capacity;
        order.str_total_length = (unsigned int)capacity + 4;
        order.str_pad_bytes = 0;
        use_layout(&order, false);
        use_heap_data(capacity + 4);
        critical_block(&tag->api_mutex) { memset(tag->data, 0, (size_t)tag->size); }

        check(plc_tag_set_string(id, 0, text) == PLCTAG_ERR_TOO_LARGE, "one character too many");
        check(plc_tag_get_string_length(id, 0) == 0, "the refused string changed nothing");
        text[capacity] = 0;
        check(plc_tag_set_string(id, 0, text) == PLCTAG_STATUS_OK, "a full string");
        check(plc_tag_get_string(id, 0, buffer, capacity) == PLCTAG_ERR_TOO_SMALL, "a buffer one byte too small");
        check(plc_tag_get_string(id, 0, buffer, capacity + 1) == PLCTAG_STATUS_OK, "a buffer that is just large enough");
        check(strcmp(text, buffer) == 0, "the string reads back");

        drop_heap_data();
        use_layout(&logix_order, false);
        free(text);
        free(buffer);
    }
}


void test_get_string_refused_leaves_buffer(void) {
    char buffer[32] = {0};
    size_t written = 0;

    use_layout(&logix_order, false);
    use_guarded_data(LOGIX_SIZE);

    case_name = "get_string, offset outside the tag";
    memset(buffer, BUFFER_BYTE, sizeof(buffer));
    check(plc_tag_get_string(id, 1000, buffer, (int)sizeof(buffer)) == PLCTAG_ERR_OUT_OF_BOUNDS, "refused");
    for(size_t i = 0; i < sizeof(buffer); i++) { written += (buffer[i] != BUFFER_BYTE); }
    check(written == 0, "the buffer is untouched");

    /* the PLC says 21 characters.  The last one's partner byte is behind the tag's data. */
    case_name = "get_string, half a byte-swapped pair";
    use_layout(&swapped_order, false);
    use_guarded_data(23);
    critical_block(&tag->api_mutex) { tag->data[0] = 21; }
    memset(buffer, BUFFER_BYTE, sizeof(buffer));
    written = 0;
    check(plc_tag_get_string(id, 0, buffer, (int)sizeof(buffer)) == PLCTAG_ERR_OUT_OF_BOUNDS, "refused");
    for(size_t i = 0; i < sizeof(buffer); i++) { written += (buffer[i] != BUFFER_BYTE); }
    check(written == 0, "the buffer is untouched");
}


void test_offsets(void) {
    /* three strings.  One byte past the start of the last is no place for a whole string. */
    int32_t size = 3 * LOGIX_SIZE;
    int32_t last = 2 * LOGIX_SIZE;
    int32_t bad[] = {INT_MIN,  INT_MIN + 1, -1000, -LOGIX_SIZE, -16,         -4,     -1,
                     last + 1, size - 1,    size,  size + 1,    INT_MAX - 7, INT_MAX};
    char name[64] = {0};
    char buffer[LOGIX_SIZE] = {0};

    use_layout(&logix_order, false);

    for(size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        int32_t offset = bad[i];
        size_t changed = 0;

        snprintf(name, sizeof(name), "offset %" PRId32, offset);
        case_name = name;
        use_guarded_data(size);

        check(plc_tag_set_string(id, offset, "abc") == PLCTAG_ERR_OUT_OF_BOUNDS, "set_string");
        for(size_t j = 0; j < sizeof(guarded); j++) {
            bool in_tag = (j >= GUARD_SIZE && j < GUARD_SIZE + (size_t)size);
            changed += (guarded[j] != (in_tag ? 0 : GUARD_BYTE));
        }
        check(changed == 0, "no byte in the tag or around it changed");

        check(plc_tag_get_string_capacity(id, offset) == PLCTAG_ERR_OUT_OF_BOUNDS, "get_string_capacity");
        check(plc_tag_get_string_total_length(id, offset) == PLCTAG_ERR_OUT_OF_BOUNDS, "get_string_total_length");

        /* these two read only the count and the characters, which can fit where the padding does not. */
        if(offset != last + 1) {
            check(plc_tag_get_string_length(id, offset) == PLCTAG_ERR_OUT_OF_BOUNDS, "get_string_length");
            check(plc_tag_get_string(id, offset, buffer, (int)sizeof(buffer)) == PLCTAG_ERR_OUT_OF_BOUNDS, "get_string");
        }
    }

    case_name = "the last string";
    use_guarded_data(size);
    check(plc_tag_set_string(id, last, "abc") == PLCTAG_STATUS_OK, "set_string");
    check(plc_tag_get_string_capacity(id, last) == LOGIX_CAPACITY, "get_string_capacity");
    check(plc_tag_get_string_total_length(id, last) == LOGIX_SIZE, "get_string_total_length");
    check(plc_tag_get_string_length(id, last) == 3, "get_string_length");
    check(plc_tag_get_string(id, last, buffer, 4) == PLCTAG_STATUS_OK && strcmp(buffer, "abc") == 0, "get_string");
}


void test_set_string_fits_exactly(void) {
    char *text = make_string(255);
    char buffer[256] = {0};

    case_name = "255 characters and a 1-byte count";
    use_layout(&packed_order, true);
    use_heap_data(6);
    check(plc_tag_set_string(id, 0, text) == PLCTAG_STATUS_OK, "set_string");
    check(plc_tag_get_size(id) == 256, "the tag grew to fit");
    check(plc_tag_get_string(id, 0, buffer, (int)sizeof(buffer)) == PLCTAG_STATUS_OK && strcmp(buffer, text) == 0, "get_string");
    drop_heap_data();

    case_name = "byte swapped, 20 characters";
    use_layout(&swapped_order, false);
    use_guarded_data(23);
    text[20] = 0;
    check(plc_tag_set_string(id, 0, text) == PLCTAG_STATUS_OK, "set_string");
    check(plc_tag_get_string(id, 0, buffer, 21) == PLCTAG_STATUS_OK && strcmp(buffer, text) == 0, "get_string");

    free(text);
}


/* the library must stop looking for the nul one byte after the longest string that fits. */
void test_set_string_without_nul(void) {
    char *text = make_string(LOGIX_CAPACITY);

    case_name = "a string without a nul";
    use_layout(&logix_order, false);
    use_heap_data(LOGIX_SIZE);
    critical_block(&tag->api_mutex) { memset(tag->data, 0, LOGIX_SIZE); }

    /* the allocation holds 83 characters and nothing after them. */
    text[LOGIX_CAPACITY] = 'x';

    (void)plc_tag_register_logger(logger);
    plc_tag_set_debug_level(PLCTAG_DEBUG_DETAIL);

    check(plc_tag_set_string(id, 0, text) == PLCTAG_ERR_TOO_LARGE, "refused");

    plc_tag_set_debug_level(PLCTAG_DEBUG_NONE);
    (void)plc_tag_unregister_logger();

    check(!saw_text, "the string is not in the log");
    check(plc_tag_get_string_length(id, 0) == 0, "the tag is unchanged");

    drop_heap_data();
    free(text);
}


void test_set_string_refused_changes_nothing(void) {
    char *text = make_string(TAG_LIMIT + 1);

    case_name = "256 characters and a 1-byte count, packed";
    use_layout(&packed_order, true);
    use_heap_data(264);
    text[256] = 0;
    check(plc_tag_set_string(id, 0, text) == PLCTAG_ERR_TOO_LARGE, "refused");
    check_unchanged(264);
    drop_heap_data();

    case_name = "300 characters and a 1-byte count, fixed size";
    use_layout(&small_count_order, false);
    use_heap_data(401);
    text[256] = 'x';
    text[300] = 0;
    check(plc_tag_set_string(id, 0, text) == PLCTAG_ERR_TOO_LARGE, "refused");
    check_unchanged(401);
    drop_heap_data();

    case_name = "byte swapped, 21 characters in 21 bytes";
    use_layout(&swapped_order, false);
    use_heap_data(46);
    text[300] = 'x';
    text[21] = 0;
    check(plc_tag_set_string(id, 0, text) == PLCTAG_ERR_TOO_LARGE, "refused in front of another string");
    check_unchanged(46);
    check(plc_tag_set_string(id, 23, text) == PLCTAG_ERR_TOO_LARGE, "refused at the end");
    check_unchanged(46);
    drop_heap_data();

    case_name = "a string over 8 MB";
    use_layout(&c_string_order, true);
    use_heap_data(16);
    critical_block(&tag->api_mutex) { tag->data[15] = 0; }
    text[21] = 'x';
    check(plc_tag_set_string(id, 0, text) == PLCTAG_ERR_TOO_LARGE, "refused");
    check(plc_tag_get_size(id) == 16, "the size is unchanged");
    check(plc_tag_get_string_length(id, 0) == 15, "the old string is still there");
    drop_heap_data();

    free(text);
}


/* a system or Modbus tag can have allow_field_resize set, but its data never changes size. */
void test_set_string_on_fixed_data(void) {
    size_t changed = 0;

    use_layout(&c_string_order, true);

    case_name = "a shorter string in data of a fixed size";
    use_guarded_data(8);
    critical_block(&tag->api_mutex) { memcpy(tag->data, "abcd\0ef", 8); }
    check(plc_tag_set_string(id, 0, "a") == PLCTAG_ERR_UNSUPPORTED, "refused");
    check(memcmp(guarded + GUARD_SIZE, "abcd\0ef", 8) == 0, "the data is unchanged");
    for(size_t i = 0; i < GUARD_SIZE; i++) {
        changed += (guarded[i] != GUARD_BYTE);
        changed += (guarded[GUARD_SIZE + 8 + i] != GUARD_BYTE);
    }
    check(changed == 0, "nothing around the data changed");

    case_name = "a string of the same size in data of a fixed size";
    check(plc_tag_set_string(id, 0, "wxyz") == PLCTAG_STATUS_OK, "accepted");
    check(memcmp(guarded + GUARD_SIZE, "wxyz\0ef", 8) == 0, "only the string changed");
}


void test_size_limit(void) {
    use_layout(&c_string_order, true);
    use_heap_data(16);

    case_name = "plc_tag_set_size()";
    check(plc_tag_set_size(id, TAG_LIMIT + 1) == PLCTAG_ERR_TOO_LARGE, "8 MB + 1");
    check(plc_tag_set_size(id, INT_MAX) == PLCTAG_ERR_TOO_LARGE, "INT_MAX");
    check(plc_tag_set_size(id, -1) == PLCTAG_ERR_BAD_PARAM, "-1");
    check_unchanged(16);

    case_name = "the size attribute";
    check(plc_tag_set_int_attribute(id, "size", TAG_LIMIT + 1) == PLCTAG_ERR_TOO_LARGE, "8 MB + 1");
    check_unchanged(16);
    check(plc_tag_set_int_attribute(id, "size", TAG_LIMIT) >= 0, "8 MB");
    check(plc_tag_set_size(id, 100) >= 0, "100");
    check(plc_tag_set_size(id, TAG_LIMIT) >= 0, "8 MB again");

    case_name = "a longer string in a tag of 8 MB";
    critical_block(&tag->api_mutex) { tag->data[0] = 0; }
    check(plc_tag_set_string(id, 0, "abcdef") == PLCTAG_ERR_TOO_LARGE, "refused");
    check(plc_tag_get_size(id) == TAG_LIMIT, "the size is unchanged");
    check(plc_tag_get_string_length(id, 0) == 0, "the old string is still there");

    drop_heap_data();
}


/* every attribute call, on the library and on a tag. */
void check_attrib_name_refused(const char *name, int32_t expected) {
    int32_t ids[] = {0, id};
    uint8_t buffer[4] = {0};

    for(size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        check(plc_tag_get_int_attribute(ids[i], name, -42) == -42, "get_int_attribute");
        check(plc_tag_get_int64_attribute(ids[i], name, -42) == -42, "get_int64_attribute");
        check(plc_tag_set_int_attribute(ids[i], name, 1) == expected, "set_int_attribute");
        check(plc_tag_get_byte_array_attribute(ids[i], name, buffer, (int)sizeof(buffer)) == expected, "get_byte_array_attribute");
        check(plc_tag_get_attribute_size(ids[i], name) == expected, "get_attribute_size");
    }
}


void test_attrib_name_limit(void) {
    char *name = make_string(ATTRIB_NAME_LIMIT - 1);

    case_name = "the longest attribute name";
    check_attrib_name_refused(name, PLCTAG_ERR_UNSUPPORTED);

    case_name = "an attribute name without a nul";
    name[ATTRIB_NAME_LIMIT - 1] = 'x';
    check_attrib_name_refused(name, PLCTAG_ERR_TOO_LARGE);

    case_name = "an empty attribute name";
    check_attrib_name_refused("", PLCTAG_ERR_BAD_PARAM);

    case_name = "no attribute name";
    check_attrib_name_refused(NULL, PLCTAG_ERR_BAD_PARAM);

    free(name);
}


void test_tag_string_limit(void) {
    const char *start = SYSTEM_TAG "&unknown=";
    char *text = make_string(TAG_STRING_LIMIT - 1);
    int32_t new_id = 0;

    memcpy(text, start, strlen(start));

    case_name = "the longest tag string";
    new_id = plc_tag_create(text, 0);
    check(new_id > 0, "create");
    plc_tag_destroy(new_id);

    case_name = "a tag string without a nul";
    text[TAG_STRING_LIMIT - 1] = 'x';
    check(plc_tag_create(text, 0) == PLCTAG_ERR_TOO_LARGE, "create");
    check(plc_tag_create_ex(text, NULL, NULL, 0) == PLCTAG_ERR_TOO_LARGE, "create_ex");

    free(text);
}

