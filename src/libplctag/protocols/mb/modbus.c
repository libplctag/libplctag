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

#include <ctype.h>
#include <float.h>
#include <inttypes.h>
#include <libplctag/lib/conn_stats.h>
#include <libplctag/lib/libplctag.h>
#include <libplctag/protocols/mb/modbus.h>
#include <limits.h>
#include <platform.h>
#include <stdlib.h>
#include <string.h>
#include <utils/atomic_utils.h>
#include <utils/attr.h>
#include <utils/backoff.h>
#include <utils/debug.h>
#include <utils/random_utils.h>
#include <utils/rc.h>
#include <utils/vector.h>
#include <utils/time_utils.h>

/* data definitions */

/* reconnect waits, as on CIP: at least 100ms, and up to connection_retry_max_delay_ms (default 10s). */
#define RETRY_WAIT_INITIAL_MS (100)
#define RETRY_WAIT_MAX_MS (10000)
#define CONN_RETRY_MAX_DELAY_MIN_MS (100)
#define CONN_RETRY_MAX_DELAY_LIMIT_MS (300000)
#define PLC_SOCKET_ERR_DELAY_WAIT_INCREMENT (10)
#define MODBUS_DEFAULT_PORT (502)
/* a DNS name is at most 253 characters. */
#define PLC_READ_DATA_LEN (300)
#define PLC_WRITE_DATA_LEN (300)
#define MODBUS_MBAP_SIZE (6)
/* smallest response we can act on: the MBAP header, plus unit id, function code, and one
 * byte-count/exception-code byte. check_read_response()/check_write_response() read up to
 * this offset unconditionally. */
#define MODBUS_MIN_RESPONSE_SIZE (MODBUS_MBAP_SIZE + 3)
/* Modbus registers are addressed with 16 bits, so this is the most that can exist. */
#define MAX_MODBUS_ELEM_COUNT (65536)
#define MAX_MODBUS_REQUEST_PAYLOAD (246)
#define MAX_MODBUS_RESPONSE_PAYLOAD (250)
#define MAX_MODBUS_PDU_PAYLOAD (253) /* everything after the server address */
#define MODBUS_INACTIVITY_TIMEOUT (30000)
#define SOCKET_READ_TIMEOUT (20)       /* read timeout in milliseconds */
#define SOCKET_WRITE_TIMEOUT (20)      /* write timeout in milliseconds */
#define SOCKET_CONNECT_TIMEOUT (20)    /* connect timeout step in milliseconds */
#define MODBUS_IDLE_WAIT_TIMEOUT (100) /* idle wait timeout in milliseconds */
#define MAX_MODBUS_REQUESTS (16)       /* per the Modbus specification */
#define MB_DEFAULT_REQUESTS_IN_FLIGHT (1)

typedef struct modbus_tag_t *modbus_tag_p;

#define MB_CONN_EVENT_RING_SIZE 64
#define MB_CONN_EVENT_RING_MASK (MB_CONN_EVENT_RING_SIZE - 1)

struct modbus_plc_t {
    struct modbus_plc_t *next;

    /* Active tag vector: holds only tags with pending or upcoming operations,
     * sorted ascending by op_time. Idle tags are absent. */
    vector_p active_tags;
    int walk_cursor; /* the next index the handler's walk of active_tags looks at; the list changes keep it in step */

    /* This PLC's connection tags, guarded by plc->mutex.  The handler delivers their events itself,
     * so the global tickler is never woken for Modbus.  Nothing is published for I/O without one. */
    vector_p conn_tags;
    atomic_int32_t conn_tag_count;

    /* Count of tags currently attached to this PLC */
    atomic_int32_t tag_count;

    /* connection status - readable by tags via atomics */
    atomic_int32_t connection_status; /* plc_tag_conn_status_t values */

    /* event ring for device tags (single writer: PLC handler thread) */
    tag_conn_event_t conn_event_ring[MB_CONN_EVENT_RING_SIZE];
    atomic_int32_t conn_event_ring_write_idx;
    /* Timestamp tracking for inactivity detection */
    int64_t last_packet_time_ms;
    int64_t disconnect_at_time_ms; /* Calculated deadline for disconnection based on inactivity timeout */
    int64_t next_auto_sync_time_ms;
    int64_t next_expiry_sweep_ms; /* the next time the whole due prefix is searched for expired idle tags */
    int32_t cached_inactivity_timeout_ms; /* Cached value for detecting timeout changes */

    /* hostname/ip and possibly port of the server. */
    char *server;
    sock_p sock;
    uint8_t server_id;
    int connection_group_id;

    /* State */

    /* Each was a 1-bit field packed into a shared storage unit, read/written from
     * different lock domains (the PLC's own mutex vs. no lock at all in
     * wake_plc_thread()) -- a write to one bit could race a concurrent read of a
     * sibling bit sharing the same byte. Individual atomics have no such sharing. */
    struct {
        atomic_bool terminate;
        atomic_bool response_ready;
        atomic_bool request_ready;
    } flags;
    uint16_t seq_id;

    /* thread related state */
    thread_p handler_thread;
    mutex_t mutex;

    enum {
        PLC_CONNECT_START = 0,
        PLC_CONNECT_WAIT,
        PLC_READY,
        PLC_SEND_REQUEST,
        PLC_RECEIVE_RESPONSE,
        PLC_IDLE_WAIT,
        PLC_ERR_WAIT
    } state;
    int max_requests_in_flight; /* handler thread only: copied from max_requests_in_flight_setting once per loop */
    atomic_int32_t max_requests_in_flight_setting; /* any thread writes it; the handler applies it */
    atomic_int32_t pending_request_count;

    /*
     * One entry per request in flight, guarded by plc->mutex.  tid 0 = free.  A tag that is
     * aborted or removed keeps its slot with tag NULL: the device still owes the reply, so the
     * slot stays busy until that reply arrives or the connection resets.  A reply is matched
     * by its transaction ID here, not by the tag's place in active_tags.
     */
    struct {
        int64_t deadline; /* for the reply, milliseconds */
        modbus_tag_p tag;
        uint16_t tid;
    } slots[MAX_MODBUS_REQUESTS];

    /* Timing statistics - queue time (request to send) and network time (send to response) */
    int64_t queue_time_min;
    int64_t queue_time_max;
    int64_t queue_time_sum;
    int64_t queue_time_sum_sq;
    int64_t network_time_min;
    int64_t network_time_max;
    int64_t network_time_sum;
    int64_t network_time_sum_sq;
    int64_t timing_sample_count;
    int64_t last_stats_report_time;
    int64_t last_request_sent_time; /* timestamp when last request was sent */

    /* Cycle timing - measures where time is spent in the main loop (microseconds) */
    int64_t cycle_tickle_time_sum_us;
    int64_t cycle_wait_time_sum_us;
    int64_t cycle_send_time_sum_us;
    int64_t cycle_count;

    /* comms timeout/disconnect - readable/writable by tags via atomics */
    atomic_int32_t connection_inactivity_timeout_ms; /* milliseconds */
    atomic_int32_t connection_retry_max_delay_ms;    /* the longest reconnect wait, milliseconds */
    atomic_int32_t connection_max_reply_wait_ms;     /* the longest wait for a connect or a reply, milliseconds */

    /* statistics read by @connection tags; the handler thread writes them. */
    conn_stats_t stats;

    /* data */
    int read_data_len;
    uint8_t read_data[PLC_READ_DATA_LEN];
    int32_t response_tag_id;

    int write_data_len;
    int write_data_offset;
    uint8_t write_data[PLC_WRITE_DATA_LEN];
    int32_t request_tag_id;
};

typedef struct modbus_plc_t *modbus_plc_p;

typedef enum {
    MB_REG_UNKNOWN,
    MB_REG_COIL,
    MB_REG_DISCRETE_INPUT,
    MB_REG_HOLDING_REGISTER,
    MB_REG_INPUT_REGISTER
} modbus_reg_type_t;

typedef enum {
    MB_CMD_READ_COIL_MULTI = 0x01,
    MB_CMD_READ_DISCRETE_INPUT_MULTI = 0x02,
    MB_CMD_READ_HOLDING_REGISTER_MULTI = 0x03,
    MB_CMD_READ_INPUT_REGISTER_MULTI = 0x04,
    MB_CMD_WRITE_COIL_SINGLE = 0x05,
    MB_CMD_WRITE_HOLDING_REGISTER_SINGLE = 0x06,
    MB_CMD_WRITE_COIL_MULTI = 0x0F,
    MB_CMD_WRITE_HOLDING_REGISTER_MULTI = 0x10
} modbus_cmd_t;


typedef enum {
    TAG_OP_IDLE = 0,
    TAG_OP_READ_REQUEST,
    /*
     * Armed for a future auto-sync read: the tag sits in active_tags keyed on its
     * next scheduled op_time, but nothing the caller asked for is in flight. Kept
     * separate from TAG_OP_READ_REQUEST purely so mb_tag_status_unsafe() can tell the two
     * apart -- an auto-sync tag is re-armed the instant its previous read completes,
     * so treating that as "busy" would leave status() permanently PENDING and stall
     * plc_tag_create()'s wait loop until it times out. The PLC handler treats this
     * state exactly like TAG_OP_READ_REQUEST.
     */
    TAG_OP_READ_SCHEDULED,
    TAG_OP_READ_RESPONSE,
    /* auto-sync read past READ_STARTED: resend after a partial reply or reconnect, and in flight. */
    TAG_OP_AUTO_READ_REQUEST,
    TAG_OP_AUTO_READ_RESPONSE,
    TAG_OP_WRITE_REQUEST,
    TAG_OP_WRITE_RESPONSE,
    /* auto-sync write past WRITE_STARTED: resend after a partial reply or reconnect, and in flight. */
    TAG_OP_AUTO_WRITE_REQUEST,
    TAG_OP_AUTO_WRITE_RESPONSE,
    /*
     * Idle, with destroy_tag_after_idle_sec set: the tag sits in active_tags keyed on when it
     * expires.  Due, the handler destroys it.  A read or write moves it to now, as for an idle
     * tag.  Nothing is in flight, and it needs no connection.
     */
    TAG_OP_IDLE_EXPIRY
} tag_op_type_t;


struct modbus_tag_t {
    /* base tag parts. */
    TAG_BASE_STRUCT;

    /* next one in the list for this PLC */
    struct modbus_tag_t *next;

    /* register type. */
    modbus_reg_type_t reg_type;
    uint16_t reg_base;

    /* the PLC we are using */
    modbus_plc_p plc;

    /* a tag_op_type_t, read without a lock by status and the handler's scans: use tag_op_get()/tag_op_set(). */
    atomic_int32_t op;
    uint16_t request_num;
    uint16_t seq_id;

    /* transaction ID of current pending request (0 = none) */
    uint16_t pending_transaction_id;

    /* chains the idle tags one pass of tickle_all_tags takes off active_tags, until it destroys them. */
    modbus_tag_p expire_next;

    /*
     * Function code of the request in flight.  A server answering a holding-register read with
     * a coil response hands back bit-packed data that we would copy into the tag as words, so
     * the reply has to name the same function we asked for.
     */
    uint8_t req_fn_code;

    /* timestamp when the operation last changed */
    int64_t op_changed_time;

    /* Scheduled absolute time (ms) for next operation.
     * Set to now on first insertion; advanced by interval on reschedule. */
    int64_t op_time;

    /* True if this tag is currently in plc->active_tags.
     * Prevents duplicate insertion from concurrent API and auto-sync paths. */
    bool in_active_vector;

    /* request timing - tracks time from entering REQUEST state to receiving response */
    int64_t request_start_time;
    int64_t request_sent_time; /* time_us() when the request was built, for the response time */

    /* data for the tag. */
    int elem_count;
    int elem_size;
};


/* Connection tag (@connection) — monitors Modbus TCP connection state */
typedef struct modbus_connection_tag_s {
    TAG_BASE_STRUCT;
    modbus_plc_p plc;
    int32_t last_conn_state;
    int32_t event_ring_read_idx;
    int32_t io_events;
    bool first_tickler_run;
} modbus_connection_tag_t;
typedef modbus_connection_tag_t *modbus_connection_tag_p;


/* default string types used for Modbus PLCs. */
static tag_byte_order_t modbus_tag_byte_order = {.is_allocated = 0,

                                          .int16_order = {1, 0},
                                          .int32_order = {3, 2, 1, 0},
                                          .int64_order = {7, 6, 5, 4, 3, 2, 1, 0},
                                          .float32_order = {3, 2, 1, 0},
                                          .float64_order = {7, 6, 5, 4, 3, 2, 1, 0},

                                          .str_is_defined = 0, /* FIXME */
                                          .str_is_counted = 0,
                                          .str_is_fixed_length = 0,
                                          .str_is_zero_terminated = 0,
                                          .str_is_byte_swapped = 0,

                                          .str_pad_to_multiple_bytes = 0,
                                          .str_count_word_bytes = 0,
                                          .str_max_capacity = 0,
                                          .str_total_length = 0,
                                          .str_pad_bytes = 0};


/* Modbus module globals. */
static mutex_t mb_mutex;
static modbus_plc_p plcs = NULL;
static bool mb_shutting_down = false; /* under mb_mutex: set by mb_teardown(), cleared by mb_init() */

/* PLC lifecycle management */

/* Track active handler threads for proper shutdown synchronization */


/* device tag functions */
static plc_tag_p mb_connection_tag_create(attr attribs,
                                          void (*tag_callback_func)(int32_t tag_id, int event, int status, void *userdata),
                                          void *userdata, plc_tag_p src_tag);
static int mb_connection_tag_abort_unsafe(plc_tag_p tag);
static int mb_connection_tag_status_unsafe(plc_tag_p tag);
static int mb_connection_tag_tickler_unsafe(plc_tag_p tag);
static int32_t mb_connection_get_connection_status(plc_tag_p tag, int32_t *result);
static int32_t mb_connection_get_inactivity_timeout_ms(plc_tag_p tag, int32_t *result);
static int32_t mb_connection_set_inactivity_timeout_ms(plc_tag_p tag, int32_t value);
static int32_t mb_connection_get_retry_max_delay_ms(plc_tag_p tag, int32_t *result);
static int32_t mb_connection_set_retry_max_delay_ms(plc_tag_p tag, int32_t value);
static int32_t mb_connection_get_max_reply_wait_ms(plc_tag_p tag, int32_t *result);
static int32_t mb_connection_set_max_reply_wait_ms(plc_tag_p tag, int32_t value);
static int32_t mb_connection_get_max_requests_in_flight(plc_tag_p tag, int32_t *result);
static int32_t mb_connection_set_max_requests_in_flight(plc_tag_p tag, int32_t value);
static int32_t mb_connection_get_io_events(plc_tag_p tag, int32_t *result);
static int32_t mb_connection_set_io_events(plc_tag_p tag, int32_t value);
static void mb_connection_tag_destructor(void *ptr);
static void mb_plc_publish_event(modbus_plc_p plc, int32_t event_type, int32_t status);
static bool mb_plc_publish_event_unsafe(modbus_plc_p plc, int32_t event_type, int32_t status);
static void mb_plc_deliver_conn_events(modbus_plc_p plc);
static void mb_plc_set_conn_status(modbus_plc_p plc, int32_t new_status);

/* helper functions */
static int create_tag_object(attr attribs, modbus_tag_p *tag);
static int find_or_create_plc(attr attribs, modbus_plc_p *plc, bool *out_is_new);
static int parse_register_name(attr attribs, modbus_reg_type_t *reg_type, int *reg_base);
static void modbus_tag_destructor(void *tag_arg);
static void modbus_plc_destructor(void *plc_arg);
static THREAD_FUNC(modbus_plc_handler);
static void wake_plc_thread(modbus_plc_p plc);

/* the PLC whose handler runs on this thread: it needs no wake byte, it computes its next wait after every pass. */
static THREAD_LOCAL modbus_plc_p handler_plc = NULL;

static int32_t mb_clamp(int32_t tag_id, const char *name, int32_t value, int32_t min_value, int32_t max_value, int32_t *result);
static int32_t mb_plc_set_inactivity_timeout_ms(modbus_plc_p plc, int32_t tag_id, int32_t value);
static int32_t mb_plc_set_retry_max_delay_ms(modbus_plc_p plc, int32_t tag_id, int32_t value);
static int32_t mb_plc_set_max_reply_wait_ms(modbus_plc_p plc, int32_t tag_id, int32_t value);
static int32_t mb_plc_set_max_requests_in_flight(modbus_plc_p plc, int32_t tag_id, int32_t value);
static int connect_plc(modbus_plc_p plc);
static int tickle_all_tags(modbus_plc_p plc, int64_t *out_wait_time_ms);
static int tickle_tag_unsafe(modbus_plc_p plc, modbus_tag_p tag, int64_t now, int64_t *min_wait_time);
static int receive_response(modbus_plc_p plc);
static int send_request(modbus_plc_p plc);
static int check_read_response(modbus_plc_p plc, modbus_tag_p tag);
static int create_read_request(modbus_plc_p plc, modbus_tag_p tag);
static int check_write_response(modbus_plc_p plc, modbus_tag_p tag);
static void finish_write_unsafe(modbus_plc_p plc, modbus_tag_p tag, int32_t rc);
static void finish_read_unsafe(modbus_plc_p plc, modbus_tag_p tag, int32_t rc);
static void end_lost_requests(modbus_plc_p plc);
static bool slot_is_late_unsafe(modbus_plc_p plc, size_t slot);
static bool reply_is_late_unsafe(modbus_plc_p plc);
static int create_write_request(modbus_plc_p plc, modbus_tag_p tag);
static int translate_modbus_error(uint8_t err_code);
static const char *op_to_str(tag_op_type_t op);
static tag_op_type_t tag_op_get(modbus_tag_p tag);
static void tag_op_set(modbus_tag_p tag, tag_op_type_t op);
static bool op_is_response(tag_op_type_t op);

/* tag list functions */
static int add_tag(modbus_plc_p plc, modbus_tag_p tag);
static int remove_tag(modbus_plc_p plc, modbus_tag_p tag);

/* active tag vector management -- all callers must hold plc->mutex (the _unsafe suffix) */
static void insert_tag_sorted_unsafe(modbus_plc_p plc, modbus_tag_p tag, int64_t op_time);
static void move_tag_sorted_unsafe(modbus_plc_p plc, modbus_tag_p tag, int current_index, int64_t new_op_time);
static void remove_tag_from_active_unsafe(modbus_plc_p plc, modbus_tag_p tag);
static void idle_tag_unsafe(modbus_plc_p plc, modbus_tag_p tag, int64_t now);
static int slot_find_unsafe(modbus_plc_p plc, uint16_t tid);
static void slot_acquire_unsafe(modbus_plc_p plc, modbus_tag_p tag, uint16_t tid);
static void slot_release_unsafe(modbus_plc_p plc, uint16_t tid);
static void slot_release(modbus_plc_p plc, uint16_t tid);
static void slot_orphan_unsafe(modbus_plc_p plc, modbus_tag_p tag);

/* atomic decrement of pending_request_count, clamped at zero */
static void decrement_request_count(modbus_plc_p plc);


/* tag vtable functions. */

/* control functions. */
static int mb_abort_unsafe(plc_tag_p p_tag);
static int mb_activate_unsafe(plc_tag_p p_tag);
static int mb_read_start_unsafe(plc_tag_p p_tag);
static int mb_tag_data_written_unsafe(plc_tag_p p_tag);
static int mb_idle_changed(plc_tag_p p_tag);
static int mb_auto_sync_changed_unsafe(plc_tag_p p_tag);
static int mb_tag_status_unsafe(plc_tag_p p_tag);
static int mb_tickler_unsafe(plc_tag_p p_tag);
static int mb_write_start_unsafe(plc_tag_p p_tag);
static int mb_wake_plc_unsafe(plc_tag_p p_tag);


/* data accessors */
static uint16_t next_seq_id(uint16_t current);
static struct tag_vtable_t modbus_vtable;
static struct tag_vtable_t mb_connection_tag_vtable;



/****** main entry point *******/

plc_tag_p mb_tag_create(attr attribs, void (*tag_callback_func)(int32_t tag_id, int event, int status, void *userdata),
                        void *userdata, plc_tag_p src_tag) {
    int rc = PLCTAG_STATUS_OK;
    modbus_tag_p tag = NULL;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Starting.");

    if(str_cmp(attr_get_str(attribs, "name", ""), "@connection") == 0) {
        return mb_connection_tag_create(attribs, tag_callback_func, userdata, src_tag);
    }

    /* create the tag object. */
    rc = create_tag_object(attribs, &tag);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unable to create new tag!  Error %s!", plc_tag_decode_error(rc));
        return NULL;
    }

    /* set up the generic parts. */
    rc = plc_tag_generic_init_tag((plc_tag_p)tag, attribs, tag_callback_func, userdata);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unable to initialize generic tag parts!");
        rc_dec(tag);
        return (plc_tag_p)NULL;
    }

    if(attr_get_str(attribs, "data_format", NULL)) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Ignoring data_format: only @tags and @udt/N tags have it.");
    }

    tag->can_auto_destroy = 1;

    /* find the PLC object. */
    if(src_tag) {
        tag->plc = rc_inc((modbus_plc_p)src_tag->conn);
        rc = tag->plc ? PLCTAG_STATUS_OK : PLCTAG_ERR_NOT_FOUND;
    } else {
        rc = find_or_create_plc(attribs, &(tag->plc), NULL);
    }

    tag->conn = tag->plc;
    tag->create_func = mb_tag_create;
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unable to create new tag!  Error %s!", plc_tag_decode_error(rc));
        tag->status = (int8_t)rc;
    }

    /* Do NOT put the tag on the PLC's list or kick off a read here: the generic
     * layer (plc_tag_create_impl) still has several fields left to initialize on
     * this tag object. Publishing now would let the PLC's background handler
     * thread observe a half-initialized tag. plc_tag_create_impl calls
     * tag->vtable->activate() (mb_activate_unsafe() below) once setup is complete. */

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Done.");

    return (plc_tag_p)tag;
}


/***** helper functions *****/

int create_tag_object(attr attribs, modbus_tag_p *tag) {
    int rc = PLCTAG_STATUS_OK;
    int data_size = 0;
    int reg_size = 0;
    int elem_count = attr_get_int(attribs, "elem_count", 1);
    modbus_reg_type_t reg_type = MB_REG_UNKNOWN;
    int reg_base = 0;

    if(elem_count < 0) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Element count should not be a negative value!");
        return PLCTAG_ERR_BAD_PARAM;
    }

    /*
     * elem_count comes from the attribute string, so cap it.  Modbus registers are
     * addressed with 16 bits, so more than 65536 of them is meaningless, and without
     * this the elem_count * reg_size below can overflow or ask for a huge allocation.
     */
    if(elem_count > MAX_MODBUS_ELEM_COUNT) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Element count %d is larger than the maximum of %d!", elem_count,
               MAX_MODBUS_ELEM_COUNT);
        return PLCTAG_ERR_TOO_LARGE;
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Starting.");

    *tag = NULL;

    /* get register type. */
    rc = parse_register_name(attribs, &reg_type, &reg_base);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Error parsing base register name!");
        return rc;
    }

    /* a register address has 16 bits, for the last element too. */
    if(reg_base >= MAX_MODBUS_ELEM_COUNT || elem_count > MAX_MODBUS_ELEM_COUNT - reg_base) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "%d elements from register %d do not fit in registers 0 to 65535!", elem_count,
               reg_base);
        return PLCTAG_ERR_BAD_PARAM;
    }

    /* determine register type. */
    switch(reg_type) {
        case MB_REG_COIL:
            /* fall through */
        case MB_REG_DISCRETE_INPUT: reg_size = 1; break;

        case MB_REG_HOLDING_REGISTER:
            /* fall through */
        case MB_REG_INPUT_REGISTER: reg_size = 16; break;

        default:
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unsupported register type!");
            return PLCTAG_ERR_BAD_PARAM;
            break;
    }

    /* calculate the data size in bytes. */
    data_size = ((elem_count * reg_size) + 7) / 8;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Tag data size is %d bytes.", data_size);

    /* allocate the tag */
    *tag = (modbus_tag_p)rc_alloc((int)(unsigned int)sizeof(struct modbus_tag_t) + data_size, modbus_tag_destructor);
    if(!*tag) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unable to allocate Modbus tag!");
        return PLCTAG_ERR_NO_MEM;
    }

    /* point the data just after the tag struct. */
    (*tag)->data = (uint8_t *)((*tag) + 1);
    (*tag)->data_is_fixed = true;

    /* set the various size/element fields. */
    (*tag)->reg_base = (uint16_t)(unsigned int)reg_base;
    (*tag)->reg_type = reg_type;
    (*tag)->elem_count = elem_count;
    (*tag)->elem_size = reg_size;
    (*tag)->size = data_size;

    /* set up the vtable */
    (*tag)->vtable = &modbus_vtable;

    /* set the default byte order */
    (*tag)->byte_order = &modbus_tag_byte_order;

    /* set initial tag operation state. */
    atomic_init_int32(&(*tag)->op, (int32_t)TAG_OP_IDLE);

    /* initialize the pending transaction ID */
    (*tag)->pending_transaction_id = 0;

    /* initialize the operation changed time for fairness sorting */
    (*tag)->op_changed_time = time_ms();

    /* make sure the generic tag tickler thread does not call the generic tickler. */
    atomic_set_bool(&(*tag)->skip_tickler, true);

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Done.");

    return PLCTAG_STATUS_OK;
}


