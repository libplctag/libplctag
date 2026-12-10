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
 * Attribute strings (docs/MVP_architecture.md A28): kept as given, never parsed into storage.  Pure functions:
 * no lock, no allocation, no state.  Values are returned as slices into the string, which must outlive them.
 */

#include <stdbool.h>
#include <stdint.h>

#include <libplctag/lib/libplctag.h>
#include <utils/byte_slice.h>


/* the longest attribute string create accepts (M10) */
#define ATTR_STRING_MAX (4096)

typedef enum {
    ATTR_NONE = -1,
#define ATTR(id, name, type, choices, min, max, def, flags) ATTR_##id,
#include <libplctag/lib/attr_list.h>
#undef ATTR
    ATTR_COUNT
} attr_id_t;


/* the ID for a name in any case, with or without '_' (R17); ATTR_NONE for an unknown name */
extern attr_id_t attr_find(byte_slice_t name);

/* the whole string: syntax, names, values, required names.  Not the values with their own syntax. */
extern plctag_error_code_t attr_check(const char *attrs);

/*
 * The last value given for id; an absent INT or CHOICE gets its default, an absent STR is PLCTAG_ERR_NOT_FOUND.
 * An ignored attribute is never read from the string: PLCTAG_ERR_BAD_PARAM.
 */
extern plctag_error_code_t attr_get_int(const char *attrs, attr_id_t id, int64_t *out);
extern plctag_error_code_t attr_get_str(const char *attrs, attr_id_t id, byte_slice_t *out);

/* true when the string names id; for an INT whose default must not be applied when absent (debug) */
extern bool attr_present(const char *attrs, attr_id_t id);
