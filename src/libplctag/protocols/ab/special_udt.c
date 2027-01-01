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
#include <libplctag/protocols/ab/eip_cip.h>
#include <libplctag/protocols/ab/error_codes.h>
#include <libplctag/protocols/ab/session.h>
#include <libplctag/protocols/ab/special_common.h>
#include <libplctag/protocols/ab/special_tags.h>
#include <libplctag/protocols/ab/special_udt.h>
#include <libplctag/protocols/ab/tag.h>
#include <platform.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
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
static int next_udt(ab_tag_p tag);
static bool can_skip_udt(ab_tag_p tag, int rc);
static int finish_udt(ab_tag_p tag);
static int logix_udt_to_record(ab_tag_p tag);
static int check_udt_ids_reply(ab_tag_p tag);
static plctag_error_code_t store_udt_ids(ab_tag_p tag, const uint8_t *entries, int32_t size, bool more);
static bool is_udt_scan(ab_tag_p tag);
static uint32_t next_udt_id(ab_tag_p tag);
static int end_udt_read(ab_tag_p tag);
static bool string_record_layout(const uint8_t *record, tag_byte_order_t *layout);
static void append_udt(json_buf_t *buf, ab_tag_p tag, const uint8_t **udts, const uint8_t *record, int32_t size);
static int32_t append_udt_name(json_buf_t *buf, const uint8_t *data, int32_t size, int32_t offset);
static void append_field_count(json_buf_t *buf, const uint8_t *member);
static int32_t next_string(const uint8_t *data, int32_t size, int32_t offset, int32_t *len);


/* a Logix template ID has 12 bits. */
#define MAX_TEMPLATE_ID (4095)

/* udt_get_fields while the PLC lists its UDTs; otherwise it is 0 for the metadata and 1 for the fields of one UDT. */
#define UDT_GET_IDS (2)

/* an entry of that list: the ID (4), the handle or the member count (2 each, in the order asked). */
#define UDT_LIST_ENTRY_SIZE (8)

/* the list as it is kept. */
#define UDT_ID_SIZE (2)

/* a Logix string has two members: the length, a DINT, and the characters, a SINT array. */
#define STRING_MEMBERS (2)
#define STRING_LEN_BYTES (4)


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

/* @udts is left out: no tag string sets all_udts until JSON has an accessor of its own.  The unit tests set it. */
extern bool is_udt_tag_name(const char *name) { return str_str_cmp_i(name, "@udt/") != NULL; }