void modbus_tag_destructor(void *tag_arg) {
    modbus_tag_p tag = (modbus_tag_p)tag_arg;
    modbus_plc_p plc = NULL;

    if(!tag) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Destructor called with null pointer!");
        return;
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, tag->tag_id, "Starting.");

    /* Take a reference to the PLC to safely check its state */
    if(tag->plc) { plc = rc_inc(tag->plc); }

    /* abort everything, but only if PLC is still valid and not terminating */
    if(plc && !atomic_get_bool(&plc->flags.terminate)) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "PLC is active, calling mb_abort_unsafe.");
        mb_abort_unsafe((plc_tag_p)tag);
    } else {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "PLC is terminating or null, skipping mb_abort_unsafe.");
    }

    /* Release the temporary reference */
    if(plc) { plc = rc_dec(plc); }

    if(tag->plc) {
        /* unlink the tag from the PLC. */
        int rc = remove_tag(tag->plc, tag);
        if(rc == PLCTAG_STATUS_OK) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Tag removed from the PLC successfully.");
        } else if(rc == PLCTAG_ERR_NOT_FOUND) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Tag not found in the PLC's list.");
        } else {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Error %s while trying to remove the tag from the PLC's list!",
                   plc_tag_decode_error(rc));
        }

        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "rc_dec: Releasing the reference to the PLC.");
        tag->plc = rc_dec(tag->plc);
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

    if(tag->instance) {
        rc_dec(tag->instance);
        tag->instance = NULL;
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, tag->tag_id, "Done.");
}


int find_or_create_plc(attr attribs, modbus_plc_p *plc, bool *out_is_new) {
    const char *server = attr_get_str(attribs, "gateway", NULL);
    int server_id = attr_get_int(attribs, "path", -1);
    int connection_group_id = attr_get_int(attribs, "connection_group_id", 0);
    int is_new = 0;
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Starting.");

    if(server_id < 0 || server_id > 255) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Server ID, %d, out of bounds or missing!", server_id);
        return PLCTAG_ERR_BAD_PARAM;
    }

    /* see if we can find a matching server. */
    critical_block(&mb_mutex) {
        /* Keep searching until we find a valid PLC or run out of existing plc objects */
        modbus_plc_p *walker = &plcs;

        /* we have to match and the reference count must be > 0 */
        while(*walker
              && ((*walker)->connection_group_id != connection_group_id
                  || (*walker)->server_id != (uint8_t)(unsigned int)server_id || str_cmp_i(server, (*walker)->server) != 0
                  || !rc_inc(*walker))) {

            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "walking past PLC: connection_group_id=%d, server_id=%d, server=%s",
                   (*walker)->connection_group_id, (*walker)->server_id, (*walker)->server);

            walker = &((*walker)->next);
        }

        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Finished walking PLC list walker=%p.", (void *)*walker);

        if(*walker) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Found matching PLC: connection_group_id=%d, server_id=%d, server=%s",
                   (*walker)->connection_group_id, (*walker)->server_id, (*walker)->server);

            /* we have taken a reference above when walking the list */

            is_new = 0;
            rc = PLCTAG_STATUS_OK;

            *plc = *walker;

            /* leave the critical section, we found a match. */
            break;
        }

        /* mb_teardown() has started: a handler made now would never be joined. */
        if(mb_shutting_down) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "The library is shutting down, not creating a new PLC.");
            rc = PLCTAG_ERR_NOT_ALLOWED;
            break;
        }

        /* we did not find a matching PLC, create a new one. */
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "No matching PLC found, creating a new one.");

        is_new = 1;

        /* No matching PLC found in list, will create a new one */
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Creating new PLC connection.");

        pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "connection_group_id=%d, server_id=%d, server=%s", connection_group_id,
               server_id, server);

        /* Allocate and initialize the PLC object inside the mutex.
         * This prevents duplicate creation when multiple threads race to create the same PLC.
         * Note: rc_alloc() already zero-initializes the memory. */
        *plc = (modbus_plc_p)rc_alloc((int)(unsigned int)sizeof(struct modbus_plc_t), modbus_plc_destructor);
        if(*plc) {

            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Setting connection_group_id to %d.", connection_group_id);
            (*plc)->connection_group_id = connection_group_id;

            /* copy the server string so that we can find this again. */
            (*plc)->server = str_dup(server);
            if(!((*plc)->server)) {
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unable to allocate Modbus PLC server string!");
                rc = PLCTAG_ERR_NO_MEM;
            } else {
                /* make sure we can be found. */
                (*plc)->server_id = (uint8_t)(unsigned int)server_id;

                /* create the active tag vector */
                (*plc)->active_tags = vector_create(16, 16);
                (*plc)->conn_tags = vector_create(4, 4);
                atomic_init_int32(&(*plc)->conn_tag_count, 0);
                if(!(*plc)->active_tags || !(*plc)->conn_tags) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unable to create active tag vector!");
                    rc = PLCTAG_ERR_NO_MEM;
                }

                /* initialize timestamp tracking */
                (*plc)->last_packet_time_ms = time_ms();
                (*plc)->next_auto_sync_time_ms = 0;

                /* create the PLC mutex to protect the tag list.  Not if the vector failed: keep its error. */
                if(rc == PLCTAG_STATUS_OK && (rc = mutex_init(&((*plc)->mutex))) != PLCTAG_STATUS_OK) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unable to create new mutex, error %s!", plc_tag_decode_error(rc));
                    rc = PLCTAG_ERR_MUTEX_INIT;
                }

                /*
                 * Before the handler thread starts, as on CIP.  The socket object lives as long as the PLC: reconnects close
                 * and reopen it, and its wake channel is how other threads wake the handler.
                 */
                if(rc == PLCTAG_STATUS_OK && (rc = socket_create(&((*plc)->sock))) != PLCTAG_STATUS_OK) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unable to create PLC socket, error %s!",
                           plc_tag_decode_error(rc));
                }

                if(rc == PLCTAG_STATUS_OK) {
                    /* the defaults; a value in the tag string is applied below, as for a joining tag. */
                    (*plc)->max_requests_in_flight = MB_DEFAULT_REQUESTS_IN_FLIGHT;
                    atomic_init_int32(&(*plc)->max_requests_in_flight_setting, MB_DEFAULT_REQUESTS_IN_FLIGHT);

                    /* Initialize PLC state before making it visible to other threads */
                    (*plc)->state = PLC_CONNECT_START;
                    atomic_init_int32(&(*plc)->connection_inactivity_timeout_ms, MODBUS_INACTIVITY_TIMEOUT);
                    atomic_init_int32(&(*plc)->connection_retry_max_delay_ms, RETRY_WAIT_MAX_MS);
                    atomic_init_int32(&(*plc)->connection_max_reply_wait_ms, CONN_MAX_REPLY_WAIT_MS);
                    atomic_init_int32(&(*plc)->connection_status, PLCTAG_CONN_STATUS_DOWN);
                    conn_stats_init(&(*plc)->stats);

                    /* conn_event_ring_write_idx always points at the ring slot holding the
                     * current state, not the next free slot: mb_plc_publish_event() dedups
                     * a new event against ring[write_idx] before writing ring[write_idx+1],
                     * and a connection tag seeds event_ring_read_idx to this same index to
                     * mean "I've already seen this one." Both of those need ring[0] to hold
                     * a real DOWN entry, not the zeroed garbage rc_alloc() leaves behind. */
                    (*plc)->conn_event_ring[0].event_type = PLCTAG_EVENT_CONN_STATUS_DOWN;
                    (*plc)->conn_event_ring[0].status = PLCTAG_STATUS_OK;
                    atomic_init_int32(&(*plc)->conn_event_ring_write_idx, 0);

                    /* Calculate initial disconnect deadline */
                    (*plc)->cached_inactivity_timeout_ms = atomic_get_int32(&(*plc)->connection_inactivity_timeout_ms);
                    (*plc)->disconnect_at_time_ms = (*plc)->last_packet_time_ms + (*plc)->cached_inactivity_timeout_ms;

                    /* Add the new PLC to the global list. We already have the mutex,
                     * so no duplicate can be created by another thread. The struct is
                     * fully initialized and the mutex exists, so other threads can
                     * safely find and use this PLC. */
                    (*plc)->next = plcs;
                    plcs = *plc;
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "New PLC added to the global PLC list.");
                }
            }
        } else {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unable to allocate Modbus PLC object!");
            rc = PLCTAG_ERR_NO_MEM;
        }

        /* still under mb_mutex, so mb_teardown() sees either no PLC or one with its handler thread set. */
        if(rc == PLCTAG_STATUS_OK) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Initializing new PLC.");

            /*
             * With deferred cleanup, the handler thread does NOT need to hold an explicit
             * reference to the PLC. The tags hold the references through tag->plc pointers.
             * When the handler thread exits, it will not decrement the refcount, so the PLC
             * will stay alive as long as tags reference it. When the last tag is destroyed,
             * its destructor will release the final PLC reference and trigger PLC destruction
             * via deferred cleanup.
             */
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0,
                   "Handler thread will reference PLC through task parameter (no explicit rc_inc).");

            rc = thread_create(&((*plc)->handler_thread), modbus_plc_handler, 32768 /* ignored */, (void *)(*plc));
            if(rc != PLCTAG_STATUS_OK) {
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unable to create new handler thread, error %s!",
                       plc_tag_decode_error(rc));
            } else {
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Created thread %p.", (void *)(*plc)->handler_thread);
            }
        }
    }

    /*
     * The PLC takes the latest value it is given, from the tag that creates it or one that joins it.  Only a value in
     * the tag string counts: a tag without one must not reset the PLC to the default.  Out of range is clamped with a
     * warning; create does not fail on it (#689).
     */
    if(rc == PLCTAG_STATUS_OK && *plc) {
        if(attr_get_str(attribs, "connection_inactivity_timeout_ms", NULL)) {
            mb_plc_set_inactivity_timeout_ms(*plc, 0,
                                             attr_get_int(attribs, "connection_inactivity_timeout_ms", MODBUS_INACTIVITY_TIMEOUT));
        }

        if(attr_get_str(attribs, "connection_retry_max_delay_ms", NULL)) {
            mb_plc_set_retry_max_delay_ms(*plc, 0, attr_get_int(attribs, "connection_retry_max_delay_ms", RETRY_WAIT_MAX_MS));
        }

        if(attr_get_str(attribs, "connection_max_reply_wait_ms", NULL)) {
            mb_plc_set_max_reply_wait_ms(*plc, 0, attr_get_int(attribs, "connection_max_reply_wait_ms", CONN_MAX_REPLY_WAIT_MS));
        }

        if(attr_get_str(attribs, "max_requests_in_flight", NULL)) {
            mb_plc_set_max_requests_in_flight(*plc, 0,
                                              attr_get_int(attribs, "max_requests_in_flight", MB_DEFAULT_REQUESTS_IN_FLIGHT));
        }
    }

    if(rc != PLCTAG_STATUS_OK && *plc) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "PLC lookup or creation failed!");

        /* clean up. */
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "rc_dec: Releasing the reference to the PLC due to creation error!");
        *plc = rc_dec(*plc);
    }

    if(out_is_new) { *out_is_new = (is_new != 0); }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Done.");

    return rc;
}


/* never enter this from within the handler thread itself! */
void modbus_plc_destructor(void *plc_arg) {
    modbus_plc_p plc = (modbus_plc_p)plc_arg;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Starting.");

    if(!plc) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Destructor called with null pointer!");
        return;
    }

    /* remove the plc from the list. */
    critical_block(&mb_mutex) {
        modbus_plc_p *walker = &plcs;

        /*
         * FIXME - this has an ABA problem.  We should compare the host, port and
         * connection group ID to be sure we have the right one.  Even then we
         * could have a new connection that matches the same parameters.
         */

        while(*walker && *walker != plc) { walker = &((*walker)->next); }

        if(*walker) {
            /* unlink the list. */
            *walker = plc->next;
            plc->next = NULL;
        } else {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "PLC not found in the list!");
        }
    }

    /* shut down the thread. */
    if(plc->handler_thread) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Terminating Modbus handler thread %p.", (void *)plc->handler_thread);

        /* set the flag to cause the thread to terminate. */
        atomic_set_bool(&plc->flags.terminate, true);

        /* Signal the socket to free the thread.  This is before thread_join(), so the handler may still be running. */
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Waking Modbus handler thread %p.", (void *)plc->handler_thread);
        critical_block(&plc->mutex) {
            if(plc->sock) {
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Waking socket directly.");
                socket_wake(plc->sock);
            }
        }

        /* wait for the thread to terminate and destroy it. */
        thread_join(plc->handler_thread);
        thread_destroy(&plc->handler_thread);

        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Modbus handler thread %p destroyed.", (void *)plc->handler_thread);

        plc->handler_thread = NULL;
    }

    if(plc->mutex.initialized) {
        mutex_destroy(&plc->mutex);
    }

    if(plc->sock) {
        socket_destroy(&plc->sock);
        plc->sock = NULL;
    }

    if(plc->server) {
        mem_free(plc->server);
        plc->server = NULL;
    }

    /* destroy the active tag vector */
    if(plc->active_tags) {
        if(vector_length(plc->active_tags) > 0) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0,
                   "There are tags still remaining in the active tag list, memory leak possible!");
        }
        vector_destroy(plc->active_tags);
        plc->active_tags = NULL;
    }

    if(plc->conn_tags) {
        vector_destroy(plc->conn_tags);
        plc->conn_tags = NULL;
    }


    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Done.");
}


/**
 * @brief Reset all pending requests for a Modbus PLC.
 *
 * This function resets all pending requests for a Modbus PLC by clearing
 * the request slots and resetting the tags to their request state if they were waiting for
 * a response. This is typically called when the socket is disconnected or has an error.
 *
 * This closes the socket if it is open!
 *
 * This resets all the flags and data lengths to their initial state.
 *
 * @param plc Pointer to the Modbus PLC structure.
 * @return int Status code indicating success or failure.
 */
static int reset_plc(modbus_plc_p plc) {
    pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Starting reset_plc() - connection will be closed.");

    if(!plc) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Null PLC pointer passed!");
        return PLCTAG_ERR_NULL_PTR;
    }

    if(!plc->mutex.initialized) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "PLC mutex is null!");
        return PLCTAG_ERR_NULL_PTR;
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0,
           "Clearing all pending transaction IDs due to socket disconnect. In-flight was: %" PRId32,
           atomic_get_int32(&plc->pending_request_count));

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "MUTEX: Acquire. Resetting PLC.");
    critical_block(&plc->mutex) {
        /*
         * Reset all RESPONSE-state tags back to REQUEST state.
         * Their op_time values are already in the past (responses may take
         * milliseconds), so they naturally stay at the front of active_tags
         * and will fire immediately when the connection is re-established.
         * No op_time update is needed -- the stale past value is intentional.
         *
         * No tag's api_mutex is needed.  plc->mutex keeps out every other change to
         * pending_transaction_id and the request count, and only this thread sets a RESPONSE
         * state.  op changes by compare-and-set, so a tag some other thread moved out of its
         * RESPONSE state is skipped.
         */
        int active_count = vector_length(plc->active_tags);
        for(int i = 0; i < active_count; i++) {
            modbus_tag_p cur = vector_get(plc->active_tags, i);
            tag_op_type_t op = TAG_OP_IDLE;
            tag_op_type_t next = TAG_OP_IDLE;

            if(!cur) { continue; }

            op = tag_op_get(cur);
            switch(op) {
                case TAG_OP_READ_RESPONSE: next = TAG_OP_READ_REQUEST; break;
                case TAG_OP_AUTO_READ_RESPONSE: next = TAG_OP_AUTO_READ_REQUEST; break;
                case TAG_OP_WRITE_RESPONSE: next = TAG_OP_WRITE_REQUEST; break;
                case TAG_OP_AUTO_WRITE_RESPONSE: next = TAG_OP_AUTO_WRITE_REQUEST; break;
                default: continue;
            }

            if(atomic_compare_and_set_int32(&cur->op, (int32_t)op, (int32_t)next) != (int32_t)op) { continue; }

            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Resetting tag %" PRId32 " from %s to %s due to socket disconnect.",
                   cur->tag_id, op_to_str(op), op_to_str(next));

            cur->pending_transaction_id = 0;
        }

        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "After reset, in-flight count is: %" PRId32,
               atomic_get_int32(&plc->pending_request_count));

        /* the socket closes below, so nothing is in flight; this frees every slot, aborted requests' too. */
        mem_set(plc->slots, 0, (int)sizeof(plc->slots));
        atomic_set_int32(&plc->pending_request_count, 0);

        if(plc->sock) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Closing socket due to error or disconnect.");
            socket_close(plc->sock);
        } else {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Socket already closed.");
        }

        /* set up the state. */
        atomic_set_bool(&plc->flags.response_ready, false);
        atomic_set_bool(&plc->flags.request_ready, false);
        plc->read_data_len = 0;
        plc->write_data_len = 0;
        plc->write_data_offset = 0;
    }
    pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "MUTEX: Release. PLC reset.");

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Done.");

    return PLCTAG_STATUS_OK;
}


/*
 * The connection failed.  These requests end with PLCTAG_ERR_BAD_CONNECTION, and reset_plc() sends all others again:
 *   - a plc_tag_write() that the device can have: sent again, the device could do it twice.  If anything is not
 *     acknowledged, there is no telling which request it belongs to, and every write is sent again.
 *   - a read whose reply is later than connection_max_reply_wait_ms, but not the read of a create.
 * A late request that is sent again goes behind the requests that wait: a device that never answers it does not stop
 * the rest.  Handler thread only, with no lock held.
 */
static void end_lost_requests(modbus_plc_p plc) {
    bool arrived = !socket_discard_unacked(plc->sock);

    for(size_t i = 0; i < MAX_MODBUS_REQUESTS; i++) {
        modbus_tag_p tag = NULL;
        bool unsent = false;
        bool late = false;

        critical_block(&plc->mutex) {
            if(plc->slots[i].tag) { tag = rc_inc(plc->slots[i].tag); }
            /* built, and not all of it went to the socket. */
            unsent = (tag && atomic_get_bool(&plc->flags.request_ready) && plc->request_tag_id == tag->tag_id);
            late = slot_is_late_unsafe(plc, i);
        }

        if(late) { conn_stats_request_timeout(&plc->stats); }

        if(!tag) { continue; }

        critical_block(&tag->api_mutex) {
            /* only this thread sets a RESPONSE state, so it is still the same operation, or it was aborted. */
            tag_op_type_t op = tag_op_get(tag);
            bool is_read = (op == TAG_OP_READ_RESPONSE || op == TAG_OP_AUTO_READ_RESPONSE);
            bool is_write = (op == TAG_OP_WRITE_RESPONSE || op == TAG_OP_AUTO_WRITE_RESPONSE);
            bool lost_write = (op == TAG_OP_WRITE_RESPONSE && arrived && !unsent);

            if(lost_write || (is_read && late && tag->create_done)) {
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id,
                       "The connection failed after this request was sent, so it is not sent again.");
                if(is_read) {
                    finish_read_unsafe(plc, tag, PLCTAG_ERR_BAD_CONNECTION);
                } else {
                    finish_write_unsafe(plc, tag, PLCTAG_ERR_BAD_CONNECTION);
                }
                plc_tag_generic_handle_event_callbacks_unsafe((plc_tag_p)tag);
                plc_tag_generic_wake_tag((plc_tag_p)tag);
            } else if((is_read || is_write) && late) {
                critical_block(&plc->mutex) {
                    move_tag_sorted_unsafe(plc, tag, vector_find_index(plc->active_tags, tag), time_ms());
                }
            }
        }

        rc_dec(tag);
    }
}


/*
 * A failed connect or a lost connection: close it and wait in PLC_ERR_WAIT before connecting again.
 * The backoff makes a connection that keeps dropping wait longer and longer, so a device that
 * accepts and then closes at once does not get reconnected to hundreds of times a second.
 */
static void retry_later(modbus_plc_p plc, backoff_t *retry_backoff, int64_t *err_delay_until) {
    int64_t retry_wait_ms = 0;

    end_lost_requests(plc);
    reset_plc(plc);
    mb_plc_set_conn_status(plc, PLCTAG_CONN_STATUS_DOWN);

    /* the cap is read on every retry, as on CIP. */
    backoff_set_max_ms(retry_backoff, atomic_get_int32(&plc->connection_retry_max_delay_ms));
    retry_wait_ms = backoff_retry_wait_ms(retry_backoff, time_ms());
    *err_delay_until = time_ms() + retry_wait_ms;
    conn_stats_retry_wait(&plc->stats, retry_wait_ms);

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Retry %" PRIu32 ", waiting %" PRId64 "ms before reconnecting.",
           retry_backoff->attempts, retry_wait_ms);

    plc->state = PLC_ERR_WAIT;
}


