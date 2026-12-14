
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
 * Attribute strings (docs/MVP_architecture.md A28): the attribute table, the one value parser, the check of a
 * whole string, and the getters.  A string is name=value pairs joined by '&'; the last of a repeated name wins.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <libplctag/lib/attr.h>
#include <libplctag/lib/libplctag.h>
#include <utils/byte_slice.h>
#include <utils/debug.h>


/* longest canonical name, with its NUL; a longer name matches nothing */
#define ATTR_NAME_MAX (32)


/* deprecated spellings (R17): canonical alias, then the attribute it names */
static const struct {
    const char *name;
    attr_id_t id;
} attr_aliases[] = {
    {"cpu", ATTR_PLC},
    {"debuglevel", ATTR_DEBUG},
};

/* the index is the protocol (attr_protocol_t) */
static const char *const protocol_choices[] = {"ab_eip", "ab-eip", "system", NULL};
static const char *const plc_choices[] = {"controllogix", "compactlogix", "clgx", "lgx", "contrologix", "logix", NULL};

static const attr_def_t attr_defs[ATTR_COUNT] = {
#define ATTR(id, name, type, choices, min, max, def, flags) [ATTR_##id] = {name, choices, min, max, def, ATTR_TYPE_##type, flags},
#include <libplctag/lib/attr_list.h>
#undef ATTR
};


static plctag_error_code_t attr_parse(attr_id_t id, byte_slice_t value, int64_t *int_out, byte_slice_t *str_out);
static plctag_error_code_t parse_int(byte_slice_t value, int64_t *out);
static bool choice_matches(const char *choice, byte_slice_t value);
static byte_slice_t next_pair(byte_slice_t rest, byte_slice_t *name, byte_slice_t *value);
static plctag_error_code_t find_last(const char *attrs, attr_id_t id, byte_slice_t *value);
static byte_slice_t attrs_slice(const char *attrs);
static uint8_t ascii_lower(uint8_t c);


extern attr_id_t attr_find(byte_slice_t name)
{
    char canon[ATTR_NAME_MAX] = {0};
    size_t len = 0;
    const uint8_t *data = byte_slice_get_data(name);

    for(int32_t i = 0; i < byte_slice_len(name); i++) {
        if(data[i] == '_') { continue; }

        if(len >= ATTR_NAME_MAX - 1) { return ATTR_NONE; }

        canon[len] = (char)ascii_lower(data[i]);
        len++;
    }

    for(size_t id = 0; id < ATTR_COUNT; id++) {
        if(strcmp(canon, attr_defs[id].name) == 0) { return (attr_id_t)id; }
    }

    for(size_t i = 0; i < sizeof(attr_aliases) / sizeof(attr_aliases[0]); i++) {
        if(strcmp(canon, attr_aliases[i].name) == 0) { return attr_aliases[i].id; }
    }

    return ATTR_NONE;
}


extern const attr_def_t *attr_def(attr_id_t id)
{
    if(id <= ATTR_NONE || id >= ATTR_COUNT) { return NULL; }

    return &attr_defs[id];
}


extern attr_id_t attr_find_str(const char *name)
{
    if(!name) { return ATTR_NONE; }

    return attr_find(byte_slice_make((uint8_t *)(uintptr_t)name, (int32_t)strlen(name)));
}


