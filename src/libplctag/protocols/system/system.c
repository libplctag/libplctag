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

#include <inttypes.h>
#include <libplctag/lib/init.h>
#include <libplctag/lib/libplctag.h>
#include <libplctag/lib/tag.h>
#include <libplctag/lib/version.h>
#include <libplctag/protocols/system/system.h>
#include <libplctag/protocols/system/tag.h>
#include <platform.h>
#include <utils/attr.h>
#include <utils/debug.h>
#include <utils/rc.h>


static void system_tag_destroy(void *tag_arg);


static int system_tag_abort_unsafe(plc_tag_p tag);
static int system_tag_read_unsafe(plc_tag_p tag);
static int system_tag_status_unsafe(plc_tag_p tag);
static int system_tag_write_unsafe(plc_tag_p tag);

/* Both accessors NULL: the core's attribute is suppressed, so using it returns PLCTAG_ERR_UNSUPPORTED. */
static const attr_def_t system_attribs[] = {
    {.name = "autosyncreadms", .type = ATTR_TYPE_INT, .description = "Not supported on system tags."},
    {.name = "autosyncwritems", .type = ATTR_TYPE_INT, .description = "Not supported on system tags."},
    {.name = NULL},
};

struct tag_vtable_t system_tag_vtable = {
    .abort = system_tag_abort_unsafe,
    .read = system_tag_read_unsafe,
    .status = system_tag_status_unsafe,
    .tickler = NULL,
    .write = system_tag_write_unsafe,
    .wake_plc = NULL,
    .tag_data_written = NULL,

    /* data accessors */
    .attribs = system_attribs,
};

tag_byte_order_t system_tag_byte_order = {.is_allocated = 0,

                                          .int16_order = {0, 1},
                                          .int32_order = {0, 1, 2, 3},
                                          .int64_order = {0, 1, 2, 3, 4, 5, 6, 7},
                                          .float32_order = {0, 1, 2, 3},
                                          .float64_order = {0, 1, 2, 3, 4, 5, 6, 7},

                                          .str_is_defined = 1,
                                          .str_is_counted = 0,
                                          .str_is_fixed_length = 0,
                                          .str_is_zero_terminated = 1, /* C-style string. */
                                          .str_is_byte_swapped = 0,

                                          .str_pad_to_multiple_bytes = 1,
                                          .str_count_word_bytes = 0,
                                          .str_max_capacity = 0,
                                          .str_total_length = 0,
                                          .str_pad_bytes = 0};


plc_tag_p system_tag_create(attr attribs, void (*tag_callback_func)(int32_t tag_id, int event, int status, void *userdata),
                            void *userdata, plc_tag_p src_tag) {
    int rc = PLCTAG_STATUS_OK;
    system_tag_p tag = NULL;
    const char *name = attr_get_str(attribs, "name", NULL);

    (void)src_tag;

    pdebug(DEBUG_MODULE_SYSTEM, DEBUG_INFO, 0, "Starting.");

    /* check the name, if none given, punt. */
    if(!name || str_length(name) < 1) {
        pdebug(DEBUG_MODULE_SYSTEM, DEBUG_ERROR, 0, "System tag name is empty or missing!");
        return PLC_TAG_P_NULL;
    }

    pdebug(DEBUG_MODULE_SYSTEM, DEBUG_DETAIL, 0, "Creating special tag %s", name);

    /*
     * allocate memory for the new tag.  Do this first so that
     * we have a vehicle for returning status.
     */

    tag = (system_tag_p)rc_alloc(sizeof(struct system_tag_t), system_tag_destroy);

    if(!tag) {
        pdebug(DEBUG_MODULE_SYSTEM, DEBUG_ERROR, 0, "Unable to allocate memory for system tag!");
        return PLC_TAG_P_NULL;
    }

    /*
     * we got far enough to allocate memory, set the default vtable up
     * in case we need to abort later.
     */
    tag->vtable = &system_tag_vtable;

    /* set up the generic parts. */
    rc = plc_tag_generic_init_tag((plc_tag_p)tag, attribs, tag_callback_func, userdata);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_SYSTEM, DEBUG_WARN, tag->tag_id, "Unable to initialize generic tag parts!");
        pdebug(DEBUG_MODULE_SYSTEM, DEBUG_DETAIL, tag->tag_id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
        rc_dec(tag);
        return (plc_tag_p)NULL;
    }

    /* set the byte order. */
    tag->byte_order = &system_tag_byte_order;

    /*
     * Get the name and copy it.
     *
     * str_copy() refuses rather than truncating, so a name too long for the buffer is an
     * error here.  No system tag has a name anywhere near this long, and a truncated one
     * would not match any of them anyway.
     */
    rc = str_copy(tag->name, MAX_SYSTEM_TAG_NAME - 1, name);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_SYSTEM, DEBUG_WARN, tag->tag_id, "System tag name is too long, maximum is %d characters!",
               MAX_SYSTEM_TAG_NAME - 2);
        pdebug(DEBUG_MODULE_SYSTEM, DEBUG_DETAIL, tag->tag_id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
        rc_dec(tag);
        return (plc_tag_p)NULL;
    }

    tag->name[MAX_SYSTEM_TAG_NAME - 1] = '\0';

    /*
     * Point data at the backing store.  The size is the size of the payload the named tag
     * actually carries, not the size of the backing store, so that plc_tag_get_size() and the
     * bounds checks in the data accessors both report the truth.  Only version and debug exist,
     * so any other name fails the create.
     */
    tag->data = &tag->backing_data[0];
    tag->data_is_fixed = true;

    if(str_cmp_i(&tag->name[0], "version") == 0) {
        tag->size = (int)(str_length(VERSION) + 1);
    } else if(str_cmp_i(&tag->name[0], "debug") == 0) {
        tag->size = (int)sizeof(int32_t);
    } else {
        pdebug(DEBUG_MODULE_SYSTEM, DEBUG_WARN, 0, "Unsupported system tag name \"%s\"!", tag->name);
        tag->size = 0;
        tag->status = PLCTAG_ERR_BAD_PARAM;
    }

    if(attr_get_str(attribs, "data_format", NULL)) {
        pdebug(DEBUG_MODULE_SYSTEM, DEBUG_WARN, 0, "data_format is only supported on AB/Omron @tags and @udt/N tags!");
        tag->status = PLCTAG_ERR_UNSUPPORTED;
    }

    if(attr_get_int(attribs, "auto_sync_read_ms", 0) != 0 || attr_get_int(attribs, "auto_sync_write_ms", 0) != 0) {
        pdebug(DEBUG_MODULE_SYSTEM, DEBUG_WARN, 0, "System tags do not support auto_sync_read_ms or auto_sync_write_ms!");
        tag->status = PLCTAG_ERR_UNSUPPORTED;
    }

    pdebug(DEBUG_MODULE_SYSTEM, DEBUG_INFO, tag->tag_id, "Done");

    /* nothing to read from a PLC, so the create ends here. */
    if(tag->status == PLCTAG_STATUS_OK) { tag_raise_event((plc_tag_p)tag, PLCTAG_EVENT_CREATED, PLCTAG_STATUS_OK); }

    return (plc_tag_p)tag;
}