THREAD_FUNC(modbus_plc_handler) {
    int rc = PLCTAG_STATUS_OK;
    modbus_plc_p plc = (modbus_plc_p)arg;
    backoff_t retry_backoff;
    int64_t err_delay_until = 0;
    int sock_events = SOCK_EVENT_NONE;
    int waitable_events = SOCK_EVENT_NONE;
    int32_t timeout_ms = 0;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Starting.");

    if(!plc) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Null PLC pointer passed!");
        THREAD_RETURN(0);
    }

    backoff_init(&retry_backoff, RETRY_WAIT_INITIAL_MS, atomic_get_int32(&plc->connection_retry_max_delay_ms));

    handler_plc = plc;

    while(!atomic_get_bool(&plc->flags.terminate) && atomic_get_bool(&lib_active)) {
        int64_t wait_time_ms = MODBUS_IDLE_WAIT_TIMEOUT;
        int64_t tickle_start_us, tickle_end_us;
        bool late = false;

        /*
         * The safe point for max_requests_in_flight: between passes, so one pass sees one limit.  Every use is a
         * "pending < max" gate on a new send, so a lower limit sends nothing new until the requests in flight
         * finish below it, and a higher one sends more at once.  Nothing is sized by it.
         */
        plc->max_requests_in_flight = atomic_get_int32(&plc->max_requests_in_flight_setting);

        tickle_start_us = time_us();
        rc = tickle_all_tags(plc, &wait_time_ms);
        tickle_end_us = time_us();
        plc->cycle_tickle_time_sum_us += (tickle_end_us - tickle_start_us);

        /* the tickle sends and completes requests, so publish the count before any wait. */
        conn_stats_requests_in_flight(&plc->stats, atomic_get_int32(&plc->pending_request_count));

        if(rc != PLCTAG_STATUS_OK) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Error %s tickling tags!", plc_tag_decode_error(rc));
            /* FIXME - what should we do here? */
        }

        /* if there is still a response marked ready, clean it up.
         * We must protect this with the mutex because responses can be received
         * while tickle_all_tags() is running. A tag's response might arrive
         * after its tag_op_read_response_unsafe() check but before tickle_all_tags()
         * completes, so we need atomic access to the flag. */
        critical_block(&plc->mutex) {
            if(atomic_get_bool(&plc->flags.response_ready)) {
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Orphan response found.");
                atomic_set_bool(&plc->flags.response_ready, false);
                plc->read_data_len = 0;
            }

            late = reply_is_late_unsafe(plc);
        }

        if(late) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "No reply within connection_max_reply_wait_ms, dropping the connection.");
            retry_later(plc, &retry_backoff, &err_delay_until);
            continue;
        }

        switch(plc->state) {
            case PLC_CONNECT_START:
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "in PLC_CONNECT_START state.");

                /* Reset the disconnect deadline when entering connection state */
                plc->last_packet_time_ms = time_ms();
                timeout_ms = atomic_get_int32(&plc->connection_inactivity_timeout_ms);
                plc->cached_inactivity_timeout_ms = timeout_ms;
                plc->disconnect_at_time_ms = plc->last_packet_time_ms + timeout_ms;
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Resetting disconnect deadline to %" PRId64 " (timeout=%dms)",
                       plc->disconnect_at_time_ms, timeout_ms);

                mb_plc_set_conn_status(plc, PLCTAG_CONN_STATUS_CONNECTING);

                /* reset the PLC to initial state, including closing the socket */
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Calling reset_plc() from PLC_CONNECT_START state.");
                reset_plc(plc);

                /* connect to the PLC */
                rc = connect_plc(plc);
                if(rc == PLCTAG_STATUS_PENDING) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0,
                           "Socket connection process started.  Going to PLC_CONNECT_WAIT state.");
                    plc->state = PLC_CONNECT_WAIT;
                } else if(rc == PLCTAG_STATUS_OK) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Successfully connected to the PLC.  Going to PLC_READY state.");

                    backoff_connected(&retry_backoff, time_ms());

                    /* Update timestamp for inactivity tracking now that we're connected */
                    plc->last_packet_time_ms = time_ms();
                    int32_t timeout_ms = atomic_get_int32(&plc->connection_inactivity_timeout_ms);
                    plc->cached_inactivity_timeout_ms = timeout_ms;
                    plc->disconnect_at_time_ms = plc->last_packet_time_ms + timeout_ms;
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0,
                           "Updated last_packet_time_ms=%" PRId64 ", disconnect_at=%" PRId64
                           " (connection succeeded immediately in PLC_CONNECT_START).",
                           plc->last_packet_time_ms, plc->disconnect_at_time_ms);

                    plc->state = PLC_READY;
                } else {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Error %s received while starting socket connection.",
                           plc_tag_decode_error(rc));

                    /* the connect failed, so the connection is down before the retry wait starts. */
                    retry_later(plc, &retry_backoff, &err_delay_until);
                }
                break;

            case PLC_CONNECT_WAIT:
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "in PLC_CONNECT_WAIT state.");
                mb_plc_set_conn_status(plc, PLCTAG_CONN_STATUS_CONNECTING);
                rc = socket_connect_tcp_check(plc->sock, SOCKET_CONNECT_TIMEOUT);
                if(rc == PLCTAG_STATUS_OK) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Socket connected, going to state PLC_READY.");

                    /* Update timestamp for inactivity tracking now that we're connected */
                    plc->last_packet_time_ms = time_ms();
                    timeout_ms = atomic_get_int32(&plc->connection_inactivity_timeout_ms);
                    plc->cached_inactivity_timeout_ms = timeout_ms;
                    plc->disconnect_at_time_ms = plc->last_packet_time_ms + timeout_ms;
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0,
                           "Updated last_packet_time_ms=%" PRId64 ", disconnect_at=%" PRId64
                           " (connection established in PLC_CONNECT_WAIT).",
                           plc->last_packet_time_ms, plc->disconnect_at_time_ms);

                    backoff_connected(&retry_backoff, time_ms());

                    plc->state = PLC_READY;
                } else if(rc == PLCTAG_ERR_TIMEOUT
                          && time_ms() - plc->last_packet_time_ms < atomic_get_int32(&plc->connection_max_reply_wait_ms)) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Still waiting for socket to connect.");

                    /* do not wait more.   The TCP connection check will wait in select(). */
                } else {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Error %s received while waiting for socket connection.",
                           plc_tag_decode_error(rc));

                    /* the connect failed, so the connection is down before the retry wait starts. */
                    retry_later(plc, &retry_backoff, &err_delay_until);
                }
                break;

            case PLC_READY:
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "in PLC_READY state.");
                mb_plc_set_conn_status(plc, PLCTAG_CONN_STATUS_UP);

                /* make sure that our timeout period has not changed */
                if(plc->cached_inactivity_timeout_ms != atomic_get_int32(&plc->connection_inactivity_timeout_ms)) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0,
                           "Inactivity timeout changed from %" PRId32 "ms to %" PRId32 "ms, updating disconnect deadline.",
                           plc->cached_inactivity_timeout_ms, atomic_get_int32(&plc->connection_inactivity_timeout_ms));
                    plc->cached_inactivity_timeout_ms = atomic_get_int32(&plc->connection_inactivity_timeout_ms);
                    plc->disconnect_at_time_ms = plc->last_packet_time_ms + plc->cached_inactivity_timeout_ms;
                }

                /* calculate what events we should be waiting for. */
                waitable_events = SOCK_EVENT_DEFAULT_MASK | SOCK_EVENT_CAN_READ;

                /* if there is a request queued for sending, send it. */
                if(atomic_get_bool(&plc->flags.request_ready)) { waitable_events |= SOCK_EVENT_CAN_WRITE; }

                /* wait using calculated time from tickle_all_tags */
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Waiting up to %" PRId64 "ms for socket events.", wait_time_ms);
                {
                    int64_t wait_start_us = time_us();
                    sock_events = socket_wait_event(plc->sock, waitable_events, (int)wait_time_ms);
                    plc->cycle_wait_time_sum_us += (time_us() - wait_start_us);
                }
                if(sock_events & SOCK_EVENT_TIMEOUT) {
                    int64_t current_time = time_ms();
                    int64_t idle_time = current_time - plc->last_packet_time_ms;
                    int32_t inactivity_timeout_ms = plc->cached_inactivity_timeout_ms;

                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0,
                           "Socket wait timed out. Idle for %" PRId64 "ms. Pending requests: %" PRId32, idle_time,
                           atomic_get_int32(&plc->pending_request_count));

                    /* Only disconnect if truly idle AND no pending responses expected */
                    if(idle_time >= inactivity_timeout_ms && atomic_get_int32(&plc->pending_request_count) == 0) {
                        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0,
                               "Inactivity timeout reached after %" PRId64 "ms idle (threshold=%dms). current_time=%" PRId64
                               ", last_packet_time=%" PRId64 ". Calling reset_plc() and going to PLC_IDLE_WAIT.",
                               idle_time, inactivity_timeout_ms, current_time, plc->last_packet_time_ms);

                        /* reset the PLC state */
                        mb_plc_set_conn_status(plc, PLCTAG_CONN_STATUS_DISCONNECTING);
                        reset_plc(plc);
                        mb_plc_set_conn_status(plc, PLCTAG_CONN_STATUS_DOWN);

                        /* go to the state where we wait for something to happen. */
                        plc->state = PLC_IDLE_WAIT;
                    } else if(atomic_get_int32(&plc->pending_request_count) > 0) {
                        /* Timeout while waiting for responses, just continue waiting */
                        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0,
                               "Socket timeout while waiting for %" PRId32 " pending response(s) (idle %" PRId64
                               "ms), continuing to wait.",
                               atomic_get_int32(&plc->pending_request_count), idle_time);
                    } else {
                        /* Timeout was for auto-sync, continue immediately */
                        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Auto-sync timeout, continuing.");
                    }
                }

                /*
                 * a closed connection can still hold answers: read them first.  The read hits EOF once they are gone.
                 * A reset is reported as an error as well, and still leaves what arrived before it to read.
                 */
                if((sock_events & SOCK_EVENT_DISCONNECT) && (sock_events & SOCK_EVENT_CAN_READ)) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Peer closed the connection; reading the responses it sent first.");
                    plc->state = PLC_RECEIVE_RESPONSE;
                    break;
                }

                /* check for socket errors or disconnects. */
                if((sock_events & SOCK_EVENT_ERROR) || (sock_events & SOCK_EVENT_DISCONNECT)) {
                    if(sock_events & SOCK_EVENT_DISCONNECT) {
                        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unexepected socket disconnect!");
                    } else {
                        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unexpected socket error!");
                    }

                    retry_later(plc, &retry_backoff, &err_delay_until);
                    break;
                }

                /* preference pushing requests to the PLC */
                if(sock_events & SOCK_EVENT_CAN_WRITE) {
                    if(atomic_get_bool(&plc->flags.request_ready)) {
                        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0,
                               "There is a request ready to send and we can send, going to state PLC_SEND_REQUEST.");
                        plc->state = PLC_SEND_REQUEST;
                        break;
                    } else {
                        /* clear the buffer indexes just in case */
                        plc->write_data_len = 0;
                        plc->write_data_offset = 0;
                        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Request ready state changed while we waited for the socket.");
                    }
                }

                if(sock_events & SOCK_EVENT_CAN_READ) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "We can receive a response going to state PLC_RECEIVE_RESPONSE.");
                    plc->state = PLC_RECEIVE_RESPONSE;
                    break;
                }

                if(sock_events & SOCK_EVENT_TIMEOUT) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Timed out waiting for something to happen.");
                }

                if(sock_events & SOCK_EVENT_WAKE_UP) { pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Someone woke us up."); }

                break;

            case PLC_SEND_REQUEST:
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "in PLC_SEND_REQUEST state.");

                mb_plc_publish_event(plc, TAG_CONN_EVENT_SEND_REQUEST_STARTED, PLCTAG_STATUS_OK);
                {
                    int64_t send_start_us = time_us();
                    rc = send_request(plc);
                    plc->cycle_send_time_sum_us += (time_us() - send_start_us);
                }
                if(rc == PLCTAG_STATUS_OK) {
                    mb_plc_publish_event(plc, TAG_CONN_EVENT_SEND_REQUEST_COMPLETED, PLCTAG_STATUS_OK);
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Request sent, going to back to state PLC_READY.");
                    plc->cycle_count++;
                    conn_stats_request_sent(&plc->stats);

                    atomic_set_bool(&plc->flags.request_ready, false);
                    plc->write_data_len = 0;
                    plc->write_data_offset = 0;

                    plc->state = PLC_READY;
                } else if(rc == PLCTAG_STATUS_PENDING) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Not all data written, will try again.");
                } else {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Resetting PLC due to write error %s.", plc_tag_decode_error(rc));
                    retry_later(plc, &retry_backoff, &err_delay_until);
                }

                /* if we did not send all the packet, we stay in this state and keep trying. */


                break;


            case PLC_RECEIVE_RESPONSE:
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "in PLC_RECEIVE_RESPONSE state.");

                /* get a packet */
                mb_plc_publish_event(plc, TAG_CONN_EVENT_RECEIVE_RESPONSE_STARTED, PLCTAG_STATUS_OK);
                rc = receive_response(plc);
                if(rc == PLCTAG_STATUS_OK) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Response ready, going back to PLC_READY state.");
                    mb_plc_publish_event(plc, TAG_CONN_EVENT_RECEIVE_RESPONSE_COMPLETED, PLCTAG_STATUS_OK);
                    conn_stats_response_received(&plc->stats);
                    atomic_set_bool(&plc->flags.response_ready, true);
                    plc->state = PLC_READY;
                } else if(rc == PLCTAG_STATUS_PENDING) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Response not complete, continue reading data.");
                } else {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Reconnecting due to read error %s.", plc_tag_decode_error(rc));
                    retry_later(plc, &retry_backoff, &err_delay_until);
                }

                /* in all cases we want to cycle through the state machine immediately. */

                break;


            case PLC_IDLE_WAIT:
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "in PLC_IDLE_WAIT state.");
                mb_plc_set_conn_status(plc, PLCTAG_CONN_STATUS_IDLE_WAIT);

                /* Check if any tags need connection (active_tags is non-empty).
                 * All access to active_tags must hold plc->mutex -- mb_read_start_unsafe()/
                 * mb_write_start_unsafe() insert into it under that same lock. */
                bool has_active_tags = false;
                critical_block(&plc->mutex) {
                    /* a tag only waiting to expire needs no connection. */
                    for(int i = 0; i < vector_length(plc->active_tags) && !has_active_tags; i++) {
                        modbus_tag_p t = vector_get(plc->active_tags, i);
                        has_active_tags = (t && tag_op_get(t) != TAG_OP_IDLE_EXPIRY);
                    }
                }
                if(has_active_tags) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0,
                           "PLC has active tags needing connection, transitioning to PLC_CONNECT_START.");
                    plc->state = PLC_CONNECT_START;
                    break;
                }

                /* wait until something happens. */
                sock_events = socket_wait_event(plc->sock, SOCK_EVENT_DEFAULT_MASK, MODBUS_IDLE_WAIT_TIMEOUT);

                if(sock_events & SOCK_EVENT_TIMEOUT) { pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "PLC idle wait timed out."); }

                break;

            case PLC_ERR_WAIT:
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "in PLC_ERR_WAIT state.");
                mb_plc_set_conn_status(plc, PLCTAG_CONN_STATUS_ERR_WAIT);

                /* wait until done. */
                if(err_delay_until > time_ms()) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Waiting for at least %" PRId64 "ms.",
                           (err_delay_until - time_ms()));
                    socket_wait_event(plc->sock, SOCK_EVENT_WAKE_UP | SOCK_EVENT_TIMEOUT, (int)(err_delay_until - time_ms()));
                } else {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Error wait is over, going to state PLC_CONNECT_START.");
                    plc->state = PLC_CONNECT_START;
                }
                break;

            default:
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unknown state %d!", plc->state);
                plc->state = PLC_CONNECT_START;
                break;
        }

        /* wait if needed, could be signalled already. */
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Handler thread exiting.");

    /* With deferred cleanup thread, we do NOT call rc_dec() here.
     * The tags hold references to the PLC through their tag->plc pointers.
     * When each tag is destroyed, its destructor calls rc_dec() on the PLC.
     * The last tag's destructor will trigger the PLC destructor via deferred cleanup.
     *
     * If we called rc_dec() here, we could trigger PLC destruction while teardown
     * code is still running and trying to access the PLC (race condition).
     */
    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0,
           "Handler thread exiting without decrementing PLC reference (deferred cleanup will handle it).");


    THREAD_RETURN(0);
}


void wake_plc_thread(modbus_plc_p plc) {
    modbus_plc_p plc_ref = NULL;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Starting.");

    /* the handler waking itself: its wait time comes from active_tags after this pass, so skip the pipe write. */
    if(plc && plc == handler_plc) { return; }

    if(plc) {
        /* Take a reference to the PLC to safely access it */
        plc_ref = rc_inc(plc);

        if(!plc_ref) {
            /* PLC refcount already hit zero, it's being destroyed or already destroyed */
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "PLC reference count is zero, cannot wake (PLC is being destroyed).");
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Done.");
            return;
        }

        /* Check if PLC is terminating to avoid accessing freed mutex */
        if(atomic_get_bool(&plc_ref->flags.terminate)) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "PLC is terminating, skipping wake.");
            plc_ref = rc_dec(plc_ref);
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Done.");
            return;
        }

        /*
         * Holding a reference guarantees the destructor (and so socket_destroy()
         * and mutex_destroy()) hasn't started, so plc_ref->mutex and plc_ref->sock
         * are still valid.
         */
        critical_block(&plc_ref->mutex) {
            if(plc_ref->sock) {
                socket_wake(plc_ref->sock);
            } else {
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "PLC socket pointer is NULL.");
            }
        }

        /* Release the reference */
        plc_ref = rc_dec(plc_ref);
    } else {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "PLC pointer is NULL!");
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Done.");
}


/**
 * @brief Connect to the PLC.
 *
 * This may be called to (re)establish a connection to the PLC. In that case,
 * we may already have a socket object and a parsed server/port.
 *
 * @param plc
 * @return int
 */
int connect_plc(modbus_plc_p plc) {
    int rc = PLCTAG_STATUS_OK;
    char **server_port = NULL;
    char *server = NULL;
    int port = MODBUS_DEFAULT_PORT;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Starting.");


    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Parsing server host and port from server string.");

    server_port = str_split(plc->server, ":");
    if(!server_port) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unable to split server and port string!");
        return PLCTAG_ERR_BAD_CONFIG;
    }

    if(server_port[0] == NULL) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Server string is malformed or empty!");
        mem_free(server_port);
        return PLCTAG_ERR_BAD_CONFIG;
    } else {
        server = server_port[0];
    }

    if(server_port[1] != NULL) {
        rc = str_to_int(server_port[1], &port);
        if(rc != PLCTAG_STATUS_OK) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unable to extract port number from server string \"%s\"!", plc->server);
            mem_free(server_port);
            server_port = NULL;
            return PLCTAG_ERR_BAD_CONFIG;
        }
    } else {
        port = MODBUS_DEFAULT_PORT;
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Using server \"%s\" and port %d.", server, port);

    /* connect to the socket */
    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Connecting to %s on port %d...", server, port);
    rc = socket_connect_tcp_start(plc->sock, server, port);
    if(rc != PLCTAG_STATUS_OK && rc != PLCTAG_STATUS_PENDING) {
        /* done with the split string. */
        mem_free(server_port);

        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unable to connect to the server \"%s\", got error %s!", plc->server,
               plc_tag_decode_error(rc));
        return rc;
    }

    /* done with the split string. */
    if(server_port) {
        mem_free(server_port);
        server_port = NULL;
    }

    /* clear the state for reading and writing. */
    atomic_set_bool(&plc->flags.request_ready, false);
    atomic_set_bool(&plc->flags.response_ready, false);
    plc->read_data_len = 0;
    plc->write_data_len = 0;
    plc->write_data_offset = 0;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Done with status %s.", plc_tag_decode_error(rc));

    return rc;
}