extern plctag_error_code_t attr_check(const char *attrs)
{
    bool seen[ATTR_COUNT] = {false};
    byte_slice_t rest;
    byte_slice_t name;
    byte_slice_t value;
    byte_slice_t str_val;
    int64_t int_val = 0;
    attr_id_t id = ATTR_NONE;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    if(!attrs) {
        pdebug(DEBUG_WARN, 0, "The attribute string is NULL.");
        return PLCTAG_ERR_BAD_PARAM;
    }

    /* strnlen() first, so an unterminated or huge string is never read past the limit */
    if(strnlen(attrs, ATTR_STRING_MAX + 1) > ATTR_STRING_MAX) {
        pdebug(DEBUG_WARN, 0, "The attribute string is longer than %d bytes.", ATTR_STRING_MAX);
        return PLCTAG_ERR_TOO_LARGE;
    }

    rest = attrs_slice(attrs);

    while(byte_slice_len(rest) > 0) {
        rest = next_pair(rest, &name, &value);
        if(byte_slice_has_error(rest)) {
            pdebug(DEBUG_WARN, 0, "Each pair needs a name, '=' and a value, in \"%s\".", attrs);
            return PLCTAG_ERR_BAD_PARAM;
        }

        id = attr_find(name);
        if(id == ATTR_NONE || !(attr_defs[id].flags & ATTR_IN_STRING)) {
            pdebug(DEBUG_WARN, 0, "Attribute \"%.*s\" is not supported.", (int)byte_slice_len(name),
                   (const char *)byte_slice_get_data(name));
            return PLCTAG_ERR_UNSUPPORTED;
        }

        if(attr_defs[id].flags & ATTR_IGNORED) {
            pdebug(DEBUG_WARN, 0, "Attribute \"%s\" is ignored.", attr_defs[id].name);
            continue;
        }

        if(id == ATTR_SHARE_SESSION) { pdebug(DEBUG_WARN, 0, "Attribute \"sharesession\" is deprecated."); }

        rc = attr_parse(id, value, &int_val, &str_val);
        if(rc != PLCTAG_STATUS_OK) {
            pdebug(DEBUG_WARN, 0, "Bad value \"%.*s\" for attribute \"%s\".", (int)byte_slice_len(value),
                   (const char *)byte_slice_get_data(value), attr_defs[id].name);
            return rc;
        }

        seen[id] = true;
    }

    for(size_t i = 0; i < ATTR_COUNT; i++) {
        if((attr_defs[i].flags & ATTR_REQUIRED) && !seen[i]) {
            pdebug(DEBUG_WARN, 0, "Attribute \"%s\" is required.", attr_defs[i].name);
            return PLCTAG_ERR_BAD_PARAM;
        }
    }

    return PLCTAG_STATUS_OK;
}


extern plctag_error_code_t attr_get_int(const char *attrs, attr_id_t id, int64_t *out)
{
    byte_slice_t value;
    byte_slice_t unused;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    *out = 0;

    if(id <= ATTR_NONE || id >= ATTR_COUNT || (attr_defs[id].type != ATTR_TYPE_INT && attr_defs[id].type != ATTR_TYPE_CHOICE)
       || (attr_defs[id].flags & ATTR_IGNORED)) {
        return PLCTAG_ERR_BAD_PARAM;
    }

    rc = find_last(attrs, id, &value);
    if(rc == PLCTAG_ERR_NOT_FOUND) {
        *out = attr_defs[id].def;
        return PLCTAG_STATUS_OK;
    }

    if(rc != PLCTAG_STATUS_OK) { return rc; }

    return attr_parse(id, value, out, &unused);
}


extern plctag_error_code_t attr_get_str(const char *attrs, attr_id_t id, byte_slice_t *out)
{
    byte_slice_t value;
    int64_t unused = 0;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    *out = byte_slice_make(NULL, 0);

    if(id <= ATTR_NONE || id >= ATTR_COUNT || attr_defs[id].type != ATTR_TYPE_STR || (attr_defs[id].flags & ATTR_IGNORED)) {
        return PLCTAG_ERR_BAD_PARAM;
    }

    rc = find_last(attrs, id, &value);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    return attr_parse(id, value, &unused, out);
}


/* the one value parser, shared by attr_check() and the getters, so a checked string cannot fail a get */
static plctag_error_code_t attr_parse(attr_id_t id, byte_slice_t value, int64_t *int_out, byte_slice_t *str_out)
{
    const attr_def_t *def = &attr_defs[id];
    int64_t len = byte_slice_len(value);
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    *int_out = 0;
    *str_out = byte_slice_make(NULL, 0);

    if(def->type == ATTR_TYPE_STR) {
        if(len < def->min || len > def->max) { return PLCTAG_ERR_BAD_PARAM; }

        *str_out = value;

        return PLCTAG_STATUS_OK;
    }

    if(def->type == ATTR_TYPE_CHOICE) {
        for(int64_t i = 0; def->choices[i]; i++) {
            if(choice_matches(def->choices[i], value)) {
                *int_out = i;
                return PLCTAG_STATUS_OK;
            }
        }

        /* the attribute is valid; what it names is not in the MVP (M1) */
        return PLCTAG_ERR_UNSUPPORTED;
    }

    rc = parse_int(value, int_out);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    if(*int_out < def->min || *int_out > def->max) {
        *int_out = 0;
        return PLCTAG_ERR_BAD_PARAM;
    }

    return PLCTAG_STATUS_OK;
}


