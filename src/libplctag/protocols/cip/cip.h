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


/* "a.b.c.d" or "a.b.c.d:port", port 1 to 65535; anything else is PLCTAG_ERR_BAD_GATEWAY (M2) */
extern plctag_error_code_t cip_gateway_parse(byte_slice_t gateway, uint32_t *ipv4, uint16_t *port);

/* "1,0": comma-separated numbers 0 to 255, one byte each (M3) */
extern byte_slice_t cip_encode_route_path(byte_slice_t out, byte_slice_t path);

/* a Logix tag name as symbolic and element segments, without the leading word count */
extern byte_slice_t cip_encode_tag_name(byte_slice_t out, byte_slice_t name);

/* the gateway, path and name of a string that passed attr_check(), each run through its parser */
extern plctag_error_code_t cip_attr_check(const char *attrs);