static int tickle_all_tags(modbus_plc_p plc, int64_t *out_wait_time_ms) {
    int rc = PLCTAG_STATUS_OK;
    modbus_tag_p response_tag = NULL;          /* matched RESPONSE-state tag, ref incremented */
    modbus_tag_p deferred_response_tag = NULL; /* matched tag whose api_mutex was busy */
    modbus_tag_p expired_tag = NULL;           /* idled past destroy_tag_after_idle_sec, ref incremented */
    int64_t min_wait_time = MODBUS_IDLE_WAIT_TIMEOUT;
    int64_t now = time_ms();
    bool has_due_request_pending = false; /* REQUEST-state tag is due now but was not sent this cycle */
    uint16_t response_tid_phase1 = 0;     /* transaction ID of the reply seen in phase 1; its slot frees when it is discarded */

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Starting.");

    /*
     * Phase 1 -- inside plc->mutex.
     *
     * a) Find the tag that owns the pending response (if any).
     * b) (Phase 1b) Walk the due tags: expire IDLE_EXPIRY tags, send one request if a slot
     *    is free, and compute min_wait_time from the first tag due in the future.
     *
     * Response processing is done OUTSIDE the mutex (Phase 2/3) so that
     * tag_op_*_response can acquire plc->mutex for remove/re-insert.
     * The lock ordering is api_mutex -> plc->mutex throughout.
     */
    critical_block(&plc->mutex) {
        uint16_t response_transaction_id = 0;

        /* Extract transaction ID from the pending response buffer. */
        if(atomic_get_bool(&plc->flags.response_ready) && plc->read_data_len >= 2) {
            response_transaction_id = (uint16_t)((uint16_t)plc->read_data[1] + (uint16_t)(plc->read_data[0] << 8));
            response_tid_phase1 = response_transaction_id;
        }

        /* The slot holding this transaction ID names the tag that owns the response; hold a reference. */
        if(response_transaction_id != 0) {
            int slot = slot_find_unsafe(plc, response_transaction_id);
            if(slot >= 0 && plc->slots[slot].tag) {
                response_tag = rc_inc(plc->slots[slot].tag);
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Response TID %u matched tag %" PRId32 ".", response_transaction_id,
                       response_tag ? response_tag->tag_id : 0);
            }
        }

        /* If a response is ready but no tag owns it, discard it now.  An orphaned slot frees here; an unknown ID frees nothing. */
        if(atomic_get_bool(&plc->flags.response_ready) && response_tag == NULL) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "No tag owns response TID %u -- discarding.", response_transaction_id);
            atomic_set_bool(&plc->flags.response_ready, false);
            plc->read_data_len = 0;
            slot_release_unsafe(plc, response_transaction_id);
        }

    } /* end critical_block(&plc->mutex) */

    /*
     * Phase 1b -- due tags.
     *
     * active_tags is sorted by op_time, so every due tag, request or expiry, is ahead of every
     * future tag.  Requests go out in order: the walk skips the (at most MAX_MODBUS_REQUESTS)
     * tags waiting for a reply, sends the first due request tag if a slot is free, and stops at
     * the next one.  One pass is O(requests in flight).
     *
     * A due IDLE_EXPIRY tag met on the way is taken off the list.  A due request tag in front of
     * the expired ones would hide them, so once a second the walk goes through the whole due
     * part of the list for them.  Expiry is on second boundaries, so that is soon enough.
     *
     * plc->mutex is held only to pick the next tag and take a reference on it.  The tag is then
     * worked on with plc->mutex dropped, under its own api_mutex; anything that changes the list
     * takes plc->mutex again.  plc->walk_cursor is the next index to look at, and the list
     * changes keep it on the same tag, so a tag added or removed meanwhile does not make the walk
     * skip or repeat one.  The destroy of an expired tag runs after the walk, with no lock held.
     */
    {
        bool sweep = false;
        bool requests_done = false; /* the first due request tag has been dealt with */

        critical_block(&plc->mutex) {
            sweep = (now >= plc->next_expiry_sweep_ms);
            if(sweep) { plc->next_expiry_sweep_ms = now - (now % 1000) + 1000; }
            plc->walk_cursor = 0;
        }

        for(;;) {
            modbus_tag_p candidate = NULL;
            bool expiry = false;

            critical_block(&plc->mutex) {
                bool done = false;

                while(!candidate && !done && plc->walk_cursor < vector_length(plc->active_tags)) {
                    modbus_tag_p t = vector_get(plc->active_tags, plc->walk_cursor);
                    tag_op_type_t op = TAG_OP_IDLE;

                    plc->walk_cursor++;

                    if(!t) { continue; }

                    op = tag_op_get(t);

                    /* waiting for a reply; its op_time is not a due time. */
                    if(op_is_response(op)) { continue; }

                    /* sorted, so nothing after this is due either. */
                    if(t->op_time > now) {
                        if(t->op_time - now < min_wait_time) { min_wait_time = t->op_time - now; }
                        done = true;
                        continue;
                    }

                    expiry = (op == TAG_OP_IDLE_EXPIRY);

                    if(!expiry) {
                        /* a due request tag behind the first, or with no slot free: it goes on a later pass. */
                        if(requests_done || atomic_get_bool(&plc->flags.request_ready)
                           || atomic_get_int32(&plc->pending_request_count) >= plc->max_requests_in_flight) {
                            requests_done = true;
                            has_due_request_pending = true;
                            done = !sweep; /* only the sweep goes on: it looks for expired tags. */
                            continue;
                        }

                        requests_done = true;
                    }

                    /* the reference keeps the tag while plc->mutex is dropped.  None: it is being destroyed. */
                    candidate = rc_inc(t);
                    if(!candidate && !expiry) { has_due_request_pending = true; }
                }
            }

            if(!candidate) { break; }

            if(mutex_try_lock(&candidate->api_mutex) != PLCTAG_STATUS_OK) {
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Tag %" PRId32 " api_mutex busy; skipping it this pass.", candidate->tag_id);
                if(!expiry) { has_due_request_pending = true; }
            } else if(expiry) {
                bool expired = false;

                /* still due to expire: the application may have used it since it was picked. */
                critical_block(&plc->mutex) {
                    if(tag_op_get(candidate) == TAG_OP_IDLE_EXPIRY && candidate->in_active_vector && candidate->op_time <= now) {
                        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Tag %" PRId32 " idled past its limit.", candidate->tag_id);
                        remove_tag_from_active_unsafe(plc, candidate);
                        tag_op_set(candidate, TAG_OP_IDLE);
                        candidate->op_changed_time = now;
                        expired = true;
                    }
                }

                mutex_unlock(&candidate->api_mutex);

                if(expired) {
                    candidate->expire_next = expired_tag; /* keeps the reference */
                    expired_tag = candidate;
                    candidate = NULL;
                }
            } else {
                /* still a due request: the application may have rescheduled or aborted it since it was picked. */
                if(!op_is_response(tag_op_get(candidate)) && candidate->op_time <= now) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Sending request for tag %" PRId32 " (op=%s).", candidate->tag_id,
                           op_to_str(tag_op_get(candidate)));

                    rc = tickle_tag_unsafe(plc, candidate, now, &min_wait_time);
                    if(rc == PLCTAG_STATUS_PENDING) {
                        rc = PLCTAG_STATUS_OK;
                    } else if(rc != PLCTAG_STATUS_OK) {
                        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Error %s sending request for tag %" PRId32 "!",
                               plc_tag_decode_error(rc), candidate->tag_id);
                    }
                }

                mutex_unlock(&candidate->api_mutex);
            }

            if(candidate) { candidate = rc_dec(candidate); }
        }
    }

    while(expired_tag) {
        modbus_tag_p done = expired_tag;

        expired_tag = done->expire_next;
        done->expire_next = NULL;
        plc_tag_generic_auto_destroy((plc_tag_p)done);
        done = rc_dec(done);
    }

    /*
     * Phase 2 -- outside plc->mutex.
     *
     * Process the matched response tag.  We try mutex_try_lock first; if the
     * tag mutex is busy (user API call in progress), we save it for blocking
     * deferred processing in Phase 3.
     */
    if(response_tag != NULL) {

        if(mutex_try_lock(&response_tag->api_mutex) == PLCTAG_STATUS_OK) {
            /*
             * Re-verify: pending_transaction_id may have been cleared by mb_abort_unsafe
             * while we were outside the mutex.
             */
            if(atomic_get_bool(&plc->flags.response_ready) && response_tag->pending_transaction_id != 0) {
                uint16_t resp_tid = (uint16_t)((plc->read_data_len >= 2)
                                                  ? ((uint16_t)plc->read_data[1] + (uint16_t)(plc->read_data[0] << 8))
                                                  : 0);

                /* Did the tag get aborted before we cause it here? */
                if(resp_tid == response_tag->pending_transaction_id) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Processing response TID %u for tag %" PRId32 ".", resp_tid,
                           response_tag->tag_id);
                    rc = tickle_tag_unsafe(plc, response_tag, time_ms(), &min_wait_time);
                    if(rc == PLCTAG_STATUS_PENDING) {
                        rc = PLCTAG_STATUS_OK;
                    } else if(rc != PLCTAG_STATUS_OK) {
                        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Error %s processing response for tag %" PRId32 "!",
                               plc_tag_decode_error(rc), response_tag->tag_id);
                    }
                } else {
                    /* TID changed (tag was aborted between Phase 1 and now). Discard. */
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0,
                           "TID mismatch after re-verify for tag %" PRId32 " (tag has %u, response has %u); discarding.",
                           response_tag->tag_id, response_tag->pending_transaction_id, resp_tid);
                    atomic_set_bool(&plc->flags.response_ready, false);
                    plc->read_data_len = 0;
                    slot_release(plc, resp_tid);
                }
            } else {
                /* Tag aborted or response already consumed. Discard. */
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0,
                       "Response no longer valid for tag %" PRId32 " (response_ready=%d, pending_tid=%u); discarding.",
                       response_tag->tag_id, atomic_get_bool(&plc->flags.response_ready), response_tag->pending_transaction_id);
                if(atomic_get_bool(&plc->flags.response_ready)) {
                    slot_release(plc, response_tid_phase1);
                    atomic_set_bool(&plc->flags.response_ready, false);
                    plc->read_data_len = 0;
                }
            }

            mutex_unlock(&response_tag->api_mutex);
            response_tag = rc_dec(response_tag);
        } else {
            /* api_mutex busy -- hand off to Phase 3 deferred path. */
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Tag %" PRId32 " api_mutex busy; deferring response processing.",
                   response_tag->tag_id);
            deferred_response_tag = response_tag;
            response_tag = NULL; /* ownership transferred; don't release here */
        }
    }

    /*
     * Phase 3 -- deferred response processing (blocking mutex acquire).
     *
     * We do not hold plc->mutex here, so blocking on api_mutex is safe.
     */
    if(deferred_response_tag != NULL) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Deferred: blocking on api_mutex for tag %" PRId32 ".",
               deferred_response_tag->tag_id);

        mutex_lock(&deferred_response_tag->api_mutex);

        if(atomic_get_bool(&plc->flags.response_ready) && deferred_response_tag->pending_transaction_id != 0) {
            uint16_t resp_tid = (uint16_t)((plc->read_data_len >= 2)
                                              ? ((uint16_t)plc->read_data[1] + (uint16_t)(plc->read_data[0] << 8))
                                              : 0);

            if(resp_tid == deferred_response_tag->pending_transaction_id) {
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Deferred: processing response TID %u for tag %" PRId32 ".",
                       resp_tid, deferred_response_tag->tag_id);
                rc = tickle_tag_unsafe(plc, deferred_response_tag, time_ms(), &min_wait_time);
                if(rc == PLCTAG_STATUS_PENDING) {
                    rc = PLCTAG_STATUS_OK;
                } else if(rc != PLCTAG_STATUS_OK) {
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Error %s in deferred response for tag %" PRId32 "!",
                           plc_tag_decode_error(rc), deferred_response_tag->tag_id);
                }
            } else {
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0,
                       "Deferred TID mismatch for tag %" PRId32 " (tag %u, response %u); discarding.",
                       deferred_response_tag->tag_id, deferred_response_tag->pending_transaction_id, resp_tid);
                atomic_set_bool(&plc->flags.response_ready, false);
                plc->read_data_len = 0;
                slot_release(plc, resp_tid);
            }
        } else {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0,
                   "Deferred response no longer valid for tag %" PRId32 " (response_ready=%d, pending_tid=%u); discarding.",
                   deferred_response_tag->tag_id, atomic_get_bool(&plc->flags.response_ready), deferred_response_tag->pending_transaction_id);
            if(atomic_get_bool(&plc->flags.response_ready)) {
                slot_release(plc, response_tid_phase1);
                atomic_set_bool(&plc->flags.response_ready, false);
                plc->read_data_len = 0;
            }
        }

        mutex_unlock(&deferred_response_tag->api_mutex);
        deferred_response_tag = rc_dec(deferred_response_tag);
    }

    /*
     * min_wait_time was computed in Phase 1 before any response was processed.
     * If a response was just handled (pending_request_count decremented), capacity
     * may now be available for a tag that was due but unsent.  Only override to 0
     * when there is actually a due REQUEST-state tag waiting (has_due_request_pending),
     * to avoid spinning when all active tags have future op_times.
     */
    critical_block(&plc->mutex) {
        if(!atomic_get_bool(&plc->flags.response_ready) && atomic_get_int32(&plc->pending_request_count) < plc->max_requests_in_flight
           && has_due_request_pending) {
            min_wait_time = 0;
        }
    }

    *out_wait_time_ms = min_wait_time;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Done: %s, wait time %" PRId64 "ms.", plc_tag_decode_error(rc), min_wait_time);

    return rc;
}


static int tag_op_read_request_unsafe(modbus_plc_p plc, modbus_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Starting read request operation for tag %d. In-flight: %" PRId32 "/%d.",
           tag->tag_id, atomic_get_int32(&plc->pending_request_count), plc->max_requests_in_flight);

    if(tag->tag_id == 0) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Tag not ready.");
        return PLCTAG_STATUS_PENDING;
    }

    /* Check if we've hit the concurrency limit */
    if(atomic_get_int32(&plc->pending_request_count) >= plc->max_requests_in_flight) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id,
               "Request concurrency limit reached (%" PRId32 "/%d). Waiting for response.",
               atomic_get_int32(&plc->pending_request_count), plc->max_requests_in_flight);
        return PLCTAG_STATUS_PENDING;
    }

    /* For auto-sync tags: advance auto_sync_next_read to the next future interval.
     * Use a loop to handle the case where auto_sync_next_read is 0 or fell behind
     * by multiple intervals (e.g., after startup or reconnect).  Before the request is
     * built: one that cannot be built is tried again an interval later, not at once. */
    if(tag->auto_sync_read_ms > 0) {
        int64_t now_for_sched = time_ms();
        if(tag->auto_sync_next_read == 0) { tag->auto_sync_next_read = now_for_sched; }
        do { tag->auto_sync_next_read += tag->auto_sync_read_ms; } while(tag->auto_sync_next_read <= now_for_sched);
    }

    /* Create the read request (this sets tag->seq_id) */
    rc = create_read_request(plc, tag);
    if(rc == PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Read request created with transaction_id=%d.", tag->seq_id);

        /* The request is encoded: now the tag gets its transaction ID and a slot. */
        tag->pending_transaction_id = tag->seq_id;
        tag->request_sent_time = time_us();

        critical_block(&plc->mutex) { slot_acquire_unsafe(plc, tag, tag->seq_id); }
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Incremented request count to %" PRId32 "/%d.",
               atomic_get_int32(&plc->pending_request_count), plc->max_requests_in_flight);

        /* plc_tag_read() sets read_in_flight; the create-time read has neither.  An automatic read that has started
         * stays one when they are turned off. */
        bool auto_read = !tag->read_in_flight && (tag->auto_sync_read_ms > 0 || tag_op_get(tag) == TAG_OP_AUTO_READ_REQUEST);
        bool raise_started = auto_read && tag_op_get(tag) != TAG_OP_AUTO_READ_REQUEST;

        /* Flip to RESPONSE state in-place (no movement in active_tags required). */
        tag_op_set(tag, auto_read ? TAG_OP_AUTO_READ_RESPONSE : TAG_OP_READ_RESPONSE);
        tag->op_changed_time = time_ms();
        atomic_set_bool(&plc->flags.request_ready, true);

        /* For auto-sync reads, plc_tag_read() is never called so lib.c does not raise
         * READ_STARTED.  Raise it here when the request is built and sent. */
        if(raise_started) { tag_raise_event((plc_tag_p)tag, PLCTAG_EVENT_READ_STARTED, PLCTAG_STATUS_OK); }

        rc = PLCTAG_STATUS_PENDING;
    } else {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Error %s creating read request!", plc_tag_decode_error(rc));

        /* no longer due, or no other tag on this PLC is sent. */
        critical_block(&plc->mutex) { idle_tag_unsafe(plc, tag, time_ms()); }
        tag->read_complete = 1;
        tag->read_in_flight = 0;
        tag->status = (int8_t)rc;

        tag_raise_event((plc_tag_p)tag, PLCTAG_EVENT_READ_COMPLETED, (int8_t)rc);

        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Read completed event raised for tag %d with status %s.",
               tag->tag_id, plc_tag_decode_error((int8_t)rc));

        rc = PLCTAG_STATUS_OK;
    }

    return rc;
}


/* a read has ended, one way or another.  Hold the tag's api_mutex. */
static void finish_read_unsafe(modbus_plc_p plc, modbus_tag_p tag, int32_t rc) {
    int64_t now = time_ms();

    slot_release(plc, tag->pending_transaction_id);

    tag->pending_transaction_id = 0;
    tag->request_num = 0;
    tag_op_set(tag, TAG_OP_IDLE);
    tag->op_changed_time = now;
    tag->read_in_flight = 0;
    tag->read_complete = 1;
    tag->status = (int8_t)rc;
    conn_stats_tag_ops(&plc->stats, 1, (rc != PLCTAG_STATUS_OK) ? 1 : 0);

    critical_block(&plc->mutex) {
        /* a reply that took longer than the interval skips reads: they do not run back to back. */
        if(tag->auto_sync_read_ms > 0) {
            while(tag->auto_sync_next_read <= now) { tag->auto_sync_next_read += tag->auto_sync_read_ms; }
        }

        idle_tag_unsafe(plc, tag, now);
    }

    tag_raise_event((plc_tag_p)tag, PLCTAG_EVENT_READ_COMPLETED, (int8_t)rc);

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Read completed event raised for tag %d with status %s.", tag->tag_id,
           plc_tag_decode_error((int8_t)rc));
}


static int tag_op_read_response_unsafe(modbus_plc_p plc, modbus_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;
    int64_t now = time_ms();

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Starting read response for tag %d.", tag->tag_id);

    /*
     * Called only after find_response_tag() confirmed a match and response_ready is set.
     * plc->mutex is NOT held here.  pending_request_count is atomic_int32_t so it is
     * safe to decrement without the mutex.
     * No need to re-check state regression: reset_plc() already resets all
     * RESPONSE-state tags back to REQUEST state when the connection drops.
     */
    rc = check_read_response(plc, tag);
    conn_stats_response_time(&plc->stats, time_us() - tag->request_sent_time);

    switch(rc) {
        case PLCTAG_STATUS_PENDING: /* send the next piece */
            /* Partial response: need to send another request for remaining data.
             * The tag stays in active_tags; op_time is already in the past so it
             * fires again on the next send-request pass. */
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Partial read response for tag %d, sending another request.",
                   tag->tag_id);

            slot_release(plc, tag->pending_transaction_id);

            atomic_set_bool(&plc->flags.response_ready, false);

            tag->pending_transaction_id = 0;
            tag_op_set(tag, (tag_op_get(tag) == TAG_OP_AUTO_READ_RESPONSE) ? TAG_OP_AUTO_READ_REQUEST : TAG_OP_READ_REQUEST);
            tag->op_changed_time = now;
            tag->request_start_time = now;
            /* fire on the next pass; re-sort so the scans, which stop early, see it. */
            critical_block(&plc->mutex) { move_tag_sorted_unsafe(plc, tag, vector_find_index(plc->active_tags, tag), now); }
            tag->status = PLCTAG_STATUS_PENDING;

            rc = PLCTAG_STATUS_PENDING;
            break;

        case PLCTAG_STATUS_OK:
            /* fall through */
        default:
            if(rc == PLCTAG_STATUS_OK) {
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Read response complete for tag %d.", tag->tag_id);
            } else {
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Error %s in read response for tag %d!",
                       plc_tag_decode_error(rc), tag->tag_id);
            }

            atomic_set_bool(&plc->flags.response_ready, false);

            /* Calculate and accumulate timing statistics */
            // #if 0
            {
                int64_t queue_time = plc->last_request_sent_time - tag->request_start_time;
                int64_t network_time = now - plc->last_request_sent_time;

                if(plc->timing_sample_count == 0) {
                    plc->queue_time_min = queue_time;
                    plc->queue_time_max = queue_time;
                    plc->network_time_min = network_time;
                    plc->network_time_max = network_time;
                } else {
                    if(queue_time < plc->queue_time_min) { plc->queue_time_min = queue_time; }
                    if(queue_time > plc->queue_time_max) { plc->queue_time_max = queue_time; }
                    if(network_time < plc->network_time_min) { plc->network_time_min = network_time; }
                    if(network_time > plc->network_time_max) { plc->network_time_max = network_time; }
                }
                plc->queue_time_sum += queue_time;
                plc->queue_time_sum_sq += queue_time * queue_time;
                plc->network_time_sum += network_time;
                plc->network_time_sum_sq += network_time * network_time;
                plc->timing_sample_count++;

                if(now - plc->last_stats_report_time >= 1000) {
                    int64_t n = plc->timing_sample_count;
                    if(n > 0) {
                        int64_t q_avg = plc->queue_time_sum / n;
                        int64_t n_avg = plc->network_time_sum / n;
                        int64_t q_var = (plc->queue_time_sum_sq / n) - (q_avg * q_avg);
                        int64_t n_var = (plc->network_time_sum_sq / n) - (n_avg * n_avg);

                        pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, tag->tag_id,
                               "TIMING STATS (%" PRId64 " samples): Queue: min=%" PRId64 " max=%" PRId64 " avg=%" PRId64
                               " var=%" PRId64 "ms | Network: min=%" PRId64 " max=%" PRId64 " avg=%" PRId64 " var=%" PRId64 "ms",
                               n, plc->queue_time_min, plc->queue_time_max, q_avg, q_var, plc->network_time_min,
                               plc->network_time_max, n_avg, n_var);

                        if(plc->cycle_count > 0) {
                            int64_t avg_tickle_us = plc->cycle_tickle_time_sum_us / plc->cycle_count;
                            int64_t avg_wait_us = plc->cycle_wait_time_sum_us / plc->cycle_count;
                            int64_t avg_send_us = plc->cycle_send_time_sum_us / plc->cycle_count;
                            pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, tag->tag_id,
                                   "CYCLE BREAKDOWN (%" PRId64 " cycles): tickle=%" PRId64 "us wait=%" PRId64 "us send=%" PRId64
                                   "us total=%" PRId64 "us",
                                   plc->cycle_count, avg_tickle_us, avg_wait_us, avg_send_us,
                                   avg_tickle_us + avg_wait_us + avg_send_us);
                        }
                    }
                    plc->last_stats_report_time = now;
                }
            }
            // #endif
            finish_read_unsafe(plc, tag, rc);

            rc = PLCTAG_STATUS_OK;
            break;
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Done with status %s.", plc_tag_decode_error(rc));

    return rc;
}


static int tag_op_write_request_unsafe(modbus_plc_p plc, modbus_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id,
           "Starting write request operation for tag %d. In-flight: %" PRId32 "/%d.", tag->tag_id,
           atomic_get_int32(&plc->pending_request_count), plc->max_requests_in_flight);

    if(tag->tag_id == 0) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Tag not ready.");
        return PLCTAG_STATUS_PENDING;
    }

    /* Check if we've hit the concurrency limit */
    if(atomic_get_int32(&plc->pending_request_count) >= plc->max_requests_in_flight) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id,
               "Request concurrency limit reached (%" PRId32 "/%d). Waiting for response.",
               atomic_get_int32(&plc->pending_request_count), plc->max_requests_in_flight);
        return PLCTAG_STATUS_PENDING;
    }

    /* Clear the dirty flag when the first request of the write captures the data.
     * Any data written by the user after this point will set tag_is_dirty
     * again and trigger a follow-up write once this one completes.  Not on later
     * requests of a split write: they carry only their own part of the buffer, so
     * a set that landed after the first request went out would otherwise be lost.
     * Before the request is built: a write that cannot be built is not tried again. */
    if(tag->request_num == 0) { tag->tag_is_dirty = 0; }

    /* Create the write request (this sets tag->seq_id) */
    rc = create_write_request(plc, tag);
    if(rc == PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Write request created with transaction_id=%d.", tag->seq_id);

        /* The request is encoded: now the tag gets its transaction ID and a slot. */
        tag->pending_transaction_id = tag->seq_id;
        tag->request_sent_time = time_us();

        critical_block(&plc->mutex) { slot_acquire_unsafe(plc, tag, tag->seq_id); }
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Incremented request count to %" PRId32 "/%d.",
               atomic_get_int32(&plc->pending_request_count), plc->max_requests_in_flight);

        /* plc_tag_write() sets write_in_flight.  An automatic write that has started stays one when they are turned off. */
        bool auto_write =
            !tag->write_in_flight && (tag->auto_sync_write_ms > 0 || tag_op_get(tag) == TAG_OP_AUTO_WRITE_REQUEST);
        bool raise_started = auto_write && tag_op_get(tag) != TAG_OP_AUTO_WRITE_REQUEST;

        /* Flip to RESPONSE state in-place (no movement in active_tags required). */
        tag_op_set(tag, auto_write ? TAG_OP_AUTO_WRITE_RESPONSE : TAG_OP_WRITE_RESPONSE);
        tag->op_changed_time = time_ms();
        atomic_set_bool(&plc->flags.request_ready, true);

        /* For auto-sync writes, plc_tag_write() is never called so lib.c does not raise
         * WRITE_STARTED.  Raise it here when the request is built and sent. */
        if(raise_started) { tag_raise_event((plc_tag_p)tag, PLCTAG_EVENT_WRITE_STARTED, PLCTAG_STATUS_OK); }

        rc = PLCTAG_STATUS_PENDING;
    } else {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Error %s creating write request!", plc_tag_decode_error(rc));

        /* no longer due, or no other tag on this PLC is sent. */
        critical_block(&plc->mutex) { idle_tag_unsafe(plc, tag, time_ms()); }
        tag->write_complete = 1;
        tag->write_in_flight = 0;
        tag->status = (int8_t)rc;

        tag_raise_event((plc_tag_p)tag, PLCTAG_EVENT_WRITE_COMPLETED, (int8_t)rc);

        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Write completed event raised for tag %d with status %s.",
               tag->tag_id, plc_tag_decode_error((int8_t)rc));

        rc = PLCTAG_STATUS_OK;
    }

    return rc;
}


static int tag_op_write_response_unsafe(modbus_plc_p plc, modbus_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;
    int64_t now = time_ms();

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Starting write response for tag %d.", tag->tag_id);

    /*
     * Called only after find_response_tag() confirmed a match and response_ready is set.
     * plc->mutex is NOT held here.  pending_request_count is atomic_int32_t so it is
     * safe to decrement without the mutex.
     * No need to re-check state regression: reset_plc() already resets all
     * RESPONSE-state tags back to REQUEST state when the connection drops.
     */
    rc = check_write_response(plc, tag);
    conn_stats_response_time(&plc->stats, time_us() - tag->request_sent_time);

    switch(rc) {
        case PLCTAG_STATUS_PENDING: /* send the next piece */
            /* Partial response: need to send another request for remaining data.
             * The tag stays in active_tags; op_time is already in the past so it
             * fires again on the next send-request pass. */
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Partial write response for tag %d, sending another request.",
                   tag->tag_id);

            slot_release(plc, tag->pending_transaction_id);

            atomic_set_bool(&plc->flags.response_ready, false);

            tag->pending_transaction_id = 0;
            tag_op_set(tag, (tag_op_get(tag) == TAG_OP_AUTO_WRITE_RESPONSE) ? TAG_OP_AUTO_WRITE_REQUEST : TAG_OP_WRITE_REQUEST);
            tag->op_changed_time = now;
            /* fire on the next pass; re-sort so the scans, which stop early, see it. */
            critical_block(&plc->mutex) { move_tag_sorted_unsafe(plc, tag, vector_find_index(plc->active_tags, tag), now); }

            rc = PLCTAG_STATUS_PENDING;
            break;

        case PLCTAG_STATUS_OK:
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Write response complete for tag %d.", tag->tag_id);
            /* fall through */
        default:
            if(rc != PLCTAG_STATUS_OK) {
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Error %s in write response for tag %d!",
                       plc_tag_decode_error(rc), tag->tag_id);
            }

            atomic_set_bool(&plc->flags.response_ready, false);

            finish_write_unsafe(plc, tag, rc);

            rc = PLCTAG_STATUS_OK;
            break;
    }

    return rc;
}


/* A write that was sent has ended with rc.  The caller holds the tag's api_mutex, not plc->mutex. */
static void finish_write_unsafe(modbus_plc_p plc, modbus_tag_p tag, int32_t rc) {
    int64_t now = time_ms();

    slot_release(plc, tag->pending_transaction_id);

    tag->pending_transaction_id = 0;
    tag->request_num = 0;
    tag_op_set(tag, TAG_OP_IDLE);
    tag->op_changed_time = now;
    tag->write_complete = 1;
    tag->write_in_flight = 0;
    tag->status = (int8_t)rc;
    conn_stats_tag_ops(&plc->stats, 1, (rc != PLCTAG_STATUS_OK) ? 1 : 0);

    critical_block(&plc->mutex) { idle_tag_unsafe(plc, tag, now); }

    tag_raise_event((plc_tag_p)tag, PLCTAG_EVENT_WRITE_COMPLETED, (int8_t)rc);

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Write completed event raised for tag %d.", tag->tag_id);
}