int setup_udt_tag(ab_tag_p tag, const char *name) {
    int rc = PLCTAG_STATUS_OK;
    const char *tag_id_str = name + str_length("@udt/");
    int tag_id = 0;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Starting.");

    tag->all_udts = (str_cmp_i(name, "@udts") == 0);
    if(tag->all_udts) { tag->data_format = AB_DATA_FORMAT_JSON; }

    /* decode the UDT ID */
    if(!tag->all_udts) { rc = str_to_int(tag_id_str, &tag_id); }
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Badly formatted or missing UDT id in UDT string %s!",
               name);
        return PLCTAG_ERR_BAD_PARAM;
    }

    if(tag_id < 0 || tag_id > MAX_TEMPLATE_ID) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "UDT ID must be between 0 and %d but was %d!",
               MAX_TEMPLATE_ID, tag_id);
        return PLCTAG_ERR_OUT_OF_BOUNDS;
    }

    /*fill in the blanks. */
    tag->udt_id = (uint16_t)(unsigned int)tag_id;
    tag->asked_udt_id = tag->udt_id;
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
    tag->udt_start = 0;
    tag->udt_ids_size = 0;
    tag->string_udts = 0;
    tag->udt_id = tag->asked_udt_id;

    if(tag->all_udts) {
        tag->udt_get_fields = UDT_GET_IDS;
        tag->udt_id = 0;
        tag->last_udt_id = MAX_TEMPLATE_ID;
        tag->size = 0;
        tag->elem_count = 0;
    }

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
        rc = check_udt_reply(tag);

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

        /* most of the IDs that @udts tries are not in use. */
        if(is_udt_scan(tag) && special_is_missing_instance(tag)) {
            rc = PLCTAG_ERR_NOT_FOUND;
            break;
        }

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
            uint8_t *header = NULL;
            int new_size = (int)(tag->udt_start + UDT_HEADER_SIZE);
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

            /* only a string is of interest. */
            if(tag->string_udts > 0 && special_get_u16(payload + UDT_METADATA_MEMBERS_OFFSET) != STRING_MEMBERS) {
                rc = PLCTAG_ERR_NOT_FOUND;
                break;
            }

            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Increasing tag buffer size to %d bytes.",
                   new_size); /* MAGIC */

            new_buffer = (uint8_t *)mem_realloc(tag->data, tag->size, new_size);
            if(!new_buffer) {
                pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Unable to reallocate tag data memory!");
                rc = PLCTAG_ERR_NO_MEM;
                break;
            }

            tag->data = new_buffer;
            tag->size = new_size;
            header = tag->data + tag->udt_start;

            if(!is_udt_scan(tag)) {
                tag->elem_count = 1;
                tag->elem_size = new_size;
            }

            /* fill in the data. */

            /* put in the UDT ID */
            tmp_u16 = h2le16(tag->udt_id);
            mem_copy(header + 0, &tmp_u16, (int)(unsigned int)(sizeof(tmp_u16)));

            /* copy in the UDT member description size in 32-bit words */
            mem_copy(header + UDT_HEADER_WORDS_OFFSET, payload + 6, (int)(unsigned int)(sizeof(tmp_u32)));

            /* copy in the UDT instance size in bytes */
            mem_copy(header + UDT_HEADER_SIZE_OFFSET, payload + 14, (int)(unsigned int)(sizeof(tmp_u32)));

            /* copy in the UDT number of members */
            mem_copy(header + UDT_HEADER_MEMBERS_OFFSET, payload + 22, (int)(unsigned int)(sizeof(tmp_u16)));

            /* copy in the UDT number of members */
            mem_copy(header + UDT_HEADER_HANDLE_OFFSET, payload + UDT_METADATA_HANDLE_OFFSET,
                     (int)(unsigned int)(sizeof(tmp_u16)));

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
    if(can_skip_udt(tag, rc)) {
        rc = next_udt(tag);
    } else if(rc == PLCTAG_STATUS_OK) {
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

        if(tag->all_udts) {
            tag->size = 0;
            tag->elem_count = 0;
        }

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
    bool get_ids = (tag->udt_get_fields == UDT_GET_IDS);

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
     * With UDT_GET_IDS this is the same request as @tags uses, service 0x55, from the instance after the last one
     * listed, for the last two attributes only.
     *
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

    *data = get_ids ? AB_EIP_CMD_CIP_LIST_TAGS : AB_EIP_CMD_CIP_GET_ATTR_LIST;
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
    tmp_u16 = h2le16((uint16_t)((get_ids && tag->udt_id > 0) ? tag->udt_id + 1 : tag->udt_id));
    mem_copy(data, &tmp_u16, (int)sizeof(tmp_u16));
    data += (int)sizeof(tmp_u16);

    /* set up the request itself.  We are asking for a number of attributes. */

    /* set up the request attributes, first the number of attributes. */
    tmp_u16 = h2le16((uint16_t)(get_ids ? 2 : 4));
    mem_copy(data, &tmp_u16, (int)sizeof(tmp_u16));
    data += (int)sizeof(tmp_u16);

    if(!get_ids) {
        /* first attribute: symbol type */
        tmp_u16 = h2le16((uint16_t)0x04); /* MAGIC, Total field definition size in 32-bit words. */
        mem_copy(data, &tmp_u16, (int)sizeof(tmp_u16));
        data += (int)sizeof(tmp_u16);

        /* second attribute: base type size in bytes */
        tmp_u16 = h2le16((uint16_t)0x05); /* MAGIC, struct size in bytes. */
        mem_copy(data, &tmp_u16, (int)sizeof(tmp_u16));
        data += (int)sizeof(tmp_u16);
    }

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
            uint32_t def_size = udt_fields_size(special_get_u32(tag->data + tag->udt_start + UDT_HEADER_WORDS_OFFSET));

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

            new_buffer = (uint8_t *)mem_realloc(tag->data, tag->size, new_size);
            if(!new_buffer) {
                pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Unable to reallocate tag data memory!");
                rc = PLCTAG_ERR_NO_MEM;
                break;
            }

            /* copy the data into the tag's data buffer. */
            mem_copy(new_buffer + tag->udt_start + UDT_HEADER_SIZE + tag->offset, data, (int)payload_size);

            tag->data = new_buffer;
            tag->size = new_size;
            if(!is_udt_scan(tag)) { tag->elem_size = new_size; }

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
    if(can_skip_udt(tag, rc)) {
        rc = next_udt(tag);
    } else if(rc == PLCTAG_STATUS_OK) {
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

            rc = finish_udt(tag);
        }
    }

    /* this is not an else clause because the above if could result in bad rc. */
    if(rc != PLCTAG_STATUS_OK && rc != PLCTAG_STATUS_PENDING) {
        /* error ! */
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Error received: %s!", plc_tag_decode_error(rc));

        tag->offset = 0;
        tag->udt_get_fields = 0;

        if(tag->all_udts) {
            tag->size = 0;
            tag->elem_count = 0;
        }

        /* clean up everything. */
        ab_tag_abort_request_unsafe(tag);
    }

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_SPEW, tag->tag_id, "Done.");

    return rc;
}


