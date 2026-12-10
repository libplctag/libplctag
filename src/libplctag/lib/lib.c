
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
 * The library core (docs/MVP_architecture.md): library state, the tag list and IDs, operations, the callback
 * ring, the wait helper, abort and destroy, data access, and the API calls that need no IO thread.  Nothing here
 * knows a protocol: a tag's operations come from its tag_ops_t (A32).
 */

#include <float.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <libplctag/lib/attr.h>
#include <libplctag/lib/libplctag.h>
#include <libplctag/lib/mvp_limits.h>
#include <libplctag/lib/tag.h>
#include <libplctag/lib/version.h>
#include <libplctag/protocols/cip/cip.h>
#include <libplctag/protocols/cip/cip_ops.h>
#include <libplctag/protocols/cip/io.h>
#include <utils/byte_slice.h>
#include <utils/bytes.h>
#include <utils/debug.h>
#include <utils/native.h>


/* the reserve at the end of the ring: EVENTS_LOST and DESTROYED for each possible tag (A15) */
#define RING_RESERVE (2 * MVP_MAX_TAGS)

/* the longest single condition wait; every waiter checks its condition again after each wake (A4) */
#define WAIT_SLICE_MS (1000)

typedef enum { LIB_STOPPED = 0, LIB_RUNNING, LIB_SHUTTING_DOWN } lib_state_t;


typedef struct {
    tag_callback_t fn; /* never NULL */
    void *userdata;
    int32_t id;
    int32_t event;
    int32_t status;
} cb_entry_t;

typedef struct {
    mutex_t mu;
    cond_t cv;
    tag_t *tags;
    cb_entry_t ring[MVP_RING_SIZE];
    uint64_t next_op_id; /* never reset, so an op_id never repeats (A32) */
    size_t ring_head;
    size_t ring_count;
    int32_t next_id;    /* never reset (A8) */
    int32_t cb_running; /* the ID whose callback is running; 0: none (A21) */
    lib_state_t state;
    thread_t io_thread; /* set by start; joined by shutdown */
    thread_t cb_thread;
    bool initialized; /* cv and next_id set up, once per load (A24) */
} lib_t;

/* the cond_wait of wait_op_locked(); a parameter so the unit tests can step it (U3) */
typedef plctag_error_code_t (*cond_wait_fn_t)(cond_t *c, mutex_t *m, int64_t timeout_ms);


static lib_t lib = {.mu = MUTEX_INIT};

/* true on the IO and callback threads, where a call that waits could wait on itself (A1, R9) */
static THREAD_LOCAL bool on_lib_thread = false;

static const struct {
    int32_t code;
    const char *name;
} error_names[] = {
    {PLCTAG_STATUS_PENDING, "PLCTAG_STATUS_PENDING"},
    {PLCTAG_STATUS_OK, "PLCTAG_STATUS_OK"},
    {PLCTAG_ERR_ABORT, "PLCTAG_ERR_ABORT"},
    {PLCTAG_ERR_BAD_CONFIG, "PLCTAG_ERR_BAD_CONFIG"},
    {PLCTAG_ERR_BAD_CONNECTION, "PLCTAG_ERR_BAD_CONNECTION"},
    {PLCTAG_ERR_BAD_DATA, "PLCTAG_ERR_BAD_DATA"},
    {PLCTAG_ERR_BAD_DEVICE, "PLCTAG_ERR_BAD_DEVICE"},
    {PLCTAG_ERR_BAD_GATEWAY, "PLCTAG_ERR_BAD_GATEWAY"},
    {PLCTAG_ERR_BAD_PARAM, "PLCTAG_ERR_BAD_PARAM"},
    {PLCTAG_ERR_BAD_REPLY, "PLCTAG_ERR_BAD_REPLY"},
    {PLCTAG_ERR_BAD_STATUS, "PLCTAG_ERR_BAD_STATUS"},
    {PLCTAG_ERR_CLOSE, "PLCTAG_ERR_CLOSE"},
    {PLCTAG_ERR_CREATE, "PLCTAG_ERR_CREATE"},
    {PLCTAG_ERR_DUPLICATE, "PLCTAG_ERR_DUPLICATE"},
    {PLCTAG_ERR_ENCODE, "PLCTAG_ERR_ENCODE"},
    {PLCTAG_ERR_MUTEX_DESTROY, "PLCTAG_ERR_MUTEX_DESTROY"},
    {PLCTAG_ERR_MUTEX_INIT, "PLCTAG_ERR_MUTEX_INIT"},
    {PLCTAG_ERR_MUTEX_LOCK, "PLCTAG_ERR_MUTEX_LOCK"},
    {PLCTAG_ERR_MUTEX_UNLOCK, "PLCTAG_ERR_MUTEX_UNLOCK"},
    {PLCTAG_ERR_NOT_ALLOWED, "PLCTAG_ERR_NOT_ALLOWED"},
    {PLCTAG_ERR_NOT_FOUND, "PLCTAG_ERR_NOT_FOUND"},
    {PLCTAG_ERR_NOT_IMPLEMENTED, "PLCTAG_ERR_NOT_IMPLEMENTED"},
    {PLCTAG_ERR_NO_DATA, "PLCTAG_ERR_NO_DATA"},
    {PLCTAG_ERR_NO_MATCH, "PLCTAG_ERR_NO_MATCH"},
    {PLCTAG_ERR_NO_MEM, "PLCTAG_ERR_NO_MEM"},
    {PLCTAG_ERR_NO_RESOURCES, "PLCTAG_ERR_NO_RESOURCES"},
    {PLCTAG_ERR_NULL_PTR, "PLCTAG_ERR_NULL_PTR"},
    {PLCTAG_ERR_OPEN, "PLCTAG_ERR_OPEN"},
    {PLCTAG_ERR_OUT_OF_BOUNDS, "PLCTAG_ERR_OUT_OF_BOUNDS"},
    {PLCTAG_ERR_READ, "PLCTAG_ERR_READ"},
    {PLCTAG_ERR_REMOTE_ERR, "PLCTAG_ERR_REMOTE_ERR"},
    {PLCTAG_ERR_THREAD_CREATE, "PLCTAG_ERR_THREAD_CREATE"},
    {PLCTAG_ERR_THREAD_JOIN, "PLCTAG_ERR_THREAD_JOIN"},
    {PLCTAG_ERR_TIMEOUT, "PLCTAG_ERR_TIMEOUT"},
    {PLCTAG_ERR_TOO_LARGE, "PLCTAG_ERR_TOO_LARGE"},
    {PLCTAG_ERR_TOO_SMALL, "PLCTAG_ERR_TOO_SMALL"},
    {PLCTAG_ERR_UNSUPPORTED, "PLCTAG_ERR_UNSUPPORTED"},
    {PLCTAG_ERR_WINSOCK, "PLCTAG_ERR_WINSOCK"},
    {PLCTAG_ERR_WRITE, "PLCTAG_ERR_WRITE"},
    {PLCTAG_ERR_PARTIAL, "PLCTAG_ERR_PARTIAL"},
    {PLCTAG_ERR_BUSY, "PLCTAG_ERR_BUSY"},
};