/**
 * @brief tickle the tag to find out if it has work to do.
 *
 * This will check for aborts, auto-reads, auto-writes, and existing operations.
 *
 * It will wake the tag if the operation completes.
 *
 * @param plc The PLC instance.
 * @param tag The tag to tickle.
 * @param now The current time in milliseconds.
 * @param min_wait_time Pointer to minimum wait time to update (for socket timeout).
 * @return int - PLCTAG_STATUS_OK if done, PLCTAG_STATUS_PENDING if still working, other
 *    on error.
 */
/* Run the tag's operation.  The caller holds the tag's api_mutex, not plc->mutex. */
static int tickle_tag_unsafe(modbus_plc_p plc, modbus_tag_p tag, int64_t now, int64_t *min_wait_time) {
    int rc = PLCTAG_STATUS_OK;
    tag_op_type_t op = tag_op_get(tag);

    /* now and min_wait_time are kept for API compatibility but are not used in this
     * simplified dispatch -- scheduling is handled by tickle_all_tags directly. */
    (void)now;
    (void)min_wait_time;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Starting with tag %d, op=%s.", tag->tag_id, op_to_str(op));

    /*
     * Dispatch to the appropriate operation handler.
     *
     * Tags in active_tags are already in REQUEST or RESPONSE state; abort and
     * auto-sync scheduling are handled outside this function (mb_abort_unsafe removes
     * the tag from active_tags; add_tag and tag_op_read_response_unsafe insert it with
     * the correct op and op_time).
     */
    switch(op) {
        case TAG_OP_IDLE_EXPIRY: /* fall through: tickle_all_tags() handles the expiry. */
        case TAG_OP_IDLE:
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Tag is idle.");
            rc = PLCTAG_STATUS_OK;
            break;

        /* A scheduled auto-sync read only reaches here once its op_time is due. */
        case TAG_OP_READ_SCHEDULED: /* fall through */
        case TAG_OP_AUTO_READ_REQUEST: /* fall through */
        case TAG_OP_READ_REQUEST: rc = tag_op_read_request_unsafe(plc, tag); break;

        case TAG_OP_AUTO_READ_RESPONSE: /* fall through */
        case TAG_OP_READ_RESPONSE: rc = tag_op_read_response_unsafe(plc, tag); break;

        case TAG_OP_AUTO_WRITE_REQUEST: /* fall through */
        case TAG_OP_WRITE_REQUEST: rc = tag_op_write_request_unsafe(plc, tag); break;

        case TAG_OP_AUTO_WRITE_RESPONSE: /* fall through */
        case TAG_OP_WRITE_RESPONSE: rc = tag_op_write_response_unsafe(plc, tag); break;

        default:
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Unknown tag operation %d!", op);
            tag_op_set(tag, TAG_OP_IDLE);
            tag->op_changed_time = time_ms();
            tag->status = (int8_t)PLCTAG_ERR_NOT_IMPLEMENTED;
            plc_tag_generic_wake_tag((plc_tag_p)tag);
            rc = PLCTAG_STATUS_OK;
            break;
    }

    if(op != tag_op_get(tag)) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Tag operation changed from %s to %s.", op_to_str(op),
               op_to_str(tag_op_get(tag)));
        tag->op_changed_time = time_ms();
    }

    /* Dispatch any events raised by the operation handler.  The caller holds the tag's api_mutex. */
    plc_tag_generic_handle_event_callbacks_unsafe((plc_tag_p)tag);

    if(tag->write_complete == 1 || tag->read_complete == 1) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Tag operation complete, waking waiters.");
        plc_tag_generic_wake_tag((plc_tag_p)tag);
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Done.");

    return rc;
}


int receive_response(modbus_plc_p plc) {
    int rc = 0;
    int data_needed = 0;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Starting.");

    /* socket could be closed due to inactivity. */
    if(!plc->sock) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Socket is closed or missing.");
        return PLCTAG_STATUS_OK;
    }

    do {
        /* how much data do we need? */
        if(plc->read_data_len >= MODBUS_MBAP_SIZE) {
            int packet_size = plc->read_data[5] + (plc->read_data[4] << 8);
            data_needed = (MODBUS_MBAP_SIZE + packet_size) - plc->read_data_len;

            pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Packet header read, data_needed=%d, packet_size=%d, read_data_len=%d",
                   data_needed, packet_size, plc->read_data_len);

            if((MODBUS_MBAP_SIZE + packet_size) > PLC_READ_DATA_LEN) {
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Error, packet size, %d, greater than buffer size, %d!",
                       (MODBUS_MBAP_SIZE + packet_size), PLC_READ_DATA_LEN);
                return PLCTAG_ERR_TOO_LARGE;
            } else if(data_needed < 0) {
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Read more than a packet!  Expected %d bytes, but got %d bytes!",
                       (MODBUS_MBAP_SIZE + packet_size), plc->read_data_len);
                return PLCTAG_ERR_TOO_LARGE;
            }
        } else {
            data_needed = MODBUS_MBAP_SIZE - plc->read_data_len;
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Still reading packet header, data_needed=%d, read_data_len=%d",
                   data_needed, plc->read_data_len);
        }

        if(data_needed == 0) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Got all data needed.");
            break;
        }

        /* read the socket. */
        rc = socket_read(plc->sock, plc->read_data + plc->read_data_len, data_needed, SOCKET_READ_TIMEOUT);
        if(rc >= 0) {
            /* got data! Or got nothing, but no error. */
            plc->read_data_len += rc;
            conn_stats_bytes_received(&plc->stats, rc);

            pdebug_dump_bytes(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, plc->read_data, plc->read_data_len);
        } else if(rc == PLCTAG_ERR_TIMEOUT) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Done. Socket read timed out.");
            return PLCTAG_STATUS_PENDING;
        } else {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Error, %s, reading socket!", plc_tag_decode_error(rc));
            return rc;
        }

        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "After reading the socket, total read=%d and data needed=%d.",
               plc->read_data_len, data_needed);
    } while(rc > 0);

    /* are we done? */
    if(data_needed == 0) {
        /* we got our packet. */
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Received full packet.");
        pdebug_dump_bytes(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, plc->read_data, plc->read_data_len);

        if(plc->read_data_len < MODBUS_MIN_RESPONSE_SIZE) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Response of %d bytes is too short to be a valid Modbus reply!",
                   plc->read_data_len);
            plc->read_data_len = 0;
            return PLCTAG_ERR_TOO_SMALL;
        }

        /*
         * The MBAP header is fixed by the spec, so check it here where the whole packet is in
         * hand rather than leaving it to the per-tag handlers.  A non-zero protocol identifier
         * is not Modbus/TCP at all, and a reply carrying somebody else's unit ID is a reply to
         * somebody else -- neither is data we should hand to a tag.
         */
        if(plc->read_data[2] != 0 || plc->read_data[3] != 0) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Response protocol identifier is %u, expected zero!",
                   (unsigned int)((plc->read_data[2] << 8) + plc->read_data[3]));
            plc->read_data_len = 0;
            return PLCTAG_ERR_BAD_DATA;
        }

        if(plc->read_data[6] != plc->server_id) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Response is for unit %u but we are talking to unit %u!",
                   (unsigned int)plc->read_data[6], (unsigned int)plc->server_id);
            plc->read_data_len = 0;
            return PLCTAG_ERR_BAD_DATA;
        }

        /* Update packet timestamp for inactivity tracking */
        plc->last_packet_time_ms = time_ms();
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Updated last_packet_time_ms=%" PRId64 " (received full packet).",
               plc->last_packet_time_ms);

        atomic_set_bool(&plc->flags.response_ready, true);

        rc = PLCTAG_STATUS_OK;
    } else {
        /* data_needed is greater than zero. */
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Received partial packet of %d bytes of %d.", plc->read_data_len,
               (data_needed + plc->read_data_len));
        rc = PLCTAG_STATUS_PENDING;
    }

    /* if we have some data in the buffer, update the inactivity timer. */
    if(plc->read_data_len > 0) {
        plc->last_packet_time_ms = time_ms();
        int32_t timeout_val = atomic_get_int32(&plc->connection_inactivity_timeout_ms);
        plc->disconnect_at_time_ms = plc->last_packet_time_ms + timeout_val;
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Done.");

    return rc;
}


int send_request(modbus_plc_p plc) {
    int rc = 1;
    int data_left = plc->write_data_len - plc->write_data_offset;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Starting.");

    /* check socket, could be closed due to inactivity. */
    if(!plc->sock) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "No socket or socket is closed.");
        return PLCTAG_ERR_BAD_CONNECTION;
    }

    /* if we have some data in the buffer, update the inactivity timer. */
    if(plc->write_data_len > 0) {
        plc->last_packet_time_ms = time_ms();
        int32_t timeout_val = atomic_get_int32(&plc->connection_inactivity_timeout_ms);
        plc->disconnect_at_time_ms = plc->last_packet_time_ms + timeout_val;
    }

    /* is there anything to do? */
    if(!atomic_get_bool(&plc->flags.request_ready)) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "No packet to send!");
        return PLCTAG_ERR_NO_DATA;
    }

    /* try to send some data. */
    rc = socket_write(plc->sock, plc->write_data + plc->write_data_offset, data_left, SOCKET_WRITE_TIMEOUT);
    if(rc >= 0) {
        plc->write_data_offset += rc;
        data_left = plc->write_data_len - plc->write_data_offset;
        conn_stats_bytes_sent(&plc->stats, rc);
    } else if(rc == PLCTAG_ERR_TIMEOUT) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Done.  Timeout writing to socket.");
    } else {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Error, %s, writing to socket!", plc_tag_decode_error(rc));
        return rc;
    }

    /* clean up if full write was done. */
    if(data_left == 0) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Full packet written.");
        pdebug_dump_bytes(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, plc->write_data, plc->write_data_len);

        /* Update packet timestamp for inactivity tracking */
        plc->last_packet_time_ms = time_ms();
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Updated last_packet_time_ms=%" PRId64 " (sent full packet).",
               plc->last_packet_time_ms);

        /* Record when request was sent for timing statistics */
        plc->last_request_sent_time = plc->last_packet_time_ms;

        // plc->flags.request_ready = 0;
        plc->write_data_len = 0;
        plc->write_data_offset = 0;
        plc->response_tag_id = plc->request_tag_id;
        plc->request_tag_id = 0;

        rc = PLCTAG_STATUS_OK;
    } else {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Partial packet written.");
        rc = PLCTAG_STATUS_PENDING;
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, 0, "Done.");

    return rc;
}


/*
 * Advance the MBAP transaction identifier, skipping zero.
 *
 * Zero is reserved: pending_transaction_id == 0 is the "no transaction
 * outstanding" sentinel, so a live request must never carry it. The wrap is
 * done in uint16_t explicitly because a bare ++ on a uint16_t promotes to int
 * and narrows again on store, which -fsanitize=implicit-integer-truncation
 * reports once the value reaches 65535.
 */
static uint16_t next_seq_id(uint16_t current) {
    uint16_t next = (uint16_t)(current + 1);

    if(next == 0) { next = 1; }

    return next;
}


int create_read_request(modbus_plc_p plc, modbus_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;
    uint16_t seq_id = 0;
    int registers_per_request = (MAX_MODBUS_RESPONSE_PAYLOAD * 8) / tag->elem_size;
    int base_register = tag->reg_base + (tag->request_num * registers_per_request);
    int register_count = tag->elem_count - (tag->request_num * registers_per_request);

    plc->seq_id = next_seq_id(plc->seq_id);
    seq_id = plc->seq_id;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Starting.");

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "seq_id=%d", seq_id);
    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "registers_per_request = %d", registers_per_request);
    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "base_register = %d", base_register);
    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "register_count = %d", register_count);

    /* clamp the number of registers we ask for to what will fit. */
    if(register_count > registers_per_request) { register_count = registers_per_request; }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, tag->tag_id,
           "preparing read request for %d registers (of %d total) from base register %d.", register_count, tag->elem_count,
           base_register);

    /* build the read request.
     *    Byte  Meaning
     *      0    High byte of request sequence ID.
     *      1    Low byte of request sequence ID.
     *      2    High byte of the protocol version identifier (zero).
     *      3    Low byte of the protocol version identifier (zero).
     *      4    High byte of the message length.
     *      5    Low byte of the message length.
     *      6    Device address.
     *      7    Function code.
     *      8    High byte of first register address.
     *      9    Low byte of the first register address.
     *     10    High byte of the register count.
     *     11    Low byte of the register count.
     */

    plc->write_data_len = 0;

    /* build the request sequence ID */
    plc->write_data[plc->write_data_len] = (uint8_t)((seq_id >> 8) & 0xFF);
    plc->write_data_len++;
    plc->write_data[plc->write_data_len] = (uint8_t)((seq_id >> 0) & 0xFF);
    plc->write_data_len++;

    /* protocol version is always zero */
    plc->write_data[plc->write_data_len] = 0;
    plc->write_data_len++;
    plc->write_data[plc->write_data_len] = 0;
    plc->write_data_len++;

    /* request packet length */
    plc->write_data[plc->write_data_len] = 0;
    plc->write_data_len++;
    plc->write_data[plc->write_data_len] = 6;
    plc->write_data_len++;

    /* device address */
    plc->write_data[plc->write_data_len] = plc->server_id;
    plc->write_data_len++;

    /* function code depends on the register type. */
    switch(tag->reg_type) {
        case MB_REG_COIL:
            plc->write_data[7] = MB_CMD_READ_COIL_MULTI;
            plc->write_data_len++;
            break;

        case MB_REG_DISCRETE_INPUT:
            plc->write_data[7] = MB_CMD_READ_DISCRETE_INPUT_MULTI;
            plc->write_data_len++;
            break;

        case MB_REG_HOLDING_REGISTER:
            plc->write_data[7] = MB_CMD_READ_HOLDING_REGISTER_MULTI;
            plc->write_data_len++;
            break;

        case MB_REG_INPUT_REGISTER:
            plc->write_data[7] = MB_CMD_READ_INPUT_REGISTER_MULTI;
            plc->write_data_len++;
            break;

        default:
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Unsupported register type %d!", tag->reg_type);
            return PLCTAG_ERR_UNSUPPORTED;
            break;
    }

    /* register base. */
    plc->write_data[plc->write_data_len] = (uint8_t)((base_register >> 8) & 0xFF);
    plc->write_data_len++;
    plc->write_data[plc->write_data_len] = (uint8_t)((base_register >> 0) & 0xFF);
    plc->write_data_len++;

    /* number of elements to read. */
    plc->write_data[plc->write_data_len] = (uint8_t)((register_count >> 8) & 0xFF);
    plc->write_data_len++;
    plc->write_data[plc->write_data_len] = (uint8_t)((register_count >> 0) & 0xFF);
    plc->write_data_len++;

    tag->seq_id = seq_id;
    tag->req_fn_code = plc->write_data[7];
    atomic_set_bool(&plc->flags.request_ready, true);
    plc->request_tag_id = tag->tag_id;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Created read request:");
    pdebug_dump_bytes(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, plc->write_data, plc->write_data_len);

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Done.");

    return rc;
}


/* Read response.
 *    Byte  Meaning
 *      0    High byte of request sequence ID.
 *      1    Low byte of request sequence ID.
 *      2    High byte of the protocol version identifier (zero).
 *      3    Low byte of the protocol version identifier (zero).
 *      4    High byte of the message length.
 *      5    Low byte of the message length.
 *      6    Device address.
 *      7    Function code.
 *      8    First byte of the result.
 *      ...  up to 253 bytes of payload.
 */


int check_read_response(modbus_plc_p plc, modbus_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;
    uint16_t seq_id = (uint16_t)((uint16_t)plc->read_data[1] + (uint16_t)(plc->read_data[0] << 8));
    int partial_read = 0;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Starting.");

    if(seq_id == tag->seq_id) {
        uint8_t has_error = plc->read_data[7] & (uint8_t)0x80;

        /* the operation is complete regardless of the outcome. */
        // tag->flags.operation_complete = 1;

        /*
         * The transaction ID only says the server is answering this request.  It does not say
         * it is answering the question we asked: the function code has to match too, or we
         * decode a coil bitmap as register words.  An exception reply sets the high bit and is
         * otherwise the same code.
         */
        if((plc->read_data[7] & (uint8_t)0x7F) != tag->req_fn_code) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Got function code %u in response to function code %u!",
                   (unsigned int)(plc->read_data[7] & (uint8_t)0x7F), (unsigned int)tag->req_fn_code);

            plc->read_data_len = 0;
            atomic_set_bool(&plc->flags.response_ready, false);

            tag->seq_id = 0;
            tag->read_complete = 1;
            tag->read_in_flight = 0;
            tag->request_num = 0;
            tag->status = (int8_t)PLCTAG_ERR_BAD_DATA;

            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Done.");

            return PLCTAG_ERR_BAD_DATA;
        }

        if(has_error) {
            rc = translate_modbus_error(plc->read_data[8]);

            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Got read response %ud, with error %s, of length %d.",
                   (int)(unsigned int)seq_id, plc_tag_decode_error(rc), plc->read_data_len);
        } else {
            int registers_per_request = (MAX_MODBUS_RESPONSE_PAYLOAD * 8) / tag->elem_size;
            int register_offset = (tag->request_num * registers_per_request);
            int byte_offset = (register_offset * tag->elem_size) / 8;
            int32_t register_count = tag->elem_count - register_offset;
            int32_t expected_size = 0;
            uint8_t payload_size = plc->read_data[8];
            /* payload_size is wire-supplied; do not trust it past what we actually received. */
            int payload_available = plc->read_data_len - MODBUS_MIN_RESPONSE_SIZE;

            /* what create_read_request() asked for. */
            if(register_count > registers_per_request) { register_count = registers_per_request; }

            expected_size = ((register_count * tag->elem_size) + 7) / 8;

            /* no error. So copy the data. */
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Got read response %u of length %d with payload of size %d.",
                   (int)(unsigned int)seq_id, plc->read_data_len, payload_size);
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "registers_per_request = %d", registers_per_request);
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "register_offset = %d", register_offset);
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "byte_offset = %d", byte_offset);
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "expected_size = %d", expected_size);

            /*
             * byte_offset and expected_size come from our own request numbering, but the copy below must
             * stay in the tag's data whatever they are.
             */
            if(byte_offset < 0 || expected_size < 0 || byte_offset > tag->size - expected_size) {
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "%d bytes at offset %d are outside a tag of %d bytes!",
                       expected_size, byte_offset, tag->size);
                rc = PLCTAG_ERR_OUT_OF_BOUNDS;
            } else if(payload_size < expected_size || payload_available < expected_size) {
                /* not asked for again: a server that always sends too little would keep the read going for ever. */
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id,
                       "Expected %d bytes of data but got %d bytes, with a byte count of %u!", expected_size, payload_available,
                       (unsigned int)payload_size);
                rc = PLCTAG_ERR_BAD_DATA;
            } else {
                mem_copy(tag->data + byte_offset, &plc->read_data[9], expected_size);

                /* are we done? */
                if(tag->size > (byte_offset + expected_size)) {
                    /* Not yet. */
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Not done reading entire tag.");
                    partial_read = 1;
                } else {
                    /* read is done. */
                    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Read is complete.");
                    partial_read = 0;
                }

                rc = PLCTAG_STATUS_OK;
            }
        }

        /* either way, clean up the PLC buffer. */
        plc->read_data_len = 0;
        atomic_set_bool(&plc->flags.response_ready, false);

        /* clean up tag*/
        if(!partial_read) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Read is complete.  Cleaning up tag state.");
            tag->seq_id = 0;
            tag->read_complete = 1;
            tag->read_in_flight = 0;
            tag->status = (int8_t)rc;
            tag->request_num = 0;
        } else {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id,
                   "Read is partially complete.  We need to do at least one more request.");
            rc = PLCTAG_STATUS_PENDING;
            tag->request_num++;
            tag->status = (int8_t)PLCTAG_STATUS_PENDING;
        }
    } else {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Not our response.");

        rc = PLCTAG_ERR_NO_MATCH;
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Done: %s", plc_tag_decode_error(rc));

    return rc;
}


/* build the write request.
 *    Byte  Meaning
 *      0    High byte of request sequence ID.
 *      1    Low byte of request sequence ID.
 *      2    High byte of the protocol version identifier (zero).
 *      3    Low byte of the protocol version identifier (zero).
 *      4    High byte of the message length.
 *      5    Low byte of the message length.
 *      6    Device address.
 *      7    Function code.
 *      8    High byte of first register address.
 *      9    Low byte of the first register address.
 *     10    High byte of the register count.
 *     11    Low byte of the register count.
 *     12    Number of bytes of data to write.
 *     13... Data bytes.
 */

int create_write_request(modbus_plc_p plc, modbus_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;
    uint16_t seq_id = 0;
    int registers_per_request = (MAX_MODBUS_REQUEST_PAYLOAD * 8) / tag->elem_size;
    int base_register = tag->reg_base + (tag->request_num * registers_per_request);
    int register_count = tag->elem_count - (tag->request_num * registers_per_request);
    int register_offset = (tag->request_num * registers_per_request);
    int byte_offset = (register_offset * tag->elem_size) / 8;
    int request_payload_size = 0;

    plc->seq_id = next_seq_id(plc->seq_id);
    seq_id = plc->seq_id;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Starting.");

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "seq_id=%d", seq_id);
    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "registers_per_request = %d", registers_per_request);
    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "base_register = %d", base_register);
    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "register_count = %d", register_count);
    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "register_offset = %d", register_offset);
    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "byte_offset = %d", byte_offset);

    /* clamp the number of registers we ask for to what will fit. */
    if(register_count > registers_per_request) { register_count = registers_per_request; }

    /* how many bytes, rounded up to the nearest byte. */
    request_payload_size = ((register_count * tag->elem_size) + 7) / 8;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id,
           "preparing write request for %d registers (of %d total) from base register %d of payload size %d in bytes.",
           register_count, tag->elem_count, base_register, request_payload_size);

    /* FIXME - remove this when we figure out how to push multiple requests. */
    plc->write_data_len = 0;

    /* build the request sequence ID */
    plc->write_data[plc->write_data_len] = (uint8_t)((seq_id >> 8) & 0xFF);
    plc->write_data_len++;
    plc->write_data[plc->write_data_len] = (uint8_t)((seq_id >> 0) & 0xFF);
    plc->write_data_len++;

    /* protocol version is always zero */
    plc->write_data[plc->write_data_len] = 0;
    plc->write_data_len++;
    plc->write_data[plc->write_data_len] = 0;
    plc->write_data_len++;

    /* request packet length */
    plc->write_data[plc->write_data_len] = (uint8_t)(((request_payload_size + 7) >> 8) & 0xFF);
    plc->write_data_len++;
    plc->write_data[plc->write_data_len] = (uint8_t)(((request_payload_size + 7) >> 0) & 0xFF);
    plc->write_data_len++;

    /* device address */
    plc->write_data[plc->write_data_len] = plc->server_id;
    plc->write_data_len++;

    /* function code depends on the register type. */
    switch(tag->reg_type) {
        case MB_REG_COIL:
            plc->write_data[7] = MB_CMD_WRITE_COIL_MULTI;
            plc->write_data_len++;
            break;

        case MB_REG_DISCRETE_INPUT:
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Done. You cannot write a discrete input!");
            return PLCTAG_ERR_UNSUPPORTED;
            break;

        case MB_REG_HOLDING_REGISTER:
            plc->write_data[7] = MB_CMD_WRITE_HOLDING_REGISTER_MULTI;
            plc->write_data_len++;
            break;

        case MB_REG_INPUT_REGISTER:
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Done. You cannot write an analog input!");
            return PLCTAG_ERR_UNSUPPORTED;
            break;

        default:
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Done. Unsupported register type %d!", tag->reg_type);
            return PLCTAG_ERR_UNSUPPORTED;
            break;
    }

    /* register base. */
    plc->write_data[plc->write_data_len] = (uint8_t)((base_register >> 8) & 0xFF);
    plc->write_data_len++;
    plc->write_data[plc->write_data_len] = (uint8_t)((base_register >> 0) & 0xFF);
    plc->write_data_len++;

    /* number of elements to read. */
    plc->write_data[plc->write_data_len] = (uint8_t)((register_count >> 8) & 0xFF);
    plc->write_data_len++;
    plc->write_data[plc->write_data_len] = (uint8_t)((register_count >> 0) & 0xFF);
    plc->write_data_len++;

    /* number of bytes of data to write. */
    plc->write_data[plc->write_data_len] = (uint8_t)(unsigned int)(request_payload_size);
    plc->write_data_len++;

    /*
     * Copy the tag data into the fixed write buffer.  request_payload_size is derived from the
     * tag's element count and size, so bound it against what is left in write_data[] rather than
     * trusting the arithmetic above to have stayed under PLC_WRITE_DATA_LEN.
     */
    if(mem_copy_bounded(&plc->write_data[plc->write_data_len], PLC_WRITE_DATA_LEN - plc->write_data_len,
                        &tag->data[byte_offset], request_payload_size)
       < 0) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id,
               "Write payload of %d bytes does not fit in the remaining %d bytes of the request buffer!", request_payload_size,
               PLC_WRITE_DATA_LEN - plc->write_data_len);
        return PLCTAG_ERR_TOO_LARGE;
    }
    plc->write_data_len += request_payload_size;

    tag->seq_id = (uint16_t)(unsigned int)seq_id;
    tag->req_fn_code = plc->write_data[7];
    atomic_set_bool(&plc->flags.request_ready, true);
    plc->request_tag_id = tag->tag_id;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Created write request:");
    pdebug_dump_bytes(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, plc->write_data, plc->write_data_len);

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Done.");

    return rc;
}