/*
 * One UDT is in, laid out as @udt/N returns it, and the definition bytes after its header are exactly
 * as the PLC sent them.  The JSON is made from a record.  OK ends the read; PENDING means
 * that it went on to the next UDT.
 */
static int finish_udt(ab_tag_p tag) {
    const uint8_t *header = tag->data + tag->udt_start;
    int rc = check_udt_definition(tag->tag_id, header + UDT_HEADER_SIZE, tag->size - tag->udt_start - UDT_HEADER_SIZE,
                                  special_get_u16(header + UDT_HEADER_MEMBERS_OFFSET));

    if(rc == PLCTAG_STATUS_OK && tag->data_format == AB_DATA_FORMAT_JSON) { rc = logix_udt_to_record(tag); }

    if(is_udt_scan(tag) && (rc == PLCTAG_STATUS_OK || can_skip_udt(tag, rc))) {
        if(rc == PLCTAG_STATUS_OK) {
            tag->udt_start = (int32_t)tag->size;
            if(tag->all_udts) { tag->elem_count++; }
        }

        return next_udt(tag);
    }

    tag->udt_get_fields = 0;
    tag->offset = 0;

    if(rc != PLCTAG_STATUS_OK) {
        tag->read_in_progress = 0;
        return rc;
    }

    tag->elem_count = 1;

    return find_string_udts(tag);
}


extern int find_string_udts(ab_tag_p tag) {
    if(tag->data_format != AB_DATA_FORMAT_JSON || tag->plc_type != AB_PLC_LGX) { return end_udt_read(tag); }

    tag->string_udts = (int32_t)tag->size;
    tag->udt_start = (int32_t)tag->size;
    tag->udt_id = 0;

    return next_udt(tag);
}


extern int check_udt_reply(ab_tag_p tag) {
    if(tag->udt_get_fields == UDT_GET_IDS) { return check_udt_ids_reply(tag); }

    return tag->udt_get_fields ? udt_tag_check_read_fields_status(tag) : udt_tag_check_read_metadata_status(tag);
}


/*
 * Rockwell documents listing instances (service 0x55) only for tags, but a ControlLogix L61 lists its UDTs too.
 * When a PLC does not, or its list cannot be used, every ID is tried.
 */
