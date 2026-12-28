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
 * atomic types.  The Logix and Omron tags of one kind lay out their data the same way, so one
 * encoder per kind serves both.
 */

#include <libplctag/lib/libplctag.h>
#include <libplctag/protocols/ab/defs.h>
#include <libplctag/protocols/ab/session.h>
#include <libplctag/protocols/ab/special_common.h>
#include <libplctag/protocols/ab/tag.h>
#include <platform.h>
#include <stdbool.h>
#include <stdint.h>


#define JSON_FIRST_CAPACITY ((int32_t)256)

#define CIP_STATUS_NO_PATH_DESTINATION ((uint8_t)0x05)
#define CIP_STATUS_NO_OBJECT ((uint8_t)0x16)

/* the first CIP atomic type with a name here, BOOL. */
#define CIP_TYPE_FIRST_NAMED ((uint16_t)0xC1)

/* the first of Omron's own types, UINT BCD. */
#define OMRON_TYPE_FIRST_NAMED ((uint16_t)0x04)

/* what an atomic type is called by the PLC and what it is in libplctag.h. */
typedef struct {
    const char *name;
    plctag_type_t data_type;
} type_names_t;

static void json_append_bytes(json_buf_t *buf, const uint8_t *src, int32_t len);
static bool json_reserve(json_buf_t *buf, int32_t len);
static void json_append_escaped_byte(json_buf_t *buf, uint8_t c);
static const char *type_kind(uint16_t type);
static const type_names_t *atomic_type(plc_type_t plc_type, uint16_t code);
static plctag_type_t special_data_type(plc_type_t plc_type, uint16_t type, const tag_byte_order_t *string);
static void json_append_string_layout(json_buf_t *buf, const tag_byte_order_t *string);


/* the CIP elementary data types, CIP Vol. 1 C-6.1, from 0xC1. */
static const type_names_t cip_types[] = {
    {"BOOL", PLCTAG_TYPE_BOOL},               /* 0xC1 */
    {"SINT", PLCTAG_TYPE_INT8},               /* 0xC2 */
    {"INT", PLCTAG_TYPE_INT16},               /* 0xC3 */
    {"DINT", PLCTAG_TYPE_INT32},              /* 0xC4 */
    {"LINT", PLCTAG_TYPE_INT64},              /* 0xC5 */
    {"USINT", PLCTAG_TYPE_UINT8},             /* 0xC6 */
    {"UINT", PLCTAG_TYPE_UINT16},             /* 0xC7 */
    {"UDINT", PLCTAG_TYPE_UINT32},            /* 0xC8 */
    {"ULINT", PLCTAG_TYPE_UINT64},            /* 0xC9 */
    {"REAL", PLCTAG_TYPE_FLOAT32},            /* 0xCA */
    {"LREAL", PLCTAG_TYPE_FLOAT64},           /* 0xCB */
    {"STIME", PLCTAG_TYPE_TIME},              /* 0xCC */
    {"DATE", PLCTAG_TYPE_DATE},               /* 0xCD */
    {"TIME_OF_DAY", PLCTAG_TYPE_TIME_OF_DAY}, /* 0xCE */
    {"DATE_AND_TIME", PLCTAG_TYPE_DATE_TIME}, /* 0xCF */
    {"STRING", PLCTAG_TYPE_STRING},           /* 0xD0 */
    {"BYTE", PLCTAG_TYPE_UINT8},              /* 0xD1 */
    {"WORD", PLCTAG_TYPE_UINT16},             /* 0xD2 */
    {"DWORD", PLCTAG_TYPE_UINT32},            /* 0xD3 */
    {"LWORD", PLCTAG_TYPE_UINT64},            /* 0xD4 */
    {"STRING2", PLCTAG_TYPE_STRING},          /* 0xD5 */
    {"FTIME", PLCTAG_TYPE_TIME},              /* 0xD6 */
    {"LTIME", PLCTAG_TYPE_TIME},              /* 0xD7 */
    {"ITIME", PLCTAG_TYPE_TIME},              /* 0xD8 */
    {"STRINGN", PLCTAG_TYPE_STRING},          /* 0xD9 */
    {"SHORT_STRING", PLCTAG_TYPE_STRING},     /* 0xDA */
    {"TIME", PLCTAG_TYPE_TIME},               /* 0xDB */
    {"EPATH", PLCTAG_TYPE_UNKNOWN},           /* 0xDC */
    {"ENGUNIT", PLCTAG_TYPE_UNKNOWN},         /* 0xDD */
    {"STRINGI", PLCTAG_TYPE_STRING},          /* 0xDE */
};


