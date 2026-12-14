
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
 * knows a protocol: a tag's operations come from its tag_vtable_t (A32).
 */

#include <float.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <libplctag/lib/attr.h>
#include <libplctag/lib/encoding.h>
#include <libplctag/lib/libplctag.h>
#include <libplctag/lib/mvp_limits.h>
#include <libplctag/lib/tag.h>
#include <libplctag/lib/version.h>
#include <libplctag/protocols/cip/cip.h>
#include <libplctag/protocols/cip/cip_ops.h>
#include <libplctag/protocols/cip/io.h>
#include <libplctag/protocols/system/system.h>
#include <utils/byte_slice.h>
#include <utils/byte_buf.h>
#include <utils/debug.h>
#include <utils/native.h>


/* the reserve at the end of the ring: EVENTS_LOST and DESTROYED for each possible tag (A15) */
#define RING_RESERVE (2 * MVP_MAX_TAGS)

/* the longest single condition wait; every waiter checks its condition again after each wake (A4) */
#define WAIT_SLICE_MS (1000)

/* get_attr() width that matches either integer width */
#define ATTR_WIDTH_ANY (0)

/* the library_state values; the library starts under the lock, so STARTING is never seen (LS2) */
typedef enum {
    LIB_STOPPED = PLCTAG_LIB_STATE_STOPPED,
    LIB_RUNNING = PLCTAG_LIB_STATE_RUNNING,
    LIB_SHUTTING_DOWN = PLCTAG_LIB_STATE_SHUTTING_DOWN
} lib_state_t;


/* a string call that returns a count (encoding.h) */
typedef int32_t (*str_count_fn_t)(const enc_string_t *s, byte_slice_t data, int32_t offset);

typedef struct {
    tag_callback_t fn;               /* exactly one of fn and legacy_fn is set */
    tag_legacy_callback_t legacy_fn;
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

/* each protocol's operations, by attr_protocol_t; the one place lib.c chooses a protocol */
static const tag_vtable_t *const protocol_ops[] = {&cip_tag_ops, &cip_tag_ops, &system_tag_ops};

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
static plctag_error_code_t get_attr(int32_t id, const char *name, int32_t width, int64_t *out);
static plctag_error_code_t lib_attr(attr_id_t attr, int64_t *out);
static plctag_error_code_t tag_attr_locked(tag_t *t, attr_id_t attr, int64_t *out);
static int32_t attr_width(const attr_def_t *def);
static int32_t get_bytes(int32_t id, const char *name, uint8_t *buf, int32_t buf_len);
static int32_t register_callback(int32_t id, tag_callback_t fn, tag_legacy_callback_t legacy_fn, void *userdata);
static int32_t set_size_locked(tag_t *t, int32_t new_size);
static plctag_error_code_t string_layout_locked(tag_t *t, enc_string_t *s);
static int32_t string_count(int32_t id, int32_t offset, str_count_fn_t fn);
static plctag_error_code_t start_locked(void);
static bool running_locked(void);
THREAD_FUNC(io_thread_main);
THREAD_FUNC(cb_thread_main);
static plctag_error_code_t init_once_locked(void);
static tag_t *find_locked(int32_t id);
static void link_locked(tag_t *t);
static void unlink_locked(tag_t *t);
static int32_t next_id_locked(void);
static void op_start_locked(tag_t *t, const op_kind_t *op);
static void push_locked(tag_t *t, int32_t event, int32_t status);
static void push_destroyed_locked(tag_t *t);
static void ring_put_locked(tag_t *t, int32_t event, int32_t status);
static bool ring_pop_locked(cb_entry_t *out);
static bool ring_has_locked(int32_t id);
static void ring_drop_locked(int32_t id);
static void ring_dropped(int32_t id, int32_t event, int32_t status, void *userdata);
static size_t tag_count_locked(void);
static plctag_error_code_t wait_op_locked(int32_t id, uint64_t my_op_id, int64_t timeout_ms, cond_wait_fn_t wait);
static plctag_error_code_t abort_locked(int32_t id);
static void destroy_locked(tag_t *t);
static void tag_free(tag_t *t);
static plctag_error_code_t tag_read_bytes(int32_t id, int32_t offset, uint8_t *buf, int32_t n, attr_id_t order_attr, bool ex);
static plctag_error_code_t tag_write_bytes(int32_t id, int32_t offset, const uint8_t *buf, int32_t n, attr_id_t order_attr,
                                           bool ex);
static plctag_error_code_t get_val(int32_t id, int32_t offset, int32_t n, attr_id_t order_attr, uint64_t *out);
static int32_t set_val(int32_t id, int32_t offset, int32_t n, attr_id_t order_attr, uint64_t val);
static plctag_error_code_t ex_layout(int32_t size_bits, int32_t byte_order, int32_t *n, attr_id_t *order_attr, bool *big);
static plctag_error_code_t get_ex(int32_t id, int32_t offset, int32_t size_bits, int32_t byte_order, bool is_signed,
                                  uint64_t *out);
static plctag_error_code_t set_ex(int32_t id, int32_t offset, int32_t size_bits, int32_t byte_order, bool is_signed,
                                  uint64_t val);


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

    if(get_attr(id, attrib_name, 4, &value) != PLCTAG_STATUS_OK) { return default_value; }

    return (int32_t)value;
}


