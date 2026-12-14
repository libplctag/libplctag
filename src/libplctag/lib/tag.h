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
 * Tags and their operations (docs/MVP_architecture.md A7, A32), shared by lib.c and the protocol code.  lib.c
 * owns the tag list and every change of t->op; a protocol supplies the operations through tag_vtable_t.
 */

#include <stdbool.h>
#include <stdint.h>

#include <libplctag/lib/libplctag.h>
#include <utils/byte_slice.h>
#include <utils/byte_buf.h>


struct conn_t;
struct cip_reply_t;
struct tag_t;

/* the app's callback, as plc_tag_create_ex() takes it */
typedef void (*tag_callback_t)(int32_t tag_id, int32_t event, int32_t status, void *userdata);

/* what varies by operation (A32) */
typedef struct {
    int32_t started_event;   /* 0: none (create) */
    int32_t completed_event; /* CREATED, READ_COMPLETED, WRITE_COMPLETED */
    /* the request into out, as the CIP encoders do: returns what is left, or an error slice */
    byte_slice_t (*encode)(const struct tag_t *t, byte_slice_t out, uint32_t session, uint32_t conn_id_ot, uint16_t seq);
    plctag_error_code_t (*complete)(struct tag_t *t, const struct cip_reply_t *reply);
    /* a local operation, with no IO: op_start_locked() ends it at once with this result; NULL for IO */
    plctag_error_code_t (*run)(struct tag_t *t);
} op_kind_t;

/* a protocol's operations; a tag points to its protocol's set from create on */
typedef struct {
    const op_kind_t *create;
    const op_kind_t *read;
    const op_kind_t *write;
    plctag_error_code_t (*attr_check)(const char *attrs); /* the protocol's attributes, at create */
    const char *defaults; /* the encoding attributes' defaults, as a tag string (A35) */
    bool needs_conn;      /* false: no connection (system tags) */
    bool fixed_size;      /* plc_tag_set_size() refused */
} tag_vtable_t;

/* the deprecated callback without userdata (plc_tag_register_callback()) */
typedef void (*tag_legacy_callback_t)(int32_t tag_id, int32_t event, int32_t status);

typedef struct tag_t {
    struct tag_t *next;     /* lib.tags */
    struct conn_t *conn;    /* set once by create; never changes */
    const tag_vtable_t *ops; /* the protocol's operations; set once by create */
    const op_kind_t *op;    /* the operation in progress (A32); NULL when none */
    byte_buf_t *attrs;         /* the attribute string, as given (A28, A29) */
    byte_buf_t *data;          /* the app's view; NULL until the create succeeds */
    byte_buf_t *write_buf;     /* the commit: data as it was at plc_tag_write() */
    byte_buf_t *type;          /* from the create read; sent back in writes */
    tag_callback_t fn;      /* NULL with legacy_fn NULL: no events (A15) */
    tag_legacy_callback_t legacy_fn; /* never set with fn */
    void *userdata;
    uint64_t op_id;         /* the current or last operation, unique (A32) */
    int32_t id;
    int32_t last_rc;        /* result of the last operation */
    bool events_lost;
    bool app_locked;        /* plc_tag_lock(); only plc_tag_lock() waits on it */
} tag_t;


/* lib.c, under the lock: the first tag on the list; walk the rest with t->next */
extern tag_t *tag_list_locked(void);

/* lib.c, under the lock: ends t's operation with rc (A32) */
extern void op_end_locked(tag_t *t, plctag_error_code_t rc);