static plctag_error_code_t check_timeout(int32_t timeout);
static int32_t create_impl(const char *attrs, tag_callback_t fn, void *userdata, int32_t timeout);
static int32_t op_impl(int32_t id, int32_t timeout, bool write);
static plctag_error_code_t get_attr(int32_t id, const char *name, int64_t *out);
static plctag_error_code_t start_locked(void);
static bool running_locked(void);
THREAD_FUNC(io_thread_main);
THREAD_FUNC(cb_thread_main);
static plctag_error_code_t init_once_locked(void);
static tag_t *find_locked(int32_t id);
static void link_locked(tag_t *t);
static void unlink_locked(tag_t *t);
static int32_t next_id_locked(void);
static void op_start_locked(tag_t *t, const tag_op_t *op);
static void push_locked(tag_t *t, int32_t event, int32_t status);
static void push_destroyed_locked(tag_t *t);
static void ring_put_locked(tag_t *t, int32_t event, int32_t status);
static bool ring_pop_locked(cb_entry_t *out);
static bool ring_has_locked(int32_t id);
static size_t tag_count_locked(void);
static plctag_error_code_t wait_op_locked(int32_t id, uint64_t my_op_id, int64_t timeout_ms, cond_wait_fn_t wait);
static plctag_error_code_t abort_locked(int32_t id);
static void destroy_locked(tag_t *t);
static void tag_free(tag_t *t);
static plctag_error_code_t tag_read_bytes(int32_t id, int32_t offset, uint8_t *buf, int32_t n);
static plctag_error_code_t tag_write_bytes(int32_t id, int32_t offset, const uint8_t *buf, int32_t n);
static plctag_error_code_t get_le(int32_t id, int32_t offset, int32_t n, uint64_t *out);
static int32_t set_le(int32_t id, int32_t offset, int32_t n, uint64_t val);


/*
 * Library calls: no tag, no lock.
 */

extern const char *plc_tag_decode_error(int32_t err)
{
    for(size_t i = 0; i < sizeof(error_names) / sizeof(error_names[0]); i++) {
        if(error_names[i].code == err) { return error_names[i].name; }
    }

    return "Unknown error.";
}


/* the major version equal; the minor not greater; the patch not greater when the minors are equal */
extern int32_t plc_tag_check_lib_version(int32_t req_major, int32_t req_minor, int32_t req_patch)
{
    if(req_major != LIB_VER_MAJOR || req_minor < 0 || req_patch < 0) { return PLCTAG_ERR_UNSUPPORTED; }

    if(req_minor > LIB_VER_MINOR) { return PLCTAG_ERR_UNSUPPORTED; }

    if(req_minor == LIB_VER_MINOR && req_patch > LIB_VER_PATCH) { return PLCTAG_ERR_UNSUPPORTED; }

    return PLCTAG_STATUS_OK;
}


extern void plc_tag_set_debug_level(int32_t debug_level)
{
    if(debug_set_level(debug_level) != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_WARN, 0, "Debug level %d is not 0 to 5; unchanged.", (int)debug_level);
    }
}


extern int32_t plc_tag_get_debug_level(void) { return (int32_t)debug_get_level(); }


/*
 * Tag calls (A18 to A22).
 */

extern int32_t plc_tag_create(const char *attrib_str, int32_t timeout)
{
    return create_impl(attrib_str, NULL, NULL, timeout);
}


extern int32_t plc_tag_create_ex(const char *attrib_str, tag_callback_t fn, void *userdata, int32_t timeout)
{
    return create_impl(attrib_str, fn, userdata, timeout);
}


extern int32_t plc_tag_read(int32_t id, int32_t timeout)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return op_impl(id, timeout, false);
}


extern int32_t plc_tag_write(int32_t id, int32_t timeout)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return op_impl(id, timeout, true);
}


extern int32_t plc_tag_status(int32_t id)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;
    tag_t *t = NULL;

    critical_block(&lib.mu) {
        t = find_locked(id);
        if(!t) {
            rc = PLCTAG_ERR_NOT_FOUND;
        } else {
            rc = t->op ? PLCTAG_STATUS_PENDING : t->last_rc;
        }
    } else {
        pdebug(DEBUG_ERROR, id, "Unable to take the library lock.");
    }

    return rc;
}


