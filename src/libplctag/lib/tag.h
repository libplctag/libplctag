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


#pragma once


#include <libplctag/lib/libplctag.h>
#include <platform.h>
#include <utils/atomic_utils.h>
#include <utils/attr.h>
#include <utils/debug.h>


typedef struct plc_tag_t *plc_tag_p;

/* Opaque handle to the library-scoped instance (tag hashtable, its lookup mutex,
 * and the tag tickler thread/condvar). Full definition lives in lib.c. A tag holds
 * a reference for its whole lifetime (see plc_tag_create_impl()/each protocol
 * destructor), so any code reachable from a valid plc_tag_p may use
 * tag->instance->tags / tag->instance->tag_lookup_mutex directly: those objects
 * cannot be destroyed while a tag referencing them still exists. */
typedef struct lib_instance_t *lib_instance_p;

typedef int (*tag_vtable_func)(plc_tag_p tag);

/* a protocol's tag constructor.  src_tag is set by plc_tag_create_from_tag(). */
typedef plc_tag_p (*tag_create_function)(attr attributes,
                                         void (*tag_callback_func)(int32_t tag_id, int event, int status, void *userdata),
                                         void *userdata, plc_tag_p src_tag);

/*
 * Runtime attribute descriptors.  The core and each protocol publish a NULL-name-terminated
 * table.  Lookup is by name; the entry's type selects the live union branch.
 *
 * A NULL accessor is the permission: NULL setter is read-only, NULL getter is write-only,
 * both NULL suppresses the core entry of that name for that protocol.  Create-time-only
 * values are not in these tables.
 */

typedef enum {
    ATTR_TYPE_INT,
    ATTR_TYPE_BYTES,

    /* ATTR_TYPE_BYTES holding NUL-terminated text.  The reported size includes the terminator. */
    ATTR_TYPE_STRING,

    /* a 64-bit integer, read with plc_tag_get_int64_attribute() through get_int64. */
    ATTR_TYPE_INT64
} attr_val_type_t;

typedef struct attr_def_t attr_def_t;

struct attr_def_t {
    const char *name;
    attr_val_type_t type;
    const char *description; /* source for the generated documentation table */

    union {
        int32_t (*get_int)(plc_tag_p tag, int32_t *result);
        int32_t (*get_int64)(plc_tag_p tag, int64_t *result);
        int32_t (*get_bytes)(plc_tag_p tag, uint8_t *buffer, int32_t buffer_length);
    };

    union {
        int32_t (*set_int)(plc_tag_p tag, int32_t value);
        int32_t (*set_bytes)(plc_tag_p tag, const uint8_t *buffer, int32_t buffer_length);
    };

    /* ATTR_TYPE_BYTES only: the current length of the value in bytes.  An ATTR_TYPE_INT
     * entry leaves this NULL and the core reports the width of an integer. */
    int32_t (*get_bytes_size)(plc_tag_p tag);
};

/* Resolve a name against the tag's protocol table first, then the core table.
 * Returns NULL when neither table carries it. */
extern const attr_def_t *attr_find(plc_tag_p tag, const char *name);

/* Resolve a name against the library-scope table, used when the tag id is zero.  Those
 * accessors take a NULL tag. */
extern const attr_def_t *attr_find_lib(const char *name);

/* The most data the application or a PLC can put in a tag. */
#define MAX_TAG_DATA_SIZE (8 * 1024 * 1024)

/* Resize the tag's data buffer.  The caller holds tag->api_mutex.  PLCTAG_ERR_BAD_PARAM for a negative size,
 * PLCTAG_ERR_TOO_LARGE above MAX_TAG_DATA_SIZE, PLCTAG_ERR_BUSY while a read or write is in flight. */
extern int32_t tag_set_size_unsafe(plc_tag_p tag, int32_t new_size);

/* Turn off automatic reads or writes on a tag that does not support them: one with no read or write function,
 * such as an @connection tag, or whose protocol suppresses the attribute, as system tags do.  The caller holds
 * tag->api_mutex, or the tag is not published yet. */
extern void tag_drop_unsupported_auto_sync_unsafe(plc_tag_p tag);

