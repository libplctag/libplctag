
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
 * The system protocol (docs/MVP_architecture.md A36).  "version" holds the version string with its NUL;
 * "debug" holds the debug level as a 32-bit integer, and a write sets it.  Every operation is a run() that
 * op_start_locked() ends at once, under the lock.
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <libplctag/protocols/system/system.h>
#include <libplctag/lib/attr.h>
#include <libplctag/lib/libplctag.h>
#include <libplctag/lib/tag.h>
#include <libplctag/lib/version.h>
#include <utils/byte_buf.h>
#include <utils/byte_slice.h>
#include <utils/debug.h>


typedef enum { SYSTEM_NONE = 0, SYSTEM_VERSION, SYSTEM_DEBUG } system_name_t;


static plctag_error_code_t system_attr_check(const char *attrs);
static plctag_error_code_t system_create(tag_t *t);
static plctag_error_code_t system_read(tag_t *t);
static plctag_error_code_t system_write(tag_t *t);
static system_name_t system_name(const char *attrs);
static bool name_matches(byte_slice_t name, const char *want);


static const op_kind_t system_create_op = {0, PLCTAG_EVENT_CREATED, NULL, NULL, system_create};
static const op_kind_t system_read_op = {PLCTAG_EVENT_READ_STARTED, PLCTAG_EVENT_READ_COMPLETED, NULL, NULL, system_read};
static const op_kind_t system_write_op = {PLCTAG_EVENT_WRITE_STARTED, PLCTAG_EVENT_WRITE_COMPLETED, NULL, NULL, system_write};

/* the version is a C string */
const tag_vtable_t system_tag_ops = {&system_create_op, &system_read_op, &system_write_op, system_attr_check,
                                     "str_is_zero_terminated=1", false, true};


static plctag_error_code_t system_attr_check(const char *attrs)
{
    if(system_name(attrs) == SYSTEM_NONE) {
        pdebug(DEBUG_WARN, 0, "A system tag's name is \"version\" or \"debug\".");
        return PLCTAG_ERR_BAD_PARAM;
    }

    return PLCTAG_STATUS_OK;
}


/* the data at its size, filled as a read fills it */
static plctag_error_code_t system_create(tag_t *t)
{
    size_t size = system_name((const char *)t->attrs->data) == SYSTEM_VERSION ? sizeof(LIB_VER_STRING) : sizeof(int32_t);
    byte_buf_t *data = byte_buf_alloc(size);
    byte_buf_t *write_buf = byte_buf_alloc(size);

    if(!data || !write_buf) {
        byte_buf_free(data);
        byte_buf_free(write_buf);
        return PLCTAG_ERR_NO_MEM;
    }

    t->data = data;
    t->write_buf = write_buf;

    return system_read(t);
}


static plctag_error_code_t system_read(tag_t *t)
{
    if(system_name((const char *)t->attrs->data) == SYSTEM_VERSION) {
        memcpy(t->data->data, LIB_VER_STRING, sizeof(LIB_VER_STRING));
        return PLCTAG_STATUS_OK;
    }

    (void)byte_slice_write_uint(byte_buf_slice(t->data), 4, false, (uint64_t)debug_get_level());

    return PLCTAG_STATUS_OK;
}


/* sends the commit, write_buf (R14) */
static plctag_error_code_t system_write(tag_t *t)
{
    uint64_t level = 0;

    if(system_name((const char *)t->attrs->data) == SYSTEM_VERSION) { return PLCTAG_ERR_NOT_IMPLEMENTED; }

    (void)byte_slice_read_uint(byte_buf_slice(t->write_buf), 4, false, &level);

    return debug_set_level((int32_t)(uint32_t)level);
}


static system_name_t system_name(const char *attrs)
{
    byte_slice_t name;

    if(attr_get_str(attrs, ATTR_NAME, &name) != PLCTAG_STATUS_OK) { return SYSTEM_NONE; }

    if(name_matches(name, "version")) { return SYSTEM_VERSION; }

    if(name_matches(name, "debug")) { return SYSTEM_DEBUG; }

    return SYSTEM_NONE;
}


/* ASCII, ignoring case */
static bool name_matches(byte_slice_t name, const char *want)
{
    const uint8_t *data = byte_slice_get_data(name);

    if((size_t)byte_slice_len(name) != strlen(want)) { return false; }

    for(int32_t i = 0; i < byte_slice_len(name); i++) {
        uint8_t c = (data[i] >= 'A' && data[i] <= 'Z') ? (uint8_t)(data[i] - 'A' + 'a') : data[i];

        if(c != (uint8_t)want[i]) { return false; }
    }

    return true;
}