extern int32_t plc_tag_abort(int32_t id)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;

    critical_block(&lib.mu) {
        rc = abort_locked(id);
    } else {
        pdebug(DEBUG_ERROR, id, "Unable to take the library lock.");
    }

    return rc;
}


/* returns once DESTROYED has been delivered, except on the callback thread, which would wait on itself (A21) */
extern int32_t plc_tag_destroy(int32_t id)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;
    tag_t *t = NULL;

    critical_block(&lib.mu) {
        t = find_locked(id);
        rc = t ? PLCTAG_STATUS_OK : PLCTAG_ERR_NOT_FOUND;
        if(t) { destroy_locked(t); }

        while(!on_lib_thread && (ring_has_locked(id) || lib.cb_running == id)) {
            cond_wait_ms(&lib.cv, &lib.mu, WAIT_SLICE_MS);
        }
    } else {
        pdebug(DEBUG_ERROR, id, "Unable to take the library lock.");
    }

    return rc;
}


extern int32_t plc_tag_get_size(int32_t id)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;
    tag_t *t = NULL;

    critical_block(&lib.mu) {
        t = find_locked(id);
        if(!t) {
            rc = PLCTAG_ERR_NOT_FOUND;
        } else {
            rc = t->data ? (int32_t)t->data->len : 0;
        }
    } else {
        pdebug(DEBUG_ERROR, id, "Unable to take the library lock.");
    }

    return rc;
}


/* A25: only one shutdown runs; tags are freed as they are destroyed, so there is nothing to wait for but the joins */
extern int32_t plc_tag_shutdown(void)
{
    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;
    bool stopping = false;

    if(on_lib_thread) { return PLCTAG_ERR_NOT_ALLOWED; }

    critical_block(&lib.mu) {
        if(lib.state == LIB_STOPPED) {
            rc = PLCTAG_STATUS_OK;
        } else if(lib.state == LIB_SHUTTING_DOWN) {
            rc = PLCTAG_ERR_BUSY;
        } else {
            pdebug(DEBUG_INFO, 0, "Shutting down.");
            lib.state = LIB_SHUTTING_DOWN;
            while(lib.tags) { destroy_locked(lib.tags); }
            cond_broadcast(&lib.cv);
            stopping = true;
        }
    } else {
        pdebug(DEBUG_ERROR, 0, "Unable to take the library lock.");
    }

    if(!stopping) { return rc; }

    /* no start can run while the state is SHUTTING_DOWN, so the thread handles do not change */
    thread_join(lib.io_thread);
    thread_join(lib.cb_thread);

    critical_block(&lib.mu) {
        lib.state = LIB_STOPPED;
        cond_broadcast(&lib.cv);
        rc = PLCTAG_STATUS_OK;
    } else {
        pdebug(DEBUG_ERROR, 0, "Unable to take the library lock.");
    }

    pdebug(DEBUG_INFO, 0, "Shut down.");

    return rc;
}


/*
 * Attribute calls (A28).  The library has the attributes with ID 0; a tag has elem_count, size and elem_size.
 */

extern int32_t plc_tag_get_int_attribute(int32_t id, const char *attrib_name, int32_t default_value)
{
    if(id < 0) { return default_value; }

    int64_t value = 0;

    if(get_attr(id, attrib_name, &value) != PLCTAG_STATUS_OK || value < INT32_MIN || value > INT32_MAX) {
        return default_value;
    }

    return (int32_t)value;
}


extern int64_t plc_tag_get_int64_attribute(int32_t id, const char *attrib_name, int64_t default_value)
{
    if(id < 0) { return default_value; }

    int64_t value = 0;

    return get_attr(id, attrib_name, &value) == PLCTAG_STATUS_OK ? value : default_value;
}


/* only the library's debug level can be set */
extern int32_t plc_tag_set_int_attribute(int32_t id, const char *attrib_name, int32_t new_value)
{
    if(id < 0) { return PLCTAG_ERR_NOT_FOUND; }

    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;
    attr_id_t attr = attrib_name ? attr_find(byte_slice_make((uint8_t *)(uintptr_t)attrib_name, (int32_t)strlen(attrib_name)))
                                 : ATTR_NONE;

    if(id == 0) { return attr == ATTR_DEBUG ? debug_set_level(new_value) : PLCTAG_ERR_UNSUPPORTED; }

    critical_block(&lib.mu) {
        rc = find_locked(id) ? PLCTAG_ERR_UNSUPPORTED : PLCTAG_ERR_NOT_FOUND;
    } else {
        pdebug(DEBUG_ERROR, id, "Unable to take the library lock.");
    }

    return rc;
}


/*
 * Functions outside the MVP (M9): they do nothing.
 */

