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

/* @udt/N: a Logix or Micro800 UDT (template) definition. */

#include <libplctag/lib/libplctag.h>
#include <libplctag/lib/tag.h>
#include <libplctag/protocols/ab/ab_common.h>
#include <libplctag/protocols/ab/cip.h>
#include <libplctag/protocols/ab/defs.h>
#include <libplctag/protocols/ab/error_codes.h>
#include <libplctag/protocols/ab/session.h>
#include <libplctag/protocols/ab/special_common.h>
#include <libplctag/protocols/ab/special_udt.h>
#include <libplctag/protocols/ab/tag.h>
#include <platform.h>
#include <utils/debug.h>


/* byte offset of the UDT handle/type attribute within a Get_Attributes_List response payload */
#define UDT_METADATA_HANDLE_OFFSET (28)

/* the Get_Attributes_List reply: a count, then ID, status and value for attributes 4, 5, 2 and 1. */
#define UDT_METADATA_REPLY_SIZE (30)
#define UDT_METADATA_DEF_SIZE_OFFSET (6)
#define UDT_METADATA_MEMBERS_OFFSET (22)

/* the longest UDT or member name, in bytes, without its zero terminator. */
#define UDT_MAX_NAME_LEN ((int32_t)255)


/* UDT tag functions. */
static int udt_tag_read_start_unsafe(plc_tag_p tag_arg);
static int udt_tag_tickler_unsafe(plc_tag_p tag_arg);
// static int listing_tag_write_start(ab_tag_p tag);
static int udt_tag_check_read_metadata_status(ab_tag_p tag);
static int udt_tag_build_read_metadata_request(ab_tag_p tag);
static int udt_tag_check_read_fields_status(ab_tag_p tag);
static int udt_tag_build_read_fields_request(ab_tag_p tag);
static uint32_t udt_fields_size(uint32_t words);
static plctag_error_code_t check_udt_metadata(int32_t tag_id, const uint8_t *payload, int32_t size);
static plctag_error_code_t check_udt_definition(int32_t tag_id, const uint8_t *def, int32_t size, uint16_t num_members);
static int32_t append_udt_name(json_buf_t *buf, const uint8_t *data, int32_t size, int32_t offset);
static int32_t append_udt_field(json_buf_t *buf, const uint8_t *data, int32_t size, const uint8_t *member, int32_t names);
static void append_field_count(json_buf_t *buf, uint16_t type, uint16_t metadata);
static void append_name(json_buf_t *buf, const uint8_t *name, int32_t len);
static int32_t next_string(const uint8_t *data, int32_t size, int32_t offset, int32_t *len);


/* the UDT tag's data: the header, a description per member, then zero-terminated names. */
#define UDT_HEADER_SIZE ((int32_t)14)
#define UDT_HEADER_SIZE_OFFSET (6)
#define UDT_HEADER_MEMBERS_OFFSET (10)
#define UDT_MEMBER_SIZE ((int32_t)8)
#define UDT_MEMBER_TYPE_OFFSET (2)
#define UDT_MEMBER_OFFSET_OFFSET (4)
#define UDT_MEMBER_ARRAY ((uint16_t)0x2000)
#define CIP_TYPE_BOOL ((uint16_t)0xC1)


/* define the vtable for udt tag type. */
struct tag_vtable_t udt_tag_vtable = {
    .abort = ab_tag_vtable_abort_unsafe,
    .read = udt_tag_read_start_unsafe,
    .status = ab_tag_status_unsafe,
    .tickler = udt_tag_tickler_unsafe,
    .write = NULL,
    .wake_plc = NULL,
    .tag_data_written = NULL,

    /* attribute accessors */
    .attribs = ab_attribs,
};


/* strings are zero terminated. */
tag_byte_order_t udt_tag_logix_byte_order = {.is_allocated = 0,

                                             .int16_order = {0, 1},
                                             .int32_order = {0, 1, 2, 3},
                                             .int64_order = {0, 1, 2, 3, 4, 5, 6, 7},
                                             .float32_order = {0, 1, 2, 3},
                                             .float64_order = {0, 1, 2, 3, 4, 5, 6, 7},

                                             .str_is_defined = 1,
                                             .str_is_counted = 0,
                                             .str_is_fixed_length = 0,
                                             .str_is_zero_terminated = 1,
                                             .str_is_byte_swapped = 0,

                                             .str_pad_to_multiple_bytes = 1,
                                             .str_count_word_bytes = 0,
                                             .str_max_capacity = 0,
                                             .str_total_length = 0,
                                             .str_pad_bytes = 0};


/*
 * Handle UDT tag set up.
 */