/* Helpers for an ATTR_TYPE_STRING accessor.  attr_copy_string() copies str and its
 * terminator into buffer and returns the number of bytes copied, or PLCTAG_ERR_TOO_SMALL.
 * attr_string_size() returns what plc_tag_get_attribute_size() should report for str. */
extern int32_t attr_copy_string(const char *str, uint8_t *buffer, int32_t buffer_length);
extern int32_t attr_string_size(const char *str);

/* Render a byte order array, e.g. {0,1,2,3}, as the "0,1,2,3" text the tag string uses. */
extern int32_t attr_copy_byte_order(const int *order, size_t order_len, uint8_t *buffer, int32_t buffer_length);
extern int32_t attr_byte_order_size(const int *order, size_t order_len);


/* we'll need to set these per protocol type. */
struct tag_vtable_t {
    tag_vtable_func abort;
    tag_vtable_func read;
    tag_vtable_func status;
    tag_vtable_func tickler;
    tag_vtable_func write;

    tag_vtable_func wake_plc;

    /*
     * Called once by plc_tag_create_impl() after every generic tag field has been
     * initialized, right before it returns. Protocols that publish the tag to their
     * own worker-thread infrastructure (e.g. Modbus's per-PLC handler thread) must
     * do so here rather than during the protocol's own tag_create_function, since
     * that runs before the generic layer finishes setting up the tag object --
     * publishing any earlier lets the worker thread observe a half-initialized tag.
     * NULL for protocols that only rely on the generic tag_tickler_func()/tag lookup
     * hashtable, since add_tag_lookup() already runs after generic setup completes.
     */
    tag_vtable_func activate;

    /*
     * Called from data-setter functions (plc_tag_set_int8 etc.) when
     * auto_sync_write_ms > 0 and the tag has just been marked dirty.
     * Called while api_mutex is held.  NULL if not implemented.
     */
    tag_vtable_func tag_data_written;

    /*
     * Called after destroy_tag_after_idle_sec changes at runtime, while api_mutex is held.
     * NULL for a protocol whose tags the generic tickler checks for idling.
     */
    tag_vtable_func idle_changed;

    /*
     * Called after auto_sync_read_ms or auto_sync_write_ms changes at runtime, while api_mutex is held.
     * NULL for a protocol whose automatic reads and writes the generic tickler starts.
     */
    tag_vtable_func auto_sync_changed;

    /* Runtime attributes this protocol publishes, NULL-name-terminated.  Consulted before
     * the core table, so a protocol can override or suppress a core attribute. */
    const attr_def_t *attribs;
};

typedef struct tag_vtable_t *tag_vtable_p;


/* Shared connection event types — used by AB, Modbus, and Omron connection tags */

typedef enum {
    TAG_CONN_EVENT_SEND_REQUEST_STARTED = 1,
    TAG_CONN_EVENT_SEND_REQUEST_COMPLETED = 2,
    TAG_CONN_EVENT_RECEIVE_RESPONSE_STARTED = 3,
    TAG_CONN_EVENT_RECEIVE_RESPONSE_COMPLETED = 4,
} tag_conn_event_type_t;

typedef struct {
    int32_t event_type; /* tag_conn_event_type_t */
    int32_t status;
} tag_conn_event_t;


/*
 * Per-tag event queue.  Raising an event only queues it; plc_tag_generic_handle_event_callbacks()
 * delivers the queue in order.  A callback that raises events, or destroys its own tag, gets them
 * delivered after it returns, by the dispatch loop that called it.
 *
 * ponytail: fixed 16 entries.  The handler dispatches every pass, so a full ring means the
 * dispatcher is starved; the push logs ERROR and drops the event.  Grow it if a real workload
 * hits that.
 */
#define TAG_EVENT_RING_SIZE (16)
#define TAG_EVENT_RING_MASK (TAG_EVENT_RING_SIZE - 1)

typedef struct {
    uint8_t event; /* PLCTAG_EVENT_*, all below 256 */
    int8_t status;
} tag_event_t;


/* byte ordering */

struct tag_byte_order_s {
    /* set if we allocated this specifically for the tag. */
    unsigned int is_allocated : 1;

    /* string type and ordering. */
    unsigned int str_is_defined : 1;
    unsigned int str_is_counted : 1;
    unsigned int str_is_fixed_length : 1;
    unsigned int str_is_zero_terminated : 1;
    unsigned int str_is_byte_swapped : 1;

