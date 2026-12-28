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

/* @identity: Get_Attributes_All on the CIP Identity object. */

#include <libplctag/lib/libplctag.h>
#include <libplctag/lib/tag.h>
#include <libplctag/protocols/ab/ab_common.h>
#include <libplctag/protocols/ab/cip.h>
#include <libplctag/protocols/ab/defs.h>
#include <libplctag/protocols/ab/eip_cip.h> /* logix_tag_byte_order */
#include <libplctag/protocols/ab/session.h>
#include <libplctag/protocols/ab/special_identity.h>
#include <libplctag/protocols/ab/tag.h>
#include <platform.h>
#include <utils/debug.h>


/*
 * size of the fixed-size fields preceding the CIP response in an identity reply:
 * interface_handle (one uint32_le) followed by timeout, item_count, NAI type, NAI length,
 * UDI type, and UDI length (six uint16_le fields).
 */


/* identity tag functions */
static int identity_tag_read_start_unsafe(plc_tag_p tag_arg);
static int identity_tag_tickler_unsafe(plc_tag_p tag_arg);
static int identity_tag_check_read_status(ab_tag_p tag);
static int identity_tag_build_read_request_unsafe(ab_tag_p tag);


/* define the vtable for identity tag type. */
struct tag_vtable_t identity_tag_vtable = {.abort = ab_tag_vtable_abort_unsafe,
                                           .read = identity_tag_read_start_unsafe,
                                           .status = ab_tag_status_unsafe,
                                           .tickler = identity_tag_tickler_unsafe,
                                           .write = NULL,
                                           .wake_plc = NULL,

                                           /* attribute accessors */
                                           .attribs = ab_attribs};


int setup_identity_tag(ab_tag_p tag) {
    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Starting.");

    /* set up identity tag */
    tag->special_tag = 1;
    tag->elem_type = AB_TYPE_TAG_IDENTITY;
    tag->elem_count = 1;
    tag->elem_size = 1;

    tag->byte_order = &logix_tag_byte_order;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Setting vtable to %p.", (void *)&identity_tag_vtable);

    tag->vtable = &identity_tag_vtable;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Done.");

    return PLCTAG_STATUS_OK;
}


int identity_tag_read_start_unsafe(plc_tag_p tag_arg) {
    ab_tag_p tag = (ab_tag_p)tag_arg;
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_INFO, tag->tag_id, "Starting");

    if(tag->write_in_progress) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Identity tag found with a write in flight!");
        return PLCTAG_ERR_BAD_STATUS;
    }

    if(tag->read_in_progress) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Read operation already in flight!");
        return PLCTAG_ERR_BUSY;
    }

    /* mark the tag read in progress */
    tag->read_in_progress = 1;

    rc = identity_tag_build_read_request_unsafe(tag);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Unable to build identity read request!");
        tag->read_in_progress = 0;
        return rc;
    }

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_INFO, tag->tag_id, "Done.");

    return PLCTAG_STATUS_PENDING;
}


int identity_tag_tickler_unsafe(plc_tag_p tag_arg) {
    ab_tag_p tag = (ab_tag_p)tag_arg;
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_SPEW, tag->tag_id, "Starting.");

    rc = check_request_status_unsafe(tag);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Error %s getting request status!",
               plc_tag_decode_error(rc));
        return rc;
    }

    if(tag->write_in_progress) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Identity tags do not support writes!");
        ab_tag_abort_request_unsafe(tag);
        tag->write_complete = 1;
        return PLCTAG_ERR_UNSUPPORTED;
    }

    if(tag->read_in_progress) {
        rc = identity_tag_check_read_status(tag);
        tag->status = (int8_t)rc;

        if(!tag->read_in_progress) { tag->read_complete = 1; }

        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_SPEW, tag->tag_id, "Done.");
        return rc;
    }

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_SPEW, tag->tag_id, "Done.  No operation in progress.");

    return tag->status;
}


/* Get_Attributes_All on the Identity object, instance 1. */
int identity_tag_build_read_request_unsafe(ab_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;
    ab_request_p req = NULL;
    static uint8_t get_identity[] = {
        0x01,       /* service, Get_Attributes_All */
        0x02,       /* path size in 16-bit words */
        0x20, 0x01, /* class segment, Identity */
        0x24, 0x01  /* instance segment, instance 1 */
    };

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_INFO, tag->tag_id, "Starting.");

    rc = session_reuse_request(tag->session, ab_tag_take_spare_request_unsafe(tag), tag->tag_id, &req);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_ERROR, tag->tag_id, "Unable to get new request.  rc=%s",
               plc_tag_decode_error(rc));
        return rc;
    }

    mem_copy(req->data, get_identity, (int)sizeof(get_identity));
    req->request_size = (int)sizeof(get_identity);
    req->connected = (tag->use_connected_msg != 0);
    req->allow_packing = 0; /* identity requests should not be packed */

    /* save the request for later */
    tag->req = req;

    rc = session_add_request(tag->session, req);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_ERROR, tag->tag_id, "Unable to add request to session! rc=%s",
               plc_tag_decode_error(rc));
        ab_tag_abort_request_unsafe(tag);
        return rc;
    }

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_INFO, tag->tag_id, "Done.");

    return PLCTAG_STATUS_OK;
}


/* The tag's data is the Identity attributes, after the CIP reply header and its status words. */
int identity_tag_check_read_status(ab_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;
    uint8_t *reply = tag->req->data;
    uint8_t *data_end = tag->req->data + tag->req->request_size;
    uint8_t *data = NULL;
    int data_size = 0;
    uint8_t *tag_data_buffer = NULL;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_SPEW, tag->tag_id, "Starting.");

    do {
        /* a successful Unconnected Send may come back wrapped; step into the embedded reply. */
        if(reply[0] == (AB_EIP_CMD_UNCONNECTED_SEND | AB_EIP_CMD_CIP_OK) && reply[2] == AB_CIP_STATUS_OK) {
            reply += sizeof(cip_header);

            if((data_end - reply) < (ptrdiff_t)sizeof(cip_header)) {
                rc = PLCTAG_ERR_TOO_SMALL;
                break;
            }
        }

        if(reply[0] != (0x01 | AB_EIP_CMD_CIP_OK)) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Unexpected CIP reply service 0x%02x!",
                   (unsigned int)reply[0]);
            rc = PLCTAG_ERR_BAD_DATA;
            break;
        }

        if(reply[2] != AB_CIP_STATUS_OK) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "CIP status is not OK: 0x%02x",
                   (unsigned int)reply[2]);
            rc = PLCTAG_ERR_REMOTE_ERR;
            break;
        }

        data = reply + sizeof(cip_header) + ((size_t)reply[3] * 2);

        if((intptr_t)data > (intptr_t)data_end) {
            rc = PLCTAG_ERR_TOO_SMALL;
            break;
        }

        data_size = (int)(data_end - data);

        tag_data_buffer = mem_realloc(tag->data, tag->size, data_size);
        if(!tag_data_buffer) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Unable to reallocate tag data buffer!");
            rc = PLCTAG_ERR_NO_MEM;
            break;
        }

        tag->data = tag_data_buffer;
        tag->size = data_size;
        mem_copy(tag->data, data, data_size);
    } while(0);

    /* clean up the request */
    ab_tag_abort_request_unsafe(tag);

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_SPEW, tag->tag_id, "Done.");

    return rc;
}