int setup_udt_tag(ab_tag_p tag, const char *name) {
    int rc = PLCTAG_STATUS_OK;
    const char *tag_id_str = name + str_length("@udt/");
    int tag_id = 0;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Starting.");

    /* decode the UDT ID */
    rc = str_to_int(tag_id_str, &tag_id);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Badly formatted or missing UDT id in UDT string %s!",
               name);
        return PLCTAG_ERR_BAD_PARAM;
    }

    if(tag_id < 0 || tag_id > 4095) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "UDT ID must be between 0 and 4095 but was %d!", tag_id);
        return PLCTAG_ERR_OUT_OF_BOUNDS;
    }

    /*fill in the blanks. */
    tag->udt_id = (uint16_t)(unsigned int)tag_id;
    tag->special_tag = 1;
    tag->elem_type = AB_TYPE_TAG_UDT;
    tag->elem_count = 1;
    tag->elem_size = 1;

    tag->byte_order = &udt_tag_logix_byte_order;

    tag->vtable = &udt_tag_vtable;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_INFO, tag->tag_id, "Done. Found UDT tag name %s.", name);

    return rc;
}


/*
 * udt_tag_read_start_unsafe
 *
 * This function must be called only from within one thread, or while
 * the tag's mutex is locked.
 *
 * The function starts the process of getting UDT data from the PLC.
 */

int udt_tag_read_start_unsafe(plc_tag_p tag_arg) {
    ab_tag_p tag = (ab_tag_p)tag_arg;
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_INFO, tag->tag_id, "Starting");

    if(tag->write_in_progress) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "A write is in progress on a UDT tag!");
        return PLCTAG_ERR_BAD_STATUS;
    }

    if(tag->read_in_progress) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Read or write operation already in flight!");
        return PLCTAG_ERR_BUSY;
    }

    /* mark the tag read in progress */
    tag->read_in_progress = 1;

    /* set up the state for the requests (there are two!) */
    tag->udt_get_fields = 0;
    tag->offset = 0;

    /* build the new request */
    rc = udt_tag_build_read_metadata_request(tag);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Unable to build read request!");

        tag->read_in_progress = 0;

        return rc;
    }

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_INFO, tag->tag_id, "Done.");

    return PLCTAG_STATUS_PENDING;
}


int udt_tag_tickler_unsafe(plc_tag_p tag_arg) {
    ab_tag_p tag = (ab_tag_p)tag_arg;
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_SPEW, tag->tag_id, "Starting.");

    rc = check_request_status_unsafe(tag);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    if(tag->write_in_progress) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
               "Something started a write on a UDT tag.   This is not supported!");

        ab_tag_abort_request_unsafe(tag);

        /* fire the event anyway. */
        tag->write_complete = 1;

        return PLCTAG_ERR_UNSUPPORTED;
    }

    if(tag->read_in_progress) {
        if(tag->udt_get_fields) {
            rc = udt_tag_check_read_fields_status(tag);
        } else {
            rc = udt_tag_check_read_metadata_status(tag);
        }

        tag->status = (int8_t)rc;

        /* if the operation completed, make a note so that the callback will be called. */
        if(!tag->read_in_progress) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_INFO, tag->tag_id, "Read complete.");
            tag->read_complete = 1;
        } else {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_SPEW, tag->tag_id, "Done. Read in progress.");
        }

        return rc;
    }

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_SPEW, tag->tag_id, "Done.  No operation in progress.");

    return tag->status;
}


/*
 * udt_tag_check_read_metadata_status
 *
 * This routine checks for any outstanding tag udt requests.  It will
 * terminate when there is no data in the response and the error is not "more data".
 *
 * This is not thread-safe!  It should be called with the tag mutex
 * locked!
 */

