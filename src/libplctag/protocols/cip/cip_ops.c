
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
 * The CIP tag operations (docs/MVP_architecture.md A32).  complete() runs under the lock, after the reply's CIP
 * status was mapped to PLCTAG_STATUS_OK (A14), so it sees only a successful, already checked reply.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <libplctag/protocols/cip/cip_ops.h>
#include <libplctag/lib/libplctag.h>
#include <libplctag/lib/tag.h>
#include <libplctag/protocols/cip/cip.h>
#include <utils/byte_slice.h>
#include <utils/byte_buf.h>
#include <utils/debug.h>


static byte_slice_t read_encode(const tag_t *t, byte_slice_t out, uint32_t session, uint32_t conn_id_ot, uint16_t seq);
static byte_slice_t write_encode(const tag_t *t, byte_slice_t out, uint32_t session, uint32_t conn_id_ot, uint16_t seq);
static plctag_error_code_t create_complete(tag_t *t, const cip_reply_t *reply);
static plctag_error_code_t read_complete(tag_t *t, const cip_reply_t *reply);
static plctag_error_code_t write_complete(tag_t *t, const cip_reply_t *reply);
static byte_buf_t *byte_buf_from_slice(byte_slice_t s);


/* a create is a read: its reply gives the type and the data size */
static const op_kind_t cip_create_op = {0, PLCTAG_EVENT_CREATED, read_encode, create_complete, NULL};
static const op_kind_t cip_read_op = {PLCTAG_EVENT_READ_STARTED, PLCTAG_EVENT_READ_COMPLETED, read_encode, read_complete, NULL};
static const op_kind_t cip_write_op = {PLCTAG_EVENT_WRITE_STARTED, PLCTAG_EVENT_WRITE_COMPLETED, write_encode, write_complete,
                                       NULL};

/* the Logix STRING: a DINT count, 82 characters and 2 pad bytes */
const tag_vtable_t cip_tag_ops = {
    &cip_create_op, &cip_read_op, &cip_write_op, cip_attr_check,
    "str_is_counted=1&str_is_fixed_length=1&str_count_word_bytes=4&str_max_capacity=82&str_total_length=88&str_pad_bytes=2",
    true, false};


static byte_slice_t read_encode(const tag_t *t, byte_slice_t out, uint32_t session, uint32_t conn_id_ot, uint16_t seq)
{
    return cip_encode_read(out, session, conn_id_ot, seq, (const char *)t->attrs->data);
}


/* sends write_buf, the commit, not data (R14); a request larger than the connection is PLCTAG_ERR_TOO_LARGE (M4) */
static byte_slice_t write_encode(const tag_t *t, byte_slice_t out, uint32_t session, uint32_t conn_id_ot, uint16_t seq)
{
    return cip_encode_write(out, session, conn_id_ot, seq, (const char *)t->attrs->data, byte_buf_slice(t->type),
                            byte_buf_slice(t->write_buf));
}


/* stores the type, and allocates data and write_buf at the size the PLC returned (A7: data stands for all three) */
static plctag_error_code_t create_complete(tag_t *t, const cip_reply_t *reply)
{
    byte_buf_t *type = NULL;
    byte_buf_t *data = NULL;
    byte_buf_t *write_buf = NULL;

    if(reply->service != (CIP_SERVICE_READ | CIP_SERVICE_REPLY)) {
        pdebug(DEBUG_WARN, t->id, "Create got a reply to service 0x%02x, not a read.", (unsigned)reply->service);
        return PLCTAG_ERR_BAD_REPLY;
    }

    type = byte_buf_from_slice(reply->type);
    data = byte_buf_from_slice(reply->data);
    write_buf = byte_buf_alloc((size_t)byte_slice_len(reply->data));

    if(!type || !data || !write_buf) {
        pdebug(DEBUG_WARN, t->id, "No memory for the tag's %d bytes of data.", (int)byte_slice_len(reply->data));
        byte_buf_free(type);
        byte_buf_free(data);
        byte_buf_free(write_buf);
        return PLCTAG_ERR_NO_MEM;
    }

    t->type = type;
    t->data = data;
    t->write_buf = write_buf;

    pdebug(DEBUG_DETAIL, t->id, "Created with %u bytes of data.", (unsigned)data->len);

    return PLCTAG_STATUS_OK;
}


/* replaces the whole of the data at once (R14); a reply of another size changes nothing */
static plctag_error_code_t read_complete(tag_t *t, const cip_reply_t *reply)
{
    if(reply->service != (CIP_SERVICE_READ | CIP_SERVICE_REPLY)) {
        pdebug(DEBUG_WARN, t->id, "Read got a reply to service 0x%02x.", (unsigned)reply->service);
        return PLCTAG_ERR_BAD_REPLY;
    }

    if((uint32_t)byte_slice_len(reply->data) != t->data->len) {
        pdebug(DEBUG_WARN, t->id, "Read returned %d bytes, the tag has %u.", (int)byte_slice_len(reply->data),
               (unsigned)t->data->len);
        return PLCTAG_ERR_BAD_REPLY;
    }

    if(t->data->len > 0) { memcpy(t->data->data, byte_slice_get_data(reply->data), t->data->len); }

    return PLCTAG_STATUS_OK;
}


static plctag_error_code_t write_complete(tag_t *t, const cip_reply_t *reply)
{
    if(reply->service != (CIP_SERVICE_WRITE | CIP_SERVICE_REPLY)) {
        pdebug(DEBUG_WARN, t->id, "Write got a reply to service 0x%02x.", (unsigned)reply->service);
        return PLCTAG_ERR_BAD_REPLY;
    }

    return PLCTAG_STATUS_OK;
}


static byte_buf_t *byte_buf_from_slice(byte_slice_t s)
{
    byte_buf_t *b = byte_buf_alloc((size_t)byte_slice_len(s));

    if(!b) { return NULL; }

    if(b->len > 0) { memcpy(b->data, byte_slice_get_data(s), b->len); }

    return b;
}
