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

#include <libplctag/protocols/ab/special_common.h>
#include <libplctag/protocols/ab/tag.h>
#include <stdbool.h>
#include <stdint.h>
#include <utils/attr.h>

extern tag_byte_order_t listing_tag_logix_byte_order;

extern int setup_tag_listing_tag(ab_tag_p tag, const char *name);

/* with data_format=json, save the protocol, gateway, path and plc that start each entry's tag string. */
extern int special_tags_set_tag_string_base(ab_tag_p tag, attr attribs);

/* with data_format=json, rewrite a finished @tags read as JSON; nothing to do otherwise. */
extern int special_tags_to_json(ab_tag_p tag);

/* the lowest UDT ID after tag->udt_id that a listed tag has and that might be a string, 0 if there is none. */
extern uint32_t special_tags_next_string_udt(ab_tag_p tag);

/* what the JSON says about one listed tag. */
typedef struct {
    const uint8_t *name;
    int32_t name_len;
    uint32_t instance_id;
    uint32_t udt_id;
    uint32_t elem_size;
    const tag_byte_order_t *string; /* the layout of a string, NULL if it is not one or it is not known. */
    uint32_t dims[3];
    uint32_t dim_starts[3];
    uint64_t read_count; /* the elem_count that reads the whole tag by name. */
    uint16_t type;       /* as in the Logix listing, less its UDT id. */
    uint16_t num_dims;
} special_tag_entry_t;

/* the JSON around the entries, and one entry; first is true for the first of the list. */
extern void special_tags_json_start(json_buf_t *buf);
extern void special_tags_json_append(json_buf_t *buf, ab_tag_p tag, const special_tag_entry_t *entry, bool first);
extern int special_tags_json_finish(ab_tag_p tag, json_buf_t *buf);