extern int64_t plc_tag_get_int64_attribute(int32_t id, const char *attrib_name, int64_t default_value)
{
    if(id < 0) { return default_value; }

    int64_t value = 0;

    return get_attr(id, attrib_name, 8, &value) == PLCTAG_STATUS_OK ? value : default_value;
}


/* the library's debug level, and a tag's size */
extern int32_t plc_tag_set_int_attribute(int32_t id, const char *attrib_name, int32_t new_value)
{
    if(id < 0) { return PLCTAG_ERR_NOT_FOUND; }

    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;
    attr_id_t attr = attr_find_str(attrib_name);
    tag_t *t = NULL;

    if(id == 0) { return attr == ATTR_DEBUG ? debug_set_level(new_value) : PLCTAG_ERR_UNSUPPORTED; }

    critical_block(&lib.mu) {
        t = find_locked(id);
        if(!t) {
            rc = PLCTAG_ERR_NOT_FOUND;
        } else if(attr == ATTR_SIZE) {
            rc = set_size_locked(t, new_value);
            if(rc >= 0) { rc = PLCTAG_STATUS_OK; }
        } else {
            rc = PLCTAG_ERR_UNSUPPORTED;
        }
    } else {
        pdebug(DEBUG_ERROR, id, "Unable to take the library lock.");
    }

    return rc;
}


/*
 * Calls outside the MVP's first scope: create from tag stays out until connections can be shared by ID.
 */