int udt_tag_check_read_metadata_status(ab_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;
    cip_header *cip_resp;
    uint8_t *data;
    uint8_t *data_end;
    bool partial_data = false;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_SPEW, tag->tag_id, "Starting.");

    /* if we got here then we have a response and it is valid. */

    /* point to the data */
    cip_resp = (cip_header *)(tag->req->data);

    /* point to the start of the data */
    data = (tag->req->data) + sizeof(cip_header);

    /* point the end of the data */
    data_end = tag->req->data + tag->req->request_size;

    /* check the status */
    do {
        ptrdiff_t payload_size = (data_end - data);

        rc = cip_check_reply(tag->tag_id, tag->req->data, data_end, AB_EIP_CMD_CIP_GET_ATTR_LIST, &partial_data);
        if(rc != PLCTAG_STATUS_OK) { break; }

        /*
         * check to see if there is any data to process.  If this is a packed
         * response, there might not be.
         */

        /* FIXME - it is not clear, but since we do not update tag->offset, a partial result
           will trigger a full retry.
       */
        if(payload_size > 0 && !partial_data) {
            /* we got the metadata, so the transfer made progress. */
            uint8_t *new_buffer = NULL;
            int new_size = 14; /* MAGIC, size of the header below */
            uint32_le tmp_u32;
            uint16_le tmp_u16;
            uint8_t *payload = (uint8_t *)(cip_resp + 1);

            /*
             * We are going to build a 14-byte fake header in the buffer:
             *
             * Bytes   Meaning
             * 0-1     16-bit UDT ID
             * 2-5     32-bit UDT member description size, in 32-bit words.
             * 6-9     32-bit UDT instance size, in bytes.
             * 10-11   16-bit UDT number of members (fields).
             * 12-13   16-bit UDT handle/type.
             */

            rc = check_udt_metadata(tag->tag_id, payload, (int32_t)payload_size);
            if(rc != PLCTAG_STATUS_OK) { break; }

            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Increasing tag buffer size to %d bytes.",
                   new_size); /* MAGIC */

            new_buffer = (uint8_t *)mem_realloc(tag->data, new_size);
            if(!new_buffer) {
                pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Unable to reallocate tag data memory!");
                rc = PLCTAG_ERR_NO_MEM;
                break;
            }

            tag->data = new_buffer;
            tag->size = new_size;
            tag->elem_count = 1;
            tag->elem_size = new_size;

            /* fill in the data. */

            /* put in the UDT ID */
            tmp_u16 = h2le16(tag->udt_id);
            mem_copy(tag->data + 0, &tmp_u16, (int)(unsigned int)(sizeof(tmp_u16)));

            /* copy in the UDT member description size in 32-bit words */
            mem_copy(tag->data + 2, payload + 6, (int)(unsigned int)(sizeof(tmp_u32)));

            /* copy in the UDT instance size in bytes */
            mem_copy(tag->data + 6, payload + 14, (int)(unsigned int)(sizeof(tmp_u32)));

            /* copy in the UDT number of members */
            mem_copy(tag->data + 10, payload + 22, (int)(unsigned int)(sizeof(tmp_u16)));

            /* copy in the UDT number of members */
            mem_copy(tag->data + 12, payload + UDT_METADATA_HANDLE_OFFSET, (int)(unsigned int)(sizeof(tmp_u16)));

            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "current size %d", tag->size);
            pdebug_dump_bytes(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, tag->data, tag->size);
        } else if(partial_data) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Partial response, no data to process yet.");

            /* tag->offset is not advanced here, so a partial result retries the whole read. */
            tag->fragment_retry_count++;
        } else {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "UDT metadata response contained no data!");
            rc = PLCTAG_ERR_TOO_SMALL;
            break;
        }

        /* set the return code */
        rc = PLCTAG_STATUS_OK;
    } while(0);

    /* the old request is done */
    ab_tag_abort_request_unsafe(tag);

    /* are we actually done? */
    if(rc == PLCTAG_STATUS_OK) {
        /* keep going if we are not done yet, unless we are getting nowhere. */
        if(partial_data && tag->fragment_retry_count > MAX_FRAGMENT_RETRIES) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
                   "Got %d partial responses in a row with no data.  The transfer is not making progress, giving up.",
                   tag->fragment_retry_count);
            rc = PLCTAG_ERR_PARTIAL;
        } else if(partial_data) {
            /* call read start again to try again.  The data returned might be zero bytes if this is a packed result */
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id,
                   "calling udt_tag_build_read_metadata_request() to try again.");
            rc = udt_tag_build_read_metadata_request(tag);
        } else {
            /* done!  Start the next transfer with a clean progress counter. */
            tag->fragment_retry_count = 0;

            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Done reading udt metadata!");

            tag->elem_count = 1;
            tag->offset = 0;
            tag->udt_get_fields = 1;

            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id,
                   "calling udt_tag_build_read_fields_request() to get field data.");
            rc = udt_tag_build_read_fields_request(tag);

            /* an OK from the builder means that we need to return PENDING because we just queued the new request*/
            if(rc == PLCTAG_STATUS_OK) { rc = PLCTAG_STATUS_PENDING; }
        }
    }

    /* this is not an else clause because the above if could result in bad rc. */
    if(rc_is_error(rc)) {
        /* error ! */
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Error received: %s!", plc_tag_decode_error(rc));

        tag->offset = 0;
        tag->udt_get_fields = 0;

        /* clean up everything in case we managed to create a request before failing. */
        ab_tag_abort_request_unsafe(tag);
    }

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_SPEW, tag->tag_id, "Done.");

    return rc;
}