static int check_udt_ids_reply(ab_tag_p tag) {
    const uint8_t *data = tag->req->data + sizeof(cip_header);
    uint8_t *data_end = tag->req->data + tag->req->request_size;
    bool partial_data = false;
    int rc = cip_check_reply(tag->tag_id, tag->req->data, data_end, AB_EIP_CMD_CIP_LIST_TAGS, &partial_data);

    if(rc == PLCTAG_STATUS_OK) { rc = store_udt_ids(tag, data, (int32_t)(data_end - data), partial_data); }

    /* the old request is done */
    ab_tag_abort_request_unsafe(tag);

    if(rc == PLCTAG_STATUS_OK && partial_data) {
        rc = udt_tag_build_read_metadata_request(tag);
        if(rc == PLCTAG_STATUS_OK) { return PLCTAG_STATUS_PENDING; }
    } else if(rc != PLCTAG_ERR_NO_MEM) {
        if(rc == PLCTAG_STATUS_OK && tag->size > 0) {
            tag->udt_ids_size = (int32_t)tag->size;
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "The PLC lists %d UDTs.",
                   tag->udt_ids_size / UDT_ID_SIZE);
        } else {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
                   "The PLC does not list its UDTs, %s.  Trying every ID, which is slow.", plc_tag_decode_error(rc));
        }

        tag->udt_start = tag->udt_ids_size;
        tag->udt_id = 0;

        rc = next_udt(tag);
    }

    if(rc_is_error(rc)) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Error received: %s!", plc_tag_decode_error(rc));

        tag->udt_get_fields = 0;
        tag->size = 0;

        ab_tag_abort_request_unsafe(tag);
    }

    return rc;
}


/* The IDs must go up, which also ends the listing: there are at most MAX_TEMPLATE_ID.  tag->udt_id is the last one. */
static plctag_error_code_t store_udt_ids(ab_tag_p tag, const uint8_t *entries, int32_t size, bool more) {
    uint8_t *data = NULL;
    int32_t count = size / UDT_LIST_ENTRY_SIZE;

    if(size < 0 || size % UDT_LIST_ENTRY_SIZE != 0 || (more && count == 0)) { return PLCTAG_ERR_BAD_REPLY; }

    if(count == 0) { return PLCTAG_STATUS_OK; }

    data = (uint8_t *)mem_realloc(tag->data, tag->size, tag->size + (count * UDT_ID_SIZE));
    if(!data) { return PLCTAG_ERR_NO_MEM; }

    tag->data = data;

    for(int32_t i = 0; i < count; i++) {
        uint32_t udt_id = special_get_u32(entries + (i * UDT_LIST_ENTRY_SIZE));

        if(udt_id <= tag->udt_id || udt_id > MAX_TEMPLATE_ID) { return PLCTAG_ERR_BAD_REPLY; }

        tag->udt_id = (uint16_t)udt_id;
        special_put_u16(tag->data + tag->size, tag->udt_id);
        tag->size += UDT_ID_SIZE;
    }

    return PLCTAG_STATUS_OK;
}


/* more than one UDT is read, and one that cannot be is passed over. */
static bool is_udt_scan(ab_tag_p tag) { return tag->all_udts || tag->string_udts > 0; }


/* all the replies are in. */
static int end_udt_read(ab_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;

    tag->read_in_progress = 0;

    if(tag->elem_type == AB_TYPE_TAG_ENTRY) { return special_tags_to_json(tag); }

    rc = udt_records_to_json(tag);
    if(!tag->all_udts) { tag->elem_size = tag->size; }

    return rc;
}


/* ask for the next template, dropping what is left of one that was skipped.  OK when there are no more. */
static int next_udt(ab_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;
    uint32_t next_id = next_udt_id(tag);

    tag->size = (int)tag->udt_start;
    tag->udt_get_fields = 0;
    tag->offset = 0;
    tag->fragment_retry_count = 0;

    if(next_id == 0) { return end_udt_read(tag); }

    tag->udt_id = (uint16_t)next_id;

    rc = udt_tag_build_read_metadata_request(tag);

    return (rc == PLCTAG_STATUS_OK) ? PLCTAG_STATUS_PENDING : rc;
}


