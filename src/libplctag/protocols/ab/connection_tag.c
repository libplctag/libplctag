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

#include "connection_tag.h"
#include <libplctag/protocols/ab/ab.h>
#include <libplctag/lib/conn_stats.h>
#include <libplctag/lib/tag.h>
#include <libplctag/lib/libplctag.h>
#include <libplctag/protocols/ab/tag.h>
#include "session.h"
#include <utils/atomic_utils.h>
#include <utils/attr.h>
#include <utils/debug.h>
#include <platform.h>
#include <utils/rc.h>
#include <inttypes.h>

typedef struct ab_connection_tag_s {
    TAG_BASE_STRUCT;
    cip_conn_p session;
    int32_t use_connected_msg;    /* sets up a CIP connection with Forward Open if set */
    int32_t last_conn_state;      /* previous value; used to detect changes */
    int32_t io_events;            /* 1 = fire READ/WRITE events for session IO, 0 = suppress */
    int32_t status_ring_read_idx; /* index of the last ring buffer entry this tag has processed */
    bool first_tickler_run;       /* true until the first post-CREATED tickler; fires late-join synthetic event */
} ab_connection_tag_t;

typedef ab_connection_tag_t *ab_connection_tag_p;

static int connection_tag_abort_unsafe(plc_tag_p tag);
static int connection_tag_status_unsafe(plc_tag_p tag);
static int connection_tag_tickler_unsafe(plc_tag_p tag);
static int32_t connection_get_connection_status(plc_tag_p tag, int32_t *result);
static int32_t connection_get_inactivity_timeout_ms(plc_tag_p tag, int32_t *result);
static int32_t connection_set_inactivity_timeout_ms(plc_tag_p tag, int32_t value);
static int32_t connection_get_retry_max_delay_ms(plc_tag_p tag, int32_t *result);
static int32_t connection_set_retry_max_delay_ms(plc_tag_p tag, int32_t value);
static int32_t connection_get_max_reply_wait_ms(plc_tag_p tag, int32_t *result);
static int32_t connection_set_max_reply_wait_ms(plc_tag_p tag, int32_t value);
static int32_t connection_get_only_use_old_forward_open(plc_tag_p tag, int32_t *result);
static int32_t connection_set_only_use_old_forward_open(plc_tag_p tag, int32_t value);
static int32_t connection_get_max_buffer_size(plc_tag_p tag, int32_t *result);
static int32_t connection_get_io_events(plc_tag_p tag, int32_t *result);
static int32_t connection_set_io_events(plc_tag_p tag, int32_t value);
static int32_t connection_get_forward_open_size(plc_tag_p tag, int32_t *result);
static int32_t connection_get_connection_id_ot(plc_tag_p tag, int64_t *result);
static int32_t connection_get_connection_id_to(plc_tag_p tag, int64_t *result);
static void ab_connection_tag_destructor(void *ptr);
static const char *conn_status_name(int32_t conn_status);

/* A connection tag carries no PLC data: its runtime attributes are the link state and the connection's settings. */
static const attr_def_t connection_tag_attribs[] = {
    {.name = "connectionstatus",
     .type = ATTR_TYPE_INT,
     .description = "The state of the session this connection tag monitors, as a plc_tag_conn_status_t.",
     .get_int = connection_get_connection_status},

    {.name = "connectioninactivitytimeoutms",
     .type = ATTR_TYPE_INT,
     .description = "Disconnect the session after this many milliseconds without traffic.",
     .get_int = connection_get_inactivity_timeout_ms,
     .set_int = connection_set_inactivity_timeout_ms},

    {.name = "connectionretrymaxdelayms",
     .type = ATTR_TYPE_INT,
     .description = "The longest wait between reconnect attempts, in milliseconds.",
     .get_int = connection_get_retry_max_delay_ms,
     .set_int = connection_set_retry_max_delay_ms},

    {.name = "connectionmaxreplywaitms",
     .type = ATTR_TYPE_INT,
     .description = "Drop the connection when the PLC takes longer than this many milliseconds to answer.",
     .get_int = connection_get_max_reply_wait_ms,
     .set_int = connection_set_max_reply_wait_ms},

    {.name = "connonlyuseoldforwardopen",
     .type = ATTR_TYPE_INT,
     .description = "The session uses the original Forward Open only, never the large one.",
     .get_int = connection_get_only_use_old_forward_open,
     .set_int = connection_set_only_use_old_forward_open},

    {.name = "connmaxbuffersize",
     .type = ATTR_TYPE_INT,
     .description = "The largest connection size to ask the PLC for, in bytes.  Set by the tag that creates the session.",
     .get_int = connection_get_max_buffer_size},

    {.name = "ioevents",
     .type = ATTR_TYPE_INT,
     .description = "1 raises read and write events for the session's IO on this tag, 0 does not.",
     .get_int = connection_get_io_events,
     .set_int = connection_set_io_events},

    {.name = "forwardopensize",
     .type = ATTR_TYPE_INT,
     .description = "The connection size the PLC accepted in the open Forward Open; 0 while there is none.",
     .get_int = connection_get_forward_open_size},

    {.name = "connectionidot",
     .type = ATTR_TYPE_INT64,
     .description = "The O->T connection ID the PLC gave the open Forward Open, which requests carry; 0 while there is none.",
     .get_int64 = connection_get_connection_id_ot},

    {.name = "connectionidto",
     .type = ATTR_TYPE_INT64,
     .description = "The T->O connection ID of the open Forward Open, which replies carry; 0 while there is none.",
     .get_int64 = connection_get_connection_id_to},

    {.name = NULL},
};

