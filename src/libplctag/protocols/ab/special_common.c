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
 * Shared by the special tags: the JSON writer for data_format=json and the names of the CIP
 * atomic types.  The Logix and Omron @tags and @udt/N tags all lay out their data the Logix way,
 * so one encoder per tag type serves both.
 */

#include <libplctag/lib/libplctag.h>
#include <libplctag/protocols/ab/special_common.h>
#include <libplctag/protocols/ab/tag.h>
#include <platform.h>
#include <stdbool.h>
#include <stdint.h>


#define JSON_FIRST_CAPACITY ((int32_t)256)

/* the first CIP atomic type with a name here, BOOL. */
#define CIP_TYPE_FIRST_NAMED ((uint16_t)0xC1)

/* the first of Omron's own types with a name here, ENUM. */
#define OMRON_TYPE_FIRST_NAMED ((uint16_t)0x07)

static void json_append_bytes(json_buf_t *buf, const uint8_t *src, int32_t len);
static bool json_reserve(json_buf_t *buf, int32_t len);
static void json_append_escaped_byte(json_buf_t *buf, uint8_t c);
static const char *type_kind(uint16_t type);
static const char *atomic_type_name(uint16_t code);


/* the CIP elementary data types, CIP Vol. 1 C-6.1, from 0xC1. */
static const char *const atomic_type_names[] = {
    "BOOL",          /* 0xC1 */
    "SINT",          /* 0xC2 */
    "INT",           /* 0xC3 */
    "DINT",          /* 0xC4 */
    "LINT",          /* 0xC5 */
    "USINT",         /* 0xC6 */
    "UINT",          /* 0xC7 */
    "UDINT",         /* 0xC8 */
    "ULINT",         /* 0xC9 */
    "REAL",          /* 0xCA */
    "LREAL",         /* 0xCB */
    "STIME",         /* 0xCC */
    "DATE",          /* 0xCD */
    "TIME_OF_DAY",   /* 0xCE */
    "DATE_AND_TIME", /* 0xCF */
    "STRING",        /* 0xD0 */
    "BYTE",          /* 0xD1 */
    "WORD",          /* 0xD2 */
    "DWORD",         /* 0xD3 */
    "LWORD",         /* 0xD4 */
    "STRING2",       /* 0xD5 */
    "FTIME",         /* 0xD6 */
    "LTIME",         /* 0xD7 */
    "ITIME",         /* 0xD8 */
    "STRINGN",       /* 0xD9 */
    "SHORT_STRING",  /* 0xDA */
    "TIME",          /* 0xDB */
    "EPATH",         /* 0xDC */
    "ENGUNIT",       /* 0xDD */
    "STRINGI",       /* 0xDE */
};


/*
 * Omron's own types, from 0x07.  UNION is an assumption: it fits the variables of issue 466 that
 * overlay BOOL and WORD arrays, and Omron does not document the code.
 */
static const char *const omron_type_names[] = {
    "ENUM",          /* 0x07 */
    "DATE",          /* 0x08 */
    "TIME",          /* 0x09 */
    "DATE_AND_TIME", /* 0x0A */
    "TIME_OF_DAY",   /* 0x0B */
    "UNION",         /* 0x0C */
};


extern void json_append_text(json_buf_t *buf, const char *text) {
    json_append_bytes(buf, (const uint8_t *)text, str_length(text));
}


/* a quoted JSON string.  Names are passed through as UTF-8; quotes, backslashes and control bytes are escaped. */
extern void json_append_string(json_buf_t *buf, const uint8_t *str, int32_t len) {
    json_append_text(buf, "\"");
    json_append_escaped(buf, str, len);
    json_append_text(buf, "\"");
}


/* the inside of a JSON string, for one built from several pieces. */
extern void json_append_escaped(json_buf_t *buf, const uint8_t *str, int32_t len) {
    for(int32_t i = 0; i < len; i++) { json_append_escaped_byte(buf, str[i]); }
}


extern void json_append_uint(json_buf_t *buf, uint64_t value) {
    uint8_t digits[20];
    int32_t start = (int32_t)sizeof(digits);

    do {
        start--;
        digits[start] = (uint8_t)('0' + (value % 10));
        value /= 10;
    } while(value > 0);

    json_append_bytes(buf, digits + start, (int32_t)sizeof(digits) - start);
}


/*
 * A Logix symbol or member type: {"kind":"udt","udt_id":N} for a structure, otherwise
 * {"kind":"atomic","code":N,"name":"DINT"}, with a null name for a code not in the table.  The
 * kind is "system" for either when the system bit is set.  Dimension and array bits are ignored.
 * udt_id is passed on its own because the type has only 12 bits for it.
 */