/* the UDT to read after tag->udt_id, 0 when there are no more. */
static uint32_t next_udt_id(ab_tag_p tag) {
    uint32_t next_id = 0;

    if(tag->all_udts && tag->udt_ids_size > 0) {
        for(int32_t i = 0; i < tag->udt_ids_size && next_id == 0; i += UDT_ID_SIZE) {
            uint16_t udt_id = special_get_u16(tag->data + i);

            if(udt_id > tag->udt_id) { next_id = udt_id; }
        }

        return next_id;
    }

    if(tag->all_udts) { return (tag->udt_id < tag->last_udt_id) ? (uint32_t)tag->udt_id + 1 : 0; }

    if(tag->elem_type == AB_TYPE_TAG_ENTRY) { return special_tags_next_string_udt(tag); }

    for(int32_t i = 0; i < special_get_u16(tag->data + UDT_RECORD_NUM_MEMBERS_OFFSET); i++) {
        const uint8_t *member = tag->data + UDT_RECORD_HEADER_SIZE + (i * UDT_RECORD_MEMBER_SIZE);

        next_id = lower_string_udt(tag, special_get_u16(member), next_id);
    }

    return next_id;
}


extern uint32_t lower_string_udt(ab_tag_p tag, uint16_t type, uint32_t best) {
    uint32_t udt_id = type & SPECIAL_TYPE_UDT_ID_MASK;

    /* the layout of the built-in STRING is known, and a user's string is not a system type. */
    if(!(type & SPECIAL_TYPE_STRUCT) || (type & SPECIAL_TYPE_SYSTEM) || udt_id == LOGIX_STRING_STRUCT_HANDLE) { return best; }

    return (udt_id > tag->udt_id && (best == 0 || udt_id < best)) ? udt_id : best;
}


extern const uint8_t **index_udt_records(ab_tag_p tag, int32_t offset) {
    const uint8_t **udts = (const uint8_t **)mem_alloc((MAX_TEMPLATE_ID + 1) * (int32_t)sizeof(*udts));

    if(!udts) { return NULL; }

    while(offset < tag->size) {
        const uint8_t *record = tag->data + offset;
        uint32_t udt_id = special_get_u32(record + UDT_RECORD_ID_OFFSET);

        if(udt_id <= MAX_TEMPLATE_ID) { udts[udt_id] = record; }

        offset += (int32_t)special_get_u32(record);
    }

    return udts;
}


extern bool find_string_layout(ab_tag_p tag, const uint8_t **udts, uint16_t type, uint32_t udt_id, uint32_t elem_size,
                               bool is_member, tag_byte_order_t *layout) {
    uint16_t code = type & SPECIAL_TYPE_ATOMIC_MASK;
    bool is_struct = (type & SPECIAL_TYPE_STRUCT) != 0;

    if(tag->plc_type == AB_PLC_OMRON_NJNX && !is_struct && code == AB_CIP_DATA_STRING && !is_member && elem_size > 0) {
        /* the declared size has room for a zero, which the PLC does not send. */
        *layout = omron_tag_byte_order;
        layout->str_max_capacity = elem_size - 1;
        return true;
    }

    if(tag->plc_type == AB_PLC_MICRO800 && !is_struct && code == AB_CIP_DATA_SHORT_STRING && !is_member) {
        *layout = cip_short_string_byte_order;
        return true;
    }

    if(tag->plc_type != AB_PLC_LGX || !is_struct) { return false; }

    if(udt_id == LOGIX_STRING_STRUCT_HANDLE) {
        *layout = logix_tag_byte_order;
        return true;
    }

    return udts && udt_id <= MAX_TEMPLATE_ID && udts[udt_id] && string_record_layout(udts[udt_id], layout);
}