int udt_tag_build_read_metadata_request(ab_tag_p tag) {
    // tag_list_req *list_req = NULL;
    ab_request_p req = NULL;
    int rc = PLCTAG_STATUS_OK;
    uint8_t *data_start = NULL;
    uint8_t *data = NULL;
    uint16_le tmp_u16 = UINT16_LE_INIT(0);

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_INFO, tag->tag_id, "Starting.");

    /* get a request buffer */
    rc = session_reuse_request(tag->session, ab_tag_take_spare_request_unsafe(tag), tag->tag_id, &req);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_ERROR, tag->tag_id, "Unable to get new request.  rc=%d", rc);
        return rc;
    }

    /* point the request struct at the buffer */

    /* point to the end of the struct */
    data_start = data = req->data;

    /*
     * set up the embedded CIP UDT metadata request packet
        uint8_t request_service;    AB_EIP_CMD_CIP_GET_ATTR_LIST=0x03
        uint8_t request_path_size;  3 word = 6 bytes
        uint8_t request_path[6];        0x20    get class
                                        0x6C    UDT class
                                        0x25    get instance (16-bit)
                                        0x00    padding
                                        0x00    instance byte 0
                                        0x00    instance byte 1
        uint16_le instance_id;      NOTE! this is the last two bytes above for convenience!
        uint16_le num_attributes;   0x04    number of attributes to get
        uint16_le requested_attributes[4];      0x04    attribute #4 - Number of 32-bit words in the template definition.
                                                0x05    attribute #5 - Number of bytes in the structure on the wire.
                                                0x02    attribute #2 - Number of structure members.
                                                0x01    attribute #1 - Handle/type of structure.
    */

    *data = AB_EIP_CMD_CIP_GET_ATTR_LIST;
    data++;

    /* request path size, in 16-bit words */
    *data = (uint8_t)(3); /* size in words of routing header + routing and instance ID. */
    data++;

    /* add in the routing header . */

    /* first the fixed part. */
    data[0] = 0x20; /* class type */
    data[1] = 0x6C; /* UDT class */
    data[2] = 0x25; /* 16-bit instance ID type */
    data[3] = 0x00; /* padding */
    data += 4;

    /* now the instance ID */
    tmp_u16 = h2le16((uint16_t)tag->udt_id);
    mem_copy(data, &tmp_u16, (int)sizeof(tmp_u16));
    data += (int)sizeof(tmp_u16);

    /* set up the request itself.  We are asking for a number of attributes. */

    /* set up the request attributes, first the number of attributes. */
    tmp_u16 = h2le16((uint16_t)4); /* MAGIC, we have four attributes we want. */
    mem_copy(data, &tmp_u16, (int)sizeof(tmp_u16));
    data += (int)sizeof(tmp_u16);

    /* first attribute: symbol type */
    tmp_u16 = h2le16((uint16_t)0x04); /* MAGIC, Total field definition size in 32-bit words. */
    mem_copy(data, &tmp_u16, (int)sizeof(tmp_u16));
    data += (int)sizeof(tmp_u16);

    /* second attribute: base type size in bytes */
    tmp_u16 = h2le16((uint16_t)0x05); /* MAGIC, struct size in bytes. */
    mem_copy(data, &tmp_u16, (int)sizeof(tmp_u16));
    data += (int)sizeof(tmp_u16);

    /* third attribute: tag array dimensions */
    tmp_u16 = h2le16((uint16_t)0x02); /* MAGIC, number of structure members. */
    mem_copy(data, &tmp_u16, (int)sizeof(tmp_u16));
    data += (int)sizeof(tmp_u16);

    /* fourth attribute: symbol/tag name */
    tmp_u16 = h2le16((uint16_t)0x01); /* MAGIC, struct type/handle. */
    mem_copy(data, &tmp_u16, (int)sizeof(tmp_u16));
    data += (int)sizeof(tmp_u16);

    /* Check if the payload size exceeds available space before setting request_size */
    int packet_payload_size = (int)(data - data_start);
    int available_payload = session_get_available_cip_payload_space(tag->session);

    if(packet_payload_size > available_payload) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
               "Request payload (%d bytes) exceeds available space (%d bytes)!", packet_payload_size, available_payload);
        rc_dec(req); /* the new request is still only ours. */
        ab_tag_abort_request_unsafe(tag);
        return PLCTAG_ERR_TOO_LARGE;
    }

    /* set the size of the request */
    req->request_size = (int)(data - data_start);
    req->connected = (tag->use_connected_msg != 0);

    req->allow_packing = tag->allow_packing;

    /* add the request to the session's list. */
    rc = session_add_request(tag->session, req);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_ERROR, tag->tag_id, "Unable to add request to session! rc=%d", rc);
        rc_dec(req); /* the new request is still only ours. */
        ab_tag_abort_request_unsafe(tag);
        return rc;
    }

    tag->read_in_progress = 1;

    /* save the request for later */
    tag->req = req;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_INFO, tag->tag_id, "Done");

    return PLCTAG_STATUS_OK;
}