/* Write response.
 *    Byte  Meaning
 *      0    High byte of request sequence ID.
 *      1    Low byte of request sequence ID.
 *      2    High byte of the protocol version identifier (zero).
 *      3    Low byte of the protocol version identifier (zero).
 *      4    High byte of the message length.
 *      5    Low byte of the message length.
 *      6    Device address.
 *      7    Function code.
 *      8    High byte of first register address/Error code.
 *      9    Low byte of the first register address.
 *     10    High byte of the register count.
 *     11    Low byte of the register count.
 */

int check_write_response(modbus_plc_p plc, modbus_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;
    uint16_t seq_id = (uint16_t)((uint16_t)plc->read_data[1] + (uint16_t)(plc->read_data[0] << 8));
    int partial_write = 0;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Starting.");

    if(seq_id == tag->seq_id) {
        uint8_t has_error = plc->read_data[7] & (uint8_t)0x80;

        /* this is our response, so the operation is complete regardless of the status. */
        // tag->flags.operation_complete = 1;

        /* as in the read case, the reply has to name the function we actually asked for. */
        if((plc->read_data[7] & (uint8_t)0x7F) != tag->req_fn_code) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Got function code %u in response to function code %u!",
                   (unsigned int)(plc->read_data[7] & (uint8_t)0x7F), (unsigned int)tag->req_fn_code);

            plc->read_data_len = 0;
            atomic_set_bool(&plc->flags.response_ready, false);

            tag->seq_id = 0;
            tag->request_num = 0;
            tag->write_complete = 1;
            tag->write_in_flight = 0;
            tag->status = (int8_t)PLCTAG_ERR_BAD_DATA;

            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Done.");

            return PLCTAG_ERR_BAD_DATA;
        }

        if(has_error) {
            rc = translate_modbus_error(plc->read_data[8]);

            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Got write response %ud, with error %s, of length %d.",
                   (int)(unsigned int)seq_id, plc_tag_decode_error(rc), plc->read_data_len);
        } else {
            /* must match the chunking in create_write_request(). */
            int registers_per_request = (MAX_MODBUS_REQUEST_PAYLOAD * 8) / tag->elem_size;
            int next_register_offset = ((tag->request_num + 1) * registers_per_request);
            int next_byte_offset = (next_register_offset * tag->elem_size) / 8;

            /* no error. So copy the data. */
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "registers_per_request = %d", registers_per_request);
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "next_register_offset = %d", next_register_offset);
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "next_byte_offset = %d", next_byte_offset);

            /* are we done? */
            if(tag->size > next_byte_offset) {
                /* Not yet. */
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Not done writing entire tag.");
                partial_write = 1;
            } else {
                /* read is done. */
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Write is complete.");
                partial_write = 0;
            }

            rc = PLCTAG_STATUS_OK;
        }

        /* either way, clean up the PLC buffer. */
        plc->read_data_len = 0;
        atomic_set_bool(&plc->flags.response_ready, false);

        /* clean up tag*/
        if(!partial_write) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Write complete. Cleaning up tag state.");
            tag->seq_id = 0;
            tag->request_num = 0;
            tag->write_complete = 1;
            tag->write_in_flight = 0;
            tag->status = (int8_t)rc;
        } else {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id,
                   "Write partially complete.  We need to do at least one more write request.");
            rc = PLCTAG_STATUS_PENDING;
            tag->request_num++;
            tag->status = (int8_t)PLCTAG_STATUS_PENDING;
        }
    } else {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Not our response.");

        rc = PLCTAG_ERR_NO_MATCH;
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_SPEW, tag->tag_id, "Done.");

    return rc;
}


int translate_modbus_error(uint8_t err_code) {
    int rc = PLCTAG_STATUS_OK;

    switch(err_code) {
        case 0x01:
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "The received function code can not be processed!");
            rc = PLCTAG_ERR_UNSUPPORTED;
            break;

        case 0x02:
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "The data address specified in the request is not available!");
            rc = PLCTAG_ERR_NOT_FOUND;
            break;

        case 0x03:
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "The value contained in the query data field is an invalid value!");
            rc = PLCTAG_ERR_BAD_PARAM;
            break;

        case 0x04:
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0,
                   "An unrecoverable error occurred while the server attempted to perform the requested action!");
            rc = PLCTAG_ERR_REMOTE_ERR;
            break;

        case 0x05:
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "The server will take a long time processing this request!");
            rc = PLCTAG_STATUS_PENDING;
            break;

        case 0x06:
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "The server is busy!");
            rc = PLCTAG_ERR_BUSY;
            break;

        case 0x07:
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0,
                   "The server can not execute the program function specified in the request!");
            rc = PLCTAG_ERR_UNSUPPORTED;
            break;

        case 0x08:
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "The slave detected a parity error when reading the extended memory!");
            rc = PLCTAG_ERR_REMOTE_ERR;
            break;

        default:
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unknown error response %u received!", (int)(unsigned int)(err_code));
            rc = PLCTAG_ERR_UNSUPPORTED;
            break;
    }

    return rc;
}


int parse_register_name(attr attribs, modbus_reg_type_t *reg_type, int *reg_base) {
    const char *reg_name = attr_get_str(attribs, "name", NULL);
    const char *digits = NULL;
    const char *allowed = "0123456789";

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Starting.");

    if(!reg_name || str_length(reg_name) < 3) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Incorrect or unsupported register name!");
        return PLCTAG_ERR_BAD_PARAM;
    }

    /* str_to_int() also takes a sign or spaces before the number, and ignores what follows it. */
    digits = &reg_name[2];
    if(digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X')) {
        digits += 2;
        allowed = "0123456789abcdefABCDEF";
    }

    if(!*digits || digits[strspn(digits, allowed)] || str_to_int(&reg_name[2], reg_base) != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unable to parse register number in \"%s\"!", reg_name);
        *reg_base = 0;
        *reg_type = MB_REG_UNKNOWN;
        return PLCTAG_ERR_BAD_PARAM;
    }

    /* get the register type. */
    if(str_cmp_i_n(reg_name, "co", 2) == 0) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Found coil type.");
        *reg_type = MB_REG_COIL;
    } else if(str_cmp_i_n(reg_name, "di", 2) == 0) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Found discrete input type.");
        *reg_type = MB_REG_DISCRETE_INPUT;
    } else if(str_cmp_i_n(reg_name, "hr", 2) == 0) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Found holding register type.");
        *reg_type = MB_REG_HOLDING_REGISTER;
    } else if(str_cmp_i_n(reg_name, "ir", 2) == 0) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Found input register type.");
        *reg_type = MB_REG_INPUT_REGISTER;
    } else {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Unknown register type, %s!", reg_name);
        *reg_base = 0;
        *reg_type = MB_REG_UNKNOWN;
        return PLCTAG_ERR_BAD_PARAM;
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Done.");

    return PLCTAG_STATUS_OK;
}

static void debug_vector(modbus_plc_p plc) {
    critical_block(&plc->mutex) {
        int count = vector_length(plc->active_tags);

        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "Dumping active tag vector:");

        if(count == 0) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "  (empty)");
            break;
        }

        for(int i = 0; i < count; i++) {
            modbus_tag_p tag = vector_get(plc->active_tags, i);
            if(tag) {
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "  [%d] Tag ID %" PRId32 " op=%s op_time=%" PRId64 " %p.", i,
                       tag->tag_id, op_to_str(tag_op_get(tag)), tag->op_time, (void *)tag);
            } else {
                pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "  [%d] NULL tag pointer!", i);
            }
        }

        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, 0, "End of vector.");
    }
}


/*
 * Atomically decrement plc->pending_request_count, clamped at zero.
 *
 * Uses a CAS loop so the check-then-decrement is atomic even when called
 * concurrently from different threads (e.g. response handler vs mb_abort_unsafe).
 */
static void decrement_request_count(modbus_plc_p plc) {
    int32_t old_val;

    do {
        old_val = atomic_get_int32(&plc->pending_request_count);
        if(old_val <= 0) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Attempted to decrement pending_request_count below 0!");
            break;
        }
    } while(atomic_compare_and_set_int32(&plc->pending_request_count, old_val, old_val - 1) != old_val);
}


/*
 * insert_tag_sorted_unsafe
 *
 * Insert a tag into active_tags at the correct sorted position by op_time.
 * For equal op_times, insert after existing entries (FIFO fairness).
 * Must be called while holding plc->mutex.
 */
static void insert_tag_sorted_unsafe(modbus_plc_p plc, modbus_tag_p tag, int64_t op_time) {
    int lo = 0;
    int hi = vector_length(plc->active_tags);

    tag->op_time = op_time;
    tag->in_active_vector = true;

    /* Binary search: find first index where op_time is strictly greater than new tag's op_time.
     * Inserting after all existing equal-time entries preserves FIFO order. */
    while(lo < hi) {
        int mid = lo + (hi - lo) / 2;
        modbus_tag_p mid_tag = vector_get(plc->active_tags, mid);
        if(mid_tag && mid_tag->op_time <= op_time) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }

    if(vector_insert(plc->active_tags, lo, tag) != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Failed to insert tag %" PRId32 " into active vector!", tag->tag_id);
        tag->in_active_vector = false;
        return;
    }

    /*
     * walk_cursor is the index of the next tag the walk looks at; the ones below it are done.
     * A tag inserted below the cursor shifts that next tag up one, so the cursor follows it.
     * One inserted at or above the cursor shifts nothing the walk has done: no change.
     */
    if(lo < plc->walk_cursor) { plc->walk_cursor++; }
}


/*
 * move_tag_sorted_unsafe
 *
 * Reposition a tag that is already in active_tags to its correct sorted position
 * for the given new_op_time, using vector_swap_element for efficiency (single
 * memmove instead of remove + reinsert).
 * Must be called while holding plc->mutex.
 */
static void move_tag_sorted_unsafe(modbus_plc_p plc, modbus_tag_p tag, int current_index, int64_t new_op_time) {
    int count = vector_length(plc->active_tags);
    int lo = 0;
    int hi = count;
    int new_index = 0;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Moving tag %" PRId32 " from index %d to new op_time %" PRId64 ".",
           tag->tag_id, current_index, new_op_time);

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Current active vector length: %d.", count);

    if(current_index < 0 || current_index >= count) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Tag %" PRId32 " not found in active_tags (index=%d)!", tag->tag_id,
               current_index);
        tag->in_active_vector = false;
        return;
    }

    /* Binary search: find the insert-before index for new_op_time. */
    while(lo < hi) {
        int mid = lo + (hi - lo) / 2;
        modbus_tag_p mid_tag = vector_get(plc->active_tags, mid);
        if(mid_tag && mid_tag->op_time <= new_op_time) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    /* lo is the insert-before index: the element belongs just before index lo.
     * This works correctly in both directions without any correction:
     *   moving right (current_index < lo): element lands at lo-1, shifting [cur+1..lo-1] left.
     *   moving left  (current_index > lo): element lands at lo,   shifting [lo..cur-1]  right. */
    new_index = lo;

    tag->op_time = new_op_time;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "New index for tag %" PRId32 " is %d.", tag->tag_id, new_index);

    vector_swap_element(plc->active_tags, current_index, new_index);

    /* a move is a remove from current_index, then an insert where the tag landed: the same two rules. */
    {
        int landed = (current_index < new_index) ? new_index - 1 : new_index;

        if(current_index < plc->walk_cursor) { plc->walk_cursor--; }
        if(landed < plc->walk_cursor) { plc->walk_cursor++; }
    }
}


/*
 * remove_tag_from_active_unsafe
 *
 * Remove a tag from active_tags by linear scan.
 * If in_active_vector is false, returns immediately without scanning.
 * Must be called while holding plc->mutex.
 */
static void remove_tag_from_active_unsafe(modbus_plc_p plc, modbus_tag_p tag) {
    /* a tag leaving the list must not stay reachable from a slot. */
    slot_orphan_unsafe(plc, tag);

    if(!tag->in_active_vector) { return; }

    int idx = vector_find_index(plc->active_tags, tag);
    if(idx >= 0) {
        vector_remove(plc->active_tags, idx);

        /*
         * A tag removed below the cursor shifts the next tag down one, so the cursor follows it.
         * One removed at or above the cursor needs no change: at the cursor, the tag after it
         * slides into its place and is the next one looked at.
         */
        if(idx < plc->walk_cursor) { plc->walk_cursor--; }
    } else {
        /* in_active_vector was set but tag was not found -- fix the flag. */
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id,
               "Tag %" PRId32 " had in_active_vector set but was not found in active_tags!", tag->tag_id);
    }

    tag->in_active_vector = false;
}


/*
 * idle_tag_unsafe
 *
 * A tag with nothing in flight: off active_tags as IDLE, or on it as what it waits for:
 *   WRITE_REQUEST   - new data for an automatic write.
 *   READ_SCHEDULED  - the next automatic read.
 *   IDLE_EXPIRY     - destroy_tag_after_idle_sec.
 * Hold plc->mutex and the tag's api_mutex.
 */
static void idle_tag_unsafe(modbus_plc_p plc, modbus_tag_p tag, int64_t now) {
    int32_t idle_sec = atomic_get_int32(&tag->destroy_idle_sec);
    int64_t op_time = 0;

    tag->op_changed_time = now;

    if(tag->auto_sync_write_ms > 0 && tag->tag_is_dirty) {
        op_time = now + tag->auto_sync_write_ms;
        tag_op_set(tag, TAG_OP_WRITE_REQUEST);
    } else if(tag->auto_sync_read_ms > 0) {
        /* an overdue read runs now, and no earlier: it must sort after every tag already sent. */
        op_time = (tag->auto_sync_next_read > now) ? tag->auto_sync_next_read : now;
        tag->request_start_time = now;
        tag_op_set(tag, TAG_OP_READ_SCHEDULED);
    } else if(idle_sec > 0) {
        op_time = now + (int64_t)idle_sec * 1000;
        tag_op_set(tag, TAG_OP_IDLE_EXPIRY);
    } else {
        remove_tag_from_active_unsafe(plc, tag);
        tag_op_set(tag, TAG_OP_IDLE);
        return;
    }

    if(tag->in_active_vector) {
        move_tag_sorted_unsafe(plc, tag, vector_find_index(plc->active_tags, tag), op_time);
    } else {
        insert_tag_sorted_unsafe(plc, tag, op_time);
    }
}


/*
 * Slot table.  All of these need plc->mutex, except slot_release(), which takes it.
 * There are at most MAX_MODBUS_REQUESTS slots, so every lookup is a short loop.
 */
static int slot_find_unsafe(modbus_plc_p plc, uint16_t tid) {
    if(tid == 0) { return -1; }

    for(int i = 0; i < MAX_MODBUS_REQUESTS; i++) {
        if(plc->slots[i].tid == tid) { return i; }
    }

    return -1;
}


/* the tag's request was encoded with this transaction ID; the caller checked that a slot is free. */
static void slot_acquire_unsafe(modbus_plc_p plc, modbus_tag_p tag, uint16_t tid) {
    for(int i = 0; i < MAX_MODBUS_REQUESTS; i++) {
        if(plc->slots[i].tid == 0) {
            plc->slots[i].tid = tid;
            plc->slots[i].tag = tag;
            plc->slots[i].deadline = time_ms() + atomic_get_int32(&plc->connection_max_reply_wait_ms);
            atomic_add_int32(&plc->pending_request_count, 1);
            return;
        }
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "No free request slot for TID %u!", tid);
}


/* the reply arrived, or was discarded: free the slot.  Unknown IDs free nothing. */
static void slot_release_unsafe(modbus_plc_p plc, uint16_t tid) {
    int i = slot_find_unsafe(plc, tid);

    if(i < 0) { return; }

    plc->slots[i].tid = 0;
    plc->slots[i].tag = NULL;
    decrement_request_count(plc);
}


static void slot_release(modbus_plc_p plc, uint16_t tid) {
    critical_block(&plc->mutex) { slot_release_unsafe(plc, tid); }
}


/* each request has its own deadline: other traffic does not put it off, and an idle connection has none. */
static bool slot_is_late_unsafe(modbus_plc_p plc, size_t slot) {
    return plc->slots[slot].tid != 0 && time_ms() >= plc->slots[slot].deadline;
}


static bool reply_is_late_unsafe(modbus_plc_p plc) {
    for(size_t i = 0; i < MAX_MODBUS_REQUESTS; i++) {
        if(slot_is_late_unsafe(plc, i)) { return true; }
    }

    return false;
}


/* the tag is gone or aborted but its reply is still owed: keep the slot busy, drop the tag. */
static void slot_orphan_unsafe(modbus_plc_p plc, modbus_tag_p tag) {
    for(int i = 0; i < MAX_MODBUS_REQUESTS; i++) {
        if(plc->slots[i].tid != 0 && plc->slots[i].tag == tag) { plc->slots[i].tag = NULL; }
    }
}


static int add_tag(modbus_plc_p plc, modbus_tag_p tag) {
    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Starting to add tag %" PRIu32 ".", (uint32_t)tag->tag_id);

    critical_block(&plc->mutex) {
        /* Count all tags (active + idle) for terminate detection. */
        atomic_add_int32(&plc->tag_count, 1);
        conn_stats_tag_added(&plc->stats);

        /* Tags with auto-sync read configured fire their first read immediately. */
        if(tag->auto_sync_read_ms > 0) {
            int64_t now = time_ms();
            /* The first read goes out now.  The send then adds one period, so this puts the second read at now + a random
             * part of the period: tags created together must not stay in step, or each period starts with a burst and, when
             * the PLC cannot keep up, the same tags at the end of it always lose.  The generic code does the same. */
            tag->auto_sync_next_read = now - (int64_t)random_u64((uint64_t)tag->auto_sync_read_ms);
            tag_op_set(tag, TAG_OP_READ_REQUEST);
            tag->op_changed_time = now;
            tag->request_start_time = now;
            insert_tag_sorted_unsafe(plc, tag, now);
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id,
                   "Auto-sync tag %" PRId32 " inserted into active_tags with op_time=now.", tag->tag_id);
        } else {
            /* idle; on active_tags only to expire, when destroy_tag_after_idle_sec is set. */
            idle_tag_unsafe(plc, tag, time_ms());
        }
    }

    if(get_debug_level() >= DEBUG_SPEW) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Active vector after adding tag:");
        debug_vector(plc);
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Tag added, count now %d.", atomic_get_int32(&plc->tag_count));
    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Done.");

    /* Wake handler to process new tag immediately */
    wake_plc_thread(plc);

    return PLCTAG_STATUS_OK;
}

static int remove_tag(modbus_plc_p plc, modbus_tag_p tag) {
    int32_t remaining = 0;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Starting to remove tag %" PRIu32 ".", (uint32_t)tag->tag_id);

    critical_block(&plc->mutex) {
        /* Remove from active_tags if present (uses in_active_vector flag for fast skip). */
        remove_tag_from_active_unsafe(plc, tag);

        /* Decrement total tag count. */
        atomic_add_int32(&plc->tag_count, -1);
        conn_stats_tag_removed(&plc->stats);
        remaining = atomic_get_int32(&plc->tag_count);
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Tag removed, count now %" PRId32 ".", remaining);
    }

    if(get_debug_level() >= DEBUG_SPEW) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Active vector after removing tag:");
        debug_vector(plc);
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Done.");

    /* Wake handler to rescan immediately */
    wake_plc_thread(plc);

    return PLCTAG_STATUS_OK;
}


/****** Tag Control Functions ******/

/* These must all be called with the API mutex on the tag held. */

int mb_abort_unsafe(plc_tag_p p_tag) {
    modbus_tag_p tag = (modbus_tag_p)p_tag;

    if(!tag) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Null tag pointer!");
        return PLCTAG_ERR_NULL_PTR;
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Starting.");

    if(!tag->plc || atomic_get_bool(&tag->plc->flags.terminate)) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "PLC is terminating or null, skipping abort operations.");
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Done.");
        return PLCTAG_STATUS_OK;
    }

    /*
     * Remove from active_tags FIRST (requires plc->mutex) before clearing
     * tag state fields, so the handler cannot observe an incoherent state.
     * We hold tag->api_mutex here and take plc->mutex inside it, the required
     * order (api_mutex -> plc->mutex).  The handler, holding plc->mutex, only
     * try-locks api_mutex.
     */
    critical_block(&tag->plc->mutex) {
        remove_tag_from_active_unsafe(tag->plc, tag);

        /* orphan any reply; its slot frees when the reply arrives or the connection resets. */
        tag->pending_transaction_id = 0;
    }

    /* Now safe to reset tag state fields with no other thread observing the tag. */
    if(tag_op_get(tag) == TAG_OP_AUTO_READ_REQUEST || tag_op_get(tag) == TAG_OP_AUTO_READ_RESPONSE) {
        tag_raise_event((plc_tag_p)tag, PLCTAG_EVENT_READ_COMPLETED, (int8_t)PLCTAG_ERR_ABORT);
    }
    if(tag_op_get(tag) == TAG_OP_AUTO_WRITE_REQUEST || tag_op_get(tag) == TAG_OP_AUTO_WRITE_RESPONSE) {
        tag_raise_event((plc_tag_p)tag, PLCTAG_EVENT_WRITE_COMPLETED, (int8_t)PLCTAG_ERR_ABORT);
    }

    tag->seq_id = 0;
    tag->request_num = 0;
    tag->read_in_flight = 0;
    tag->read_complete = 0;
    tag->write_in_flight = 0;
    tag->write_complete = 0;
    tag->status = (int8_t)PLCTAG_STATUS_OK;

    /* back on active_tags if it waits there for an automatic write or read, or to expire. */
    critical_block(&tag->plc->mutex) { idle_tag_unsafe(tag->plc, tag, time_ms()); }

    plc_tag_generic_wake_tag((plc_tag_p)tag);

    wake_plc_thread(tag->plc);

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Done.");

    return PLCTAG_STATUS_OK;
}


