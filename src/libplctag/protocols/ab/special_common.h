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

#include <libplctag/protocols/ab/tag.h>
#include <stdbool.h>
#include <stdint.h>

/* Logix symbol type bits, which the Omron listing tags fill in too. */
#define SPECIAL_TYPE_STRUCT ((uint16_t)0x8000)
#define SPECIAL_TYPE_SYSTEM ((uint16_t)0x1000)
#define SPECIAL_TYPE_UDT_ID_MASK ((uint16_t)0x0FFF)
#define SPECIAL_TYPE_ATOMIC_MASK ((uint16_t)0x00FF)
#define SPECIAL_TYPE_DIMS_SHIFT (13)
#define SPECIAL_TYPE_DIMS_MASK ((uint16_t)0x3)
#define SPECIAL_TYPE_BOOL ((uint16_t)0xC1)
#define SPECIAL_TYPE_SINT ((uint16_t)0xC2)
#define SPECIAL_TYPE_DINT ((uint16_t)0xC4)

/*
 * JSON text built up in a growing buffer.  The first error sticks in rc and every later append
 * does nothing, so a caller appends without checking each step and checks rc once at the end.
 */
typedef struct {
    uint8_t *data;
    int32_t size;
    int32_t capacity;
    int32_t rc;
} json_buf_t;

extern void json_append_text(json_buf_t *buf, const char *text);
extern void json_append_string(json_buf_t *buf, const uint8_t *str, int32_t len);
extern void json_append_escaped(json_buf_t *buf, const uint8_t *str, int32_t len);
extern void json_append_uint(json_buf_t *buf, uint64_t value);

/*
 * "type", which is deprecated, then "data_type" and what goes with it.  string is the layout of a string, NULL when it
 * is not one or its layout is not known.  udt_id is passed on its own because the type has only 12 bits for it.
 */
extern void json_append_type(json_buf_t *buf, plc_type_t plc_type, uint16_t type, uint32_t udt_id,
                             const tag_byte_order_t *string);
extern int32_t json_replace_tag_data(ab_tag_p tag, json_buf_t *buf);

/* little-endian reads and writes in a listing or UDT buffer; the caller checks the bounds. */
extern uint16_t special_get_u16(const uint8_t *data);
extern uint32_t special_get_u32(const uint8_t *data);
extern void special_put_u16(uint8_t *data, uint16_t value);
extern void special_put_u32(uint8_t *data, uint32_t value);

/* whether the reply in tag->req says that the PLC has no such instance. */
extern bool special_is_missing_instance(ab_tag_p tag);