/*
 * udt_tag_check_read_fields_status
 *
 * This routine checks for any outstanding tag udt field data requests.  It will
 * terminate when there is no data in the response and the error is not "more data".
 *
 * This is not thread-safe!  It should be called with the tag mutex
 * locked!
 */

int udt_tag_check_read_fields_status(ab_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;
    uint8_t *data;
    uint8_t *data_end;
    bool partial_data = false;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_SPEW, tag->tag_id, "Starting.");

    /* the request is there and valid */

    /* point to the start of the data */
    data = (tag->req->data) + sizeof(cip_header);

    /* point the end of the data */
    data_end = tag->req->data + tag->req->request_size;

    /* check the status */
    do {
        ptrdiff_t payload_size = (data_end - data);

        rc = cip_check_reply(tag->tag_id, tag->req->data, data_end, AB_EIP_CMD_CIP_READ, &partial_data);
        if(rc != PLCTAG_STATUS_OK) { break; }

        /*
         * check to see if there is any data to process.  If this is a packed
         * response, there might not be.
         */
        if(payload_size > 0) {
            /* we got data, so the transfer is moving again. */
            tag->fragment_retry_count = 0;

            uint8_t *new_buffer = NULL;
            int new_size = (int)(tag->size) + (int)payload_size;
            uint32_t def_size = udt_fields_size(special_get_u32(tag->data + 2));

            /* the PLC sends no more than the definition size that was asked for. */
            if((ptrdiff_t)tag->offset + payload_size > (ptrdiff_t)def_size) {
                pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
                       "UDT definition reply of %d bytes at offset %d runs past the %u bytes asked for!", (int)payload_size,
                       tag->offset, (unsigned int)def_size);
                rc = PLCTAG_ERR_BAD_REPLY;
                break;
            }

            /* a PLC can keep returning fragments forever.  Do not grow without bound. */
            if(((ptrdiff_t)tag->size + payload_size) > (ptrdiff_t)AB_MAX_TAG_DATA_SIZE) {
                pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
                       "UDT field data size of %d bytes is larger than the maximum of %d bytes!",
                       (int)((ptrdiff_t)tag->size + payload_size), AB_MAX_TAG_DATA_SIZE);
                rc = PLCTAG_ERR_TOO_LARGE;
                break;
            }

            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Increasing tag buffer size to %d bytes.",
                   new_size);

            new_buffer = (uint8_t *)mem_realloc(tag->data, new_size);
            if(!new_buffer) {
                pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Unable to reallocate tag data memory!");
                rc = PLCTAG_ERR_NO_MEM;
                break;
            }

            /* copy the data into the tag's data buffer. */
            mem_copy(new_buffer + tag->offset + 14, data, (int)payload_size); /* MAGIC, offset plus the header. */

            tag->data = new_buffer;
            tag->size = new_size;
            tag->elem_size = new_size;

            tag->offset += (int)payload_size;

            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id,
                   "payload of %d (%x) bytes resulting in current offset %d", (int)payload_size, (int)payload_size, tag->offset);
        } else {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Response returned no data and no error.");

            /* no payload means no forward progress on a fragmented transfer. */
            tag->fragment_retry_count++;
        }
    } while(0);

    /* get rid of the old request. we are done with it. */
    ab_tag_abort_request_only_unsafe(tag);

    /* are we actually done? */
    if(rc == PLCTAG_STATUS_OK) {
        /* keep going if we are not done yet, unless we are getting nowhere. */
        if(partial_data && tag->fragment_retry_count > MAX_FRAGMENT_RETRIES) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
                   "Got %d partial responses in a row with no data.  The transfer is not making progress, giving up.",
                   tag->fragment_retry_count);
            rc = PLCTAG_ERR_PARTIAL;
        } else if(partial_data) {
            /* call read start again to try again.  The data returned might be zero bytes if this is a packed result */
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id,
                   "calling udt_tag_build_read_metadata_request() to try again.");
            rc = udt_tag_build_read_fields_request(tag);

            /* if we get OK, we need to return PENDING for the new request. */
            if(rc == PLCTAG_STATUS_OK) { rc = PLCTAG_STATUS_PENDING; }
        } else {
            /* done!  Start the next transfer with a clean progress counter. */
            tag->fragment_retry_count = 0;

            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id,
                   "Done reading UDT field data.  Tag buffer contains:");
            pdebug_dump_bytes(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, tag->data, tag->size);

            tag->elem_count = 1;

            /* this read is done. */
            tag->udt_get_fields = 0;
            tag->read_in_progress = 0;
            tag->offset = 0;

            /* the definition bytes after the header are exactly as the PLC sent them. */
            rc = check_udt_definition(tag->tag_id, tag->data + UDT_HEADER_SIZE, tag->size - UDT_HEADER_SIZE,
                                      special_get_u16(tag->data + UDT_HEADER_MEMBERS_OFFSET));
            if(rc == PLCTAG_STATUS_OK) { rc = special_udt_to_json(tag); }
        }
    }

    /* this is not an else clause because the above if could result in bad rc. */
    if(rc != PLCTAG_STATUS_OK && rc != PLCTAG_STATUS_PENDING) {
        /* error ! */
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Error received: %s!", plc_tag_decode_error(rc));

        tag->offset = 0;
        tag->udt_get_fields = 0;

        /* clean up everything. */
        ab_tag_abort_request_unsafe(tag);
    }

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_SPEW, tag->tag_id, "Done.");

    return rc;
}