int mb_read_start_unsafe(plc_tag_p p_tag) {
    modbus_tag_p tag = (modbus_tag_p)p_tag;
    tag_op_type_t op = TAG_OP_IDLE;

    if(!tag) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Null tag pointer!");
        return PLCTAG_ERR_NULL_PTR;
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Starting.");

    /*
     * This is safe to do because we hold the tag
     * API mutex here.   When the PLC thread runs
     * and calls tickle_tag_unsafe (the only place where
     * the op changes) it holds the API mutex as well.
     * Thus this code below is only accessible by
     * one thread at a time.
     */
    /*
     * This is safe to do because we hold the tag API mutex here.
     * The PLC handler uses mutex_try_lock on the tag API mutex and
     * skips the tag if it cannot acquire it, so there is no deadlock
     * when we acquire plc->mutex below while already holding api_mutex.
     */
    /*
     * Allow TAG_OP_IDLE (fresh read), TAG_OP_READ_SCHEDULED (auto-sync tag armed
     * for a future op_time -- pull it forward to now) and TAG_OP_READ_REQUEST (due
     * but not yet sent).
     * Return BUSY for any genuinely in-flight state.
     */
    op = tag_op_get(tag);
    if(op == TAG_OP_READ_RESPONSE || op == TAG_OP_AUTO_READ_REQUEST || op == TAG_OP_AUTO_READ_RESPONSE || op == TAG_OP_WRITE_REQUEST
       || op == TAG_OP_WRITE_RESPONSE || op == TAG_OP_AUTO_WRITE_REQUEST || op == TAG_OP_AUTO_WRITE_RESPONSE) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Operation in progress!");
        return PLCTAG_ERR_BUSY;
    }

    {
        int64_t now = 0;

        /*
         * tag->op (and friends) must change under tag->plc->mutex, not before it: the PLC
         * handler thread's tickle_all_tags() reads candidate->op for every entry in
         * active_tags while holding this same mutex, and this tag may already be in that
         * vector (e.g. a prior auto-sync insertion) by the time we get here.
         *
         * Insert or move to front of active_tags so this read fires immediately.
         * If the tag is already in active_tags (e.g., auto-sync waiting for a
         * future op_time), move it to now (single rotate); otherwise insert fresh.
         */
        critical_block(&tag->plc->mutex) {
            /* the time is read under the lock, so this tag sorts after every tag already sent;
             * find_response_tag() stops at the first tag that is not waiting for a reply. */
            now = time_ms();

            tag_op_set(tag, TAG_OP_READ_REQUEST);
            tag->op_changed_time = now;
            tag->request_start_time = now;
            tag->read_complete = 0; /* clear stale completion flag from previous cycle */

            if(tag->in_active_vector) {
                int idx = vector_find_index(tag->plc->active_tags, tag);
                move_tag_sorted_unsafe(tag->plc, tag, idx, now);
            } else {
                insert_tag_sorted_unsafe(tag->plc, tag, now);
            }
        }
    }

    /* wake the PLC loop if we need to. */
    wake_plc_thread(tag->plc);

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Done.");

    return PLCTAG_STATUS_PENDING;
}


static int mb_tag_status_unsafe(plc_tag_p p_tag) {
    modbus_tag_p tag = (modbus_tag_p)p_tag;
    tag_op_type_t op = TAG_OP_IDLE;

    if(!tag) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Null tag pointer!");
        return PLCTAG_ERR_NULL_PTR;
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Starting.");

    if(tag->status != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Status not OK, returning %s.", plc_tag_decode_error(tag->status));
        return tag->status;
    }

    /*
     * An auto-sync read that is merely armed for its next cycle is not an operation
     * the caller is waiting on, so report idle. Deliberately state-based rather than
     * comparing op_time against the clock: when the handler thread falls behind, the
     * re-arm lands op_time only a hair into the future, so a time-based test would
     * collapse to PENDING under exactly the load that makes this matter.
     */
    op = tag_op_get(tag);
    if(op != TAG_OP_IDLE && op != TAG_OP_READ_SCHEDULED && op != TAG_OP_IDLE_EXPIRY) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Operation in progress, returning PLCTAG_STATUS_PENDING.");
        return PLCTAG_STATUS_PENDING;
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Done.");

    return PLCTAG_STATUS_OK;
}


/* not used. */
int mb_tickler_unsafe(plc_tag_p p_tag) {
    (void)p_tag;

    return PLCTAG_STATUS_OK;
}


static int mb_write_start_unsafe(plc_tag_p p_tag) {
    modbus_tag_p tag = (modbus_tag_p)p_tag;
    tag_op_type_t op = TAG_OP_IDLE;

    if(!tag) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Null tag pointer!");
        return PLCTAG_ERR_NULL_PTR;
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Starting.");

    /*
     * This is safe to do because we hold the tag API mutex here.
     * The PLC handler uses mutex_try_lock on the tag API mutex and
     * skips the tag if it cannot acquire it, so there is no deadlock
     * when we acquire plc->mutex below while already holding api_mutex.
     * The write goes ahead of an automatic read that is only scheduled; the read runs after it.
     * It takes the place of an automatic write that waits (WRITE_REQUEST; the core refuses a
     * second plc_tag_write()), and sends the same data.
     */
    op = tag_op_get(tag);
    if(op != TAG_OP_IDLE && op != TAG_OP_READ_SCHEDULED && op != TAG_OP_WRITE_REQUEST && op != TAG_OP_IDLE_EXPIRY) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Operation in progress!");
        return PLCTAG_ERR_BUSY;
    }

    {
        int64_t now = 0;

        /* tag->op must change under tag->plc->mutex -- see the comment in mb_read_start_unsafe(). */
        critical_block(&tag->plc->mutex) {
            /* read under the lock, as in mb_read_start_unsafe(). */
            now = time_ms();

            tag_op_set(tag, TAG_OP_WRITE_REQUEST);
            tag->op_changed_time = now;

            /*
             * Insert or move to front of active_tags so this write fires immediately.
             * If the tag is already in active_tags (e.g., auto-sync waiting for a
             * future op_time), move it to now (single rotate); otherwise insert fresh.
             */
            if(tag->in_active_vector) {
                int idx = vector_find_index(tag->plc->active_tags, tag);
                move_tag_sorted_unsafe(tag->plc, tag, idx, now);
            } else {
                insert_tag_sorted_unsafe(tag->plc, tag, now);
            }
        }
    }

    /* wake the PLC loop if we need to. */
    wake_plc_thread(tag->plc);

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Done.");

    return PLCTAG_STATUS_PENDING;
}


static int mb_activate_unsafe(plc_tag_p p_tag) {
    modbus_tag_p tag = (modbus_tag_p)p_tag;

    if(!tag) { return PLCTAG_ERR_NULL_PTR; }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Starting.");

    /* Publish the tag to the PLC's handler thread now that plc_tag_create_impl has
     * finished initializing every generic field on it. */
    if(tag->plc) { add_tag(tag->plc, tag); }

    /* kick off a read. */
    mb_read_start_unsafe((plc_tag_p)tag);

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Done.");

    return PLCTAG_STATUS_OK;
}


int mb_wake_plc_unsafe(plc_tag_p p_tag) {
    modbus_tag_p tag = (modbus_tag_p)p_tag;

    if(!tag) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Null tag pointer!");
        return PLCTAG_ERR_NULL_PTR;
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Starting.");

    /* wake the PLC thread. */
    wake_plc_thread(tag->plc);

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Done.");

    return PLCTAG_STATUS_PENDING;
}


/*
 * mb_idle_changed
 *
 * destroy_tag_after_idle_sec changed.  An idle tag is re-armed to expire that long from now, or
 * taken off active_tags when it was cleared.  A busy tag is armed when its operation ends.
 * Called holding the tag's api_mutex.
 */
static int mb_idle_changed(plc_tag_p p_tag) {
    modbus_tag_p tag = (modbus_tag_p)p_tag;
    tag_op_type_t op = TAG_OP_IDLE;

    if(!tag || !tag->plc || atomic_get_bool(&tag->plc->flags.terminate)) { return PLCTAG_STATUS_OK; }

    op = tag_op_get(tag);
    if(op != TAG_OP_IDLE && op != TAG_OP_IDLE_EXPIRY) { return PLCTAG_STATUS_OK; }

    critical_block(&tag->plc->mutex) { idle_tag_unsafe(tag->plc, tag, time_ms()); }

    wake_plc_thread(tag->plc);

    return PLCTAG_STATUS_OK;
}


/*
 * mb_auto_sync_changed_unsafe
 *
 * auto_sync_read_ms or auto_sync_write_ms changed.  An automatic read or write that was turned off and has
 * not started is dropped.  An idle tag with automatic reads starts them now.  Called holding the tag's api_mutex.
 */
static int mb_auto_sync_changed_unsafe(plc_tag_p p_tag) {
    modbus_tag_p tag = (modbus_tag_p)p_tag;
    bool changed = false;

    if(!tag || !tag->plc || atomic_get_bool(&tag->plc->flags.terminate)) { return PLCTAG_STATUS_OK; }

    critical_block(&tag->plc->mutex) {
        tag_op_type_t op = tag_op_get(tag);
        int64_t now = time_ms();

        /* the time is 0, or long past, on a tag that had no automatic reads until now. */
        if(tag->auto_sync_read_ms > 0 && tag->auto_sync_next_read < now) { tag->auto_sync_next_read = now; }

        /* plc_tag_write() sets write_in_flight, and a later part of an automatic write is AUTO_WRITE_REQUEST. */
        if((op == TAG_OP_READ_SCHEDULED && tag->auto_sync_read_ms == 0) || (op == TAG_OP_IDLE && tag->auto_sync_read_ms > 0)
           || (op == TAG_OP_WRITE_REQUEST && !tag->write_in_flight && tag->auto_sync_write_ms == 0)) {
            idle_tag_unsafe(tag->plc, tag, now);
            changed = true;
        }
    }

    /* after plc->mutex: the wake takes it. */
    if(changed) { wake_plc_thread(tag->plc); }

    return PLCTAG_STATUS_OK;
}


/*
 * mb_tag_data_written_unsafe
 *
 * Called from lib.c data-setter functions (plc_tag_set_int8 etc.) when
 * auto_sync_write_ms > 0 and the tag has just been marked dirty.
 * Called while tag->api_mutex is held.
 *
 * Schedules an auto-sync write by inserting the tag into active_tags at
 * (now + auto_sync_write_ms).  Handles every possible current op state:
 *
 *   IDLE            - insert fresh WRITE_REQUEST at write_time.
 *   READ_REQUEST    - request not yet sent; replace with WRITE_REQUEST.
 *   READ_RESPONSE   - request in-flight; orphan it, replace with WRITE_REQUEST.
 *   WRITE_REQUEST   - already scheduled; new data will be sent when it fires.
 *   WRITE_RESPONSE  - write in-flight; tag_is_dirty already set; follow-up
 *                     write is re-scheduled in tag_op_write_response_unsafe after
 *                     the in-flight write completes.
 */
static int mb_tag_data_written_unsafe(plc_tag_p p_tag) {
    modbus_tag_p tag = (modbus_tag_p)p_tag;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Starting.");

    if(!tag || !tag->plc) {
        pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag->tag_id, "Null tag or PLC pointer!");
        return PLCTAG_ERR_NULL_PTR;
    }

    if(tag->auto_sync_write_ms <= 0) { return PLCTAG_STATUS_OK; }

    int64_t now = time_ms();
    int64_t write_time = now + (int64_t)tag->auto_sync_write_ms;
    bool wake = false;
    bool end_explicit_read = false;

    critical_block(&tag->plc->mutex) {
        switch(tag_op_get(tag)) {
            case TAG_OP_IDLE:
                /* Insert as a new WRITE_REQUEST. */
                tag_op_set(tag, TAG_OP_WRITE_REQUEST);
                tag->op_changed_time = now;
                insert_tag_sorted_unsafe(tag->plc, tag, write_time);
                wake = true;
                break;

            case TAG_OP_AUTO_READ_REQUEST:
                /* the dropped read raised READ_STARTED, so it gets its READ_COMPLETED: BUSY, new data. */
                tag_raise_event((plc_tag_p)tag, PLCTAG_EVENT_READ_COMPLETED, (int8_t)PLCTAG_ERR_BUSY);
                /* fall through */
            case TAG_OP_READ_SCHEDULED: /* fall through */
            case TAG_OP_READ_REQUEST: {
                /* a plc_tag_read() waiting on it ends with BUSY. */
                if(tag->read_in_flight) {
                    tag_finish_read_unsafe((plc_tag_p)tag, PLCTAG_ERR_BUSY);
                    tag->status = PLCTAG_STATUS_OK;
                    end_explicit_read = true;
                }

                /* Auto-sync read queued but not yet sent; replace with write. */
                int idx = vector_find_index(tag->plc->active_tags, tag);
                tag_op_set(tag, TAG_OP_WRITE_REQUEST);
                tag->op_changed_time = now;
                move_tag_sorted_unsafe(tag->plc, tag, idx, write_time);
                wake = true;
                break;
            }

            case TAG_OP_AUTO_READ_RESPONSE: /* fall through */
            case TAG_OP_READ_RESPONSE: {
                /* Read is in-flight.  Orphan the response by clearing the
                 * transaction ID -- when tickle_all_tags processes the reply
                 * the re-verify check will fail and the response is discarded,
                 * which frees its slot. */
                tag->pending_transaction_id = 0;
                slot_orphan_unsafe(tag->plc, tag);
                int idx = vector_find_index(tag->plc->active_tags, tag);

                /* the dropped read raised READ_STARTED, so it gets its READ_COMPLETED: BUSY, new data. */
                if(tag_op_get(tag) == TAG_OP_AUTO_READ_RESPONSE) {
                    tag_raise_event((plc_tag_p)tag, PLCTAG_EVENT_READ_COMPLETED, (int8_t)PLCTAG_ERR_BUSY);
                } else if(tag->read_in_flight) {
                    /* a plc_tag_read() waiting on it ends with BUSY. */
                    tag_finish_read_unsafe((plc_tag_p)tag, PLCTAG_ERR_BUSY);
                    tag->status = PLCTAG_STATUS_OK;
                    end_explicit_read = true;
                }
                tag_op_set(tag, TAG_OP_WRITE_REQUEST);
                tag->op_changed_time = now;
                move_tag_sorted_unsafe(tag->plc, tag, idx, write_time);
                wake = true;
                break;
            }

            case TAG_OP_AUTO_WRITE_REQUEST: /* fall through */
            case TAG_OP_WRITE_REQUEST:
                /*
                 * Write already queued; the latest data will be captured
                 * when the request fires.  No action needed.
                 */
                break;

            case TAG_OP_AUTO_WRITE_RESPONSE: /* fall through */
            case TAG_OP_WRITE_RESPONSE:
                /*
                 * Write in-flight; tag_is_dirty is set so tag_op_write_response_unsafe
                 * will re-schedule a follow-up write after completion.
                 */
                break;

            default: break;
        }
    }

    /* after plc->mutex: the wake takes it. */
    if(wake) { wake_plc_thread(tag->plc); }

    if(end_explicit_read) { plc_tag_generic_wake_tag((plc_tag_p)tag); }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_DETAIL, tag->tag_id, "Done.");

    return PLCTAG_STATUS_OK;
}


/****** Data Accessor Functions ******/

/* Attribute accessors for the table below.  An accessor returns a status and never touches
 * tag->status -- the core records it. */

static int32_t mb_get_elem_size(plc_tag_p raw_tag, int32_t *result) {
    modbus_tag_p tag = (modbus_tag_p)raw_tag;

    /* the element size is held in bits, but the attribute reports bytes. */
    *result = (int32_t)((tag->elem_size + 7) / 8);

    return PLCTAG_STATUS_OK;
}


static int32_t mb_get_elem_count(plc_tag_p raw_tag, int32_t *result) {
    modbus_tag_p tag = (modbus_tag_p)raw_tag;

    *result = (int32_t)tag->elem_count;

    return PLCTAG_STATUS_OK;
}


static int32_t mb_get_connection_status(plc_tag_p raw_tag, int32_t *result) {
    modbus_tag_p tag = (modbus_tag_p)raw_tag;

    /* no PLC means the tag is not connected, which is a state and not an error. */
    *result = (tag->plc ? atomic_get_int32(&tag->plc->connection_status) : (int32_t)PLCTAG_CONN_STATUS_DOWN);

    return PLCTAG_STATUS_OK;
}


static int32_t mb_get_connection_inactivity_timeout_ms(plc_tag_p raw_tag, int32_t *result) {
    modbus_tag_p tag = (modbus_tag_p)raw_tag;

    /* no PLC means the PLC that will be created uses the default. */
    *result = (tag->plc ? atomic_get_int32(&tag->plc->connection_inactivity_timeout_ms) : (int32_t)MODBUS_INACTIVITY_TIMEOUT);

    return PLCTAG_STATUS_OK;
}


static int32_t mb_get_connection_retry_max_delay_ms(plc_tag_p raw_tag, int32_t *result) {
    modbus_tag_p tag = (modbus_tag_p)raw_tag;

    /* no PLC means the PLC that will be created uses the default. */
    *result = (tag->plc ? atomic_get_int32(&tag->plc->connection_retry_max_delay_ms) : (int32_t)RETRY_WAIT_MAX_MS);

    return PLCTAG_STATUS_OK;
}


static int32_t mb_get_connection_max_reply_wait_ms(plc_tag_p raw_tag, int32_t *result) {
    modbus_tag_p tag = (modbus_tag_p)raw_tag;

    /* no PLC means the PLC that will be created uses the default. */
    *result = (tag->plc ? atomic_get_int32(&tag->plc->connection_max_reply_wait_ms) : (int32_t)CONN_MAX_REPLY_WAIT_MS);

    return PLCTAG_STATUS_OK;
}


/*
 * Set a connection value, clamped to its range.  Any tag on the connection, data or @connection, can do this at any
 * time, at create or later; the newest value wins.  Returns PLCTAG_ERR_OUT_OF_BOUNDS, with a warning, when clamped.
 */
static int32_t mb_clamp(int32_t tag_id, const char *name, int32_t value, int32_t min_value, int32_t max_value, int32_t *result) {
    *result = value;

    if(value >= min_value && value <= max_value) { return PLCTAG_STATUS_OK; }

    *result = (value < min_value) ? min_value : max_value;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, tag_id, "%s %" PRId32 " must be between %" PRId32 " and %" PRId32 ", clamped to %" PRId32 ".",
           name, value, min_value, max_value, *result);

    return PLCTAG_ERR_OUT_OF_BOUNDS;
}


static int32_t mb_plc_set_inactivity_timeout_ms(modbus_plc_p plc, int32_t tag_id, int32_t value) {
    int32_t clamped = 0;
    int32_t rc = mb_clamp(tag_id, "connection_inactivity_timeout_ms", value, 100, MODBUS_INACTIVITY_TIMEOUT, &clamped);

    if(!plc) { return PLCTAG_ERR_NOT_FOUND; }

    /* the handler sees the change against cached_inactivity_timeout_ms and moves the deadline. */
    atomic_set_int32(&plc->connection_inactivity_timeout_ms, clamped);

    return rc;
}


static int32_t mb_plc_set_retry_max_delay_ms(modbus_plc_p plc, int32_t tag_id, int32_t value) {
    int32_t clamped = 0;
    int32_t rc = mb_clamp(tag_id, "connection_retry_max_delay_ms", value, CONN_RETRY_MAX_DELAY_MIN_MS,
                          CONN_RETRY_MAX_DELAY_LIMIT_MS, &clamped);

    if(!plc) { return PLCTAG_ERR_NOT_FOUND; }

    /* the handler reads the cap on every retry, so a wait already scheduled keeps its length. */
    atomic_set_int32(&plc->connection_retry_max_delay_ms, clamped);

    return rc;
}


static int32_t mb_plc_set_max_reply_wait_ms(modbus_plc_p plc, int32_t tag_id, int32_t value) {
    int32_t clamped = 0;
    int32_t rc = mb_clamp(tag_id, "connection_max_reply_wait_ms", value, CONN_MAX_REPLY_WAIT_MIN_MS,
                          CONN_MAX_REPLY_WAIT_LIMIT_MS, &clamped);

    if(!plc) { return PLCTAG_ERR_NOT_FOUND; }

    /* the handler reads it when it sends, so a request already sent keeps its deadline. */
    atomic_set_int32(&plc->connection_max_reply_wait_ms, clamped);

    return rc;
}


static int32_t mb_plc_set_max_requests_in_flight(modbus_plc_p plc, int32_t tag_id, int32_t value) {
    int32_t clamped = 0;
    int32_t rc = mb_clamp(tag_id, "max_requests_in_flight", value, 1, MAX_MODBUS_REQUESTS, &clamped);

    if(!plc) { return PLCTAG_ERR_NOT_FOUND; }

    /* staged: the handler applies it between passes.  Wake it so a higher limit is used now. */
    atomic_set_int32(&plc->max_requests_in_flight_setting, clamped);
    wake_plc_thread(plc);

    return rc;
}


static int32_t mb_set_connection_inactivity_timeout_ms(plc_tag_p raw_tag, int32_t value) {
    modbus_tag_p tag = (modbus_tag_p)raw_tag;

    return mb_plc_set_inactivity_timeout_ms(tag->plc, tag->tag_id, value);
}


static int32_t mb_set_connection_retry_max_delay_ms(plc_tag_p raw_tag, int32_t value) {
    modbus_tag_p tag = (modbus_tag_p)raw_tag;

    return mb_plc_set_retry_max_delay_ms(tag->plc, tag->tag_id, value);
}


static int32_t mb_set_connection_max_reply_wait_ms(plc_tag_p raw_tag, int32_t value) {
    modbus_tag_p tag = (modbus_tag_p)raw_tag;

    return mb_plc_set_max_reply_wait_ms(tag->plc, tag->tag_id, value);
}


static int32_t mb_set_max_requests_in_flight(plc_tag_p raw_tag, int32_t value) {
    modbus_tag_p tag = (modbus_tag_p)raw_tag;

    return mb_plc_set_max_requests_in_flight(tag->plc, tag->tag_id, value);
}


/* Read-only after creation.  These live on the shared PLC, so they report
 * PLCTAG_ERR_NOT_FOUND until it exists. */
static int32_t mb_get_gateway(plc_tag_p raw_tag, uint8_t *buffer, int32_t buffer_length) {
    modbus_tag_p tag = (modbus_tag_p)raw_tag;

    if(!tag->plc) { return PLCTAG_ERR_NOT_FOUND; }

    return attr_copy_string(tag->plc->server, buffer, buffer_length);
}


static int32_t mb_get_gateway_size(plc_tag_p raw_tag) {
    modbus_tag_p tag = (modbus_tag_p)raw_tag;

    if(!tag->plc) { return PLCTAG_ERR_NOT_FOUND; }

    return attr_string_size(tag->plc->server);
}


/* Modbus has no CIP path; "path" is the unit id of the server. */
static int32_t mb_get_path(plc_tag_p raw_tag, int32_t *result) {
    modbus_tag_p tag = (modbus_tag_p)raw_tag;

    if(!tag->plc) { return PLCTAG_ERR_NOT_FOUND; }

    *result = (int32_t)tag->plc->server_id;

    return PLCTAG_STATUS_OK;
}


static int32_t mb_get_max_requests_in_flight(plc_tag_p raw_tag, int32_t *result) {
    modbus_tag_p tag = (modbus_tag_p)raw_tag;

    if(!tag->plc) { return PLCTAG_ERR_NOT_FOUND; }

    /* the value set, which the handler may not have applied yet. */
    *result = atomic_get_int32(&tag->plc->max_requests_in_flight_setting);

    return PLCTAG_STATUS_OK;
}