/* RSLogix 5000 takes a UDT with the two members LEN and DATA as a string. */
static bool string_record_layout(const uint8_t *record, tag_byte_order_t *layout) {
    const uint8_t *len = record + UDT_RECORD_HEADER_SIZE;
    const uint8_t *data = len + UDT_RECORD_MEMBER_SIZE;
    uint32_t instance_size = special_get_u32(record + UDT_RECORD_INSTANCE_SIZE_OFFSET);
    uint32_t capacity = 0;
    const char *name = NULL;

    if(special_get_u16(record + UDT_RECORD_NUM_MEMBERS_OFFSET) != STRING_MEMBERS) { return false; }

    if(special_get_u16(len) != SPECIAL_TYPE_DINT || special_get_u32(len + UDT_RECORD_MEMBER_OFFSET_OFFSET) != 0) { return false; }

    if(special_get_u16(data) != (SPECIAL_TYPE_SINT | (1 << SPECIAL_TYPE_DIMS_SHIFT))
       || special_get_u32(data + UDT_RECORD_MEMBER_OFFSET_OFFSET) != STRING_LEN_BYTES) {
        return false;
    }

    capacity = special_get_u32(data + UDT_RECORD_MEMBER_COUNT_OFFSET);
    if(capacity == 0 || instance_size < STRING_LEN_BYTES + capacity) { return false; }

    /* the UDT's name, then its members'. */
    name = (const char *)(data + UDT_RECORD_MEMBER_SIZE);
    name += str_length(name) + 1;
    if(str_cmp_i(name, "LEN") != 0) { return false; }

    name += str_length(name) + 1;
    if(str_cmp_i(name, "DATA") != 0) { return false; }

    *layout = logix_tag_byte_order;
    layout->str_max_capacity = capacity;
    layout->str_total_length = instance_size;
    layout->str_pad_bytes = instance_size - STRING_LEN_BYTES - capacity;

    return true;
}


/*
 * A UDT that the PLC does not have, refuses to give or sends in a form that cannot be used is left out of
 * @udts, so that one bad UDT does not hide the rest.  Without the service there are no UDTs to read at all.
 * One read only to see if it is a string is then not one.
 */
static bool can_skip_udt(ab_tag_p tag, int rc) {
    if(!is_udt_scan(tag) || !rc_is_error(rc) || rc == PLCTAG_ERR_NO_MEM) { return false; }

    if(tag->all_udts && (rc == PLCTAG_ERR_UNSUPPORTED || rc == PLCTAG_ERR_TOO_LARGE)) { return false; }

    if(rc != PLCTAG_ERR_NOT_FOUND) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Skipping UDT %u, error %s!",
               (unsigned int)tag->udt_id, plc_tag_decode_error(rc));
    }

    return true;
}


