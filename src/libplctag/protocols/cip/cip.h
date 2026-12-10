#pragma once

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
 * CIP encoding (docs/MVP_architecture.md A17): pure functions, no lock and no state.  The encoders take the
 * free space of an output buffer and return what is left after the bytes they wrote, or an error slice:
 * PLCTAG_ERR_BAD_PARAM for bad input, PLCTAG_ERR_TOO_SMALL when the output is full.
 */

#include <stdint.h>

#include <libplctag/lib/libplctag.h>
#include <utils/byte_slice.h>


/* EtherNet/IP's TCP port, used when the gateway gives none (M2) */
#define CIP_DEFAULT_PORT (44818)

#define CIP_SERVICE_READ (0x4C)
#define CIP_SERVICE_WRITE (0x4D)

/* a reply's service is the request's with this bit set */
#define CIP_SERVICE_REPLY (0x80)

/* general status 0x06: the data did not fit in the reply (M4) */
#define CIP_STATUS_PARTIAL (0x06)


/*
 * A reply to a Read or Write Tag with every field checked against the frame and the request.  type and data
 * are set only for a read reply with status 0; they are slices into the frame and live no longer than it.
 */
typedef struct cip_reply_t {
    byte_slice_t type;   /* the CIP type: 2 bytes, or 4 for a structure (0xA0, 0xA1) */
    byte_slice_t data;   /* the values after the type */
    uint16_t ext_status; /* the first extended status word, or 0 */
    uint8_t service;     /* CIP_SERVICE_READ or CIP_SERVICE_WRITE, with CIP_SERVICE_REPLY */
    uint8_t status;      /* the general status */
} cip_reply_t;


/* "a.b.c.d" or "a.b.c.d:port", port 1 to 65535; anything else is PLCTAG_ERR_BAD_GATEWAY (M2) */
extern plctag_error_code_t cip_gateway_parse(byte_slice_t gateway, uint32_t *ipv4, uint16_t *port);

/* "1,0": comma-separated numbers 0 to 255, one byte each (M3) */
extern byte_slice_t cip_encode_route_path(byte_slice_t out, byte_slice_t path);

/* a Logix tag name as symbolic and element segments, without the leading word count */
extern byte_slice_t cip_encode_tag_name(byte_slice_t out, byte_slice_t name);

/* the gateway, path and name of a string that passed attr_check(), each run through its parser */
extern plctag_error_code_t cip_attr_check(const char *attrs);

/* RegisterSession */
extern byte_slice_t cip_encode_register(byte_slice_t out);
extern plctag_error_code_t cip_parse_register_reply(byte_slice_t frame, uint32_t *session);

/* Large Forward Open in SendRRData, to the route path in attrs; conn_id_to is ours, the one replies carry */
extern byte_slice_t cip_encode_forward_open(byte_slice_t out, uint32_t session, uint64_t context, uint32_t conn_id_to,
                                            uint16_t conn_serial, const char *attrs);
extern plctag_error_code_t cip_parse_forward_open_reply(byte_slice_t frame, uint32_t session, uint64_t context,
                                                        uint32_t conn_id_to, uint32_t *conn_id_ot);

/* Read Tag and Write Tag in SendUnitData, for the name and elem_count in attrs; conn_id_ot is the PLC's */
extern byte_slice_t cip_encode_read(byte_slice_t out, uint32_t session, uint32_t conn_id_ot, uint16_t seq, const char *attrs);
extern byte_slice_t cip_encode_write(byte_slice_t out, uint32_t session, uint32_t conn_id_ot, uint16_t seq, const char *attrs,
                                     byte_slice_t type, byte_slice_t data);

/* the first whole frame in rx; PLCTAG_STATUS_PENDING until it has arrived, PLCTAG_ERR_TOO_LARGE if it cannot fit */
extern plctag_error_code_t cip_frame_split(byte_slice_t rx, byte_slice_t *frame);

/* a SendUnitData reply that must carry this session, our connection ID and the request's sequence number */
extern plctag_error_code_t cip_parse_reply(byte_slice_t frame, uint32_t session, uint32_t conn_id_to, uint16_t seq,
                                           cip_reply_t *reply);

/* the reply's status as a library error: PLCTAG_STATUS_OK for 0, PLCTAG_ERR_TOO_LARGE for a partial reply */
extern plctag_error_code_t cip_status_to_error(const cip_reply_t *reply);