/*
 * The field definitions are (4 * words) - 23 bytes, from the docs, rounded up to 4 bytes.  The
 * request carries the size in 16 bits.  0 (refused) under 6 words or over 16 bits.
 */
static uint32_t udt_fields_size(uint32_t words) {
    uint64_t bytes = 0;

    if(words < 6) { return 0; }

    bytes = (((uint64_t)words * 4) - 23 + 3) & ~(uint64_t)3;

    return (bytes > UINT16_MAX) ? 0 : (uint32_t)bytes;
}


/*
 * The Get_Attributes_List reply as the PLC sent it: four attributes, each the one asked for in
 * order and each with a good status.  The member descriptions, the UDT's name and a name per
 * member must fit in the definition size it gives.
 */
static plctag_error_code_t check_udt_metadata(int32_t tag_id, const uint8_t *payload, int32_t size) {
    static const uint16_t attr_ids[] = {4, 5, 2, 1};
    static const int32_t attr_offsets[] = {2, 10, 18, 24};
    uint32_t def_size = 0;
    uint16_t num_members = 0;

    if(size != UDT_METADATA_REPLY_SIZE) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag_id, "UDT metadata reply is %d bytes, not %d!", size,
               UDT_METADATA_REPLY_SIZE);
        return PLCTAG_ERR_BAD_REPLY;
    }

    if(special_get_u16(payload) != 4) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag_id, "UDT metadata reply has %u attributes, not 4!",
               (unsigned int)special_get_u16(payload));
        return PLCTAG_ERR_BAD_REPLY;
    }

    for(int32_t i = 0; i < 4; i++) {
        uint16_t id = special_get_u16(payload + attr_offsets[i]);
        uint16_t status = special_get_u16(payload + attr_offsets[i] + 2);

        if(id != attr_ids[i] || status != 0) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag_id,
                   "UDT metadata attribute %d is ID %u with status 0x%04x, expected ID %u with status 0!", i,
                   (unsigned int)id, (unsigned int)status, (unsigned int)attr_ids[i]);
            return PLCTAG_ERR_BAD_REPLY;
        }
    }

    def_size = udt_fields_size(special_get_u32(payload + UDT_METADATA_DEF_SIZE_OFFSET));
    num_members = special_get_u16(payload + UDT_METADATA_MEMBERS_OFFSET);

    /* each member takes a description and at least a name terminator; the UDT name takes one more. */
    if((uint64_t)num_members * (uint64_t)(UDT_MEMBER_SIZE + 1) + 1 > (uint64_t)def_size) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag_id,
               "UDT definition of %u bytes cannot hold %u members!", (unsigned int)def_size, (unsigned int)num_members);
        return PLCTAG_ERR_BAD_REPLY;
    }

    return PLCTAG_STATUS_OK;
}


/*
 * The Read Template data as the PLC sent it: a description per member, then the UDT's name and
 * one name per member, each zero terminated and at most UDT_MAX_NAME_LEN bytes.  Bytes after the
 * last name are padding.
 */
static plctag_error_code_t check_udt_definition(int32_t tag_id, const uint8_t *def, int32_t size, uint16_t num_members) {
    int32_t offset = (int32_t)num_members * UDT_MEMBER_SIZE;

    if(size < offset) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag_id,
               "UDT definition of %d bytes is too short for %u member descriptions!", size, (unsigned int)num_members);
        return PLCTAG_ERR_BAD_REPLY;
    }

    for(int32_t i = 0; i <= (int32_t)num_members; i++) {
        int32_t len = 0;
        int32_t next = next_string(def, size, offset, &len);

        if(offset + len >= size) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag_id,
                   "UDT name %d at offset %d is not terminated in the %d bytes of the definition!", i, offset, size);
            return PLCTAG_ERR_BAD_REPLY;
        }

        if(len > UDT_MAX_NAME_LEN) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag_id, "UDT name %d is %d bytes, longer than %d!", i, len,
                   UDT_MAX_NAME_LEN);
            return PLCTAG_ERR_BAD_REPLY;
        }

        offset = next;
    }

    return PLCTAG_STATUS_OK;
}


