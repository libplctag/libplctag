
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
 * CIP encoding (docs/MVP_architecture.md A17): the gateway, route path and tag name parsers; RegisterSession,
 * Large Forward Open, Read Tag and Write Tag requests; the frame splitter and the reply parsers; the status table.
 * Each reads its input through a byte_slice_t cursor and writes through another.  Formats as the release library
 * sends them (src/tests/unit/golden/).
 *
 * The parsers check every field against the frame and the request.  Any malformed frame is PLCTAG_ERR_BAD_REPLY,
 * which fails the connection (A12); only a well-formed reply's CIP status is passed on (A14).
 *
 * Tag name grammar (MVP_requirements.md, name):
 *     name   ::= symbol ( '.' symbol | '[' index ( ',' index ){0,2} ']' )*
 *     symbol ::= [A-Za-z_] [A-Za-z0-9_:]*        1 to 255 characters; ':' for "Program:Main" and "Local:1:I"
 *     index  ::= [0-9]+                           0 to UINT32_MAX
 */

#include <stdbool.h>
#include <stddef.h>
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

/* a request path's size is one byte, counted in 16-bit words */
#define CIP_PATH_MAX_BYTES (255 * 2)

#define EIP_HEADER_SIZE (24)
#define EIP_REGISTER_SESSION (0x65)
#define EIP_SEND_RR_DATA (0x6F)
#define EIP_SEND_UNIT_DATA (0x70)
#define EIP_PROTOCOL_VERSION (1)

/* the CPF timeout field, as the release library sends it in both SendRRData and SendUnitData */
#define CPF_TIMEOUT (1)
#define CPF_ITEM_COUNT (2)
#define CPF_ITEM_NULL (0x00)
#define CPF_ITEM_CONNECTED_ADDRESS (0xA1)
#define CPF_ITEM_CONNECTED_DATA (0xB1)
#define CPF_ITEM_UNCONNECTED_DATA (0xB2)

/* the connected data item holds the sequence number and the CIP request, at most the connection size */
#define CIP_REQUEST_MAX (CIP_CONN_SIZE - 2)

#define CIP_SERVICE_FORWARD_OPEN_LARGE (0x5B)

/* Forward Open values, as the release library sends them (golden vector 02) */
#define FO_PRIORITY_TICK (0x0A)
#define FO_TIMEOUT_TICKS (0x0E)
#define FO_VENDOR_ID (0xF33D)
#define FO_ORIGINATOR_SERIAL (0x21504345)
#define FO_TIMEOUT_MULTIPLIER (3)
#define FO_RPI_US (1000000)
#define FO_CONN_PARAMS (0x42000000u | CIP_CONN_SIZE) /* point to point, low priority, variable, large size */
#define FO_TRANSPORT_CLASS_3 (0xA3)


typedef struct {
    int32_t status;     /* general status */
    int32_t ext_status; /* first extended status word; -1 matches any */
    plctag_error_code_t rc;
    const char *desc;
} cip_status_t;


/* the Connection Manager, class 6 instance 1, and the Message Router, class 2 instance 1 */
static const uint8_t cm_path[] = {0x20, 0x06, 0x24, 0x01};
static const uint8_t mr_path[] = {0x20, 0x02, 0x24, 0x01};

