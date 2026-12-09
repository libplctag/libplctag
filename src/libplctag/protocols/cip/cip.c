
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
 * CIP encoding (docs/MVP_architecture.md A17): the gateway, route path and tag name parsers.  Each reads its
 * input through a byte_slice_t cursor and writes through another.
 *
 * Tag name grammar (MVP_requirements.md, name):
 *     name   ::= symbol ( '.' symbol | '[' index ( ',' index ){0,2} ']' )*
 *     symbol ::= [A-Za-z_] [A-Za-z0-9_:]*        1 to 255 characters; ':' for "Program:Main" and "Local:1:I"
 *     index  ::= [0-9]+                           0 to UINT32_MAX
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <libplctag/protocols/cip/cip.h>
#include <libplctag/lib/attr.h>
#include <libplctag/lib/libplctag.h>
#include <libplctag/protocols/cip/cip_limits.h>
#include <utils/byte_slice.h>
#include <utils/debug.h>


#define CIP_SEG_SYMBOLIC (0x91) /* ANSI extended symbol segment */
#define CIP_SEG_ELEMENT_8 (0x28)
#define CIP_SEG_ELEMENT_16 (0x29)
#define CIP_SEG_ELEMENT_32 (0x2A)

/* an element segment holds at most 3 indices in a Logix name */
#define CIP_MAX_DIMENSIONS (3)

/* a symbolic segment's length is one byte */
#define CIP_SYMBOL_MAX (255)


static byte_slice_t encode_symbol(byte_slice_t out, byte_slice_t *name);
static byte_slice_t encode_indices(byte_slice_t out, byte_slice_t *name);
static byte_slice_t encode_index(byte_slice_t out, uint64_t index);
static byte_slice_t read_decimal(byte_slice_t in, uint64_t max, uint64_t *out);
static byte_slice_t read_char(byte_slice_t in, uint8_t expected);
static bool starts_with(byte_slice_t in, uint8_t c);
static int32_t symbol_length(byte_slice_t in);
static bool is_alpha(uint8_t c);
static bool is_digit(uint8_t c);


extern plctag_error_code_t cip_gateway_parse(byte_slice_t gateway, uint32_t *ipv4, uint16_t *port)
{
    uint64_t octet = 0;
    uint64_t port_val = CIP_DEFAULT_PORT;
    uint32_t addr = 0;

    *ipv4 = 0;
    *port = 0;

    for(int32_t i = 0; i < 4; i++) {
        if(i > 0) { gateway = read_char(gateway, '.'); }

        gateway = read_decimal(gateway, 255, &octet);
        addr = (addr << 8) | (uint32_t)octet;
    }

    if(starts_with(gateway, ':')) {
        gateway = read_char(gateway, ':');
        gateway = read_decimal(gateway, UINT16_MAX, &port_val);
    }

    gateway = byte_slice_end(gateway);

    if(byte_slice_has_error(gateway) || port_val == 0) { return PLCTAG_ERR_BAD_GATEWAY; }

    *ipv4 = addr;
    *port = (uint16_t)port_val;

    return PLCTAG_STATUS_OK;
}


extern byte_slice_t cip_encode_route_path(byte_slice_t out, byte_slice_t path)
{
    uint64_t hop = 0;

    path = read_decimal(path, UINT8_MAX, &hop);
    out = byte_slice_write_uint(out, 1, false, hop);

    while(!byte_slice_has_error(path) && byte_slice_len(path) > 0) {
        path = read_char(path, ',');
        path = read_decimal(path, UINT8_MAX, &hop);
        out = byte_slice_write_uint(out, 1, false, hop);
    }

    if(byte_slice_has_error(path)) { return byte_slice_fail(out, PLCTAG_ERR_BAD_PARAM); }

    return out;
}


extern byte_slice_t cip_encode_tag_name(byte_slice_t out, byte_slice_t name)
{
    out = encode_symbol(out, &name);

    while(!byte_slice_has_error(out) && byte_slice_len(name) > 0) {
        if(starts_with(name, '.')) {
            name = read_char(name, '.');
            out = encode_symbol(out, &name);
        } else if(starts_with(name, '[')) {
            out = encode_indices(out, &name);
        } else {
            out = byte_slice_fail(out, PLCTAG_ERR_BAD_PARAM);
        }
    }

    return out;
}


extern plctag_error_code_t cip_attr_check(const char *attrs)
{
    uint8_t buf[MVP_FRAME_MAX];
    byte_slice_t value;
    uint32_t ipv4 = 0;
    uint16_t port = 0;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    rc = attr_get_str(attrs, ATTR_GATEWAY, &value);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    rc = cip_gateway_parse(value, &ipv4, &port);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_WARN, 0, "Gateway \"%.*s\" is not an IPv4 address with an optional port.", (int)byte_slice_len(value),
               (const char *)byte_slice_get_data(value));
        return rc;
    }

    rc = attr_get_str(attrs, ATTR_PATH, &value);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    if(byte_slice_has_error(cip_encode_route_path(byte_slice_make(buf, (int32_t)sizeof(buf)), value))) {
        pdebug(DEBUG_WARN, 0, "Path \"%.*s\" is not comma-separated numbers 0 to 255.", (int)byte_slice_len(value),
               (const char *)byte_slice_get_data(value));
        return PLCTAG_ERR_BAD_PARAM;
    }

    rc = attr_get_str(attrs, ATTR_NAME, &value);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    if(byte_slice_has_error(cip_encode_tag_name(byte_slice_make(buf, (int32_t)sizeof(buf)), value))) {
        pdebug(DEBUG_WARN, 0, "Tag name \"%.*s\" is not a valid Logix tag name.", (int)byte_slice_len(value),
               (const char *)byte_slice_get_data(value));
        return PLCTAG_ERR_BAD_PARAM;
    }

    return PLCTAG_STATUS_OK;
}