/* rewrite the UDT at udt_start as a record.  A name past the end of the data is empty. */
static int logix_udt_to_record(ab_tag_p tag) {
    const uint8_t *src = tag->data + tag->udt_start;
    int32_t src_size = (int32_t)tag->size - tag->udt_start;
    uint16_t num_members = (src_size >= UDT_HEADER_SIZE) ? special_get_u16(src + UDT_HEADER_MEMBERS_OFFSET) : 0;
    int32_t src_names = UDT_HEADER_SIZE + ((int32_t)num_members * UDT_MEMBER_SIZE);
    int32_t names = UDT_RECORD_HEADER_SIZE + ((int32_t)num_members * UDT_RECORD_MEMBER_SIZE);
    int32_t capacity = 0;
    int32_t len = 0;
    uint8_t *data = NULL;
    uint8_t *record = NULL;

    if(src_size < src_names) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "UDT data of %d bytes is too short for its members!",
               src_size);
        return PLCTAG_ERR_BAD_DATA;
    }

    /* the names, a terminator for each in case they are missing, and the padding. */
    capacity = tag->udt_start + names + (src_size - src_names) + num_members + 1 + 3;

    if(capacity > AB_MAX_TAG_DATA_SIZE) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "UDT data is larger than the maximum of %d bytes!",
               AB_MAX_TAG_DATA_SIZE);
        return PLCTAG_ERR_TOO_LARGE;
    }

    data = (uint8_t *)mem_alloc(capacity);
    if(!data) { return PLCTAG_ERR_NO_MEM; }

    mem_copy(data, tag->data, (int)tag->udt_start);
    record = data + tag->udt_start;

    special_put_u32(record + UDT_RECORD_ID_OFFSET, special_get_u16(src));
    special_put_u32(record + UDT_RECORD_INSTANCE_SIZE_OFFSET, special_get_u32(src + UDT_HEADER_SIZE_OFFSET));
    special_put_u16(record + UDT_RECORD_NUM_MEMBERS_OFFSET, num_members);
    special_put_u16(record + UDT_RECORD_HANDLE_OFFSET, special_get_u16(src + UDT_HEADER_HANDLE_OFFSET));

    for(int32_t i = 0; i < num_members; i++) {
        const uint8_t *member = src + UDT_HEADER_SIZE + (i * UDT_MEMBER_SIZE);
        uint8_t *dest = record + UDT_RECORD_HEADER_SIZE + (i * UDT_RECORD_MEMBER_SIZE);
        uint16_t type = special_get_u16(member + UDT_MEMBER_TYPE_OFFSET);

        special_put_u16(dest, type);
        special_put_u32(dest + UDT_RECORD_MEMBER_OFFSET_OFFSET, special_get_u32(member + UDT_MEMBER_OFFSET_OFFSET));

        if(type & SPECIAL_TYPE_STRUCT) {
            special_put_u32(dest + UDT_RECORD_MEMBER_UDT_ID_OFFSET, type & SPECIAL_TYPE_UDT_ID_MASK);
        }

        /* the first two bytes are an array's element count or a BOOL's bit number, and nothing otherwise. */
        if((type >> SPECIAL_TYPE_DIMS_SHIFT) & SPECIAL_TYPE_DIMS_MASK) {
            special_put_u32(dest + UDT_RECORD_MEMBER_COUNT_OFFSET, special_get_u16(member));
        } else if(!(type & SPECIAL_TYPE_STRUCT) && (type & SPECIAL_TYPE_ATOMIC_MASK) == SPECIAL_TYPE_BOOL) {
            special_put_u16(dest + UDT_RECORD_MEMBER_BIT_OFFSET, special_get_u16(member));
        }
    }

    /* mem_alloc() zeroes, so every name is terminated and the padding is zero. */
    for(int32_t i = 0; i <= num_members; i++) {
        int32_t next = next_string(src, src_size, src_names, &len);

        /* the UDT's own name ends at the first ';', if there is one. */
        for(int32_t j = 0; j < len && (i > 0 || src[src_names + j] != ';'); j++) { record[names++] = src[src_names + j]; }

        names++;
        src_names = next;
    }

    names = (names + 3) & ~3;
    special_put_u32(record, (uint32_t)names);

    mem_free(tag->data);
    tag->data = data;
    tag->size = (int)(tag->udt_start + names);

    return PLCTAG_STATUS_OK;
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
 * one name per member, each zero terminated and at most UDT_MAX_NAME_LEN bytes.  The UDT's own name
 * ends at the first ';'.  1756-PM020 leaves what follows it, up to the nul, undefined, so its length is
 * not limited here.  Bytes after the last name are padding.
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

        if(i == 0) {
            const uint8_t *name_end = memchr(def + offset, ';', (size_t)len);

            if(name_end) { len = (int32_t)(name_end - (def + offset)); }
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
    if(tag->size - tag->udt_start < UDT_HEADER_SIZE) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "UDT metadata of %d bytes is too short!",
               tag->size - (int)tag->udt_start);
        return PLCTAG_ERR_BAD_REPLY;
    }

    mem_copy(&tmp_u32, tag->data + tag->udt_start + UDT_HEADER_WORDS_OFFSET, (int)(unsigned int)(sizeof(tmp_u32)));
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
 * With data_format=json, rewrite the records as JSON.  A UDT is
 * {"format":"libplctag.udt","version":1,"udt_id":...,"name":...,"instance_size":...,
 * "fields":[{"name":...,"offset":...,"type":{...},"data_type":...},...]}.  An array member adds "array" with
 * its element count and a BOOL member "bit" with its bit number.  A name the PLC did not send
 * is null.  @udt/N gives one of these and @udts
 * {"format":"libplctag.udts","version":1,"udts":[...]} with all of them.
 */
extern int udt_records_to_json(ab_tag_p tag) {
    json_buf_t buf = {0};
    int32_t end = (tag->string_udts > 0) ? tag->string_udts : (int32_t)tag->size;
    const uint8_t **udts = NULL;

    if(tag->data_format != AB_DATA_FORMAT_JSON) { return PLCTAG_STATUS_OK; }

    udts = index_udt_records(tag, tag->udt_ids_size);
    if(!udts) { return PLCTAG_ERR_NO_MEM; }

    json_append_text(&buf, tag->all_udts ? "{\"format\":\"libplctag.udts\",\"version\":1,\"udts\":[" : "");

    for(int32_t offset = tag->udt_ids_size; offset < end;) {
        int32_t size = (int32_t)special_get_u32(tag->data + offset);

        json_append_text(&buf, (offset > tag->udt_ids_size) ? "," : "");
        append_udt(&buf, tag, udts, tag->data + offset, size);
        offset += size;
    }

    json_append_text(&buf, tag->all_udts ? "]}" : "");
    mem_free(udts);

    if(buf.rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Unable to encode the UDT as JSON, error %s!",
               plc_tag_decode_error(buf.rc));
    }

    return json_replace_tag_data(tag, &buf);
}