static struct tag_vtable_t connection_tag_vtable = {
    .abort = connection_tag_abort_unsafe,               /* Not used */
    .read = NULL,                                /* Not used */
    .status = connection_tag_status_unsafe,             /* returns last connection status value */
    .tickler = connection_tag_tickler_unsafe,           /* polls connection_status, raises events */
    .write = NULL,                               /* Not used */
    .wake_plc = NULL,                            /* Not used */
    .tag_data_written = NULL,                    /* Not used */
    .attribs = connection_tag_attribs,
};


extern plc_tag_p ab_connection_tag_create(attr attribs,
                                          void (*tag_callback_func)(int32_t tag_id, int event, int status, void *userdata),
                                          void *userdata, plc_tag_p src_tag) {
    pdebug(DEBUG_MODULE_AB_CONNECTION, DEBUG_DETAIL, 0, "Starting.");

    ab_connection_tag_p tag = (ab_connection_tag_p)rc_alloc(sizeof(ab_connection_tag_t), ab_connection_tag_destructor);
    if(!tag) { return NULL; }

    tag->last_conn_state = PLCTAG_CONN_STATUS_DOWN;
    tag->io_events = attr_get_int(attribs, "io_events", 1);
    tag->use_connected_msg = attr_get_int(attribs, "use_connected_msg", 1);

    /* set the vtable to the device tag vtable. */
    tag->vtable = &connection_tag_vtable;
    tag->raw_bytes_only = true;

    /* set up the generic parts. */
    int32_t rc = plc_tag_generic_init_tag((plc_tag_p)tag, attribs, tag_callback_func, userdata);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_CONNECTION, DEBUG_WARN, 0, "Unable to initialize generic tag parts!");
        pdebug(DEBUG_MODULE_AB_CONNECTION, DEBUG_DETAIL, 0, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
        rc_dec(tag);
        return (plc_tag_p)NULL;
    }

    if(attr_get_str(attribs, "data_format", NULL)) {
        pdebug(DEBUG_MODULE_AB_CONNECTION, DEBUG_WARN, 0, "Ignoring data_format: only @tags and @udt/N tags have it.");
    }

    /* get a session */
    int new_session = 0;

    if(src_tag) {
        tag->session = rc_inc((cip_conn_p)src_tag->conn);

        if(!tag->session) {
            pdebug(DEBUG_MODULE_AB_CONNECTION, DEBUG_WARN, 0, "Unable to reuse source session.");
            tag->status = PLCTAG_ERR_NOT_ALLOWED;
            return (plc_tag_p)tag;
        }

        /* counted while the tag holds the session; the destructor takes it off. */
        conn_stats_tag_added(&tag->session->stats);
    } else {
        int32_t session_rc = session_find_or_create(&tag->session, attribs, &new_session);

        /* counted while the tag holds the session; the destructor takes it off. */
        if(tag->session) { conn_stats_tag_added(&tag->session->stats); }

        if(session_rc != PLCTAG_STATUS_OK) {
            pdebug(DEBUG_MODULE_AB_CONNECTION, DEBUG_INFO, 0, "Unable to create session!");
            tag->status = (int8_t)session_rc;
            return (plc_tag_p)tag;
        }
    }

    tag->conn = tag->session;
    tag->create_func = ab_tag_create;
    tag->conn_stats = &tag->session->stats;

    if(new_session) {
        /* We just created this session (session_find_or_create() initializes
         * connection_status to DOWN and ring[0] to a real DOWN entry before ever
         * starting its handler thread), so we know its exact birth state without
         * racing that thread for a snapshot: it may already have raced through
         * CONNECTING -> UP by the time we get here (a fast local connection can do
         * that before this thread is even scheduled again), and reading "current"
         * values at that point would silently skip every transition that already
         * happened, exactly like the joined-existing-session case below -- except
         * this tag was never really joining an existing session, it just lost a
         * scheduling race with the thread it started. */
        tag->status_ring_read_idx = 0;
        tag->last_conn_state = PLCTAG_CONN_STATUS_DOWN;
    } else {
        /* Joining a session that already existed (found by session_find_or_create(),
         * or shared via src_tag): take both values as one atomic snapshot under
         * session->session_mutex so we get a real, consistent point-in-time state
         * rather than a read_idx from before a transition paired with a status from
         * after it -- see the comment in session_set_connection_status(). */
        critical_block(&tag->session->session_mutex) {
            tag->status_ring_read_idx = atomic_get_int32(&tag->session->conn_status_ring_write_idx);
            tag->last_conn_state = atomic_get_int32(&tag->session->connection_status);
        }
    }

    pdebug(DEBUG_MODULE_AB_CONNECTION, DEBUG_DETAIL, 0, "using session=%p", (void *)tag->session);

    tag->first_tickler_run = true;

    /*
     * Queue the CREATED event. plc_tag_create_ex() will dispatch it via
     * plc_tag_generic_handle_event_callbacks() after tag->tag_id is assigned.
     */
    tag_raise_event((plc_tag_p)tag, PLCTAG_EVENT_CREATED, PLCTAG_STATUS_OK);

    pdebug(DEBUG_MODULE_AB_CONNECTION, DEBUG_DETAIL, 0, "Done with initial connection status=%s.",
           conn_status_name(tag->last_conn_state));

    return (plc_tag_p)tag;
}