    unsigned int str_pad_to_multiple_bytes;
    unsigned int str_count_word_bytes;
    unsigned int str_max_capacity;
    unsigned int str_total_length;
    unsigned int str_pad_bytes;

    int int16_order[2];
    int int32_order[4];
    int int64_order[8];

    int float32_order[4];
    int float64_order[8];
};


typedef struct tag_byte_order_s tag_byte_order_t;


typedef void (*tag_callback_func)(int32_t tag_id, int event, int status);
typedef void (*tag_extended_callback_func)(int32_t tag_id, int event, int status, void *user_data);

/*
 * The base definition of the tag structure.  This is used
 * by the protocol-specific implementations.
 *
 * The base type only has a vtable for operations.
 */

/*
 * NB: grouped by alignment, largest first, so the compiler adds no padding between fields:
 * 64-bit, then structs aligned to 8, then pointers (8 or 4 bytes by platform), then 32-bit,
 * then 8-bit, then the bitfields.  Alphabetical within a group.  atomic_bool is 4 bytes on
 * Windows; it stays with the 8-bit fields so every platform has one order.
 */

#define TAG_BASE_STRUCT                      \
    int64_t auto_sync_next_read;             \
    int64_t auto_sync_next_write;            \
    /* last read or write start, or auto-destroy change.  Under api_mutex. */ \
    int64_t last_activity_ms;                \
    int64_t read_cache_expire;               \
    int64_t read_cache_ms;                   \
    mutex_t api_mutex;                       \
    tag_byte_order_t *byte_order;            \
    tag_extended_callback_func callback;     \
    /* the tag's connection (CIP session or Modbus PLC), NULL if it has none.  The protocol's   \
     * own field holds the reference; this is a copy for plc_tag_create_from_tag(), which  \
     * passes the source tag to create_func.  Set once during create. */                   \
    void *conn;                              \
    /* the connection's statistics, on @connection tags only; NULL on other tags.  Set once    \
     * during create; lives as long as the connection the tag holds. */                          \
    struct conn_stats_t *conn_stats;         \
    tag_create_function create_func;         \
    uint8_t *data;                           \
    lib_instance_p instance;                 \
    /* the tag string while the tag is in the reuse table.  Under tag_lookup_mutex. */ \
    char *reuse_key;                         \
    cond_p tag_cond_wait;                    \
    void *userdata;                          \
    tag_vtable_p vtable;                     \
    int32_t auto_sync_read_ms;               \
    int32_t auto_sync_write_ms;              \
    int32_t bit;                             \
    int32_t connection_group_id;             \
    /* seconds without a read or write before the tickler destroys the tag; 0 = off.  Atomic: \
     * the tickler reads it without api_mutex to pick its tags. */ \
    atomic_int32_t destroy_idle_sec;         \
    /* reads and writes that have ended, and the last one's result (last_read_rc, last_write_rc), so a \
     * waiting plc_tag_read() or plc_tag_write() knows its own ended even if the next one has started. \
     * Under api_mutex. */ \
    uint32_t reads_done;                     \
    uint32_t writes_done;                    \
    int32_t size;                            \
    int32_t tag_id;                          \
    tag_event_t events[TAG_EVENT_RING_SIZE]; \
    atomic_bool abort_requested;             \
    /* Read by tag_tickler_func() under the global tag_lookup_mutex, while every other  \
     * field below is written under this tag's own per-tag api_mutex -- a different     \
     * lock domain. Packing it into the bitfield run below would race with writes to    \
     * its sibling bits sharing the same storage byte(s), so it gets its own atomic. */  \
    atomic_bool skip_tickler;                \
    /* bumped by every abort, so a caller can see an abort raised from a callback.  Under api_mutex. */ \
    uint8_t abort_count;                     \
    /* the create has ended, and how.  Under api_mutex. */ \
    bool create_done;                        \
    int8_t create_result;                    \
    /* data is part of the tag's own allocation, so it cannot be resized. */ \
    bool data_is_fixed;                      \
    /* inside the dispatch loop, so nested raises only queue.  Under api_mutex. */ \
    bool dispatching;                        \
    uint8_t event_count; /* queued */          \
    uint8_t event_head;  /* next to deliver */ \
    /* created with find_or_create_tag=1. */ \
    bool find_or_create_tag;                 \
    /* of the getters only plc_tag_get_raw_bytes() works: data is text, or there is none.  Set during create. */ \
    bool raw_bytes_only;                     \
    /* plc_tag_lock() calls not yet unlocked, and the thread that made them.  Not an OS mutex: a locked tag can \
     * be destroyed, and a locked mutex cannot.  Under api_mutex. */ \
    uint32_t ext_lock_count;                 \
    uint32_t ext_lock_owner;                 \
    int8_t last_read_rc;                     \
    int8_t last_write_rc;                    \
    int8_t status;                           \
    uint8_t allow_field_resize : 1;          \
    /* a protocol that starts its own automatic reads and writes has one running: read_in_flight and \
     * write_in_flight are not set for those. */ \
    uint8_t auto_op_in_flight : 1;           \
    /* holds PLC data, so destroy_idle_sec applies. */ \
    uint8_t can_auto_destroy : 1;            \
    /* CREATED is queued and not yet delivered. */ \
    uint8_t event_creation_complete : 1;     \
    uint8_t event_read_complete_enable : 1;  \
    uint8_t event_write_complete_enable : 1; \
    uint8_t had_created_event : 1;           \
    /* a timed create is running: events are queued, not delivered. */ \
    uint8_t hold_events : 1;                 \
    uint8_t is_bit : 1;                      \
    uint8_t read_complete : 1;               \
    uint8_t read_in_flight : 1;              \
    uint8_t tag_is_dirty : 1;                \
    uint8_t write_complete : 1;              \
    uint8_t write_in_flight : 1;             \
    /* auto_sync_write_ms started the write in flight, not plc_tag_write(). */ \
    uint8_t write_is_automatic : 1


