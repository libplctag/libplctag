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

/*
 * A UDT that the JSON is made from, the same for Logix and Omron, little-endian, one after the other.  Only used inside
 * the library: an application never sees it.
 *
 * 0  record size in bytes (4), a multiple of 4
 * 4  UDT ID (4)
 * 8  instance size in bytes (4)
 * 12 number of members (2)
 * 14 structure handle, or Omron's CRC (2)
 * 16 the members, 16 bytes each:
 *      0  type word (2)
 *      2  bit number of a BOOL (2)
 *      4  ID of the member's UDT (4), 0 if it is not a structure
 *      8  number of array elements (4), 0 if it is not an array
 *      12 offset in the structure (4)
 * then the UDT's name and one per member, each zero terminated, and zeros up to the record size.
 */
#define UDT_RECORD_HEADER_SIZE ((int32_t)16)
#define UDT_RECORD_ID_OFFSET (4)
#define UDT_RECORD_INSTANCE_SIZE_OFFSET (8)
#define UDT_RECORD_NUM_MEMBERS_OFFSET (12)
#define UDT_RECORD_HANDLE_OFFSET (14)

#define UDT_RECORD_MEMBER_SIZE ((int32_t)16)
#define UDT_RECORD_MEMBER_BIT_OFFSET (2)
#define UDT_RECORD_MEMBER_UDT_ID_OFFSET (4)
#define UDT_RECORD_MEMBER_COUNT_OFFSET (8)
#define UDT_RECORD_MEMBER_OFFSET_OFFSET (12)

/*
 * A UDT as the raw @udt/N returns it, little-endian.  This format is deprecated: the nested UDT ID is the low 12 bits
 * of the type and the element count has 16 bits, which is all a Logix needs but too little for an Omron.
 *
 * 0  UDT ID (2)
 * 2  member description size, in the PLC's 32-bit words (4)
 * 6  instance size in bytes (4)
 * 10 number of members (2)
 * 12 structure handle, or Omron's CRC (2)
 * 14 the members, 8 bytes each: element count or bit number (2), type word (2), offset (4)
 * then the names, as above.
 */
#define UDT_HEADER_SIZE ((int32_t)14)
#define UDT_HEADER_WORDS_OFFSET (2)
#define UDT_HEADER_SIZE_OFFSET (6)
#define UDT_HEADER_MEMBERS_OFFSET (10)
#define UDT_HEADER_HANDLE_OFFSET (12)
#define UDT_MEMBER_SIZE ((int32_t)8)
#define UDT_MEMBER_TYPE_OFFSET (2)
#define UDT_MEMBER_OFFSET_OFFSET (4)

/* @udts or @udt/N. */
extern bool is_udt_tag_name(const char *name);

extern int setup_udt_tag(ab_tag_p tag, const char *name);

/* with data_format=json, rewrite the finished records in the tag's data as JSON; nothing to do otherwise. */
extern int udt_records_to_json(ab_tag_p tag);

/*
 * The PLC's answer to @tags or @udt/N is in.  With data_format=json on a Logix, read the UDTs it refers to, to find
 * which are strings, and then make the JSON.  PENDING while there are replies to come, each for check_udt_reply();
 * otherwise the read is over.
 */
extern int find_string_udts(ab_tag_p tag);
extern int check_udt_reply(ab_tag_p tag);

/*
 * The UDT records from offset to the end of the tag's data, by UDT ID: NULL where there is none.  An ID that a Logix cannot
 * have is left out.  NULL if there is no memory.  The caller frees it, and it is good only until the tag's data changes.
 */
extern const uint8_t **index_udt_records(ab_tag_p tag, int32_t offset);

/*
 * How the string with this type is laid out.  False for anything else, and for a string whose layout is not known.
 * udts is from index_udt_records(), or NULL if no UDTs were read: only a Logix needs them.
 * is_member is for a member of a UDT, where an Omron or Micro800 string may not be laid out as it is on its own.
 */
extern bool find_string_layout(ab_tag_p tag, const uint8_t **udts, uint16_t type, uint32_t udt_id, uint32_t elem_size,
                               bool is_member, tag_byte_order_t *layout);

/* the lower of best and the ID of type's UDT, if that UDT comes after tag->udt_id and might be a string.  0 is none. */
extern uint32_t lower_string_udt(ab_tag_p tag, uint16_t type, uint32_t best);