static int connection_tag_abort_unsafe(plc_tag_p tag) {
    (void)tag;
    return PLCTAG_STATUS_OK;
}

static int connection_tag_status_unsafe(plc_tag_p tag) {
    ab_connection_tag_t *conn_tag = (ab_connection_tag_t *)tag;

    /* Do NOT tickle here. connection_tag_tickler_unsafe() must have exactly one caller --
     * the generic tag_tickler_func() loop -- since it advances
     * conn_tag->status_ring_read_idx past whatever is currently in the ring on
     * every call. plc_tag_create_impl() calls ->status() synchronously, in a
     * tight loop, on the creating thread while waiting for tag creation to
     * finish; if that also ticked, it could drain and mark ring entries as seen
     * before the real tickler thread ever got a chance to deliver them, silently
     * dropping the earliest connection-status events (e.g. CONNECTING). */
    return conn_tag->status;
}

static int connection_tag_tickler_unsafe(plc_tag_p raw_tag) {
    ab_connection_tag_p conn_tag = (ab_connection_tag_p)raw_tag;

    if(!conn_tag->session) { return PLCTAG_STATUS_OK; }

    /*
     * Wait until the CREATED event has been dispatched before firing any connection state events.
     * The generic tickler calls vtable->tickler before plc_tag_generic_handle_event_callbacks,
     * so draining the ring buffer here would dispatch CONNECTING before CREATED.
     */
    if(raw_tag->event_creation_complete) { return PLCTAG_STATUS_OK; }

    int32_t write_idx = atomic_get_int32(&conn_tag->session->conn_status_ring_write_idx);
    int32_t read_idx = conn_tag->status_ring_read_idx;

    /* First tickler after CREATED: if the session was already active at creation (late join),
     * synthesise the creation-time state so the tag is not silently stuck. */
    if(conn_tag->first_tickler_run) {
        conn_tag->first_tickler_run = false;
        if(conn_tag->last_conn_state != PLCTAG_CONN_STATUS_DOWN) {
            tag_event_push(raw_tag, conn_tag->last_conn_state + PLCTAG_EVENT_CONN_STATUS_OFFSET, PLCTAG_STATUS_OK);
        }
    }

    /* a full event queue leaves the rest for the next pass.  session_mutex: see session_publish_event(). */
    critical_block(&conn_tag->session->session_mutex) {
        while(read_idx != write_idx) {
            int32_t next_idx = (read_idx + 1) & SESSION_CONN_STATUS_RING_SIZE_MASK;
            int32_t event_type = conn_tag->session->conn_status_ring[next_idx].event_type;

            if(!tag_push_conn_event(raw_tag, event_type, conn_tag->session->conn_status_ring[next_idx].status,
                                    conn_tag->io_events)) {
                break;
            }

            if(event_type >= PLCTAG_EVENT_CONN_STATUS_OFFSET) { conn_tag->last_conn_state = event_type - PLCTAG_EVENT_CONN_STATUS_OFFSET; }

            read_idx = next_idx;
        }
    }

    conn_tag->status_ring_read_idx = read_idx;

    return PLCTAG_STATUS_OK;
}