/* Omron's own types, from 0x04: NJ/NX manual W506, 7-7-1. */
static const type_names_t omron_types[] = {
    {"UINT_BCD", PLCTAG_TYPE_BCD16},          /* 0x04 */
    {"UDINT_BCD", PLCTAG_TYPE_BCD32},         /* 0x05 */
    {"ULINT_BCD", PLCTAG_TYPE_BCD64},         /* 0x06 */
    {"ENUM", PLCTAG_TYPE_INT32},              /* 0x07 */
    {"DATE", PLCTAG_TYPE_DATE},               /* 0x08 */
    {"TIME", PLCTAG_TYPE_TIME},               /* 0x09 */
    {"DATE_AND_TIME", PLCTAG_TYPE_DATE_TIME}, /* 0x0A */
    {"TIME_OF_DAY", PLCTAG_TYPE_TIME_OF_DAY}, /* 0x0B */
    {"UNION", PLCTAG_TYPE_UNION},             /* 0x0C */
};


/* plctag_type_t without the prefix. */
static const char *const data_type_names[] = {
    [PLCTAG_TYPE_UNKNOWN] = "UNKNOWN",
    [PLCTAG_TYPE_BOOL] = "BOOL",
    [PLCTAG_TYPE_BOOL_ARRAY] = "BOOL_ARRAY",
    [PLCTAG_TYPE_INT8] = "INT8",
    [PLCTAG_TYPE_INT16] = "INT16",
    [PLCTAG_TYPE_INT32] = "INT32",
    [PLCTAG_TYPE_INT64] = "INT64",
    [PLCTAG_TYPE_UINT8] = "UINT8",
    [PLCTAG_TYPE_UINT16] = "UINT16",
    [PLCTAG_TYPE_UINT32] = "UINT32",
    [PLCTAG_TYPE_UINT64] = "UINT64",
    [PLCTAG_TYPE_FLOAT32] = "FLOAT32",
    [PLCTAG_TYPE_FLOAT64] = "FLOAT64",
    [PLCTAG_TYPE_STRING] = "STRING",
    [PLCTAG_TYPE_DATE] = "DATE",
    [PLCTAG_TYPE_TIME] = "TIME",
    [PLCTAG_TYPE_TIME_OF_DAY] = "TIME_OF_DAY",
    [PLCTAG_TYPE_DATE_TIME] = "DATE_TIME",
    [PLCTAG_TYPE_UDT] = "UDT",
    [PLCTAG_TYPE_UNION] = "UNION",
    [PLCTAG_TYPE_BCD16] = "BCD16",
    [PLCTAG_TYPE_BCD32] = "BCD32",
    [PLCTAG_TYPE_BCD64] = "BCD64",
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
 * {"kind":"udt","udt_id":N} for a structure, otherwise {"kind":"atomic","code":N,"name":"DINT"}, with a null name for a
 * code not in the tables.  The kind is "system" for either when the system bit is set.
 */
extern void json_append_type(json_buf_t *buf, plc_type_t plc_type, uint16_t type, uint32_t udt_id,
                             const tag_byte_order_t *string) {
    const type_names_t *atomic = atomic_type(plc_type, type & SPECIAL_TYPE_ATOMIC_MASK);
    bool is_struct = (type & SPECIAL_TYPE_STRUCT) != 0;
    plctag_type_t data_type = special_data_type(plc_type, type, string);

    json_append_text(buf, "\"type\":{\"kind\":\"");
    json_append_text(buf, type_kind(type));

    if(is_struct) {
        json_append_text(buf, "\",\"udt_id\":");
        json_append_uint(buf, udt_id);
    } else {
        json_append_text(buf, "\",\"code\":");
        json_append_uint(buf, type & SPECIAL_TYPE_ATOMIC_MASK);
        json_append_text(buf, ",\"name\":");

        if(atomic) {
            json_append_string(buf, (const uint8_t *)atomic->name, str_length(atomic->name));
        } else {
            json_append_text(buf, "null");
        }
    }

    json_append_text(buf, "},\"data_type\":\"");
    json_append_text(buf, data_type_names[data_type]);
    json_append_text(buf, "\"");

    if(is_struct) {
        json_append_text(buf, ",\"udt_id\":");
        json_append_uint(buf, udt_id);
    }

    json_append_text(buf, (type & SPECIAL_TYPE_SYSTEM) ? ",\"is_system\":true" : ",\"is_system\":false");

    if(data_type == PLCTAG_TYPE_STRING) { json_append_string_layout(buf, string); }
}


/* the names are those of the tag attributes, so that an application can put them in a tag string. */
static void json_append_string_layout(json_buf_t *buf, const tag_byte_order_t *string) {
    if(!string) {
        json_append_text(buf, ",\"string\":null");
        return;
    }

    json_append_text(buf, ",\"string\":{\"str_is_counted\":");
    json_append_uint(buf, string->str_is_counted);
    json_append_text(buf, ",\"str_count_word_bytes\":");
    json_append_uint(buf, string->str_count_word_bytes);
    json_append_text(buf, ",\"str_is_fixed_length\":");
    json_append_uint(buf, string->str_is_fixed_length);
    json_append_text(buf, ",\"str_is_zero_terminated\":");
    json_append_uint(buf, string->str_is_zero_terminated);
    json_append_text(buf, ",\"str_is_byte_swapped\":");
    json_append_uint(buf, string->str_is_byte_swapped);
    json_append_text(buf, ",\"str_max_capacity\":");
    json_append_uint(buf, string->str_max_capacity);
    json_append_text(buf, ",\"str_pad_bytes\":");
    json_append_uint(buf, string->str_pad_bytes);
    json_append_text(buf, ",\"str_total_length\":");
    json_append_uint(buf, string->str_total_length);
    json_append_text(buf, "}");
}


/* A structure is a string when its layout is known to be one.  A Logix has DWORD only for a BOOL array. */
static plctag_type_t special_data_type(plc_type_t plc_type, uint16_t type, const tag_byte_order_t *string) {
    const type_names_t *atomic = atomic_type(plc_type, type & SPECIAL_TYPE_ATOMIC_MASK);
    uint16_t code = type & SPECIAL_TYPE_ATOMIC_MASK;
    bool is_array = ((type >> SPECIAL_TYPE_DIMS_SHIFT) & SPECIAL_TYPE_DIMS_MASK) != 0;

    if(type & SPECIAL_TYPE_STRUCT) { return string ? PLCTAG_TYPE_STRING : PLCTAG_TYPE_UDT; }

    if(is_array && (code == SPECIAL_TYPE_BOOL || (code == AB_CIP_DATA_DWORD && plc_type == AB_PLC_LGX))) {
        return PLCTAG_TYPE_BOOL_ARRAY;
    }

    return atomic ? atomic->data_type : PLCTAG_TYPE_UNKNOWN;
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


extern void special_put_u16(uint8_t *data, uint16_t value) {
    data[0] = (uint8_t)(value & 0xFF);
    data[1] = (uint8_t)(value >> 8);
}


extern void special_put_u32(uint8_t *data, uint32_t value) {
    special_put_u16(data, (uint16_t)(value & 0xFFFF));
    special_put_u16(data + 2, (uint16_t)(value >> 16));
}


extern bool special_is_missing_instance(ab_tag_p tag) {
    cip_header *reply = (cip_header *)tag->req->data;

    if(tag->req->request_size < (int)sizeof(*reply)) { return false; }

    return reply->status == CIP_STATUS_NO_PATH_DESTINATION || reply->status == CIP_STATUS_NO_OBJECT;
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

    data = (uint8_t *)mem_realloc(buf->data, buf->capacity, capacity);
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


/* NULL for a code that is not in the tables. */
static const type_names_t *atomic_type(plc_type_t plc_type, uint16_t code) {
    const type_names_t *types = cip_types;
    size_t count = sizeof(cip_types) / sizeof(cip_types[0]);
    uint16_t first = CIP_TYPE_FIRST_NAMED;

    if(plc_type == AB_PLC_OMRON_NJNX && code < CIP_TYPE_FIRST_NAMED) {
        types = omron_types;
        count = sizeof(omron_types) / sizeof(omron_types[0]);
        first = OMRON_TYPE_FIRST_NAMED;
    }

    return (code >= first && (size_t)(code - first) < count) ? &types[code - first] : NULL;
}