/* from backup/src/libplctag/protocols/ab/error_codes.c, without the Forward Open codes: a rejection fails the connection */
static const cip_status_t cip_statuses[] = {
    {0x02, -1, PLCTAG_ERR_NO_RESOURCES, "Resource unavailable"},
    {0x03, -1, PLCTAG_ERR_BAD_PARAM, "Parameter value invalid"},
    {0x04, -1, PLCTAG_ERR_NOT_FOUND, "Path could not be deciphered or tag does not exist"},
    {0x05, -1, PLCTAG_ERR_BAD_PARAM, "Path destination error"},
    {0x06, -1, PLCTAG_ERR_TOO_LARGE, "Data requested would not fit in the reply"},
    {0x07, -1, PLCTAG_ERR_BAD_CONNECTION, "Connection lost"},
    {0x08, -1, PLCTAG_ERR_UNSUPPORTED, "Unsupported service"},
    {0x09, -1, PLCTAG_ERR_BAD_DATA, "Error in data segment"},
    {0x0A, -1, PLCTAG_ERR_BAD_STATUS, "Attribute list error"},
    {0x0B, -1, PLCTAG_ERR_DUPLICATE, "Already in requested mode or state"},
    {0x0C, -1, PLCTAG_ERR_BAD_STATUS, "Object state error"},
    {0x0D, -1, PLCTAG_ERR_DUPLICATE, "Object already exists"},
    {0x0E, -1, PLCTAG_ERR_NOT_ALLOWED, "Attribute not settable"},
    {0x0F, -1, PLCTAG_ERR_NOT_ALLOWED, "Permission denied"},
    {0x10, -1, PLCTAG_ERR_BAD_STATUS, "Device state error"},
    {0x11, -1, PLCTAG_ERR_TOO_LARGE, "Reply data too large"},
    {0x12, -1, PLCTAG_ERR_NOT_ALLOWED, "Fragmentation of a primitive value"},
    {0x13, -1, PLCTAG_ERR_TOO_SMALL, "Not enough data"},
    {0x14, -1, PLCTAG_ERR_UNSUPPORTED, "Attribute not supported"},
    {0x15, -1, PLCTAG_ERR_TOO_LARGE, "Too much data"},
    {0x16, -1, PLCTAG_ERR_NOT_FOUND, "Object does not exist"},
    {0x17, -1, PLCTAG_ERR_NOT_ALLOWED, "Service fragmentation sequence not in progress"},
    {0x18, -1, PLCTAG_ERR_NO_DATA, "No stored attribute data"},
    {0x19, -1, PLCTAG_ERR_REMOTE_ERR, "Store operation failure"},
    {0x1A, -1, PLCTAG_ERR_TOO_LARGE, "Routing failure, request too large"},
    {0x1B, -1, PLCTAG_ERR_TOO_LARGE, "Routing failure, reply too large"},
    {0x1C, -1, PLCTAG_ERR_NO_DATA, "Missing attribute list entry data"},
    {0x1D, -1, PLCTAG_ERR_BAD_DATA, "Invalid attribute value list"},
    {0x1E, -1, PLCTAG_ERR_PARTIAL, "One or more bundled requests failed"},
    {0x20, -1, PLCTAG_ERR_BAD_PARAM, "Invalid parameter"},
    {0x21, -1, PLCTAG_ERR_DUPLICATE, "Write-once value already written"},
    {0x22, -1, PLCTAG_ERR_BAD_REPLY, "Invalid reply received"},
    {0x25, -1, PLCTAG_ERR_BAD_PARAM, "Key failure in path"},
    {0x26, -1, PLCTAG_ERR_BAD_PARAM, "Path size does not match the path"},
    {0x27, -1, PLCTAG_ERR_BAD_PARAM, "Unexpected attribute in list"},
    {0x28, -1, PLCTAG_ERR_BAD_PARAM, "Invalid member ID"},
    {0x29, -1, PLCTAG_ERR_NOT_ALLOWED, "Member not writable"},
    {0xFF, 0x2104, PLCTAG_ERR_OUT_OF_BOUNDS, "Address is out of range"},
    {0xFF, 0x2105, PLCTAG_ERR_OUT_OF_BOUNDS, "Access beyond the end of the data object"},
    {0xFF, 0x2107, PLCTAG_ERR_BAD_PARAM, "Data type invalid or not supported"},
};


static byte_slice_t encode_symbol(byte_slice_t out, byte_slice_t *name);
static byte_slice_t encode_indices(byte_slice_t out, byte_slice_t *name);
static byte_slice_t encode_index(byte_slice_t out, uint64_t index);
static byte_slice_t read_decimal(byte_slice_t in, uint64_t max, uint64_t *out);
static byte_slice_t read_char(byte_slice_t in, uint8_t expected);
static bool starts_with(byte_slice_t in, uint8_t c);
static int32_t symbol_length(byte_slice_t in);
static bool is_alpha(uint8_t c);
static bool is_digit(uint8_t c);
static byte_slice_t encode_eip_header(byte_slice_t out, uint16_t command, uint16_t len, uint32_t session, uint64_t context);
static byte_slice_t encode_unit_data(byte_slice_t out, uint32_t session, uint32_t conn_id_ot, uint16_t seq, byte_slice_t cip);
static byte_slice_t encode_name_path(byte_slice_t out, byte_slice_t name);
static byte_slice_t parse_eip_header(byte_slice_t in, uint16_t command, uint64_t context, uint32_t *session);
static byte_slice_t parse_cip_status(byte_slice_t in, uint8_t *service, uint8_t *status, uint16_t *ext_status);
static byte_slice_t expect_u16(byte_slice_t in, uint16_t expected);
static byte_slice_t expect_u32(byte_slice_t in, uint32_t expected);
static byte_slice_t expect_u64(byte_slice_t in, uint64_t expected);
static int32_t type_size(uint8_t first);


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
    byte_slice_t start = out;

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

    if(byte_slice_len(byte_slice_used(start, out)) > CIP_PATH_MAX_BYTES) { return byte_slice_fail(out, PLCTAG_ERR_BAD_PARAM); }

    return out;
}