static int32_t connection_get_connection_status(plc_tag_p tag, int32_t *result) {
    ab_connection_tag_t *conn_tag = (ab_connection_tag_t *)tag;

    *result = (int32_t)conn_tag->last_conn_state;

    return PLCTAG_STATUS_OK;
}

static int32_t connection_get_forward_open_size(plc_tag_p tag, int32_t *result) {
    ab_connection_tag_t *conn_tag = (ab_connection_tag_t *)tag;

    *result = (conn_tag->session ? atomic_get_int32(&conn_tag->session->fo_conn_size) : 0);

    return PLCTAG_STATUS_OK;
}


static int32_t connection_get_connection_id_ot(plc_tag_p tag, int64_t *result) {
    ab_connection_tag_t *conn_tag = (ab_connection_tag_t *)tag;

    *result = (conn_tag->session ? atomic_get_int64(&conn_tag->session->fo_conn_id_ot) : 0);

    return PLCTAG_STATUS_OK;
}


static int32_t connection_get_connection_id_to(plc_tag_p tag, int64_t *result) {
    ab_connection_tag_t *conn_tag = (ab_connection_tag_t *)tag;

    *result = (conn_tag->session ? atomic_get_int64(&conn_tag->session->fo_conn_id_to) : 0);

    return PLCTAG_STATUS_OK;
}


/* no session means the session that will be created uses the default. */
static int32_t connection_get_inactivity_timeout_ms(plc_tag_p tag, int32_t *result) {
    ab_connection_tag_t *conn_tag = (ab_connection_tag_t *)tag;

    *result = (conn_tag->session ? atomic_get_int32(&conn_tag->session->connection_inactivity_timeout_ms)
                                 : (int32_t)SESSION_DISCONNECT_TIMEOUT);

    return PLCTAG_STATUS_OK;
}

static int32_t connection_set_inactivity_timeout_ms(plc_tag_p tag, int32_t value) {
    ab_connection_tag_t *conn_tag = (ab_connection_tag_t *)tag;

    return session_set_inactivity_timeout_ms(conn_tag->session, tag->tag_id, value);
}

static int32_t connection_get_retry_max_delay_ms(plc_tag_p tag, int32_t *result) {
    ab_connection_tag_t *conn_tag = (ab_connection_tag_t *)tag;

    *result = (conn_tag->session ? atomic_get_int32(&conn_tag->session->connection_retry_max_delay_ms) : (int32_t)RETRY_WAIT_MAX_MS);

    return PLCTAG_STATUS_OK;
}

static int32_t connection_set_retry_max_delay_ms(plc_tag_p tag, int32_t value) {
    ab_connection_tag_t *conn_tag = (ab_connection_tag_t *)tag;

    return session_set_retry_max_delay_ms(conn_tag->session, tag->tag_id, value);
}

static int32_t connection_get_max_reply_wait_ms(plc_tag_p tag, int32_t *result) {
    ab_connection_tag_t *conn_tag = (ab_connection_tag_t *)tag;

    *result = (conn_tag->session ? atomic_get_int32(&conn_tag->session->connection_max_reply_wait_ms)
                                 : (int32_t)CONN_MAX_REPLY_WAIT_MS);

    return PLCTAG_STATUS_OK;
}