static void append_udt(json_buf_t *buf, ab_tag_p tag, const uint8_t **udts, const uint8_t *record, int32_t size) {
    uint16_t num_members = special_get_u16(record + UDT_RECORD_NUM_MEMBERS_OFFSET);
    int32_t names = UDT_RECORD_HEADER_SIZE + ((int32_t)num_members * UDT_RECORD_MEMBER_SIZE);

    json_append_text(buf, "{\"format\":\"libplctag.udt\",\"version\":1,\"udt_id\":");
    json_append_uint(buf, special_get_u32(record + UDT_RECORD_ID_OFFSET));
    json_append_text(buf, ",\"name\":");
    names = append_udt_name(buf, record, size, names);
    json_append_text(buf, ",\"instance_size\":");
    json_append_uint(buf, special_get_u32(record + UDT_RECORD_INSTANCE_SIZE_OFFSET));
    json_append_text(buf, ",\"fields\":[");

    for(int32_t i = 0; i < num_members; i++) {
        const uint8_t *member = record + UDT_RECORD_HEADER_SIZE + (i * UDT_RECORD_MEMBER_SIZE);
        uint16_t type = special_get_u16(member);
        uint32_t udt_id = special_get_u32(member + UDT_RECORD_MEMBER_UDT_ID_OFFSET);
        tag_byte_order_t layout = {0};
        bool is_string = find_string_layout(tag, udts, type, udt_id, 0, true, &layout);

        json_append_text(buf, (i > 0) ? ",{\"name\":" : "{\"name\":");
        names = append_udt_name(buf, record, size, names);
        json_append_text(buf, ",\"offset\":");
        json_append_uint(buf, special_get_u32(member + UDT_RECORD_MEMBER_OFFSET_OFFSET));
        json_append_text(buf, ",");
        json_append_type(buf, tag->plc_type, type, udt_id, is_string ? &layout : NULL);
        append_field_count(buf, member);
        json_append_text(buf, "}");
    }

    json_append_text(buf, "]}");
}


/* the zero-terminated name at offset, null when it is empty.  Returns the offset after it. */
static int32_t append_udt_name(json_buf_t *buf, const uint8_t *data, int32_t size, int32_t offset) {
    int32_t len = 0;
    int32_t next = next_string(data, size, offset, &len);

    if(len > 0) {
        json_append_string(buf, data + offset, len);
    } else {
        json_append_text(buf, "null");
    }

    return next;
}


static void append_field_count(json_buf_t *buf, const uint8_t *member) {
    uint16_t type = special_get_u16(member);

    if((type >> SPECIAL_TYPE_DIMS_SHIFT) & SPECIAL_TYPE_DIMS_MASK) {
        json_append_text(buf, ",\"array\":");
        json_append_uint(buf, special_get_u32(member + UDT_RECORD_MEMBER_COUNT_OFFSET));
        return;
    }

    if(!(type & SPECIAL_TYPE_STRUCT) && (type & SPECIAL_TYPE_ATOMIC_MASK) == SPECIAL_TYPE_BOOL) {
        json_append_text(buf, ",\"bit\":");
        json_append_uint(buf, special_get_u16(member + UDT_RECORD_MEMBER_BIT_OFFSET));
    }
}


/* the zero-terminated string at offset, cut short by the end of the data.  Returns the offset after it. */
static int32_t next_string(const uint8_t *data, int32_t size, int32_t offset, int32_t *len) {
    int32_t end = offset;

    while(end < size && data[end] != 0) { end++; }

    *len = end - offset;

    return (end < size) ? end + 1 : size;
}