/* 0x91, length, the characters, a pad byte if the length is odd */
static byte_slice_t encode_symbol(byte_slice_t out, byte_slice_t *name)
{
    int32_t len = symbol_length(*name);
    byte_slice_t symbol;

    if(len < 1 || len > CIP_SYMBOL_MAX) { return byte_slice_fail(out, PLCTAG_ERR_BAD_PARAM); }

    *name = byte_slice_take(*name, len, &symbol);

    out = byte_slice_write_uint(out, 1, false, CIP_SEG_SYMBOLIC);
    out = byte_slice_write_uint(out, 1, false, (uint64_t)len);
    out = byte_slice_write_bytes(out, byte_slice_get_data(symbol), len);

    if(len & 1) { out = byte_slice_write_uint(out, 1, false, 0); }

    return out;
}


/* '[' index ( ',' index ){0,2} ']', one element segment per index */
static byte_slice_t encode_indices(byte_slice_t out, byte_slice_t *name)
{
    byte_slice_t in = read_char(*name, '[');
    uint64_t index = 0;

    for(int32_t i = 0; i < CIP_MAX_DIMENSIONS; i++) {
        if(i > 0 && !starts_with(in, ',')) { break; }

        if(i > 0) { in = read_char(in, ','); }

        in = read_decimal(in, UINT32_MAX, &index);
        out = encode_index(out, index);
    }

    in = read_char(in, ']');

    if(byte_slice_has_error(in)) { return byte_slice_fail(out, PLCTAG_ERR_BAD_PARAM); }

    *name = in;

    return out;
}


/* the smallest element segment that holds the index; the 16- and 32-bit forms have a pad byte */
static byte_slice_t encode_index(byte_slice_t out, uint64_t index)
{
    if(index <= UINT8_MAX) {
        out = byte_slice_write_uint(out, 1, false, CIP_SEG_ELEMENT_8);
        return byte_slice_write_uint(out, 1, false, index);
    }

    if(index <= UINT16_MAX) {
        out = byte_slice_write_uint(out, 1, false, CIP_SEG_ELEMENT_16);
        out = byte_slice_write_uint(out, 1, false, 0);
        return byte_slice_write_uint(out, 2, false, index);
    }

    out = byte_slice_write_uint(out, 1, false, CIP_SEG_ELEMENT_32);
    out = byte_slice_write_uint(out, 1, false, 0);
    return byte_slice_write_uint(out, 4, false, index);
}


/* one or more decimal digits, at most max; overflow is checked before each multiply */
static byte_slice_t read_decimal(byte_slice_t in, uint64_t max, uint64_t *out)
{
    const uint8_t *data = byte_slice_get_data(in);
    int32_t len = byte_slice_len(in);
    int32_t n = 0;
    uint64_t val = 0;
    uint64_t digit = 0;

    *out = 0;

    if(byte_slice_has_error(in)) { return in; }

    while(n < len && is_digit(data[n])) {
        digit = (uint64_t)(data[n] - '0');

        if(val > (max - digit) / 10) { return byte_slice_fail(in, PLCTAG_ERR_BAD_PARAM); }

        val = (val * 10) + digit;
        n++;
    }

    if(n == 0) { return byte_slice_fail(in, PLCTAG_ERR_BAD_PARAM); }

    *out = val;

    return byte_slice_skip(in, n);
}


static byte_slice_t read_char(byte_slice_t in, uint8_t expected)
{
    if(byte_slice_has_error(in)) { return in; }

    if(!starts_with(in, expected)) { return byte_slice_fail(in, PLCTAG_ERR_BAD_PARAM); }

    return byte_slice_skip(in, 1);
}


static bool starts_with(byte_slice_t in, uint8_t c) { return byte_slice_len(in) > 0 && byte_slice_get_data(in)[0] == c; }


/* the length of the symbol at the start of in; 0 if none starts there */
static int32_t symbol_length(byte_slice_t in)
{
    const uint8_t *data = byte_slice_get_data(in);
    int32_t len = byte_slice_len(in);
    int32_t n = 0;

    if(len == 0 || !(is_alpha(data[0]) || data[0] == '_')) { return 0; }

    while(n < len && (is_alpha(data[n]) || is_digit(data[n]) || data[n] == '_' || data[n] == ':')) { n++; }

    return n;
}


static bool is_alpha(uint8_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }


static bool is_digit(uint8_t c) { return c >= '0' && c <= '9'; }