struct plc_tag_t {
    TAG_BASE_STRUCT;
};

#define PLC_TAG_P_NULL ((plc_tag_p)0)


/* the following may need to be used where the tag is already mapped or is not yet mapped */

extern atomic_bool lib_active;

extern int lib_init(void);
extern void lib_teardown(void);

/* Acquire a reference to the current library instance, or NULL if the library is
 * not running (never started, or a shutdown has closed the gate). Safe to call
 * from any thread at any time; the caller must rc_dec() the result when done,
 * unless it is being transferred into a tag's tag->instance field (in which case
 * the tag's own destructor is the release). */
extern lib_instance_p lib_instance_acquire(void);

/* Used only by initialize_modules() (init.c): publishes the instance lib_init()
 * built (making it visible to lib_instance_acquire()) once every protocol module
 * has also initialized successfully, and only then starts the tag tickler thread.
 * The tickler must be started last -- see the design note on lib_instance_publish()
 * in lib.c for why starting it any earlier is a bug. */
extern void lib_instance_publish(void);

/* Used only by initialize_modules() on a failure path after lib_init() has already
 * succeeded (e.g. ab_init()/mb_init() failing): discards the instance
 * lib_init() built without ever publishing it. */
extern void lib_instance_discard_pending(void);

/* tags that hold PLC data; system and connection tags cannot be auto-destroyed. */
#define tag_can_auto_destroy(tag) ((tag)->can_auto_destroy)

/* zero, or at least this many seconds. */
#define TAG_AUTO_DESTROY_MIN_SEC (10)

/* the default and the bounds of the connection_max_reply_wait_ms attribute, for every protocol. */
#define CONN_MAX_REPLY_WAIT_MS (10000)
#define CONN_MAX_REPLY_WAIT_MIN_MS (100)
#define CONN_MAX_REPLY_WAIT_LIMIT_MS (300000)