static int32_t connection_set_max_reply_wait_ms(plc_tag_p tag, int32_t value) {
    ab_connection_tag_t *conn_tag = (ab_connection_tag_t *)tag;

    return session_set_max_reply_wait_ms(conn_tag->session, tag->tag_id, value);
}

static int32_t connection_get_only_use_old_forward_open(plc_tag_p tag, int32_t *result) {
    ab_connection_tag_t *conn_tag = (ab_connection_tag_t *)tag;

    return session_get_only_use_old_forward_open(conn_tag->session, result);
}

static int32_t connection_set_only_use_old_forward_open(plc_tag_p tag, int32_t value) {
    ab_connection_tag_t *conn_tag = (ab_connection_tag_t *)tag;

    return session_set_only_use_old_forward_open(conn_tag->session, tag->tag_id, value);
}

static int32_t connection_get_max_buffer_size(plc_tag_p tag, int32_t *result) {
    ab_connection_tag_t *conn_tag = (ab_connection_tag_t *)tag;

    return session_get_max_buffer_size(conn_tag->session, result);
}

static int32_t connection_get_io_events(plc_tag_p tag, int32_t *result) {
    *result = ((ab_connection_tag_t *)tag)->io_events;

    return PLCTAG_STATUS_OK;
}

/* the tickler reads it under the tag's api_mutex, which the set holds too. */
static int32_t connection_set_io_events(plc_tag_p tag, int32_t value) {
    if(value != 0 && value != 1) {
        pdebug(DEBUG_MODULE_AB_CONNECTION, DEBUG_WARN, tag->tag_id, "io_events must be 0 or 1, not %d.", value);
        return PLCTAG_ERR_OUT_OF_BOUNDS;
    }

    ((ab_connection_tag_t *)tag)->io_events = value;

    return PLCTAG_STATUS_OK;
}

static void ab_connection_tag_destructor(void *ptr) {
    ab_connection_tag_p tag = (ab_connection_tag_p)ptr;
    (void)tag;

    if(tag->session) {
        pdebug(DEBUG_MODULE_AB_CONNECTION, DEBUG_DETAIL, tag->tag_id, "Removing tag from session.");
        conn_stats_tag_removed(&tag->session->stats);
        rc_dec(tag->session);
        tag->session = NULL;
    } else {
        pdebug(DEBUG_MODULE_AB_CONNECTION, DEBUG_WARN, tag->tag_id, "No session pointer!");
    }

    if(tag->api_mutex.initialized) {
        mutex_destroy(&(tag->api_mutex));
    }

    if(tag->tag_cond_wait) {
        cond_destroy(&(tag->tag_cond_wait));
        tag->tag_cond_wait = NULL;
    }

    if(tag->byte_order && tag->byte_order->is_allocated) {
        mem_free(tag->byte_order);
        tag->byte_order = NULL;
    }

    if(tag->data) {
        mem_free(tag->data);
        tag->data = NULL;
    }

    if(tag->instance) {
        rc_dec(tag->instance);
        tag->instance = NULL;
    }

    pdebug(DEBUG_MODULE_AB_CONNECTION, DEBUG_INFO, tag->tag_id, "Finished releasing all tag resources.");

    pdebug(DEBUG_MODULE_AB_CONNECTION, DEBUG_INFO, tag->tag_id, "Done");
}


static const char *conn_status_name(int32_t conn_status) {
    if(conn_status >= PLCTAG_EVENT_CONN_STATUS_OFFSET) { conn_status -= PLCTAG_EVENT_CONN_STATUS_OFFSET; }

    switch(conn_status) {
        case PLCTAG_CONN_STATUS_UP: return "UP";
        case PLCTAG_CONN_STATUS_DOWN: return "DOWN";
        case PLCTAG_CONN_STATUS_DISCONNECTING: return "DISCONNECTING";
        case PLCTAG_CONN_STATUS_CONNECTING: return "CONNECTING";
        case PLCTAG_CONN_STATUS_IDLE_WAIT: return "IDLE_WAIT";
        case PLCTAG_CONN_STATUS_ERR_WAIT: return "ERR_WAIT";
        default: return "UNKNOWN";
    }
}