/* optional '-', then decimal digits only; overflow is checked before each multiply */
static plctag_error_code_t parse_int(byte_slice_t value, int64_t *out)
{
    const uint8_t *data = byte_slice_get_data(value);
    int32_t len = byte_slice_len(value);
    int32_t i = 0;
    bool negative = false;
    int64_t magnitude = 0;
    int64_t digit = 0;

    *out = 0;

    if(len > 0 && data[0] == '-') {
        negative = true;
        i = 1;
    }

    if(i >= len) { return PLCTAG_ERR_BAD_PARAM; }

    for(; i < len; i++) {
        if(data[i] < '0' || data[i] > '9') { return PLCTAG_ERR_BAD_PARAM; }

        digit = data[i] - '0';

        if(magnitude > (INT64_MAX - digit) / 10) { return PLCTAG_ERR_BAD_PARAM; }

        magnitude = (magnitude * 10) + digit;
    }

    *out = negative ? -magnitude : magnitude;

    return PLCTAG_STATUS_OK;
}


/* ASCII, ignoring case */
static bool choice_matches(const char *choice, byte_slice_t value)
{
    const uint8_t *data = byte_slice_get_data(value);
    int32_t len = byte_slice_len(value);

    if(strlen(choice) != (size_t)len) { return false; }

    for(int32_t i = 0; i < len; i++) {
        if(ascii_lower((uint8_t)choice[i]) != ascii_lower(data[i])) { return false; }
    }

    return true;
}


/*
 * Splits the first pair off rest; returns what follows its '&'.  An error slice for an empty name, an empty
 * value or a missing '=', which covers an empty pair ("&&", a leading or trailing '&').
 */
static byte_slice_t next_pair(byte_slice_t rest, byte_slice_t *name, byte_slice_t *value)
{
    const uint8_t *data = byte_slice_get_data(rest);
    int32_t len = byte_slice_len(rest);
    int32_t pair_len = 0;
    int32_t name_len = 0;
    byte_slice_t pair;

    while(pair_len < len && data[pair_len] != '&') { pair_len++; }

    while(name_len < pair_len && data[name_len] != '=') { name_len++; }

    if(name_len == 0 || name_len >= pair_len - 1) { return byte_slice_fail(rest, PLCTAG_ERR_BAD_PARAM); }

    rest = byte_slice_take(rest, pair_len, &pair);
    pair = byte_slice_take(pair, name_len, name);
    *value = byte_slice_skip(pair, 1);

    /* a trailing '&' leaves an empty last pair */
    if(pair_len < len) {
        rest = byte_slice_skip(rest, 1);
        if(byte_slice_len(rest) == 0) { return byte_slice_fail(rest, PLCTAG_ERR_BAD_PARAM); }
    }

    return rest;
}


/* the value of the last pair named id; PLCTAG_ERR_NOT_FOUND when there is none */
static plctag_error_code_t find_last(const char *attrs, attr_id_t id, byte_slice_t *value)
{
    byte_slice_t rest;
    byte_slice_t name;
    byte_slice_t pair_value;
    plctag_error_code_t rc = PLCTAG_ERR_NOT_FOUND;

    *value = byte_slice_make(NULL, 0);

    if(!attrs || strnlen(attrs, ATTR_STRING_MAX + 1) > ATTR_STRING_MAX) { return PLCTAG_ERR_BAD_PARAM; }

    rest = attrs_slice(attrs);

    while(byte_slice_len(rest) > 0) {
        rest = next_pair(rest, &name, &pair_value);
        if(byte_slice_has_error(rest)) { return PLCTAG_ERR_BAD_PARAM; }

        if(attr_find(name) == id) {
            *value = pair_value;
            rc = PLCTAG_STATUS_OK;
        }
    }

    return rc;
}


/* a read-only view: nothing in this file writes through it */
static byte_slice_t attrs_slice(const char *attrs) { return byte_slice_make((uint8_t *)(uintptr_t)attrs, (int32_t)strlen(attrs)); }


static uint8_t ascii_lower(uint8_t c)
{
    if(c >= 'A' && c <= 'Z') { return (uint8_t)(c - 'A' + 'a'); }

    return c;
}


extern bool attr_present(const char *attrs, attr_id_t id)
{
    byte_slice_t value;

    if(id <= ATTR_NONE || id >= ATTR_COUNT) { return false; }

    return find_last(attrs, id, &value) == PLCTAG_STATUS_OK;
}