extern plctag_error_code_t cip_attr_check(const char *attrs)
{
    uint8_t buf[MVP_FRAME_MAX];
    byte_slice_t value;
    uint32_t ipv4 = 0;
    uint16_t port = 0;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    if(!attr_present(attrs, ATTR_PLC) || !attr_present(attrs, ATTR_GATEWAY) || !attr_present(attrs, ATTR_PATH)) {
        pdebug(DEBUG_WARN, 0, "A CIP tag needs plc, gateway and path.");
        return PLCTAG_ERR_BAD_PARAM;
    }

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


extern byte_slice_t cip_encode_register(byte_slice_t out)
{
    out = encode_eip_header(out, EIP_REGISTER_SESSION, 4, 0, 0);
    out = byte_slice_write_u16_le(out, EIP_PROTOCOL_VERSION);
    return byte_slice_write_u16_le(out, 0); /* options */
}


extern plctag_error_code_t cip_parse_register_reply(byte_slice_t frame, uint32_t *session)
{
    uint32_t got_session = 0;

    *session = 0;

    frame = parse_eip_header(frame, EIP_REGISTER_SESSION, 0, &got_session);
    frame = expect_u16(frame, EIP_PROTOCOL_VERSION);
    frame = byte_slice_skip(frame, 2); /* options */
    frame = byte_slice_end(frame);

    if(byte_slice_has_error(frame) || got_session == 0) {
        pdebug(DEBUG_WARN, 0, "Malformed RegisterSession reply.");
        return PLCTAG_ERR_BAD_REPLY;
    }

    *session = got_session;

    return PLCTAG_STATUS_OK;
}


extern byte_slice_t cip_encode_forward_open(byte_slice_t out, uint32_t session, uint64_t context, uint32_t conn_id_to,
                                            uint16_t conn_serial, const char *attrs)
{
    uint8_t cip_buf[CIP_REQUEST_MAX];
    uint8_t route_buf[CIP_PATH_MAX_BYTES];
    byte_slice_t cip = byte_slice_make(cip_buf, (int32_t)sizeof(cip_buf));
    byte_slice_t route = byte_slice_make(route_buf, (int32_t)sizeof(route_buf));
    byte_slice_t path;
    int32_t route_len = 0;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    rc = attr_get_str(attrs, ATTR_PATH, &path);
    if(rc != PLCTAG_STATUS_OK) { return byte_slice_fail(out, rc); }

    route = byte_slice_used(route, cip_encode_route_path(route, path));
    if(byte_slice_has_error(route)) { return byte_slice_fail(out, byte_slice_get_error(route)); }

    /* the connection path is in 16-bit words, so an odd route gets a pad byte */
    route_len = byte_slice_len(route);

    cip = byte_slice_write_u8(cip, CIP_SERVICE_FORWARD_OPEN_LARGE);
    cip = byte_slice_write_u8(cip, (uint8_t)(sizeof(cm_path) / 2));
    cip = byte_slice_write_bytes(cip, cm_path, (int32_t)sizeof(cm_path));
    cip = byte_slice_write_u8(cip, FO_PRIORITY_TICK);
    cip = byte_slice_write_u8(cip, FO_TIMEOUT_TICKS);
    cip = byte_slice_write_u32_le(cip, 0); /* O->T connection ID: the PLC chooses it */
    cip = byte_slice_write_u32_le(cip, conn_id_to);
    cip = byte_slice_write_u16_le(cip, conn_serial);
    cip = byte_slice_write_u16_le(cip, FO_VENDOR_ID);
    cip = byte_slice_write_u32_le(cip, FO_ORIGINATOR_SERIAL);
    cip = byte_slice_write_u8(cip, FO_TIMEOUT_MULTIPLIER);
    cip = byte_slice_write_u8(cip, 0); /* 3 reserved bytes */
    cip = byte_slice_write_u16_le(cip, 0);
    cip = byte_slice_write_u32_le(cip, FO_RPI_US);
    cip = byte_slice_write_u32_le(cip, FO_CONN_PARAMS);
    cip = byte_slice_write_u32_le(cip, FO_RPI_US);
    cip = byte_slice_write_u32_le(cip, FO_CONN_PARAMS);
    cip = byte_slice_write_u8(cip, FO_TRANSPORT_CLASS_3);
    cip = byte_slice_write_u8(cip, (uint8_t)((route_len + (route_len & 1) + (int32_t)sizeof(mr_path)) / 2));
    cip = byte_slice_write_bytes(cip, byte_slice_get_data(route), route_len);
    if(route_len & 1) { cip = byte_slice_write_u8(cip, 0); }
    cip = byte_slice_write_bytes(cip, mr_path, (int32_t)sizeof(mr_path));

    cip = byte_slice_used(byte_slice_make(cip_buf, (int32_t)sizeof(cip_buf)), cip);
    if(byte_slice_has_error(cip)) { return byte_slice_fail(out, byte_slice_get_error(cip)); }

    /* interface handle, timeout, item count, null address item, unconnected data item */
    out = encode_eip_header(out, EIP_SEND_RR_DATA, (uint16_t)(16 + byte_slice_len(cip)), session, context);
    out = byte_slice_write_u32_le(out, 0);
    out = byte_slice_write_u16_le(out, CPF_TIMEOUT);
    out = byte_slice_write_u16_le(out, CPF_ITEM_COUNT);
    out = byte_slice_write_u16_le(out, CPF_ITEM_NULL);
    out = byte_slice_write_u16_le(out, 0);
    out = byte_slice_write_u16_le(out, CPF_ITEM_UNCONNECTED_DATA);
    out = byte_slice_write_u16_le(out, (uint16_t)byte_slice_len(cip));

    return byte_slice_write_bytes(out, byte_slice_get_data(cip), byte_slice_len(cip));
}


extern plctag_error_code_t cip_parse_forward_open_reply(byte_slice_t frame, uint32_t session, uint64_t context,
                                                        uint32_t conn_id_to, uint32_t *conn_id_ot)
{
    uint32_t got_session = 0;
    uint32_t got_id_ot = 0;
    uint16_t ext_status = 0;
    uint8_t service = 0;
    uint8_t status = 0;
    uint8_t app_words = 0;

    *conn_id_ot = 0;

    frame = parse_eip_header(frame, EIP_SEND_RR_DATA, context, &got_session);
    frame = byte_slice_skip(frame, 6); /* interface handle, timeout */
    frame = expect_u16(frame, CPF_ITEM_COUNT);
    frame = expect_u16(frame, CPF_ITEM_NULL);
    frame = expect_u16(frame, 0);
    frame = expect_u16(frame, CPF_ITEM_UNCONNECTED_DATA);
    frame = expect_u16(frame, (uint16_t)(byte_slice_len(frame) - 2));
    frame = parse_cip_status(frame, &service, &status, &ext_status);

    if(byte_slice_has_error(frame) || got_session != session || service != (CIP_SERVICE_FORWARD_OPEN_LARGE | CIP_SERVICE_REPLY)) {
        pdebug(DEBUG_WARN, 0, "Malformed Forward Open reply.");
        return PLCTAG_ERR_BAD_REPLY;
    }

    if(status != 0) {
        pdebug(DEBUG_WARN, 0, "Forward Open rejected with status 0x%02x, extended status 0x%04x.", (unsigned)status,
               (unsigned)ext_status);
        return PLCTAG_ERR_REMOTE_ERR;
    }

    frame = byte_slice_read_u32_le(frame, &got_id_ot);
    frame = expect_u32(frame, conn_id_to);
    frame = byte_slice_skip(frame, 2 + 2 + 4 + 4 + 4); /* serial, vendor, originator serial, both actual RPIs */
    frame = byte_slice_read_u8(frame, &app_words);
    frame = byte_slice_skip(frame, 1); /* reserved */
    frame = byte_slice_skip(frame, (int32_t)app_words * 2);
    frame = byte_slice_end(frame);

    if(byte_slice_has_error(frame)) {
        pdebug(DEBUG_WARN, 0, "Malformed Forward Open reply.");
        return PLCTAG_ERR_BAD_REPLY;
    }

    *conn_id_ot = got_id_ot;

    return PLCTAG_STATUS_OK;
}


extern byte_slice_t cip_encode_read(byte_slice_t out, uint32_t session, uint32_t conn_id_ot, uint16_t seq, const char *attrs)
{
    uint8_t cip_buf[CIP_REQUEST_MAX];
    byte_slice_t start = byte_slice_make(cip_buf, (int32_t)sizeof(cip_buf));
    byte_slice_t cip = start;
    byte_slice_t name;
    int64_t elem_count = 0;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    rc = attr_get_str(attrs, ATTR_NAME, &name);
    if(rc != PLCTAG_STATUS_OK) { return byte_slice_fail(out, rc); }

    rc = attr_get_int(attrs, ATTR_ELEM_COUNT, &elem_count);
    if(rc != PLCTAG_STATUS_OK) { return byte_slice_fail(out, rc); }

    cip = byte_slice_write_u8(cip, CIP_SERVICE_READ);
    cip = encode_name_path(cip, name);
    cip = byte_slice_write_u16_le(cip, (uint16_t)elem_count);

    return encode_unit_data(out, session, conn_id_ot, seq, byte_slice_used(start, cip));
}


extern byte_slice_t cip_encode_write(byte_slice_t out, uint32_t session, uint32_t conn_id_ot, uint16_t seq, const char *attrs,
                                     byte_slice_t type, byte_slice_t data)
{
    uint8_t cip_buf[CIP_REQUEST_MAX];
    byte_slice_t start = byte_slice_make(cip_buf, (int32_t)sizeof(cip_buf));
    byte_slice_t cip = start;
    byte_slice_t name;
    int64_t elem_count = 0;
    int64_t align = 1;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    rc = attr_get_str(attrs, ATTR_NAME, &name);
    if(rc != PLCTAG_STATUS_OK) { return byte_slice_fail(out, rc); }

    rc = attr_get_int(attrs, ATTR_ELEM_COUNT, &elem_count);
    if(rc != PLCTAG_STATUS_OK) { return byte_slice_fail(out, rc); }

    /* 0, 1, 2 or 4 (enc_check()); 0 and 1 pad nothing */
    rc = attr_get_int(attrs, ATTR_WRITE_PAD_ALIGNMENT_BYTES, &align);
    if(rc != PLCTAG_STATUS_OK) { return byte_slice_fail(out, rc); }

    cip = byte_slice_write_u8(cip, CIP_SERVICE_WRITE);
    cip = encode_name_path(cip, name);
    cip = byte_slice_write_bytes(cip, byte_slice_get_data(type), byte_slice_len(type));
    cip = byte_slice_write_u16_le(cip, (uint16_t)elem_count);
    cip = byte_slice_write_bytes(cip, byte_slice_get_data(data), byte_slice_len(data));

    for(int64_t i = byte_slice_len(data); align > 1 && i % align != 0; i++) { cip = byte_slice_write_u8(cip, 0); }

    return encode_unit_data(out, session, conn_id_ot, seq, byte_slice_used(start, cip));
}


extern plctag_error_code_t cip_frame_split(byte_slice_t rx, byte_slice_t *frame)
{
    uint16_t len = 0;
    int32_t total = 0;

    *frame = byte_slice_make(NULL, 0);

    if(byte_slice_len(rx) < EIP_HEADER_SIZE) { return PLCTAG_STATUS_PENDING; }

    byte_slice_read_u16_le(byte_slice_skip(rx, 2), &len);
    total = EIP_HEADER_SIZE + (int32_t)len;

    if(total > MVP_FRAME_MAX) {
        pdebug(DEBUG_WARN, 0, "Frame of %d bytes is larger than %d.", (int)total, (int)MVP_FRAME_MAX);
        return PLCTAG_ERR_TOO_LARGE;
    }

    if(byte_slice_len(rx) < total) { return PLCTAG_STATUS_PENDING; }

    byte_slice_take(rx, total, frame);

    return PLCTAG_STATUS_OK;
}


extern plctag_error_code_t cip_parse_reply(byte_slice_t frame, uint32_t session, uint32_t conn_id_to, uint16_t seq,
                                           cip_reply_t *reply)
{
    uint32_t got_session = 0;
    uint8_t first = 0;

    memset(reply, 0, sizeof(*reply));

    frame = parse_eip_header(frame, EIP_SEND_UNIT_DATA, 0, &got_session);
    frame = byte_slice_skip(frame, 6); /* interface handle, timeout */
    frame = expect_u16(frame, CPF_ITEM_COUNT);
    frame = expect_u16(frame, CPF_ITEM_CONNECTED_ADDRESS);
    frame = expect_u16(frame, 4);
    frame = expect_u32(frame, conn_id_to);
    frame = expect_u16(frame, CPF_ITEM_CONNECTED_DATA);
    frame = expect_u16(frame, (uint16_t)(byte_slice_len(frame) - 2));
    frame = expect_u16(frame, seq);
    frame = parse_cip_status(frame, &reply->service, &reply->status, &reply->ext_status);

    if(byte_slice_has_error(frame) || got_session != session
       || (reply->service != (CIP_SERVICE_READ | CIP_SERVICE_REPLY) && reply->service != (CIP_SERVICE_WRITE | CIP_SERVICE_REPLY))) {
        pdebug(DEBUG_WARN, 0, "Malformed reply.");
        memset(reply, 0, sizeof(*reply));
        return PLCTAG_ERR_BAD_REPLY;
    }

    /* an error reply may carry anything after its status; only a successful one is read further */
    if(reply->status != 0) { return PLCTAG_STATUS_OK; }

    if(reply->service == (CIP_SERVICE_WRITE | CIP_SERVICE_REPLY)) {
        frame = byte_slice_end(frame);
    } else {
        byte_slice_read_u8(frame, &first);
        frame = byte_slice_take(frame, type_size(first), &reply->type);
        reply->data = frame;
        if(type_size(first) == 0) { frame = byte_slice_fail(frame, PLCTAG_ERR_BAD_REPLY); }
    }

    if(byte_slice_has_error(frame)) {
        pdebug(DEBUG_WARN, 0, "Malformed reply data.");
        memset(reply, 0, sizeof(*reply));
        return PLCTAG_ERR_BAD_REPLY;
    }

    return PLCTAG_STATUS_OK;
}


extern plctag_error_code_t cip_status_to_error(const cip_reply_t *reply)
{
    if(reply->status == 0) { return PLCTAG_STATUS_OK; }

    for(size_t i = 0; i < sizeof(cip_statuses) / sizeof(cip_statuses[0]); i++) {
        const cip_status_t *entry = &cip_statuses[i];

        if(entry->status == reply->status && (entry->ext_status == -1 || entry->ext_status == reply->ext_status)) {
            pdebug(DEBUG_DETAIL, 0, "CIP status 0x%02x, extended 0x%04x: %s.", (unsigned)reply->status,
                   (unsigned)reply->ext_status, entry->desc);
            return entry->rc;
        }
    }

    pdebug(DEBUG_DETAIL, 0, "Unknown CIP status 0x%02x, extended 0x%04x.", (unsigned)reply->status, (unsigned)reply->ext_status);

    return PLCTAG_ERR_REMOTE_ERR;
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


/* command, length, session, status 0, sender context, options 0 */
static byte_slice_t encode_eip_header(byte_slice_t out, uint16_t command, uint16_t len, uint32_t session, uint64_t context)
{
    out = byte_slice_write_u16_le(out, command);
    out = byte_slice_write_u16_le(out, len);
    out = byte_slice_write_u32_le(out, session);
    out = byte_slice_write_u32_le(out, 0);
    out = byte_slice_write_u64_le(out, context);
    return byte_slice_write_u32_le(out, 0);
}


/* SendUnitData around a CIP request; a request too large for the connection is PLCTAG_ERR_TOO_LARGE (M4) */
static byte_slice_t encode_unit_data(byte_slice_t out, uint32_t session, uint32_t conn_id_ot, uint16_t seq, byte_slice_t cip)
{
    int32_t cip_len = byte_slice_len(cip);

    if(byte_slice_get_error(cip) == PLCTAG_ERR_TOO_SMALL) { return byte_slice_fail(out, PLCTAG_ERR_TOO_LARGE); }

    if(byte_slice_has_error(cip)) { return byte_slice_fail(out, byte_slice_get_error(cip)); }

    out = encode_eip_header(out, EIP_SEND_UNIT_DATA, (uint16_t)(CIP_FRAME_OVERHEAD - EIP_HEADER_SIZE + cip_len), session, 0);
    out = byte_slice_write_u32_le(out, 0); /* interface handle */
    out = byte_slice_write_u16_le(out, CPF_TIMEOUT);
    out = byte_slice_write_u16_le(out, CPF_ITEM_COUNT);
    out = byte_slice_write_u16_le(out, CPF_ITEM_CONNECTED_ADDRESS);
    out = byte_slice_write_u16_le(out, 4);
    out = byte_slice_write_u32_le(out, conn_id_ot);
    out = byte_slice_write_u16_le(out, CPF_ITEM_CONNECTED_DATA);
    out = byte_slice_write_u16_le(out, (uint16_t)(2 + cip_len));
    out = byte_slice_write_u16_le(out, seq);

    return byte_slice_write_bytes(out, byte_slice_get_data(cip), cip_len);
}


/* the request path: its size in words, then the encoded name */
static byte_slice_t encode_name_path(byte_slice_t out, byte_slice_t name)
{
    uint8_t buf[CIP_PATH_MAX_BYTES];
    byte_slice_t start = byte_slice_make(buf, (int32_t)sizeof(buf));
    byte_slice_t path = byte_slice_used(start, cip_encode_tag_name(start, name));

    if(byte_slice_has_error(path)) { return byte_slice_fail(out, byte_slice_get_error(path)); }

    out = byte_slice_write_u8(out, (uint8_t)(byte_slice_len(path) / 2));
    return byte_slice_write_bytes(out, byte_slice_get_data(path), byte_slice_len(path));
}


/* the header of a reply to command, with status 0, the sender context we sent and a length equal to what follows it */
static byte_slice_t parse_eip_header(byte_slice_t in, uint16_t command, uint64_t context, uint32_t *session)
{
    uint16_t len = 0;

    in = expect_u16(in, command);
    in = byte_slice_read_u16_le(in, &len);
    in = byte_slice_read_u32_le(in, session);
    in = expect_u32(in, 0);       /* status */
    in = expect_u64(in, context);
    in = byte_slice_skip(in, 4); /* options */

    if(!byte_slice_has_error(in) && len != byte_slice_len(in)) { return byte_slice_fail(in, PLCTAG_ERR_BAD_REPLY); }

    return in;
}


/* reply service, reserved, general status, extended status size in words, the extended status words */
static byte_slice_t parse_cip_status(byte_slice_t in, uint8_t *service, uint8_t *status, uint16_t *ext_status)
{
    uint8_t ext_words = 0;

    in = byte_slice_read_u8(in, service);
    in = byte_slice_skip(in, 1);
    in = byte_slice_read_u8(in, status);
    in = byte_slice_read_u8(in, &ext_words);

    *ext_status = 0;
    if(ext_words > 0) {
        in = byte_slice_read_u16_le(in, ext_status);
        in = byte_slice_skip(in, ((int32_t)ext_words - 1) * 2);
    }

    return in;
}


static byte_slice_t expect_u16(byte_slice_t in, uint16_t expected)
{
    uint16_t got = 0;

    in = byte_slice_read_u16_le(in, &got);
    if(!byte_slice_has_error(in) && got != expected) { return byte_slice_fail(in, PLCTAG_ERR_BAD_REPLY); }

    return in;
}


static byte_slice_t expect_u32(byte_slice_t in, uint32_t expected)
{
    uint32_t got = 0;

    in = byte_slice_read_u32_le(in, &got);
    if(!byte_slice_has_error(in) && got != expected) { return byte_slice_fail(in, PLCTAG_ERR_BAD_REPLY); }

    return in;
}


static byte_slice_t expect_u64(byte_slice_t in, uint64_t expected)
{
    uint64_t got = 0;

    in = byte_slice_read_u64_le(in, &got);
    if(!byte_slice_has_error(in) && got != expected) { return byte_slice_fail(in, PLCTAG_ERR_BAD_REPLY); }

    return in;
}


/* bytes in the type of a read reply: 2 for an elementary type, 4 for a structure with its handle; 0 if unknown */
static int32_t type_size(uint8_t first)
{
    if(first == 0xA0 || first == 0xA1) { return 4; }

    if(first >= 0xC0 && first <= 0xDF) { return 2; }

    return 0;
}