int udt_tag_build_read_fields_request(ab_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;
    uint8_t *data_start = NULL;
    uint8_t *data = NULL;
    uint16_le tmp_u16 = UINT16_LE_INIT(0);
    uint32_le tmp_u32 = UINT32_LE_INIT(0);
    uint32_t total_size = 0;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_INFO, tag->tag_id, "Starting.");

    /* the size comes from the PLC's metadata reply. */
    if(tag->size < 6) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "UDT metadata of %d bytes is too short!", tag->size);
        return PLCTAG_ERR_BAD_REPLY;
    }

    mem_copy(&tmp_u32, tag->data + 2, (int)(unsigned int)(sizeof(tmp_u32)));
    total_size = udt_fields_size(le2h32(tmp_u32));
    if(!total_size) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "UDT definition size of %u words is not valid!",
               (unsigned int)le2h32(tmp_u32));
        return PLCTAG_ERR_BAD_REPLY;
    }

    /* get a request buffer */
    rc = session_reuse_request(tag->session, ab_tag_take_spare_request_unsafe(tag), tag->tag_id, &tag->req);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_ERROR, tag->tag_id, "Unable to get new request.  rc=%d", rc);
        ab_tag_abort_request_unsafe(tag);
        return rc;
    }

    /* point the request struct at the buffer */

    /* point to the end of the struct */
    data_start = data = tag->req->data;

    /*
     * set up the embedded CIP UDT metadata request packet
        uint8_t request_service;        AB_EIP_CMD_CIP_READ=0x4C
        uint8_t request_path_size;      3 word = 6 bytes
        uint8_t request_path[6];        0x20    get class
                                        0x6C    UDT class
                                        0x25    get instance (16-bit)
                                        0x00    padding
                                        0x00    instance byte 0
                                        0x00    instance byte 1
        uint32_t offset;                Byte offset in ongoing requests.
        uint16_t total_size;            Total size of request in bytes.
    */

    *data = AB_EIP_CMD_CIP_READ;
    data++;

    /* request path size, in 16-bit words */
    *data = (uint8_t)(3); /* size in words of routing header + routing and instance ID. */
    data++;

    /* add in the routing header . */

    /* first the fixed part. */
    data[0] = 0x20; /* class type */
    data[1] = 0x6C; /* UDT class */
    data[2] = 0x25; /* 16-bit instance ID type */
    data[3] = 0x00; /* padding */
    data += 4;

    /* now the instance ID */
    tmp_u16 = h2le16((uint16_t)tag->udt_id);
    mem_copy(data, &tmp_u16, (int)sizeof(tmp_u16));
    data += (int)sizeof(tmp_u16);

    /* set the offset */
    tmp_u32 = h2le32((uint32_t)(tag->offset));
    mem_copy(data, &tmp_u32, (int)(unsigned int)sizeof(tmp_u32));
    data += sizeof(tmp_u32);

    /* set the total size */
    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id,
           "Total size %d less offset %d gives %d bytes for the request.", total_size, tag->offset,
           ((int)(unsigned int)total_size - tag->offset));
    tmp_u16 = h2le16((uint16_t)(total_size - (uint16_t)(unsigned int)tag->offset));
    mem_copy(data, &tmp_u16, (int)(unsigned int)sizeof(tmp_u16));
    data += sizeof(tmp_u16);

    /* Check if the payload size exceeds available space before setting request_size */
    int packet_payload_size = (int)(data - data_start);
    int available_payload = session_get_available_cip_payload_space(tag->session);

    if(packet_payload_size > available_payload) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
               "Request payload (%d bytes) exceeds available space (%d bytes)!", packet_payload_size, available_payload);
        ab_tag_abort_request_unsafe(tag);
        return PLCTAG_ERR_TOO_LARGE;
    }

    /* set the size of the request */
    tag->req->request_size = (int)(data - data_start);
    tag->req->connected = (tag->use_connected_msg != 0);

    tag->req->allow_packing = tag->allow_packing;

    tag->read_in_progress = 1;

    /* add the request to the session's list. */
    rc = session_add_request(tag->session, tag->req);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_ERROR, tag->tag_id, "Unable to add request to session! rc=%d", rc);
        ab_tag_abort_request_unsafe(tag);
        return rc;
    }

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_INFO, tag->tag_id, "Done");

    return PLCTAG_STATUS_OK;
}