extern void json_append_type(json_buf_t *buf, uint16_t type, uint32_t udt_id) {
    const char *name = atomic_type_name(type & SPECIAL_TYPE_ATOMIC_MASK);

    json_append_text(buf, "{\"kind\":\"");
    json_append_text(buf, type_kind(type));

    if(type & SPECIAL_TYPE_STRUCT) {
        json_append_text(buf, "\",\"udt_id\":");
        json_append_uint(buf, udt_id);
        json_append_text(buf, "}");
        return;
    }

    json_append_text(buf, "\",\"code\":");
    json_append_uint(buf, type & SPECIAL_TYPE_ATOMIC_MASK);
    json_append_text(buf, ",\"name\":");

    if(name) {
        json_append_string(buf, (const uint8_t *)name, str_length(name));
    } else {
        json_append_text(buf, "null");
    }

    json_append_text(buf, "}");
}


/* On success the JSON becomes the tag's data.  On failure the tag keeps its data and the JSON is freed. */
extern int32_t json_replace_tag_data(ab_tag_p tag, json_buf_t *buf) {
    if(buf->rc != PLCTAG_STATUS_OK) {
        mem_free(buf->data);
        return buf->rc;
    }

    mem_free(tag->data);
    tag->data = buf->data;
    tag->size = buf->size;

    return PLCTAG_STATUS_OK;
}


extern uint16_t special_get_u16(const uint8_t *data) { return (uint16_t)(data[0] | (data[1] << 8)); }


extern uint32_t special_get_u32(const uint8_t *data) {
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}


static void json_append_bytes(json_buf_t *buf, const uint8_t *src, int32_t len) {
    if(len <= 0 || !json_reserve(buf, len)) { return; }

    mem_copy(buf->data + buf->size, (void *)src, len);
    buf->size += len;
}


/* room for len more bytes, doubling the buffer. */
static bool json_reserve(json_buf_t *buf, int32_t len) {
    int32_t capacity = (buf->capacity > 0) ? buf->capacity : JSON_FIRST_CAPACITY;
    uint8_t *data = NULL;

    if(buf->rc != PLCTAG_STATUS_OK) { return false; }

    if(len > INT32_MAX - buf->size) {
        buf->rc = PLCTAG_ERR_TOO_LARGE;
        return false;
    }

    while(capacity - buf->size < len && capacity <= INT32_MAX / 2) { capacity *= 2; }

    if(capacity - buf->size < len) {
        buf->rc = PLCTAG_ERR_TOO_LARGE;
        return false;
    }

    if(capacity == buf->capacity) { return true; }

    data = (uint8_t *)mem_realloc(buf->data, capacity);
    if(!data) {
        buf->rc = PLCTAG_ERR_NO_MEM;
        return false;
    }

    buf->data = data;
    buf->capacity = capacity;

    return true;
}


static void json_append_escaped_byte(json_buf_t *buf, uint8_t c) {
    static const char hex[] = "0123456789abcdef";
    uint8_t escaped[6] = {'\\', 'u', '0', '0', 0, 0};

    if(c == '"' || c == '\\') {
        escaped[1] = c;
        json_append_bytes(buf, escaped, 2);
        return;
    }

    if(c < 0x20) {
        escaped[4] = (uint8_t)hex[c >> 4];
        escaped[5] = (uint8_t)hex[c & 0x0F];
        json_append_bytes(buf, escaped, 6);
        return;
    }

    json_append_bytes(buf, &c, 1);
}


static const char *type_kind(uint16_t type) {
    if(type & SPECIAL_TYPE_SYSTEM) { return "system"; }

    if(type & SPECIAL_TYPE_STRUCT) { return "udt"; }

    return "atomic";
}


static const char *atomic_type_name(uint16_t code) {
    size_t index = (size_t)(code - CIP_TYPE_FIRST_NAMED);
    size_t omron_index = (size_t)(code - OMRON_TYPE_FIRST_NAMED);

    if(code >= OMRON_TYPE_FIRST_NAMED && omron_index < sizeof(omron_type_names) / sizeof(omron_type_names[0])) {
        return omron_type_names[omron_index];
    }

    if(code < CIP_TYPE_FIRST_NAMED || index >= sizeof(atomic_type_names) / sizeof(atomic_type_names[0])) { return NULL; }

    return atomic_type_names[index];
}