static const attr_def_t mb_attribs[] = {
    {.name = "elemsize",
     .type = ATTR_TYPE_INT,
     .description = "The size in bytes of a single element of this tag.",
     .get_int = mb_get_elem_size},

    {.name = "elemcount",
     .type = ATTR_TYPE_INT,
     .description = "The number of elements this tag holds.",
     .get_int = mb_get_elem_count},

    {.name = "connectionstatus",
     .type = ATTR_TYPE_INT,
     .description = "The state of the connection this tag uses, as a plc_tag_conn_status_t.",
     .get_int = mb_get_connection_status},

    {.name = "connectioninactivitytimeoutms",
     .type = ATTR_TYPE_INT,
     .description = "Disconnect from the PLC after this many milliseconds without traffic.",
     .get_int = mb_get_connection_inactivity_timeout_ms,
     .set_int = mb_set_connection_inactivity_timeout_ms},

    {.name = "connectionretrymaxdelayms",
     .type = ATTR_TYPE_INT,
     .description = "The longest wait between reconnect attempts, in milliseconds.",
     .get_int = mb_get_connection_retry_max_delay_ms,
     .set_int = mb_set_connection_retry_max_delay_ms},

    {.name = "connectionmaxreplywaitms",
     .type = ATTR_TYPE_INT,
     .description = "Drop the connection when the device takes longer than this many milliseconds to answer.",
     .get_int = mb_get_connection_max_reply_wait_ms,
     .set_int = mb_set_connection_max_reply_wait_ms},

    {.name = "gateway",
     .type = ATTR_TYPE_STRING,
     .description = "The host name or address of the Modbus server this tag uses.",
     .get_bytes = mb_get_gateway,
     .get_bytes_size = mb_get_gateway_size},

    {.name = "path",
     .type = ATTR_TYPE_INT,
     .description = "The unit id of the Modbus server this tag uses.",
     .get_int = mb_get_path},

    {.name = "maxrequestsinflight",
     .type = ATTR_TYPE_INT,
     .description = "How many requests this tag's PLC will have outstanding at once.",
     .get_int = mb_get_max_requests_in_flight,
     .set_int = mb_set_max_requests_in_flight},

    {.name = NULL},
};

static struct tag_vtable_t modbus_vtable = {
    .abort = mb_abort_unsafe,
    .read = mb_read_start_unsafe,
    .status = mb_tag_status_unsafe,
    .tickler = mb_tickler_unsafe,
    .write = mb_write_start_unsafe,
    .wake_plc = mb_wake_plc_unsafe,
    .activate = mb_activate_unsafe,
    .tag_data_written = mb_tag_data_written_unsafe,
    .idle_changed = mb_idle_changed,
    .auto_sync_changed = mb_auto_sync_changed_unsafe,

    /* data accessors */
    .attribs = mb_attribs,
};


/****** Modbus connection tag (@connection) implementation *******/

/* the ring's slots are read and written under plc->mutex, so a lagging reader never sees half a slot. */
static void mb_plc_publish_event(modbus_plc_p plc, int32_t event_type, int32_t status) {
    bool published = false;
    bool io_event = (event_type < PLCTAG_EVENT_CONN_STATUS_OFFSET);

    /* nobody to tell about I/O. */
    if(io_event && atomic_get_int32(&plc->conn_tag_count) == 0) { return; }

    critical_block(&plc->mutex) { published = mb_plc_publish_event_unsafe(plc, event_type, status); }

    if(!published) { return; }

    /* I/O events come from the handler thread with no lock held: tell the connection tags now.  State
     * changes go through mb_plc_set_conn_status(), and the global tickler delivers those. */
    if(io_event) {
        mb_plc_deliver_conn_events(plc);
    } else {
        plc_tag_tickler_wake();
    }
}


/* Put the event in the ring unless it repeats the last one.  The caller holds plc->mutex. */
static bool mb_plc_publish_event_unsafe(modbus_plc_p plc, int32_t event_type, int32_t status) {
    int32_t cur_idx = atomic_get_int32(&plc->conn_event_ring_write_idx);
    int32_t idx = (cur_idx + 1) & MB_CONN_EVENT_RING_MASK;

    if(plc->conn_event_ring[cur_idx].event_type == event_type && plc->conn_event_ring[cur_idx].status == status) { return false; }

    plc->conn_event_ring[idx].event_type = event_type;
    plc->conn_event_ring[idx].status = status;
    atomic_set_int32(&plc->conn_event_ring_write_idx, idx);

    return true;
}


/* Give each of the PLC's connection tags its new events and run their callbacks.  Handler thread only. */
static void mb_plc_deliver_conn_events(modbus_plc_p plc) {
    for(int i = 0;; i++) {
        modbus_connection_tag_p tag = NULL;

        /* a tag that changes the list meanwhile is caught by the global tickler's next pass. */
        critical_block(&plc->mutex) {
            if(i < vector_length(plc->conn_tags)) { tag = rc_inc(vector_get(plc->conn_tags, i)); }
        }

        if(!tag) { break; }

        /* the handler never blocks on a tag's api_mutex. */
        if(mutex_try_lock(&tag->api_mutex) == PLCTAG_STATUS_OK) {
            mb_connection_tag_tickler_unsafe((plc_tag_p)tag);
            mutex_unlock(&tag->api_mutex);
            plc_tag_generic_handle_event_callbacks((plc_tag_p)tag);
        }

        rc_dec(tag);
    }
}

static void mb_plc_set_conn_status(modbus_plc_p plc, int32_t new_status) {
    /* connection_status and the ring publish must change together under plc->mutex:
     * mb_connection_tag_create() takes a paired snapshot of both (event_ring_write_idx
     * and connection_status) to seed a freshly created connection tag, and needs the
     * same mutex to avoid reading one from before this transition and the other from
     * after it -- see the comment there. */
    critical_block(&plc->mutex) {
        int32_t old_status = atomic_get_int32(&plc->connection_status);
        atomic_set_int32(&plc->connection_status, new_status);
        if(old_status != new_status) {
            conn_stats_status_changed(&plc->stats, old_status, new_status);
            if(mb_plc_publish_event_unsafe(plc, new_status + PLCTAG_EVENT_CONN_STATUS_OFFSET, PLCTAG_STATUS_OK)) { plc_tag_tickler_wake(); }
        }
    }
}


static int mb_connection_tag_abort_unsafe(plc_tag_p tag) {
    (void)tag;
    return PLCTAG_STATUS_OK;
}

static int mb_connection_tag_status_unsafe(plc_tag_p tag) {
    modbus_connection_tag_p dt = (modbus_connection_tag_p)tag;
    /* Do NOT tickle here. mb_connection_tag_tickler_unsafe() must have exactly one caller --
     * the generic tag_tickler_func() loop -- since it advances dt->event_ring_read_idx
     * past whatever is currently in the ring on every call. plc_tag_create_impl() calls
     * ->status() synchronously, in a tight loop, on the creating thread while waiting
     * for tag creation to finish; if that also ticked, it could drain and mark ring
     * entries as seen before the real tickler thread ever got a chance to deliver them,
     * silently dropping the earliest connection-status events (e.g. CONNECTING). */
    return dt->status;
}

static int mb_connection_tag_tickler_unsafe(plc_tag_p raw_tag) {
    modbus_connection_tag_p dt = (modbus_connection_tag_p)raw_tag;

    if(!dt->plc) { return PLCTAG_STATUS_OK; }

    /* Skip the single tickler cycle where CREATED is queued to prevent
     * connection events firing before the CREATED callback. */
    if(raw_tag->event_creation_complete) { return PLCTAG_STATUS_OK; }

    int32_t write_idx = atomic_get_int32(&dt->plc->conn_event_ring_write_idx);
    int32_t read_idx = dt->event_ring_read_idx;

    /* First tickler after CREATED: if the session was already active at creation (late join),
     * synthesise the creation-time state so the tag is not silently stuck. */
    if(dt->first_tickler_run) {
        dt->first_tickler_run = false;
        if(dt->last_conn_state != PLCTAG_CONN_STATUS_DOWN) {
            tag_event_push(raw_tag, dt->last_conn_state + PLCTAG_EVENT_CONN_STATUS_OFFSET, PLCTAG_STATUS_OK);
        }
    }

    /* a full event queue leaves the rest for the next pass.  plc->mutex: see mb_plc_publish_event(). */
    critical_block(&dt->plc->mutex) {
        while(read_idx != write_idx) {
            int32_t next_idx = (read_idx + 1) & MB_CONN_EVENT_RING_MASK;
            int32_t event_type = dt->plc->conn_event_ring[next_idx].event_type;

            if(!tag_push_conn_event(raw_tag, event_type, dt->plc->conn_event_ring[next_idx].status, dt->io_events)) { break; }

            if(event_type >= PLCTAG_EVENT_CONN_STATUS_OFFSET) { dt->last_conn_state = event_type - PLCTAG_EVENT_CONN_STATUS_OFFSET; }

            read_idx = next_idx;
        }
    }

    dt->event_ring_read_idx = read_idx;
    return PLCTAG_STATUS_OK;
}

/* A Modbus connection tag carries no PLC data: its runtime attributes are the link state and the PLC's settings. */
static const attr_def_t mb_connection_tag_attribs[] = {
    {.name = "connectionstatus",
     .type = ATTR_TYPE_INT,
     .description = "The state of the connection this connection tag monitors, as a plc_tag_conn_status_t.",
     .get_int = mb_connection_get_connection_status},

    {.name = "connectioninactivitytimeoutms",
     .type = ATTR_TYPE_INT,
     .description = "Disconnect from the PLC after this many milliseconds without traffic.",
     .get_int = mb_connection_get_inactivity_timeout_ms,
     .set_int = mb_connection_set_inactivity_timeout_ms},

    {.name = "connectionretrymaxdelayms",
     .type = ATTR_TYPE_INT,
     .description = "The longest wait between reconnect attempts, in milliseconds.",
     .get_int = mb_connection_get_retry_max_delay_ms,
     .set_int = mb_connection_set_retry_max_delay_ms},

    {.name = "connectionmaxreplywaitms",
     .type = ATTR_TYPE_INT,
     .description = "Drop the connection when the device takes longer than this many milliseconds to answer.",
     .get_int = mb_connection_get_max_reply_wait_ms,
     .set_int = mb_connection_set_max_reply_wait_ms},

    {.name = "maxrequestsinflight",
     .type = ATTR_TYPE_INT,
     .description = "How many requests the PLC will have outstanding at once.",
     .get_int = mb_connection_get_max_requests_in_flight,
     .set_int = mb_connection_set_max_requests_in_flight},

    {.name = "ioevents",
     .type = ATTR_TYPE_INT,
     .description = "1 raises read and write events for the connection's IO on this tag, 0 does not.",
     .get_int = mb_connection_get_io_events,
     .set_int = mb_connection_set_io_events},

    {.name = NULL},
};

static struct tag_vtable_t mb_connection_tag_vtable = {
    .abort = mb_connection_tag_abort_unsafe,
    .read = NULL,
    .status = mb_connection_tag_status_unsafe,
    .tickler = mb_connection_tag_tickler_unsafe,
    .write = NULL,
    .wake_plc = NULL,
    .tag_data_written = NULL,
    .attribs = mb_connection_tag_attribs,
};

static int32_t mb_connection_get_connection_status(plc_tag_p tag, int32_t *result) {
    modbus_connection_tag_p dt = (modbus_connection_tag_p)tag;

    *result = (int32_t)dt->last_conn_state;

    return PLCTAG_STATUS_OK;
}

/* no PLC means the PLC that will be created uses the default. */
static int32_t mb_connection_get_inactivity_timeout_ms(plc_tag_p tag, int32_t *result) {
    modbus_connection_tag_p dt = (modbus_connection_tag_p)tag;

    *result = (dt->plc ? atomic_get_int32(&dt->plc->connection_inactivity_timeout_ms) : (int32_t)MODBUS_INACTIVITY_TIMEOUT);

    return PLCTAG_STATUS_OK;
}

static int32_t mb_connection_set_inactivity_timeout_ms(plc_tag_p tag, int32_t value) {
    modbus_connection_tag_p dt = (modbus_connection_tag_p)tag;

    return mb_plc_set_inactivity_timeout_ms(dt->plc, tag->tag_id, value);
}

static int32_t mb_connection_get_retry_max_delay_ms(plc_tag_p tag, int32_t *result) {
    modbus_connection_tag_p dt = (modbus_connection_tag_p)tag;

    *result = (dt->plc ? atomic_get_int32(&dt->plc->connection_retry_max_delay_ms) : (int32_t)RETRY_WAIT_MAX_MS);

    return PLCTAG_STATUS_OK;
}

static int32_t mb_connection_set_retry_max_delay_ms(plc_tag_p tag, int32_t value) {
    modbus_connection_tag_p dt = (modbus_connection_tag_p)tag;

    return mb_plc_set_retry_max_delay_ms(dt->plc, tag->tag_id, value);
}

static int32_t mb_connection_get_max_reply_wait_ms(plc_tag_p tag, int32_t *result) {
    modbus_connection_tag_p dt = (modbus_connection_tag_p)tag;

    *result = (dt->plc ? atomic_get_int32(&dt->plc->connection_max_reply_wait_ms) : (int32_t)CONN_MAX_REPLY_WAIT_MS);

    return PLCTAG_STATUS_OK;
}

static int32_t mb_connection_set_max_reply_wait_ms(plc_tag_p tag, int32_t value) {
    modbus_connection_tag_p dt = (modbus_connection_tag_p)tag;

    return mb_plc_set_max_reply_wait_ms(dt->plc, tag->tag_id, value);
}

static int32_t mb_connection_get_max_requests_in_flight(plc_tag_p tag, int32_t *result) {
    modbus_connection_tag_p dt = (modbus_connection_tag_p)tag;

    *result = (dt->plc ? atomic_get_int32(&dt->plc->max_requests_in_flight_setting) : (int32_t)MB_DEFAULT_REQUESTS_IN_FLIGHT);

    return PLCTAG_STATUS_OK;
}

static int32_t mb_connection_set_max_requests_in_flight(plc_tag_p tag, int32_t value) {
    modbus_connection_tag_p dt = (modbus_connection_tag_p)tag;

    return mb_plc_set_max_requests_in_flight(dt->plc, tag->tag_id, value);
}

static int32_t mb_connection_get_io_events(plc_tag_p tag, int32_t *result) {
    *result = ((modbus_connection_tag_p)tag)->io_events;

    return PLCTAG_STATUS_OK;
}

/* the tickler reads it under the tag's api_mutex, which the set holds too. */
static int32_t mb_connection_set_io_events(plc_tag_p tag, int32_t value) {
    if(value != 0 && value != 1) {
        pdebug(DEBUG_MODULE_MB_CONNECTION, DEBUG_WARN, tag->tag_id, "io_events must be 0 or 1, not %d.", value);
        return PLCTAG_ERR_OUT_OF_BOUNDS;
    }

    ((modbus_connection_tag_p)tag)->io_events = value;

    return PLCTAG_STATUS_OK;
}

static void mb_connection_tag_destructor(void *ptr) {
    modbus_connection_tag_p dt = (modbus_connection_tag_p)ptr;

    if(dt->plc) {
        pdebug(DEBUG_MODULE_MB_CONNECTION, DEBUG_DETAIL, dt->tag_id, "Releasing PLC reference.");

        critical_block(&dt->plc->mutex) {
            int idx = vector_find_index(dt->plc->conn_tags, dt);
            if(idx >= 0) {
                vector_remove(dt->plc->conn_tags, idx);
                atomic_add_int32(&dt->plc->conn_tag_count, -1);
            }
        }

        conn_stats_tag_removed(&dt->plc->stats);
        rc_dec(dt->plc);
        dt->plc = NULL;
    }

    if(dt->api_mutex.initialized) {
        mutex_destroy(&dt->api_mutex);
    }
    if(dt->tag_cond_wait) {
        cond_destroy(&dt->tag_cond_wait);
        dt->tag_cond_wait = NULL;
    }
    if(dt->byte_order && dt->byte_order->is_allocated) {
        mem_free(dt->byte_order);
        dt->byte_order = NULL;
    }
    if(dt->data) {
        mem_free(dt->data);
        dt->data = NULL;
    }

    if(dt->instance) {
        rc_dec(dt->instance);
        dt->instance = NULL;
    }

    pdebug(DEBUG_MODULE_MB_CONNECTION, DEBUG_INFO, dt->tag_id, "Done.");
}

static plc_tag_p mb_connection_tag_create(attr attribs,
                                          void (*tag_callback_func)(int32_t tag_id, int event, int status, void *userdata),
                                          void *userdata, plc_tag_p src_tag) {
    pdebug(DEBUG_MODULE_MB_CONNECTION, DEBUG_INFO, 0, "Starting.");

    modbus_connection_tag_p dt = (modbus_connection_tag_p)rc_alloc(sizeof(modbus_connection_tag_t), mb_connection_tag_destructor);
    if(!dt) { return NULL; }

    dt->vtable = &mb_connection_tag_vtable;
    dt->raw_bytes_only = true;
    dt->last_conn_state = PLCTAG_CONN_STATUS_DOWN;
    dt->io_events = attr_get_int(attribs, "io_events", 1);

    int32_t rc = plc_tag_generic_init_tag((plc_tag_p)dt, attribs, tag_callback_func, userdata);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_MB_CONNECTION, DEBUG_WARN, 0, "Unable to initialize generic tag parts!");
        rc_dec(dt);
        return NULL;
    }

    if(attr_get_str(attribs, "data_format", NULL)) {
        pdebug(DEBUG_MODULE_MB_CONNECTION, DEBUG_WARN, 0, "Ignoring data_format: only @tags and @udt/N tags have it.");
    }

    bool plc_is_new = false;

    if(src_tag) {
        dt->plc = rc_inc((modbus_plc_p)src_tag->conn);
        rc = dt->plc ? PLCTAG_STATUS_OK : PLCTAG_ERR_NOT_ALLOWED;
    } else {
        rc = find_or_create_plc(attribs, &dt->plc, &plc_is_new);
    }

    /* counted while the tag holds the PLC; the destructor takes it off. */
    if(dt->plc) { conn_stats_tag_added(&dt->plc->stats); }

    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_MB_CONNECTION, DEBUG_WARN, 0, "Unable to find or create PLC, error %s!", plc_tag_decode_error(rc));
        dt->status = (int8_t)rc;
        tag_raise_event((plc_tag_p)dt, PLCTAG_EVENT_CREATED, (int8_t)rc);
        return (plc_tag_p)dt;
    }

    dt->conn = dt->plc;
    dt->create_func = mb_tag_create;
    dt->conn_stats = &dt->plc->stats;

    if(plc_is_new) {
        /* We just created this PLC (find_or_create_plc() initializes connection_status to
         * DOWN and the ring write index to 0 before ever starting its handler thread), so
         * we know its exact birth state without racing that thread for a snapshot: it may
         * already have raced through CONNECTING -> UP by the time we get here (a fast local
         * connection can do that before this thread is even scheduled again), and reading
         * "current" values at that point would silently skip every transition that already
         * happened, exactly like the late-join case below -- except this tag was never
         * really a late joiner, it just lost a scheduling race with the thread it started. */
        dt->event_ring_read_idx = 0;
        dt->last_conn_state = PLCTAG_CONN_STATUS_DOWN;
    } else {
        /* Joining a PLC that already existed (found by find_or_create_plc(), or shared via
         * src_tag): take both values as one atomic snapshot under plc->mutex (see the comment
         * in mb_plc_set_conn_status()) so we get a real, consistent point-in-time state rather
         * than a read_idx from before a transition paired with a status from after it. */
        critical_block(&dt->plc->mutex) {
            dt->event_ring_read_idx = atomic_get_int32(&dt->plc->conn_event_ring_write_idx);
            dt->last_conn_state = atomic_get_int32(&dt->plc->connection_status);
        }
    }
    dt->first_tickler_run = true;

    critical_block(&dt->plc->mutex) {
        if(vector_insert(dt->plc->conn_tags, vector_length(dt->plc->conn_tags), dt) == PLCTAG_STATUS_OK) {
            atomic_add_int32(&dt->plc->conn_tag_count, 1);
        }
    }

    tag_raise_event((plc_tag_p)dt, PLCTAG_EVENT_CREATED, PLCTAG_STATUS_OK);

    pdebug(DEBUG_MODULE_MB_CONNECTION, DEBUG_INFO, 0, "Done. Initial connection status: %d.", dt->last_conn_state);
    return (plc_tag_p)dt;
}


/****** Library level functions. *******/

int mb_init(void) {
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Starting.");

    /* initialized once and never destroyed: a destructor that runs after shutdown still finds it. */
    if(!mb_mutex.initialized) {
        rc = mutex_init(&mb_mutex);
        if(rc != PLCTAG_STATUS_OK) {
            pdebug(DEBUG_MODULE_MODBUS, DEBUG_WARN, 0, "Error %s creating mutex!", plc_tag_decode_error(rc));
            return rc;
        }
    }

    critical_block(&mb_mutex) { mb_shutting_down = false; }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Done.");

    return rc;
}

/*
 * Stop and join every handler thread before the refcount module stops its cleanup thread.  A
 * handler that drops the last tag reference after that would run the PLC destructor on itself.
 * A PLC already at zero references is skipped; its queued destructor joins the thread.
 */
extern void mb_teardown(void) {
    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Starting.");

    /* mb_init() never ran: no PLCs. */
    if(!mb_mutex.initialized) { return; }

    critical_block(&mb_mutex) { mb_shutting_down = true; }

    for(;;) {
        modbus_plc_p plc = NULL;

        critical_block(&mb_mutex) {
            for(modbus_plc_p walker = plcs; walker && !plc; walker = walker->next) {
                if(walker->handler_thread) { plc = rc_inc(walker); }
            }
        }

        if(!plc) { break; }

        atomic_set_bool(&plc->flags.terminate, true);

        critical_block(&plc->mutex) {
            if(plc->sock) { socket_wake(plc->sock); }
        }

        thread_join(plc->handler_thread);
        thread_destroy(&plc->handler_thread);
        plc->handler_thread = NULL;

        rc_dec(plc);
    }

    pdebug(DEBUG_MODULE_MODBUS, DEBUG_INFO, 0, "Done.");
}


/* op is read without a lock by mb_tag_status_unsafe() and the handler's scans, so every access is atomic. */
static tag_op_type_t tag_op_get(modbus_tag_p tag) { return (tag_op_type_t)atomic_get_int32(&tag->op); }

/* Hold the tag's api_mutex, or the tag is not published yet. */
static void tag_op_set(modbus_tag_p tag, tag_op_type_t op) {
    atomic_set_int32(&tag->op, (int32_t)op);

    tag->auto_op_in_flight = (op == TAG_OP_AUTO_READ_REQUEST || op == TAG_OP_AUTO_READ_RESPONSE || op == TAG_OP_AUTO_WRITE_REQUEST
                              || op == TAG_OP_AUTO_WRITE_RESPONSE)
                                 ? 1
                                 : 0;
}

/* a request is on the wire for this state. */
static bool op_is_response(tag_op_type_t op) {
    return op == TAG_OP_READ_RESPONSE || op == TAG_OP_AUTO_READ_RESPONSE || op == TAG_OP_WRITE_RESPONSE
           || op == TAG_OP_AUTO_WRITE_RESPONSE;
}


static const char *op_to_str(tag_op_type_t op) {
    switch(op) {
        case TAG_OP_IDLE: return "IDLE"; break;
        case TAG_OP_READ_REQUEST: return "READ_REQUEST"; break;
        case TAG_OP_READ_SCHEDULED: return "READ_SCHEDULED"; break;
        case TAG_OP_READ_RESPONSE: return "READ_RESPONSE"; break;
        case TAG_OP_AUTO_READ_REQUEST: return "AUTO_READ_REQUEST"; break;
        case TAG_OP_AUTO_READ_RESPONSE: return "AUTO_READ_RESPONSE"; break;
        case TAG_OP_WRITE_REQUEST: return "WRITE_REQUEST"; break;
        case TAG_OP_WRITE_RESPONSE: return "WRITE_RESPONSE"; break;
        case TAG_OP_AUTO_WRITE_REQUEST: return "AUTO_WRITE_REQUEST"; break;
        case TAG_OP_AUTO_WRITE_RESPONSE: return "AUTO_WRITE_RESPONSE"; break;
        case TAG_OP_IDLE_EXPIRY: return "IDLE_EXPIRY"; break;
        default: return "UNKNOWN_OP"; break;
    }
}