extern int32_t plc_tag_create_from_tag(int32_t src_tag_id, const char *attrib_str, tag_callback_t fn, void *userdata,
                                       int32_t timeout)
{
    if(src_tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    (void)src_tag_id;
    (void)attrib_str;
    (void)fn;
    (void)userdata;
    (void)timeout;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}

extern int32_t plc_tag_register_callback(int32_t tag_id, void (*fn)(int32_t tag_id, int32_t event, int32_t status))
{
    if(tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    (void)tag_id;
    (void)fn;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}

extern int32_t plc_tag_register_callback_ex(int32_t tag_id, tag_callback_t fn, void *userdata)
{
    if(tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    (void)tag_id;
    (void)fn;
    (void)userdata;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}

extern int32_t plc_tag_unregister_callback(int32_t tag_id)
{
    if(tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    (void)tag_id;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}

extern int32_t plc_tag_register_logger(void (*fn)(int32_t tag_id, int32_t debug_level, const char *message))
{
    (void)fn;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}

extern int32_t plc_tag_unregister_logger(void) { return PLCTAG_ERR_NOT_IMPLEMENTED; }

extern int32_t plc_tag_set_debug_module_level(plctag_debug_module_t module, int32_t debug_level)
{
    (void)module;
    (void)debug_level;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}

extern int32_t plc_tag_get_debug_module_level(plctag_debug_module_t module)
{
    (void)module;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}

extern int32_t plc_tag_lock(int32_t tag)
{
    if(tag <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    (void)tag;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}

extern int32_t plc_tag_unlock(int32_t tag)
{
    if(tag <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    (void)tag;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}

extern int32_t plc_tag_set_size(int32_t tag, int32_t new_size)
{
    if(tag <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    (void)tag;
    (void)new_size;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}

extern int32_t plc_tag_get_bit(int32_t tag, int32_t offset_bit)
{
    if(tag <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    (void)tag;
    (void)offset_bit;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}

extern int32_t plc_tag_set_bit(int32_t tag, int32_t offset_bit, int32_t val)
{
    if(tag <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    (void)tag;
    (void)offset_bit;
    (void)val;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}

extern int32_t plc_tag_get_string(int32_t tag_id, int32_t string_start_offset, char *buffer, int32_t buffer_length)
{
    if(tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    (void)tag_id;
    (void)string_start_offset;
    (void)buffer;
    (void)buffer_length;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}

extern int32_t plc_tag_set_string(int32_t tag_id, int32_t string_start_offset, const char *string_val)
{
    if(tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    (void)tag_id;
    (void)string_start_offset;
    (void)string_val;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}

extern int32_t plc_tag_get_string_length(int32_t tag_id, int32_t string_start_offset)
{
    if(tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    (void)tag_id;
    (void)string_start_offset;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}

extern int32_t plc_tag_get_string_capacity(int32_t tag_id, int32_t string_start_offset)
{
    if(tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    (void)tag_id;
    (void)string_start_offset;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}

extern int32_t plc_tag_get_string_total_length(int32_t tag_id, int32_t string_start_offset)
{
    if(tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    (void)tag_id;
    (void)string_start_offset;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}

extern int32_t plc_tag_get_byte_array_attribute(int32_t tag, const char *attrib_name, uint8_t *buffer, int32_t buffer_length)
{
    if(tag <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    (void)tag;
    (void)attrib_name;
    (void)buffer;
    (void)buffer_length;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}

extern int32_t plc_tag_get_attribute_size(int32_t tag, const char *attrib_name)
{
    if(tag <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    (void)tag;
    (void)attrib_name;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}


/*
 * Data access (A22): tag_read_bytes() and tag_write_bytes() are the only code that touches t->data.
 */

extern uint64_t plc_tag_get_uint64(int32_t id, int32_t offset)
{
    if(id <= 0) { return UINT64_MAX; }

    uint64_t v = 0;

    return get_le(id, offset, 8, &v) == PLCTAG_STATUS_OK ? v : UINT64_MAX;
}


extern int64_t plc_tag_get_int64(int32_t id, int32_t offset)
{
    if(id <= 0) { return INT64_MIN; }

    uint64_t v = 0;

    return get_le(id, offset, 8, &v) == PLCTAG_STATUS_OK ? (int64_t)v : INT64_MIN;
}


extern uint32_t plc_tag_get_uint32(int32_t id, int32_t offset)
{
    if(id <= 0) { return UINT32_MAX; }

    uint64_t v = 0;

    return get_le(id, offset, 4, &v) == PLCTAG_STATUS_OK ? (uint32_t)v : UINT32_MAX;
}


extern int32_t plc_tag_get_int32(int32_t id, int32_t offset)
{
    if(id <= 0) { return INT32_MIN; }

    uint64_t v = 0;

    return get_le(id, offset, 4, &v) == PLCTAG_STATUS_OK ? (int32_t)(uint32_t)v : INT32_MIN;
}


extern uint16_t plc_tag_get_uint16(int32_t id, int32_t offset)
{
    if(id <= 0) { return UINT16_MAX; }

    uint64_t v = 0;

    return get_le(id, offset, 2, &v) == PLCTAG_STATUS_OK ? (uint16_t)v : UINT16_MAX;
}


extern int16_t plc_tag_get_int16(int32_t id, int32_t offset)
{
    if(id <= 0) { return INT16_MIN; }

    uint64_t v = 0;

    return get_le(id, offset, 2, &v) == PLCTAG_STATUS_OK ? (int16_t)(uint16_t)v : INT16_MIN;
}


extern uint8_t plc_tag_get_uint8(int32_t id, int32_t offset)
{
    if(id <= 0) { return UINT8_MAX; }

    uint64_t v = 0;

    return get_le(id, offset, 1, &v) == PLCTAG_STATUS_OK ? (uint8_t)v : UINT8_MAX;
}


extern int8_t plc_tag_get_int8(int32_t id, int32_t offset)
{
    if(id <= 0) { return INT8_MIN; }

    uint64_t v = 0;

    return get_le(id, offset, 1, &v) == PLCTAG_STATUS_OK ? (int8_t)(uint8_t)v : INT8_MIN;
}


/* the release library's error value for the float getters */
extern double plc_tag_get_float64(int32_t id, int32_t offset)
{
    if(id <= 0) { return DBL_MIN; }

    uint64_t v = 0;
    double d = DBL_MIN;

    if(get_le(id, offset, 8, &v) == PLCTAG_STATUS_OK) { memcpy(&d, &v, sizeof(d)); }

    return d;
}


extern float plc_tag_get_float32(int32_t id, int32_t offset)
{
    if(id <= 0) { return FLT_MIN; }

    uint64_t v = 0;
    uint32_t bits = 0;
    float f = FLT_MIN;

    if(get_le(id, offset, 4, &v) == PLCTAG_STATUS_OK) {
        bits = (uint32_t)v;
        memcpy(&f, &bits, sizeof(f));
    }

    return f;
}


extern int32_t plc_tag_set_uint64(int32_t id, int32_t offset, uint64_t val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return set_le(id, offset, 8, val);
}


extern int32_t plc_tag_set_int64(int32_t id, int32_t offset, int64_t val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return set_le(id, offset, 8, (uint64_t)val);
}


extern int32_t plc_tag_set_uint32(int32_t id, int32_t offset, uint32_t val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return set_le(id, offset, 4, val);
}


extern int32_t plc_tag_set_int32(int32_t id, int32_t offset, int32_t val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return set_le(id, offset, 4, (uint32_t)val);
}


extern int32_t plc_tag_set_uint16(int32_t id, int32_t offset, uint16_t val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return set_le(id, offset, 2, val);
}


extern int32_t plc_tag_set_int16(int32_t id, int32_t offset, int16_t val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return set_le(id, offset, 2, (uint16_t)val);
}


extern int32_t plc_tag_set_uint8(int32_t id, int32_t offset, uint8_t val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return set_le(id, offset, 1, val);
}


extern int32_t plc_tag_set_int8(int32_t id, int32_t offset, int8_t val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return set_le(id, offset, 1, (uint8_t)val);
}


extern int32_t plc_tag_set_float64(int32_t id, int32_t offset, double val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    uint64_t bits = 0;

    memcpy(&bits, &val, sizeof(bits));

    return set_le(id, offset, 8, bits);
}


extern int32_t plc_tag_set_float32(int32_t id, int32_t offset, float val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    uint32_t bits = 0;

    memcpy(&bits, &val, sizeof(bits));

    return set_le(id, offset, 4, bits);
}


extern int32_t plc_tag_get_raw_bytes(int32_t id, int32_t offset, uint8_t *buffer, int32_t buffer_length)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    if(!buffer) { return PLCTAG_ERR_NULL_PTR; }

    return tag_read_bytes(id, offset, buffer, buffer_length);
}


extern int32_t plc_tag_set_raw_bytes(int32_t id, int32_t offset, uint8_t *buffer, int32_t buffer_length)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    if(!buffer) { return PLCTAG_ERR_NULL_PTR; }

    return tag_write_bytes(id, offset, buffer, buffer_length);
}


/*
 * Library state and IDs (A8, A24).
 */

/* the first start in this load: the condition variable and a random first ID; neither is ever reset */
static plctag_error_code_t init_once_locked(void)
{
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    if(lib.initialized) { return PLCTAG_STATUS_OK; }

    rc = cond_init(&lib.cv);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_ERROR, 0, "Unable to initialize the condition variable, error %s.", plc_tag_decode_error(rc));
        return rc;
    }

    /* ponytail: the clock mixed with the address of lib, which ASLR moves; a random source if IDs must be unguessable */
    lib.next_id = (int32_t)((((uint64_t)time_ms() * 2654435761u) ^ (uint64_t)(uintptr_t)&lib) % INT32_MAX) + 1;
    lib.initialized = true;

    return PLCTAG_STATUS_OK;
}


/* the one way to get a tag (A33) */
static tag_t *find_locked(int32_t id)
{
    for(tag_t *t = lib.tags; t; t = t->next) {
        if(t->id == id) { return t; }
    }

    return NULL;
}


static void link_locked(tag_t *t)
{
    t->next = lib.tags;
    lib.tags = t;
}


static void unlink_locked(tag_t *t)
{
    for(tag_t **p = &lib.tags; *p; p = &(*p)->next) {
        if(*p == t) {
            *p = t->next;
            t->next = NULL;
            return;
        }
    }
}


extern tag_t *tag_list_locked(void) { return lib.tags; }


/* the next ID in sequence, wrapping from INT32_MAX to 1, skipping live IDs (R13); at most MVP_MAX_TAGS are live */
static int32_t next_id_locked(void)
{
    int32_t id = 0;

    do {
        id = lib.next_id;
        lib.next_id = (id == INT32_MAX) ? 1 : id + 1;
    } while(find_locked(id));

    return id;
}


/*
 * Operations (A32): op_start_locked() and op_end_locked() are the only writers of t->op and t->op_id.
 */

static void op_start_locked(tag_t *t, const tag_op_t *op)
{
    t->op = op;
    lib.next_op_id++;
    t->op_id = lib.next_op_id;

    if(op->started_event) { push_locked(t, op->started_event, PLCTAG_STATUS_OK); }
}


extern void op_end_locked(tag_t *t, plctag_error_code_t rc)
{
    t->last_rc = rc;
    push_locked(t, t->op->completed_event, rc);
    t->op = NULL;
    cond_broadcast(&lib.cv);
}


/*
 * The callback ring (A15).
 */

/* a normal event: dropped when the normal space is full, which sets events_lost (R4) */
static void push_locked(tag_t *t, int32_t event, int32_t status)
{
    size_t need = t->events_lost ? 2 : 1;

    if(!t->fn) { return; }

    if(lib.ring_count + need > MVP_RING_SIZE - RING_RESERVE) {
        t->events_lost = true;
        return;
    }

    if(t->events_lost) {
        ring_put_locked(t, PLCTAG_EVENT_EVENTS_LOST, PLCTAG_STATUS_OK);
        t->events_lost = false;
    }

    ring_put_locked(t, event, status);
}


/* never dropped: it may use the reserve, which holds 2 entries for each of at most MVP_MAX_TAGS tags */
static void push_destroyed_locked(tag_t *t)
{
    if(!t->fn) { return; }

    if(t->events_lost) {
        ring_put_locked(t, PLCTAG_EVENT_EVENTS_LOST, PLCTAG_STATUS_OK);
        t->events_lost = false;
    }

    ring_put_locked(t, PLCTAG_EVENT_DESTROYED, PLCTAG_STATUS_OK);
}


/* copies fn and userdata, so DESTROYED can be delivered after the tag is freed */
static void ring_put_locked(tag_t *t, int32_t event, int32_t status)
{
    cb_entry_t *e = &lib.ring[(lib.ring_head + lib.ring_count) % MVP_RING_SIZE];

    e->fn = t->fn;
    e->userdata = t->userdata;
    e->id = t->id;
    e->event = event;
    e->status = status;
    lib.ring_count++;
}


static bool ring_pop_locked(cb_entry_t *out)
{
    if(lib.ring_count == 0) { return false; }

    *out = lib.ring[lib.ring_head];
    lib.ring_head = (lib.ring_head + 1) % MVP_RING_SIZE;
    lib.ring_count--;

    return true;
}


static bool ring_has_locked(int32_t id)
{
    for(size_t i = 0; i < lib.ring_count; i++) {
        if(lib.ring[(lib.ring_head + i) % MVP_RING_SIZE].id == id) { return true; }
    }

    return false;
}


/* derived, not kept (A9): tags on the list plus DESTROYED entries not yet delivered */
static size_t tag_count_locked(void)
{
    size_t count = 0;

    for(tag_t *t = lib.tags; t; t = t->next) { count++; }

    for(size_t i = 0; i < lib.ring_count; i++) {
        if(lib.ring[(lib.ring_head + i) % MVP_RING_SIZE].event == PLCTAG_EVENT_DESTROYED) { count++; }
    }

    return count;
}


/*
 * Waiting, abort and destroy (A6, A19, A20, A21).
 */

/* keeps only the ID and op_id across the wait, and finds the tag again after each wake (A6) */
static plctag_error_code_t wait_op_locked(int32_t id, uint64_t my_op_id, int64_t timeout_ms, cond_wait_fn_t wait)
{
    int64_t deadline = time_ms() + timeout_ms;
    int64_t now = 0;
    tag_t *t = NULL;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    for(;;) {
        t = find_locked(id);
        if(!t) { return PLCTAG_ERR_ABORT; }

        if(!t->op || t->op_id != my_op_id) { return t->last_rc; }

        now = time_ms();
        if(now >= deadline) {
            op_end_locked(t, PLCTAG_ERR_TIMEOUT);
            return PLCTAG_ERR_TIMEOUT;
        }

        rc = wait(&lib.cv, &lib.mu, deadline - now);
        if(rc != PLCTAG_STATUS_OK && rc != PLCTAG_ERR_TIMEOUT) {
            pdebug(DEBUG_WARN, id, "Condition wait failed, error %s.", plc_tag_decode_error(rc));
        }
    }
}


/* the operation ends with its own completion event; the connection is not touched (A20) */
static plctag_error_code_t abort_locked(int32_t id)
{
    tag_t *t = find_locked(id);

    if(!t) { return PLCTAG_ERR_NOT_FOUND; }

    if(t->op) { op_end_locked(t, PLCTAG_ERR_ABORT); }

    return PLCTAG_STATUS_OK;
}


/* nothing can follow DESTROYED (R6): the tag is gone at once */
static void destroy_locked(tag_t *t)
{
    if(t->op) { op_end_locked(t, PLCTAG_ERR_ABORT); }

    unlink_locked(t);
    push_destroyed_locked(t);
    tag_free(t);
    cond_broadcast(&lib.cv);
}


static void tag_free(tag_t *t)
{
    bytes_free(t->attrs);
    bytes_free(t->data);
    bytes_free(t->write_buf);
    bytes_free(t->type);
    mem_free(t);
}


static plctag_error_code_t tag_read_bytes(int32_t id, int32_t offset, uint8_t *buf, int32_t n)
{
    plctag_error_code_t rc = PLCTAG_ERR_MUTEX_LOCK;
    tag_t *t = NULL;

    critical_block(&lib.mu) {
        t = find_locked(id);
        if(!t) {
            rc = PLCTAG_ERR_NOT_FOUND;
            break;
        }

        if(!bytes_check(t->data, offset, n)) {
            rc = PLCTAG_ERR_OUT_OF_BOUNDS;
            break;
        }

        memcpy(buf, t->data->data + offset, (size_t)n);
        rc = PLCTAG_STATUS_OK;
    } else {
        pdebug(DEBUG_ERROR, id, "Unable to take the library lock.");
    }

    return rc;
}


static plctag_error_code_t tag_write_bytes(int32_t id, int32_t offset, const uint8_t *buf, int32_t n)
{
    plctag_error_code_t rc = PLCTAG_ERR_MUTEX_LOCK;
    tag_t *t = NULL;

    critical_block(&lib.mu) {
        t = find_locked(id);
        if(!t) {
            rc = PLCTAG_ERR_NOT_FOUND;
            break;
        }

        if(!bytes_check(t->data, offset, n)) {
            rc = PLCTAG_ERR_OUT_OF_BOUNDS;
            break;
        }

        memcpy(t->data->data + offset, buf, (size_t)n);
        rc = PLCTAG_STATUS_OK;
    } else {
        pdebug(DEBUG_ERROR, id, "Unable to take the library lock.");
    }

    return rc;
}


/* n little-endian bytes at offset, as ControlLogix stores them */
static plctag_error_code_t get_le(int32_t id, int32_t offset, int32_t n, uint64_t *out)
{
    uint8_t buf[8] = {0};
    plctag_error_code_t rc = tag_read_bytes(id, offset, buf, n);

    *out = 0;

    if(rc != PLCTAG_STATUS_OK) { return rc; }

    byte_slice_read_uint(byte_slice_make(buf, n), n, false, out);

    return PLCTAG_STATUS_OK;
}


static int32_t set_le(int32_t id, int32_t offset, int32_t n, uint64_t val)
{
    uint8_t buf[8] = {0};

    byte_slice_write_uint(byte_slice_make(buf, n), n, false, val);

    return tag_write_bytes(id, offset, buf, n);
}


/*
 * Create, read and write (A1, A18, A19).
 */

/* the one timeout check (A1): negative is bad; a wait on a library thread could wait on itself (R9) */
static plctag_error_code_t check_timeout(int32_t timeout)
{
    if(timeout < 0) { return PLCTAG_ERR_BAD_PARAM; }

    if(timeout > 0 && on_lib_thread) { return PLCTAG_ERR_NOT_ALLOWED; }

    return PLCTAG_STATUS_OK;
}


/* A18: everything that can fail runs before anything is linked, so linking needs no rollback */
static int32_t create_impl(const char *attrs, tag_callback_t fn, void *userdata, int32_t timeout)
{
    int32_t result = PLCTAG_ERR_MUTEX_LOCK;
    int32_t id = 0;
    int64_t level = 0;
    uint64_t my_op_id = 0;
    tag_t *t = NULL;
    struct conn_t *c_new = NULL;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    if(!attrs) { return PLCTAG_ERR_NULL_PTR; }

    rc = check_timeout(timeout);
    if(rc == PLCTAG_STATUS_OK) { rc = attr_check(attrs); }
    if(rc == PLCTAG_STATUS_OK) { rc = cip_attr_check(attrs); }
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_WARN, 0, "Create refused, error %s.", plc_tag_decode_error(rc));
        return rc;
    }

    /* debug= in a tag string sets the library's level; attr_check() passed it, so it is 0 to 5 */
    if(attr_present(attrs, ATTR_DEBUG) && attr_get_int(attrs, ATTR_DEBUG, &level) == PLCTAG_STATUS_OK) {
        debug_set_level((int32_t)level);
    }

    t = (tag_t *)mem_alloc(sizeof(tag_t));
    c_new = conn_new();
    if(t) { t->attrs = bytes_from_str(attrs); }

    if(!t || !t->attrs || !c_new) {
        if(t) { tag_free(t); }
        conn_free(c_new);
        return PLCTAG_ERR_NO_MEM;
    }

    critical_block(&lib.mu) {
        if(lib.state == LIB_STOPPED) {
            rc = start_locked();
            if(rc != PLCTAG_STATUS_OK) {
                result = rc;
                break;
            }
        }

        if(lib.state != LIB_RUNNING) {
            result = PLCTAG_ERR_NOT_ALLOWED;
            break;
        }

        if(tag_count_locked() >= MVP_MAX_TAGS) {
            result = PLCTAG_ERR_NO_RESOURCES;
            break;
        }

        /* publish: from here the tag is the list's, and t is not used again */
        t->conn = conn_get_locked(attrs, &c_new);
        t->ops = &cip_tag_ops;
        t->id = next_id_locked();
        id = t->id;
        link_locked(t);
        op_start_locked(t, t->ops->create);
        my_op_id = t->op_id;

        if(timeout == 0) {
            t->fn = fn;
            t->userdata = userdata;
            t = NULL;
            result = id;
            break;
        }

        t = NULL;

        rc = wait_op_locked(id, my_op_id, timeout, cond_wait_ms);

        /* a sync create sets fn only once it has succeeded, so a failed one never calls back */
        t = find_locked(id);
        if(!t) {
            result = PLCTAG_ERR_ABORT;
        } else if(rc != PLCTAG_STATUS_OK) {
            destroy_locked(t);
            result = rc;
        } else {
            t->fn = fn;
            t->userdata = userdata;
            push_locked(t, PLCTAG_EVENT_CREATED, PLCTAG_STATUS_OK);
            result = id;
        }

        t = NULL;
    } else {
        pdebug(DEBUG_ERROR, 0, "Unable to take the library lock.");
    }

    /* not published: a check under the lock failed */
    if(t) { tag_free(t); }
    conn_free(c_new);

    return result;
}


static int32_t op_impl(int32_t id, int32_t timeout, bool write)
{
    int32_t result = PLCTAG_ERR_MUTEX_LOCK;
    tag_t *t = NULL;
    plctag_error_code_t rc = check_timeout(timeout);

    if(rc != PLCTAG_STATUS_OK) { return rc; }

    critical_block(&lib.mu) {
        t = find_locked(id);
        if(!t) {
            result = PLCTAG_ERR_NOT_FOUND;
            break;
        }

        if(t->op) {
            result = PLCTAG_ERR_BUSY;
            break;
        }

        /* the create failed; final */
        if(!t->data) {
            result = t->last_rc;
            break;
        }

        /* the commit (R14), before WRITE_STARTED, so changes made in that callback go to the next write */
        if(write) { memcpy(t->write_buf->data, t->data->data, t->data->len); }

        op_start_locked(t, write ? t->ops->write : t->ops->read);

        if(timeout == 0) {
            result = PLCTAG_STATUS_PENDING;
            break;
        }

        result = wait_op_locked(id, t->op_id, timeout, cond_wait_ms);
    } else {
        pdebug(DEBUG_ERROR, id, "Unable to take the library lock.");
    }

    return result;
}


/* the value of a readable attribute; PLCTAG_ERR_UNSUPPORTED for any other name, NOT_FOUND for a dead ID */
static plctag_error_code_t get_attr(int32_t id, const char *name, int64_t *out)
{
    plctag_error_code_t rc = PLCTAG_ERR_MUTEX_LOCK;
    attr_id_t attr = ATTR_NONE;
    int64_t elem_count = 1;
    tag_t *t = NULL;

    *out = 0;

    if(!name) { return PLCTAG_ERR_NULL_PTR; }

    attr = attr_find(byte_slice_make((uint8_t *)(uintptr_t)name, (int32_t)strlen(name)));

    if(id == 0) {
        switch(attr) {
            case ATTR_DEBUG: *out = debug_get_level(); return PLCTAG_STATUS_OK;
            case ATTR_VERSION_MAJOR: *out = LIB_VER_MAJOR; return PLCTAG_STATUS_OK;
            case ATTR_VERSION_MINOR: *out = LIB_VER_MINOR; return PLCTAG_STATUS_OK;
            case ATTR_VERSION_PATCH: *out = LIB_VER_PATCH; return PLCTAG_STATUS_OK;
            default: return PLCTAG_ERR_UNSUPPORTED;
        }
    }

    critical_block(&lib.mu) {
        t = find_locked(id);
        if(!t) {
            rc = PLCTAG_ERR_NOT_FOUND;
            break;
        }

        /* attr_check() passed the string at create, so this cannot fail */
        attr_get_int((const char *)t->attrs->data, ATTR_ELEM_COUNT, &elem_count);

        switch(attr) {
            case ATTR_ELEM_COUNT: *out = elem_count; rc = PLCTAG_STATUS_OK; break;
            case ATTR_SIZE: *out = t->data ? t->data->len : 0; rc = PLCTAG_STATUS_OK; break;
            case ATTR_ELEM_SIZE: *out = t->data ? t->data->len / elem_count : 0; rc = PLCTAG_STATUS_OK; break;
            default: rc = PLCTAG_ERR_UNSUPPORTED; break;
        }
    } else {
        pdebug(DEBUG_ERROR, id, "Unable to take the library lock.");
    }

    return rc;
}


/*
 * Start and the library threads (A16, A23, A24).
 */

/*
 * The threads block on the lock until the caller releases it, then run while the state is RUNNING.  If the
 * callback thread fails to start, the IO thread is stopped the way shutdown does it, with no tags to destroy.
 */
static plctag_error_code_t start_locked(void)
{
    plctag_error_code_t rc = init_once_locked();

    if(rc != PLCTAG_STATUS_OK) { return rc; }

    rc = thread_start(&lib.io_thread, io_thread_main, NULL);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_ERROR, 0, "Unable to start the IO thread.");
        return PLCTAG_ERR_THREAD_CREATE;
    }

    rc = thread_start(&lib.cb_thread, cb_thread_main, NULL);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_ERROR, 0, "Unable to start the callback thread.");
        lib.state = LIB_SHUTTING_DOWN;
        cond_broadcast(&lib.cv);
        mutex_unlock(&lib.mu);
        thread_join(lib.io_thread);
        if(mutex_lock(&lib.mu) != PLCTAG_STATUS_OK) { pdebug(DEBUG_ERROR, 0, "Unable to take the library lock again."); }
        lib.state = LIB_STOPPED;
        cond_broadcast(&lib.cv);
        return PLCTAG_ERR_THREAD_CREATE;
    }

    pdebug(DEBUG_INFO, 0, "Started.");
    lib.state = LIB_RUNNING;
    cond_broadcast(&lib.cv);

    return PLCTAG_STATUS_OK;
}


static bool running_locked(void) { return lib.state == LIB_RUNNING; }


THREAD_FUNC(io_thread_main)
{
    (void)arg;

    debug_set_thread_name("io");
    on_lib_thread = true;

    critical_block(&lib.mu) {
        io_run_locked(&lib.mu, running_locked);
    } else {
        pdebug(DEBUG_ERROR, 0, "Unable to take the library lock.");
    }

    THREAD_RETURN;
}


/* A23: exits only when the ring is empty and the library is not running, so every DESTROYED is delivered */
THREAD_FUNC(cb_thread_main)
{
    cb_entry_t e;

    (void)arg;

    debug_set_thread_name("cb");
    on_lib_thread = true;

    critical_block(&lib.mu) {
        for(;;) {
            while(lib.ring_count == 0 && lib.state == LIB_RUNNING) { cond_wait_ms(&lib.cv, &lib.mu, WAIT_SLICE_MS); }

            if(!ring_pop_locked(&e)) { break; }

            lib.cb_running = e.id;
            mutex_unlock(&lib.mu);
            e.fn(e.id, e.event, e.status, e.userdata);
            if(mutex_lock(&lib.mu) != PLCTAG_STATUS_OK) { pdebug(DEBUG_ERROR, e.id, "Unable to take the library lock again."); }
            lib.cb_running = 0;
            cond_broadcast(&lib.cv);
        }
    } else {
        pdebug(DEBUG_ERROR, 0, "Unable to take the library lock.");
    }

    THREAD_RETURN;
}