/*
 * With data_format=json, rewrite a finished UDT read as
 * {"format":"libplctag.udt","version":1,"udt_id":...,"name":...,"instance_size":...,
 * "fields":[{"name":...,"offset":...,"type":{...}},...]}.  An array member adds "array" with
 * its element count and a BOOL member "bit" with its bit number.  A name the PLC did not send
 * is null.  The Omron UDT is laid out the same way and comes here too.
 */
extern int special_udt_to_json(ab_tag_p tag) {
    json_buf_t buf = {0};
    uint16_t num_members = 0;
    int32_t names = 0;
    int rc = PLCTAG_STATUS_OK;

    if(tag->data_format != AB_DATA_FORMAT_JSON) { return PLCTAG_STATUS_OK; }

    num_members = (tag->size >= UDT_HEADER_SIZE) ? special_get_u16(tag->data + UDT_HEADER_MEMBERS_OFFSET) : 0;
    names = UDT_HEADER_SIZE + ((int32_t)num_members * UDT_MEMBER_SIZE);

    if(tag->size < names) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "UDT data of %d bytes is too short for its members!",
               tag->size);
        return PLCTAG_ERR_BAD_DATA;
    }

    json_append_text(&buf, "{\"format\":\"libplctag.udt\",\"version\":1,\"udt_id\":");
    json_append_uint(&buf, special_get_u16(tag->data));
    json_append_text(&buf, ",\"name\":");
    names = append_udt_name(&buf, tag->data, tag->size, names);
    json_append_text(&buf, ",\"instance_size\":");
    json_append_uint(&buf, special_get_u32(tag->data + UDT_HEADER_SIZE_OFFSET));
    json_append_text(&buf, ",\"fields\":[");

    for(uint16_t i = 0; i < num_members; i++) {
        json_append_text(&buf, (i > 0) ? "," : "");
        names = append_udt_field(&buf, tag->data, tag->size, tag->data + UDT_HEADER_SIZE + ((int32_t)i * UDT_MEMBER_SIZE), names);
    }

    json_append_text(&buf, "]}");

    if(buf.rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Unable to encode the UDT as JSON, error %s!",
               plc_tag_decode_error(buf.rc));
    }

    rc = json_replace_tag_data(tag, &buf);

    tag->elem_size = tag->size;

    return rc;
}


/* the UDT's name ends at the first ';' (Logix adds more after it).  Returns the offset after it. */
static int32_t append_udt_name(json_buf_t *buf, const uint8_t *data, int32_t size, int32_t offset) {
    int32_t len = 0;
    int32_t next = next_string(data, size, offset, &len);
    int32_t name_len = 0;

    while(name_len < len && data[offset + name_len] != ';') { name_len++; }

    append_name(buf, data + offset, name_len);

    return next;
}


static int32_t append_udt_field(json_buf_t *buf, const uint8_t *data, int32_t size, const uint8_t *member, int32_t names) {
    uint16_t metadata = special_get_u16(member);
    uint16_t type = special_get_u16(member + UDT_MEMBER_TYPE_OFFSET);
    int32_t name_len = 0;
    int32_t next = next_string(data, size, names, &name_len);

    json_append_text(buf, "{\"name\":");
    append_name(buf, data + names, name_len);
    json_append_text(buf, ",\"offset\":");
    json_append_uint(buf, special_get_u32(member + UDT_MEMBER_OFFSET_OFFSET));
    json_append_text(buf, ",\"type\":");
    json_append_type(buf, type, type & SPECIAL_TYPE_UDT_ID_MASK);
    append_field_count(buf, type, metadata);
    json_append_text(buf, "}");

    return next;
}


/* the member's metadata is an array's element count or a BOOL's bit number, and nothing otherwise. */
static void append_field_count(json_buf_t *buf, uint16_t type, uint16_t metadata) {
    if(type & UDT_MEMBER_ARRAY) {
        json_append_text(buf, ",\"array\":");
        json_append_uint(buf, metadata);
        return;
    }

    if(!(type & SPECIAL_TYPE_STRUCT) && (type & SPECIAL_TYPE_ATOMIC_MASK) == CIP_TYPE_BOOL) {
        json_append_text(buf, ",\"bit\":");
        json_append_uint(buf, metadata);
    }
}


/* null for a name that is empty or missing. */
static void append_name(json_buf_t *buf, const uint8_t *name, int32_t len) {
    if(len > 0) {
        json_append_string(buf, name, len);
        return;
    }

    json_append_text(buf, "null");
}


/* the zero-terminated string at offset, cut short by the end of the data.  Returns the offset after it. */
static int32_t next_string(const uint8_t *data, int32_t size, int32_t offset, int32_t *len) {
    int32_t end = offset;

    while(end < size && data[end] != 0) { end++; }

    *len = end - offset;

    return (end < size) ? end + 1 : size;
}