static int system_tag_abort_unsafe(plc_tag_p tag) {
    /* there are no outstanding operations, so everything is OK. */
    tag->status = PLCTAG_STATUS_OK;
    return PLCTAG_STATUS_OK;
}


static void system_tag_destroy(void *tag_arg) {
    plc_tag_p ptag = (plc_tag_p)tag_arg;
    system_tag_p tag = (system_tag_p)tag_arg;

    if(!tag) { return; }

    if(ptag->ext_mutex.initialized) { mutex_destroy(&ptag->ext_mutex); }

    if(ptag->api_mutex.initialized) { mutex_destroy(&ptag->api_mutex); }

    if(ptag->tag_cond_wait) { cond_destroy(&ptag->tag_cond_wait); }

    if(tag->byte_order && tag->byte_order->is_allocated) {
        mem_free(tag->byte_order);
        tag->byte_order = NULL;
    }

    if(ptag->instance) {
        rc_dec(ptag->instance);
        ptag->instance = NULL;
    }

    return;
}


static int system_tag_read_unsafe(plc_tag_p ptag) {
    system_tag_p tag = (system_tag_p)ptag;
    int rc = PLCTAG_STATUS_OK;

    if(!tag) { return PLCTAG_ERR_NULL_PTR; }

    pdebug(DEBUG_MODULE_SYSTEM, DEBUG_INFO, tag->tag_id, "Starting.");

    if(str_cmp_i(&tag->name[0], "version") == 0) {
        pdebug(DEBUG_MODULE_SYSTEM, DEBUG_DETAIL, tag->tag_id, "Version is %s", VERSION);
        str_copy((char *)(&tag->data[0]), MAX_SYSTEM_TAG_SIZE, VERSION);
        tag->data[str_length(VERSION)] = 0;
        rc = PLCTAG_STATUS_OK;
    } else if(str_cmp_i(&tag->name[0], "debug") == 0) {
        int debug_level = get_debug_level();
        tag->data[0] = (uint8_t)(debug_level & 0xFF);
        tag->data[1] = (uint8_t)((debug_level >> 8) & 0xFF);
        tag->data[2] = (uint8_t)((debug_level >> 16) & 0xFF);
        tag->data[3] = (uint8_t)((debug_level >> 24) & 0xFF);
        rc = PLCTAG_STATUS_OK;
    } else {
        pdebug(DEBUG_MODULE_SYSTEM, DEBUG_WARN, tag->tag_id, "Unsupported system tag %s!", tag->name);
        rc = PLCTAG_ERR_UNSUPPORTED;
    }

    /* plc_tag_read() raises READ_STARTED and READ_COMPLETED. */

    pdebug(DEBUG_MODULE_SYSTEM, DEBUG_INFO, tag->tag_id, "Done.");

    return rc;
}


static int system_tag_status_unsafe(plc_tag_p tag) {
    tag->status = PLCTAG_STATUS_OK;
    return PLCTAG_STATUS_OK;
}


static int system_tag_write_unsafe(plc_tag_p ptag) {
    int rc = PLCTAG_STATUS_OK;
    system_tag_p tag = (system_tag_p)ptag;

    if(!tag) { return PLCTAG_ERR_NULL_PTR; }

    /* plc_tag_write() raises WRITE_STARTED and WRITE_COMPLETED. */

    /* the version is static */
    if(str_cmp_i(&tag->name[0], "debug") == 0) {
        int res = 0;
        res = (int32_t)(((uint32_t)(tag->data[0])) + ((uint32_t)(tag->data[1]) << 8) + ((uint32_t)(tag->data[2]) << 16)
                        + ((uint32_t)(tag->data[3]) << 24));
        set_debug_level(res);
        rc = PLCTAG_STATUS_OK;
    } else if(str_cmp_i(&tag->name[0], "version") == 0) {
        rc = PLCTAG_ERR_NOT_IMPLEMENTED;
    } else {
        pdebug(DEBUG_MODULE_SYSTEM, DEBUG_WARN, tag->tag_id, "Unsupported system tag %s!", tag->name);
        rc = PLCTAG_ERR_UNSUPPORTED;
    }

    pdebug(DEBUG_MODULE_SYSTEM, DEBUG_INFO, tag->tag_id, "Done.");

    return rc;
}
