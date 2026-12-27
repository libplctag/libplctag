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
#include <stdint.h>

/* Logix symbol type bits, which the Omron listing tags fill in too. */
#define SPECIAL_TYPE_STRUCT ((uint16_t)0x8000)
#define SPECIAL_TYPE_SYSTEM ((uint16_t)0x1000)
#define SPECIAL_TYPE_UDT_ID_MASK ((uint16_t)0x0FFF)
#define SPECIAL_TYPE_ATOMIC_MASK ((uint16_t)0x00FF)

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
extern void json_append_type(json_buf_t *buf, uint16_t type, uint32_t udt_id);
extern int32_t json_replace_tag_data(ab_tag_p tag, json_buf_t *buf);

/* little-endian reads from a listing or UDT buffer; the caller checks the bounds. */
extern uint16_t special_get_u16(const uint8_t *data);
extern uint32_t special_get_u32(const uint8_t *data);