extern int32_t plc_tag_create_from_tag(int32_t src_tag_id, const char *attrib_str, tag_callback_t fn, void *userdata,
                                       int32_t timeout)
{
    if(src_tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    (void)attrib_str;
    (void)fn;
    (void)userdata;
    (void)timeout;
    return PLCTAG_ERR_NOT_IMPLEMENTED;
}


/*
 * Deprecated callback registration (A15).  One callback per tag; events raised with none are dropped.
 */

extern int32_t plc_tag_register_callback(int32_t tag_id, tag_legacy_callback_t fn)
{
    if(tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    if(!fn) { return PLCTAG_ERR_NULL_PTR; }

    return register_callback(tag_id, NULL, fn, NULL);
}


extern int32_t plc_tag_register_callback_ex(int32_t tag_id, tag_callback_t fn, void *userdata)
{
    if(tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    if(!fn) { return PLCTAG_ERR_NULL_PTR; }

    return register_callback(tag_id, fn, NULL, userdata);
}


/* R10: on return the callback is not running and is never called again; from a callback it does not wait */
extern int32_t plc_tag_unregister_callback(int32_t tag_id)
{
    if(tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;
    tag_t *t = NULL;

    critical_block(&lib.mu) {
        t = find_locked(tag_id);
        if(!t || (!t->fn && !t->legacy_fn)) {
            rc = PLCTAG_ERR_NOT_FOUND;
            break;
        }

        t->fn = NULL;
        t->legacy_fn = NULL;
        t->userdata = NULL;
        ring_drop_locked(tag_id);

        while(!on_lib_thread && lib.cb_running == tag_id) { cond_wait_ms(&lib.cv, &lib.mu, WAIT_SLICE_MS); }

        rc = PLCTAG_STATUS_OK;
    } else {
        pdebug(DEBUG_ERROR, tag_id, "Unable to take the library lock.");
    }

    return rc;
}


extern int32_t plc_tag_register_logger(void (*fn)(int32_t tag_id, int32_t debug_level, const char *message))
{
    return debug_register_logger(fn);
}


extern int32_t plc_tag_unregister_logger(void) { return debug_unregister_logger(); }


extern int32_t plc_tag_set_debug_module_level(plctag_debug_module_t module, int32_t debug_level)
{
    return debug_set_module_level((int32_t)module, debug_level);
}


extern int32_t plc_tag_get_debug_module_level(plctag_debug_module_t module) { return debug_get_module_level((int32_t)module); }


/*
 * Deprecated app lock: it excludes only other plc_tag_lock() callers; the library never takes it.
 */

extern int32_t plc_tag_lock(int32_t tag)
{
    if(tag <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    if(on_lib_thread) { return PLCTAG_ERR_NOT_ALLOWED; }

    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;
    tag_t *t = NULL;

    critical_block(&lib.mu) {
        for(;;) {
            t = find_locked(tag);
            if(!t) {
                rc = PLCTAG_ERR_NOT_FOUND;
                break;
            }

            if(!t->app_locked) {
                t->app_locked = true;
                rc = PLCTAG_STATUS_OK;
                break;
            }

            cond_wait_ms(&lib.cv, &lib.mu, WAIT_SLICE_MS);
        }
    } else {
        pdebug(DEBUG_ERROR, tag, "Unable to take the library lock.");
    }

    return rc;
}


extern int32_t plc_tag_unlock(int32_t tag)
{
    if(tag <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;
    tag_t *t = NULL;

    critical_block(&lib.mu) {
        t = find_locked(tag);
        if(!t) {
            rc = PLCTAG_ERR_NOT_FOUND;
        } else if(!t->app_locked) {
            rc = PLCTAG_ERR_MUTEX_UNLOCK;
        } else {
            t->app_locked = false;
            cond_broadcast(&lib.cv);
            rc = PLCTAG_STATUS_OK;
        }
    } else {
        pdebug(DEBUG_ERROR, tag, "Unable to take the library lock.");
    }

    return rc;
}


/* returns the previous size */
extern int32_t plc_tag_set_size(int32_t tag, int32_t new_size)
{
    if(tag <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;
    tag_t *t = NULL;

    critical_block(&lib.mu) {
        t = find_locked(tag);
        rc = t ? set_size_locked(t, new_size) : PLCTAG_ERR_NOT_FOUND;
    } else {
        pdebug(DEBUG_ERROR, tag, "Unable to take the library lock.");
    }

    return rc;
}


/* bit offset_bit of the data, as it is stored: bit 0 is the low bit of byte 0 */
extern int32_t plc_tag_get_bit(int32_t tag, int32_t offset_bit)
{
    if(tag <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    uint8_t b = 0;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    /* a negative bit goes to tag_read_bytes() as offset -1, so it sets the status as any failed getter does */
    rc = tag_read_bytes(tag, offset_bit < 0 ? -1 : offset_bit / 8, &b, 1, ATTR_NONE, false);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    return (b >> (offset_bit % 8)) & 1;
}


/* one read-modify-write under the lock, so a concurrent setter of another bit in the byte is not lost */
extern int32_t plc_tag_set_bit(int32_t tag, int32_t offset_bit, int32_t val)
{
    if(tag <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;
    uint8_t mask = 0;
    tag_t *t = NULL;

    if(offset_bit < 0) { return PLCTAG_ERR_OUT_OF_BOUNDS; }

    mask = (uint8_t)(1u << (offset_bit % 8));

    critical_block(&lib.mu) {
        t = find_locked(tag);
        if(!t) {
            rc = PLCTAG_ERR_NOT_FOUND;
            break;
        }

        if(!byte_buf_check(t->data, offset_bit / 8, 1)) {
            rc = PLCTAG_ERR_OUT_OF_BOUNDS;
            break;
        }

        if(val) {
            t->data->data[offset_bit / 8] |= mask;
        } else {
            t->data->data[offset_bit / 8] &= (uint8_t)~mask;
        }

        rc = PLCTAG_STATUS_OK;
    } else {
        pdebug(DEBUG_ERROR, tag, "Unable to take the library lock.");
    }

    return rc;
}


/*
 * Strings (A35): the layout comes from the tag's str_* attributes over its protocol's defaults.
 */

extern int32_t plc_tag_get_string(int32_t tag_id, int32_t string_start_offset, char *buffer, int32_t buffer_length)
{
    if(tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;
    enc_string_t s;
    tag_t *t = NULL;

    if(!buffer) { return PLCTAG_ERR_NULL_PTR; }

    critical_block(&lib.mu) {
        t = find_locked(tag_id);
        rc = string_layout_locked(t, &s);
        if(rc != PLCTAG_STATUS_OK) { break; }

        rc = enc_str_get(&s, byte_buf_slice(t->data), string_start_offset, buffer, buffer_length);
    } else {
        pdebug(DEBUG_ERROR, tag_id, "Unable to take the library lock.");
    }

    return rc;
}


extern int32_t plc_tag_set_string(int32_t tag_id, int32_t string_start_offset, const char *string_val)
{
    if(tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;
    enc_string_t s;
    tag_t *t = NULL;

    if(!string_val) { return PLCTAG_ERR_NULL_PTR; }

    critical_block(&lib.mu) {
        t = find_locked(tag_id);
        rc = string_layout_locked(t, &s);
        if(rc != PLCTAG_STATUS_OK) { break; }

        rc = enc_str_set(&s, byte_buf_slice(t->data), string_start_offset, string_val);
    } else {
        pdebug(DEBUG_ERROR, tag_id, "Unable to take the library lock.");
    }

    return rc;
}


extern int32_t plc_tag_get_string_length(int32_t tag_id, int32_t string_start_offset)
{
    if(tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return string_count(tag_id, string_start_offset, enc_str_length);
}


extern int32_t plc_tag_get_string_capacity(int32_t tag_id, int32_t string_start_offset)
{
    if(tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return string_count(tag_id, string_start_offset, enc_str_capacity);
}


extern int32_t plc_tag_get_string_total_length(int32_t tag_id, int32_t string_start_offset)
{
    if(tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return string_count(tag_id, string_start_offset, enc_str_total_length);
}


/* the bytes copied; PLCTAG_ERR_TOO_SMALL when they do not fit */
extern int32_t plc_tag_get_byte_array_attribute(int32_t tag, const char *attrib_name, uint8_t *buffer, int32_t buffer_length)
{
    if(tag < 0) { return PLCTAG_ERR_NOT_FOUND; }

    if(!buffer || buffer_length <= 0) { return PLCTAG_ERR_BAD_PARAM; }

    return get_bytes(tag, attrib_name, buffer, buffer_length);
}


/* 4 or 8 for an integer, the byte count for a byte array */
extern int32_t plc_tag_get_attribute_size(int32_t tag, const char *attrib_name)
{
    if(tag < 0) { return PLCTAG_ERR_NOT_FOUND; }

    if(!attrib_name || !attrib_name[0]) { return PLCTAG_ERR_BAD_PARAM; }

    const attr_def_t *def = attr_def(attr_find_str(attrib_name));
    int64_t unused = 0;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    if(def && def->type == ATTR_TYPE_BYTES) { return get_bytes(tag, attrib_name, NULL, 0); }

    rc = get_attr(tag, attrib_name, ATTR_WIDTH_ANY, &unused);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    return attr_width(def);
}


/*
 * Data access (A22): tag_read_bytes() and tag_write_bytes() are the only code that touches t->data.
 */

extern uint64_t plc_tag_get_uint64(int32_t id, int32_t offset)
{
    if(id <= 0) { return UINT64_MAX; }

    uint64_t v = 0;

    return get_val(id, offset, 8, ATTR_INT64_BYTE_ORDER, &v) == PLCTAG_STATUS_OK ? v : UINT64_MAX;
}


extern int64_t plc_tag_get_int64(int32_t id, int32_t offset)
{
    if(id <= 0) { return INT64_MIN; }

    uint64_t v = 0;

    return get_val(id, offset, 8, ATTR_INT64_BYTE_ORDER, &v) == PLCTAG_STATUS_OK ? (int64_t)v : INT64_MIN;
}


extern uint32_t plc_tag_get_uint32(int32_t id, int32_t offset)
{
    if(id <= 0) { return UINT32_MAX; }

    uint64_t v = 0;

    return get_val(id, offset, 4, ATTR_INT32_BYTE_ORDER, &v) == PLCTAG_STATUS_OK ? (uint32_t)v : UINT32_MAX;
}


extern int32_t plc_tag_get_int32(int32_t id, int32_t offset)
{
    if(id <= 0) { return INT32_MIN; }

    uint64_t v = 0;

    return get_val(id, offset, 4, ATTR_INT32_BYTE_ORDER, &v) == PLCTAG_STATUS_OK ? (int32_t)(uint32_t)v : INT32_MIN;
}


extern uint16_t plc_tag_get_uint16(int32_t id, int32_t offset)
{
    if(id <= 0) { return UINT16_MAX; }

    uint64_t v = 0;

    return get_val(id, offset, 2, ATTR_INT16_BYTE_ORDER, &v) == PLCTAG_STATUS_OK ? (uint16_t)v : UINT16_MAX;
}


extern int16_t plc_tag_get_int16(int32_t id, int32_t offset)
{
    if(id <= 0) { return INT16_MIN; }

    uint64_t v = 0;

    return get_val(id, offset, 2, ATTR_INT16_BYTE_ORDER, &v) == PLCTAG_STATUS_OK ? (int16_t)(uint16_t)v : INT16_MIN;
}


extern uint8_t plc_tag_get_uint8(int32_t id, int32_t offset)
{
    if(id <= 0) { return UINT8_MAX; }

    uint64_t v = 0;

    return get_val(id, offset, 1, ATTR_NONE, &v) == PLCTAG_STATUS_OK ? (uint8_t)v : UINT8_MAX;
}


extern int8_t plc_tag_get_int8(int32_t id, int32_t offset)
{
    if(id <= 0) { return INT8_MIN; }

    uint64_t v = 0;

    return get_val(id, offset, 1, ATTR_NONE, &v) == PLCTAG_STATUS_OK ? (int8_t)(uint8_t)v : INT8_MIN;
}


/* the release library's error value for the float getters */
extern double plc_tag_get_float64(int32_t id, int32_t offset)
{
    if(id <= 0) { return DBL_MIN; }

    uint64_t v = 0;
    double d = DBL_MIN;

    if(get_val(id, offset, 8, ATTR_FLOAT64_BYTE_ORDER, &v) == PLCTAG_STATUS_OK) { memcpy(&d, &v, sizeof(d)); }

    return d;
}


extern float plc_tag_get_float32(int32_t id, int32_t offset)
{
    if(id <= 0) { return FLT_MIN; }

    uint64_t v = 0;
    uint32_t bits = 0;
    float f = FLT_MIN;

    if(get_val(id, offset, 4, ATTR_FLOAT32_BYTE_ORDER, &v) == PLCTAG_STATUS_OK) {
        bits = (uint32_t)v;
        memcpy(&f, &bits, sizeof(f));
    }

    return f;
}


extern int32_t plc_tag_set_uint64(int32_t id, int32_t offset, uint64_t val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return set_val(id, offset, 8, ATTR_INT64_BYTE_ORDER, val);
}


extern int32_t plc_tag_set_int64(int32_t id, int32_t offset, int64_t val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return set_val(id, offset, 8, ATTR_INT64_BYTE_ORDER, (uint64_t)val);
}


extern int32_t plc_tag_set_uint32(int32_t id, int32_t offset, uint32_t val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return set_val(id, offset, 4, ATTR_INT32_BYTE_ORDER, val);
}


extern int32_t plc_tag_set_int32(int32_t id, int32_t offset, int32_t val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return set_val(id, offset, 4, ATTR_INT32_BYTE_ORDER, (uint32_t)val);
}


extern int32_t plc_tag_set_uint16(int32_t id, int32_t offset, uint16_t val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return set_val(id, offset, 2, ATTR_INT16_BYTE_ORDER, val);
}


extern int32_t plc_tag_set_int16(int32_t id, int32_t offset, int16_t val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return set_val(id, offset, 2, ATTR_INT16_BYTE_ORDER, (uint16_t)val);
}


extern int32_t plc_tag_set_uint8(int32_t id, int32_t offset, uint8_t val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return set_val(id, offset, 1, ATTR_NONE, val);
}


extern int32_t plc_tag_set_int8(int32_t id, int32_t offset, int8_t val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return set_val(id, offset, 1, ATTR_NONE, (uint8_t)val);
}


extern int32_t plc_tag_set_float64(int32_t id, int32_t offset, double val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    uint64_t bits = 0;

    memcpy(&bits, &val, sizeof(bits));

    return set_val(id, offset, 8, ATTR_FLOAT64_BYTE_ORDER, bits);
}


extern int32_t plc_tag_set_float32(int32_t id, int32_t offset, float val)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    uint32_t bits = 0;

    memcpy(&bits, &val, sizeof(bits));

    return set_val(id, offset, 4, ATTR_FLOAT32_BYTE_ORDER, bits);
}


extern int32_t plc_tag_get_raw_bytes(int32_t id, int32_t offset, uint8_t *buffer, int32_t buffer_length)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    if(!buffer) { return PLCTAG_ERR_NULL_PTR; }

    if(buffer_length == 0) { return PLCTAG_ERR_BAD_PARAM; }

    return tag_read_bytes(id, offset, buffer, buffer_length, ATTR_NONE, false);
}


extern int32_t plc_tag_set_raw_bytes(int32_t id, int32_t offset, uint8_t *buffer, int32_t buffer_length)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    if(!buffer) { return PLCTAG_ERR_NULL_PTR; }

    if(buffer_length == 0) { return PLCTAG_ERR_BAD_PARAM; }

    return tag_write_bytes(id, offset, buffer, buffer_length, ATTR_NONE, false);
}


extern int32_t plc_tag_get_uint_ex(int32_t id, int32_t offset, int32_t size_bits, int32_t byte_order, uint64_t *value)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    if(!value) { return PLCTAG_ERR_NULL_PTR; }

    return get_ex(id, offset, size_bits, byte_order, false, value);
}


extern int32_t plc_tag_get_int_ex(int32_t id, int32_t offset, int32_t size_bits, int32_t byte_order, int64_t *value)
{
    plctag_error_code_t rc = PLCTAG_STATUS_OK;
    uint64_t v = 0;

    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    if(!value) { return PLCTAG_ERR_NULL_PTR; }

    rc = get_ex(id, offset, size_bits, byte_order, true, &v);
    if(rc == PLCTAG_STATUS_OK) { *value = (int64_t)v; }

    return rc;
}


extern int32_t plc_tag_set_uint_ex(int32_t id, int32_t offset, int32_t size_bits, int32_t byte_order, uint64_t value)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return set_ex(id, offset, size_bits, byte_order, false, value);
}


extern int32_t plc_tag_set_int_ex(int32_t id, int32_t offset, int32_t size_bits, int32_t byte_order, int64_t value)
{
    if(id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    return set_ex(id, offset, size_bits, byte_order, true, (uint64_t)value);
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

    lib.next_id = (int32_t)random_u64(INT32_MAX) + 1;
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

static void op_start_locked(tag_t *t, const op_kind_t *op)
{
    t->op = op;
    lib.next_op_id++;
    t->op_id = lib.next_op_id;

    if(op->started_event) { push_locked(t, op->started_event, PLCTAG_STATUS_OK); }

    if(op->run) { op_end_locked(t, op->run(t)); }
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

    if(!t->fn && !t->legacy_fn) { return; }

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
    if(!t->fn && !t->legacy_fn) { return; }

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
    e->legacy_fn = t->legacy_fn;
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


/* the entries of a callback just unregistered call nothing; DESTROYED entries belong to tags already gone */
static void ring_drop_locked(int32_t id)
{
    cb_entry_t *e = NULL;

    for(size_t i = 0; i < lib.ring_count; i++) {
        e = &lib.ring[(lib.ring_head + i) % MVP_RING_SIZE];
        if(e->id == id && e->event != PLCTAG_EVENT_DESTROYED) {
            e->fn = ring_dropped;
            e->legacy_fn = NULL;
            e->userdata = NULL;
        }
    }
}


static void ring_dropped(int32_t id, int32_t event, int32_t status, void *userdata)
{
    (void)id;
    (void)event;
    (void)status;
    (void)userdata;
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


/* the operation ends with its own completion event; ABORTED is never sent; the connection is not touched (A20) */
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
    byte_buf_free(t->attrs);
    byte_buf_free(t->data);
    byte_buf_free(t->write_buf);
    byte_buf_free(t->type);
    mem_free(t);
}


/*
 * n bytes at offset, in the order of order_attr (A35): buf holds a value's bytes least significant first.  With
 * ATTR_NONE the bytes are copied as they are.
 */
static plctag_error_code_t tag_read_bytes(int32_t id, int32_t offset, uint8_t *buf, int32_t n, attr_id_t order_attr, bool ex)
{
    plctag_error_code_t rc = PLCTAG_ERR_MUTEX_LOCK;
    uint8_t order[ENC_ORDER_MAX];
    tag_t *t = NULL;

    critical_block(&lib.mu) {
        t = find_locked(id);
        if(!t) {
            rc = PLCTAG_ERR_NOT_FOUND;
            break;
        }

        /* an _ex accessor returns its own status and leaves the tag's alone */
        if(ex && t->op) {
            rc = PLCTAG_ERR_BUSY;
            break;
        }

        /*
         * A getter returns a value, so its status is only in plc_tag_status(): every getter on a created, idle tag
         * sets it.  An operation or create in flight, or a failed create, keeps its own status.
         */
        if(!byte_buf_check(t->data, offset, n)) {
            rc = PLCTAG_ERR_OUT_OF_BOUNDS;
            if(!ex && t->data && !t->op) { t->last_rc = rc; }
            break;
        }

        if(order_attr == ATTR_NONE) {
            memcpy(buf, t->data->data + offset, (size_t)n);
        } else {
            enc_order((const char *)t->attrs->data, t->ops->defaults, order_attr, n, order);
            for(int32_t i = 0; i < n; i++) { buf[i] = t->data->data[offset + order[i]]; }
        }

        rc = PLCTAG_STATUS_OK;
        if(!ex && !t->op) { t->last_rc = rc; }
    } else {
        pdebug(DEBUG_ERROR, id, "Unable to take the library lock.");
    }

    return rc;
}


static plctag_error_code_t tag_write_bytes(int32_t id, int32_t offset, const uint8_t *buf, int32_t n, attr_id_t order_attr,
                                           bool ex)
{
    plctag_error_code_t rc = PLCTAG_ERR_MUTEX_LOCK;
    uint8_t order[ENC_ORDER_MAX];
    tag_t *t = NULL;

    critical_block(&lib.mu) {
        t = find_locked(id);
        if(!t) {
            rc = PLCTAG_ERR_NOT_FOUND;
            break;
        }

        /* an _ex accessor returns its own status and leaves the tag's alone */
        if(ex && t->op) {
            rc = PLCTAG_ERR_BUSY;
            break;
        }

        if(!byte_buf_check(t->data, offset, n)) {
            rc = PLCTAG_ERR_OUT_OF_BOUNDS;
            break;
        }

        if(order_attr == ATTR_NONE) {
            memcpy(t->data->data + offset, buf, (size_t)n);
        } else {
            enc_order((const char *)t->attrs->data, t->ops->defaults, order_attr, n, order);
            for(int32_t i = 0; i < n; i++) { t->data->data[offset + order[i]] = buf[i]; }
        }

        rc = PLCTAG_STATUS_OK;
    } else {
        pdebug(DEBUG_ERROR, id, "Unable to take the library lock.");
    }

    return rc;
}


static plctag_error_code_t get_val(int32_t id, int32_t offset, int32_t n, attr_id_t order_attr, uint64_t *out)
{
    uint8_t buf[8] = {0};
    plctag_error_code_t rc = tag_read_bytes(id, offset, buf, n, order_attr, false);

    *out = 0;

    if(rc != PLCTAG_STATUS_OK) { return rc; }

    byte_slice_read_uint(byte_slice_make(buf, n), n, false, out);

    return PLCTAG_STATUS_OK;
}


static int32_t set_val(int32_t id, int32_t offset, int32_t n, attr_id_t order_attr, uint64_t val)
{
    uint8_t buf[8] = {0};

    byte_slice_write_uint(byte_slice_make(buf, n), n, false, val);

    return tag_write_bytes(id, offset, buf, n, order_attr, false);
}


/* the byte count and order of an _ex accessor; with BIG the bytes are copied as they are and read big-endian */
static plctag_error_code_t ex_layout(int32_t size_bits, int32_t byte_order, int32_t *n, attr_id_t *order_attr, bool *big)
{
    if(size_bits == 8) {
        *order_attr = ATTR_NONE;
    } else if(size_bits == 16) {
        *order_attr = ATTR_INT16_BYTE_ORDER;
    } else if(size_bits == 32) {
        *order_attr = ATTR_INT32_BYTE_ORDER;
    } else if(size_bits == 64) {
        *order_attr = ATTR_INT64_BYTE_ORDER;
    } else {
        return PLCTAG_ERR_BAD_PARAM;
    }

    if(byte_order < PLCTAG_BYTE_ORDER_TAG || byte_order > PLCTAG_BYTE_ORDER_BIG) { return PLCTAG_ERR_BAD_PARAM; }

    if(byte_order != PLCTAG_BYTE_ORDER_TAG) { *order_attr = ATTR_NONE; }

    *n = size_bits / 8;
    *big = (byte_order == PLCTAG_BYTE_ORDER_BIG);

    return PLCTAG_STATUS_OK;
}


/* a signed value is sign-extended to 64 bits */
static plctag_error_code_t get_ex(int32_t id, int32_t offset, int32_t size_bits, int32_t byte_order, bool is_signed,
                                  uint64_t *out)
{
    uint8_t buf[8] = {0};
    int32_t n = 0;
    attr_id_t order_attr = ATTR_NONE;
    bool big = false;
    uint64_t v = 0;
    plctag_error_code_t rc = ex_layout(size_bits, byte_order, &n, &order_attr, &big);

    if(rc != PLCTAG_STATUS_OK) { return rc; }

    rc = tag_read_bytes(id, offset, buf, n, order_attr, true);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    byte_slice_read_uint(byte_slice_make(buf, n), n, big, &v);

    if(is_signed && size_bits < 64 && ((v >> (size_bits - 1)) & 1)) { v |= UINT64_MAX << size_bits; }

    *out = v;

    return PLCTAG_STATUS_OK;
}


/* val must fit in size_bits: unsigned, or a signed value as two's complement */
static plctag_error_code_t set_ex(int32_t id, int32_t offset, int32_t size_bits, int32_t byte_order, bool is_signed,
                                  uint64_t val)
{
    uint8_t buf[8] = {0};
    int32_t n = 0;
    attr_id_t order_attr = ATTR_NONE;
    bool big = false;
    int64_t limit = 0;
    plctag_error_code_t rc = ex_layout(size_bits, byte_order, &n, &order_attr, &big);

    if(rc != PLCTAG_STATUS_OK) { return rc; }

    if(size_bits < 64) {
        limit = INT64_C(1) << (size_bits - 1);
        if(is_signed && ((int64_t)val < -limit || (int64_t)val >= limit)) { return PLCTAG_ERR_TOO_LARGE; }
        if(!is_signed && (val >> size_bits) != 0) { return PLCTAG_ERR_TOO_LARGE; }
    }

    byte_slice_write_uint(byte_slice_make(buf, n), n, big, val);

    return tag_write_bytes(id, offset, buf, n, order_attr, true);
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
    int64_t protocol = 0;
    uint64_t my_op_id = 0;
    const tag_vtable_t *ops = NULL;
    tag_t *t = NULL;
    struct conn_t *c_new = NULL;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    if(!attrs) { return PLCTAG_ERR_NULL_PTR; }

    rc = check_timeout(timeout);
    if(rc == PLCTAG_STATUS_OK) { rc = attr_check(attrs); }
    if(rc == PLCTAG_STATUS_OK) {
        /* attr_check() passed protocol, so it is one of the choices */
        (void)attr_get_int(attrs, ATTR_PROTOCOL, &protocol);
        ops = protocol_ops[protocol];
        rc = ops->attr_check(attrs);
    }
    if(rc == PLCTAG_STATUS_OK) { rc = enc_check(attrs, ops->defaults); }
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_WARN, 0, "Create refused, error %s.", plc_tag_decode_error(rc));
        return rc;
    }

    /* debug= in a tag string sets the library's level; attr_check() passed it, so it is 0 to 5 */
    if(attr_present(attrs, ATTR_DEBUG) && attr_get_int(attrs, ATTR_DEBUG, &level) == PLCTAG_STATUS_OK) {
        debug_set_level((int32_t)level);
    }

    t = (tag_t *)mem_alloc(sizeof(tag_t));
    if(ops->needs_conn) { c_new = conn_new(); }
    if(t) { t->attrs = byte_buf_from_str(attrs); }

    if(!t || !t->attrs || (ops->needs_conn && !c_new)) {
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
        t->conn = ops->needs_conn ? conn_get_locked(attrs, &c_new) : NULL;
        t->ops = ops;
        t->id = next_id_locked();
        id = t->id;

        /* before the create starts: a local create ends inside op_start_locked() with CREATED */
        if(timeout == 0) {
            t->fn = fn;
            t->userdata = userdata;
        }

        link_locked(t);
        op_start_locked(t, t->ops->create);
        my_op_id = t->op_id;

        if(timeout == 0) {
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


/*
 * Attributes (A28).  An integer attribute has the width its range needs; each integer getter refuses the other
 * width (R17).
 */

static int32_t attr_width(const attr_def_t *def) { return def->max > INT32_MAX ? 8 : 4; }


/* a readable integer attribute of the width asked; PLCTAG_ERR_UNSUPPORTED for any other, NOT_FOUND for a dead ID */
static plctag_error_code_t get_attr(int32_t id, const char *name, int32_t width, int64_t *out)
{
    plctag_error_code_t rc = PLCTAG_ERR_MUTEX_LOCK;
    attr_id_t attr = attr_find_str(name);
    const attr_def_t *def = attr_def(attr);
    tag_t *t = NULL;

    *out = 0;

    if(!name) { return PLCTAG_ERR_NULL_PTR; }

    if(!def || def->type != ATTR_TYPE_INT || !(def->flags & ATTR_READABLE) || (id == 0) != ((def->flags & ATTR_LIBRARY) != 0)) {
        return PLCTAG_ERR_UNSUPPORTED;
    }

    if(width != ATTR_WIDTH_ANY && width != attr_width(def)) { return PLCTAG_ERR_UNSUPPORTED; }

    if(id == 0 && attr != ATTR_LIBRARY_STATE) { return lib_attr(attr, out); }

    critical_block(&lib.mu) {
        if(id == 0) {
            *out = lib.state;
            rc = PLCTAG_STATUS_OK;
            break;
        }

        t = find_locked(id);
        rc = t ? tag_attr_locked(t, attr, out) : PLCTAG_ERR_NOT_FOUND;
    } else {
        pdebug(DEBUG_ERROR, id, "Unable to take the library lock.");
    }

    return rc;
}


/* the library attributes that need no lock */
static plctag_error_code_t lib_attr(attr_id_t attr, int64_t *out)
{
    switch(attr) {
        case ATTR_DEBUG: *out = debug_get_level(); return PLCTAG_STATUS_OK;
        case ATTR_VERSION_MAJOR: *out = LIB_VER_MAJOR; return PLCTAG_STATUS_OK;
        case ATTR_VERSION_MINOR: *out = LIB_VER_MINOR; return PLCTAG_STATUS_OK;
        case ATTR_VERSION_PATCH: *out = LIB_VER_PATCH; return PLCTAG_STATUS_OK;
        default: return PLCTAG_ERR_UNSUPPORTED;
    }
}


/* derived from the tag's data and strings; any other readable integer is in the strings (A28, A35) */
static plctag_error_code_t tag_attr_locked(tag_t *t, attr_id_t attr, int64_t *out)
{
    const char *attrs = (const char *)t->attrs->data;
    int64_t elem_count = 1;

    /* attr_check() passed the string at create, so this cannot fail */
    (void)attr_get_int(attrs, ATTR_ELEM_COUNT, &elem_count);

    switch(attr) {
        case ATTR_SIZE: *out = t->data ? t->data->len : 0; break;
        case ATTR_ELEM_SIZE: *out = t->data ? t->data->len / elem_count : 0; break;
        case ATTR_RAW_TAG_TYPE_BYTES_LENGTH: *out = t->type ? t->type->len : 0; break;
        default: *out = enc_get_int(attrs, t->ops->defaults, attr); break;
    }

    return PLCTAG_STATUS_OK;
}


/*
 * A byte array attribute: the bytes copied into buf, or with buf NULL its size.  raw_tag_type_bytes is the only
 * one: the type from the create read, empty until the create has read it.
 */
static int32_t get_bytes(int32_t id, const char *name, uint8_t *buf, int32_t buf_len)
{
    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;
    const attr_def_t *def = attr_def(attr_find_str(name));
    tag_t *t = NULL;
    int32_t len = 0;

    if(!def || def->type != ATTR_TYPE_BYTES || !(def->flags & ATTR_READABLE) || id == 0) { return PLCTAG_ERR_UNSUPPORTED; }

    critical_block(&lib.mu) {
        t = find_locked(id);
        if(!t) {
            rc = PLCTAG_ERR_NOT_FOUND;
            break;
        }

        len = t->type ? (int32_t)t->type->len : 0;

        if(!buf) {
            rc = len;
        } else if(buf_len < len) {
            rc = PLCTAG_ERR_TOO_SMALL;
        } else {
            if(len > 0) { memcpy(buf, t->type->data, (size_t)len); }
            rc = len;
        }
    } else {
        pdebug(DEBUG_ERROR, id, "Unable to take the library lock.");
    }

    return rc;
}


/*
 * Deprecated calls' helpers.
 */

static int32_t register_callback(int32_t id, tag_callback_t fn, tag_legacy_callback_t legacy_fn, void *userdata)
{
    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;
    tag_t *t = NULL;

    critical_block(&lib.mu) {
        t = find_locked(id);
        if(!t) {
            rc = PLCTAG_ERR_NOT_FOUND;
        } else if(t->fn || t->legacy_fn) {
            rc = PLCTAG_ERR_DUPLICATE;
        } else {
            t->fn = fn;
            t->legacy_fn = legacy_fn;
            t->userdata = userdata;
            rc = PLCTAG_STATUS_OK;
        }
    } else {
        pdebug(DEBUG_ERROR, id, "Unable to take the library lock.");
    }

    return rc;
}


/* the previous size; new buffers are made before the old ones are freed, so a failure changes nothing (A18) */
static int32_t set_size_locked(tag_t *t, int32_t new_size)
{
    byte_buf_t *data = NULL;
    byte_buf_t *write_buf = NULL;
    int32_t old_size = 0;

    if(new_size < 0) { return PLCTAG_ERR_BAD_PARAM; }

    if(t->op) { return PLCTAG_ERR_BUSY; }

    /* the create failed; final */
    if(!t->data) { return t->last_rc; }

    if(t->ops->fixed_size) { return PLCTAG_ERR_UNSUPPORTED; }

    data = byte_buf_alloc((size_t)new_size);
    write_buf = byte_buf_alloc((size_t)new_size);
    if(!data || !write_buf) {
        byte_buf_free(data);
        byte_buf_free(write_buf);
        return PLCTAG_ERR_NO_MEM;
    }

    old_size = (int32_t)t->data->len;
    memcpy(data->data, t->data->data, (size_t)(old_size < new_size ? old_size : new_size));

    byte_buf_free(t->data);
    byte_buf_free(t->write_buf);
    t->data = data;
    t->write_buf = write_buf;

    return old_size;
}


/* the tag's string layout; PLCTAG_ERR_NO_DATA before its create has filled the data */
static plctag_error_code_t string_layout_locked(tag_t *t, enc_string_t *s)
{
    if(!t) { return PLCTAG_ERR_NOT_FOUND; }

    if(!t->data) { return PLCTAG_ERR_NO_DATA; }

    enc_string((const char *)t->attrs->data, t->ops->defaults, s);

    return PLCTAG_STATUS_OK;
}


static int32_t string_count(int32_t id, int32_t offset, str_count_fn_t fn)
{
    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;
    enc_string_t s;
    tag_t *t = NULL;

    critical_block(&lib.mu) {
        t = find_locked(id);
        rc = string_layout_locked(t, &s);
        if(rc != PLCTAG_STATUS_OK) { break; }

        rc = fn(&s, byte_buf_slice(t->data), offset);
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
            if(e.legacy_fn) {
                e.legacy_fn(e.id, e.event, e.status);
            } else {
                e.fn(e.id, e.event, e.status, e.userdata);
            }
            if(mutex_lock(&lib.mu) != PLCTAG_STATUS_OK) { pdebug(DEBUG_ERROR, e.id, "Unable to take the library lock again."); }
            lib.cb_running = 0;
            cond_broadcast(&lib.cv);
        }
    } else {
        pdebug(DEBUG_ERROR, 0, "Unable to take the library lock.");
    }

    THREAD_RETURN;
}