extern void plc_tag_generic_tickler(plc_tag_p tag);
/* Destroy a tag that has idled past destroy_tag_after_idle_sec.  Call holding no tag or PLC lock. */
extern void plc_tag_generic_auto_destroy(plc_tag_p tag);
extern void plc_tag_generic_handle_event_callbacks(plc_tag_p tag);
extern void plc_tag_generic_handle_event_callbacks_unsafe(plc_tag_p tag);
/* Queue an event.  False only when the ring is full; with no callback the event is dropped. */
extern bool tag_event_push(plc_tag_p tag, int event, int status);
/* Queue a connection tag event; false when the ring is full so the caller retries next pass. */
extern bool tag_push_conn_event(plc_tag_p tag, int32_t event_type, int32_t status, bool io_events);
#define plc_tag_tickler_wake() plc_tag_tickler_wake_impl(__func__, __LINE__)
extern int plc_tag_tickler_wake_impl(const char *func, int line_num);
#define plc_tag_generic_wake_tag(tag) plc_tag_generic_wake_tag_impl(__func__, __LINE__, tag)
extern int plc_tag_generic_wake_tag_impl(const char *func, int line_num, plc_tag_p tag);
extern int plc_tag_generic_init_tag(plc_tag_p tag, attr attributes,
                                    void (*tag_callback_func)(int32_t tag_id, int event, int status, void *userdata),
                                    void *userdata);

static inline void tag_raise_event(plc_tag_p tag, int event, int8_t status) {
    bool create_ended_now = false;

    /*
     * CREATED, or the create read completing, ends the create, callback or not; a failure there
     * sticks.  A refusal (BUSY) of an operation tried before then is not the create's result.
     */
    if(!tag->create_done && status != PLCTAG_STATUS_PENDING && status != PLCTAG_ERR_BUSY
       && (event == PLCTAG_EVENT_CREATED || event == PLCTAG_EVENT_READ_COMPLETED)) {
        tag->create_done = true;
        tag->create_result = status;
        create_ended_now = true;
    }

    /*
     * CREATED is raised once, when the create ends, with the create's result.  Recorded even with
     * no callback, so one registered later never gets a CREATED of its own.
     */
    if(!tag->had_created_event && tag->create_done && (event == PLCTAG_EVENT_CREATED || create_ended_now)) {
        tag->had_created_event = 1;

        if(tag->callback) {
            tag->event_creation_complete = 1;
            tag_event_push(tag, PLCTAG_EVENT_CREATED, tag->create_result);
        }
    }

    /* do not stack up events if there is no callback. */
    if(!tag->callback) { return; }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Event %d raised with status %s.", event, plc_tag_decode_error(status));

    switch(event) {
        case PLCTAG_EVENT_CREATED: break;

        case PLCTAG_EVENT_READ_COMPLETED:
            if(tag->event_read_complete_enable) {
                tag->event_read_complete_enable = 0;
                tag_event_push(tag, event, status);
            }
            break;

        case PLCTAG_EVENT_WRITE_COMPLETED:
            if(tag->event_write_complete_enable) {
                tag->event_write_complete_enable = 0;
                tag_event_push(tag, event, status);
            }
            break;

        case PLCTAG_EVENT_READ_STARTED:
            tag->event_read_complete_enable = 1;
            tag_event_push(tag, event, status);
            break;

        case PLCTAG_EVENT_WRITE_STARTED:
            tag->event_write_complete_enable = 1;
            tag_event_push(tag, event, status);
            break;

        case PLCTAG_EVENT_DESTROYED: tag_event_push(tag, event, status); break;

        default: pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Unsupported event %d!", event); break;
    }
}


/* End the read in flight with rc: its one READ_COMPLETED, and a waiting plc_tag_read() sees it ended.  Under api_mutex. */
static inline void tag_finish_read_unsafe(plc_tag_p tag, int32_t rc) {
    tag->read_in_flight = 0;
    /* a protocol that set it would end the read a second time. */
    tag->read_complete = 0;
    tag->status = (int8_t)rc;
    tag->reads_done++;
    tag->last_read_rc = (int8_t)rc;
    tag_raise_event(tag, PLCTAG_EVENT_READ_COMPLETED, (int8_t)rc);
}


/* End the write in flight with rc: its one WRITE_COMPLETED, and a waiting plc_tag_write() sees it ended.  Under api_mutex. */
static inline void tag_finish_write_unsafe(plc_tag_p tag, int32_t rc) {
    tag->write_in_flight = 0;
    /* a protocol that set it would end the write a second time. */
    tag->write_complete = 0;
    tag->status = (int8_t)rc;
    tag->writes_done++;
    tag->last_write_rc = (int8_t)rc;
    tag_raise_event(tag, PLCTAG_EVENT_WRITE_COMPLETED, (int8_t)rc);
}
