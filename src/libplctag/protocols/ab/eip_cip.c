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
#include <inttypes.h>
#include <stdbool.h>
#include <libplctag/lib/libplctag.h>
#include <libplctag/lib/tag.h>
#include <libplctag/protocols/ab/ab_common.h>
#include <libplctag/protocols/ab/cip.h>
#include <libplctag/protocols/ab/defs.h>
#include <libplctag/protocols/ab/eip_cip.h>
#include <libplctag/protocols/ab/error_codes.h>
#include <libplctag/protocols/ab/session.h>
#include <libplctag/protocols/ab/special_common.h>
#include <libplctag/protocols/ab/tag.h>
#include <platform.h>
#include <utils/attr.h>
#include <utils/debug.h>
#include <utils/vector.h>


/* tag listing packet format is as follows for controller tags:

CIP Tag Info command
    uint8_t request_service    0x55
    uint8_t request_path_size  3 - 6 bytes
    uint8_t   0x20    get class
    uint8_t   0x6B    tag info/symbol class
    uint8_t   0x25    get instance (16-bit)
    uint8_t   0x00    padding
    uint8_t   0x00    instance byte 0
    uint8_t   0x00    instance byte 1
    uint16_t  0x04    number of attributes to get
    uint16_t  0x02    attribute #2 - symbol type
    uint16_t  0x07    attribute #7 - base type size (array element) in bytes
    uint16_t  0x08    attribute #8 - array dimensions (3xu32)
    uint16_t  0x01    attribute #1 - symbol name

*/

/* tag listing packet format is as follows for program tags:

CIP Tag Info command
    uint8_t request_service    0x55
    uint8_t request_path_size  N bytes
      uint8_t   0x91    Symbolic segment header
      uint8_t   name_length   Length in bytes.
      uint8_t   name[N] program name, i.e. 'PROGRAM:foobar'
      (uint8_t padding) optional if program name is odd length.
      uint8_t   0x20    get class
      uint8_t   0x6B    tag info/symbol class
      uint8_t   0x25    get instance (16-bit)
      uint8_t   0x00    padding
      uint8_t   0x00    instance byte 0
      uint8_t   0x00    instance byte 1
    uint16_t  0x04    number of attributes to get
    uint16_t  0x02    attribute #2 - symbol type
    uint16_t  0x07    attribute #7 - base type size (array element) in bytes
    uint16_t  0x08    attribute #8 - array dimensions (3xu32)
    uint16_t  0x01    attribute #1 - symbol name

*/

//
// START_PACK typedef struct {
//    uint8_t request_service;    /* AB_EIP_CMD_CIP_LIST_TAGS=0x55 */
//    uint8_t request_path_size;  /* 3 word = 6 bytes */
//    uint8_t request_path[4];    /* MAGIC
//                                    0x20    get class
//                                    0x6B    tag info/symbol class
//                                    0x25    get instance (16-bit)
//                                    0x00    padding
//                                    0x00    instance byte 0
//                                    0x00    instance byte 1
//                                */
//    uint16_le instance_id;      /* actually last two bytes above */
//    uint16_le num_attributes;   /* 0x04    number of attributes to get */
//    uint16_le requested_attributes[4];  /*
//                                            0x02 attribute #2 - symbol type
//                                            0x07 attribute #7 - base type size (array element) in bytes
//                                            0x08    attribute #8 - array dimensions (3xu32)
//                                            0x01    attribute #1 - symbol name
//                                        */
//
//} END_PACK tag_list_req_DEAD;

/*
 * This is a pseudo UDT structure for each tag entry when listing all the tags
 * in a PLC.
 */

START_PACK typedef struct {
    uint32_le instance_id;    /* monotonically increasing but not contiguous */
    uint16_le symbol_type;    /* type of the symbol. */
    uint16_le element_length; /* length of one array element in bytes. */
    uint32_le array_dims[3];  /* array dimensions. */
    uint16_le string_len;     /* string length count. */
                              // uint8_t string_name[82]; /* MAGIC string name bytes (string_len of them, zero padded) */
} END_PACK tag_list_entry;


static int build_read_request(ab_tag_p tag, int byte_offset);
// static int build_tag_list_request_connected(ab_tag_p tag);
static int build_write_request(ab_tag_p tag, int byte_offset);
static int build_write_bit_request(ab_tag_p tag);
static int check_read_status(ab_tag_p tag);
static int check_write_status(ab_tag_p tag);
static int calculate_write_data_per_packet(ab_tag_p tag, ab_request_p req);
static bool uses_segments(ab_tag_p tag);
static bool is_counted_string(ab_tag_p tag);
static int max_read_data_size(ab_tag_p tag);
static plctag_error_code_t omron_variable_size(uint8_t *data, uint8_t *data_end, int64_t *size);
static ab_data_kind_t omron_base_kind(uint8_t type);
static ab_data_kind_t omron_variable_kind(uint8_t *data, uint8_t *data_end);
static bool name_has_index(ab_tag_p tag);
static bool name_ends_in_index(ab_tag_p tag);
static bool asks_for_attributes(ab_tag_p tag);
static bool is_single_bool(ab_tag_p tag);
static int segment_read_budget(ab_tag_p tag);
static bool reads_in_segments(ab_tag_p tag);
static int encode_segment_path(ab_tag_p tag, uint8_t *dest, int byte_offset, int size);
static plctag_error_code_t check_attributes_status(ab_tag_p tag);
static int64_t max_reply_data_size(ab_tag_p tag);
static bool is_atomic_data_short(ab_tag_p tag);

static int tag_read_start_unsafe(plc_tag_p tag_arg);
static int tag_tickler_unsafe(plc_tag_p tag_arg);
static int tag_write_start_unsafe(plc_tag_p tag_arg);

/* define the exported vtable for this tag type. */
struct tag_vtable_t eip_cip_vtable = {
    .abort = ab_tag_vtable_abort_unsafe,
    .read = tag_read_start_unsafe,
    .status = ab_tag_status_unsafe,
    .tickler = tag_tickler_unsafe,
    .write = tag_write_start_unsafe,
    .wake_plc = NULL,
    .tag_data_written = NULL,

    /* attribute accessors */
    .attribs = ab_attribs,
};

/* default string types used for ControlLogix-class PLCs. */
tag_byte_order_t logix_tag_byte_order = {.is_allocated = 0,

                                         .int16_order = {0, 1},
                                         .int32_order = {0, 1, 2, 3},
                                         .int64_order = {0, 1, 2, 3, 4, 5, 6, 7},
                                         .float32_order = {0, 1, 2, 3},
                                         .float64_order = {0, 1, 2, 3, 4, 5, 6, 7},

                                         .str_is_defined = 1,
                                         .str_is_counted = 1,
                                         .str_is_fixed_length = 1,
                                         .str_is_zero_terminated = 0,
                                         .str_is_byte_swapped = 0,

                                         .str_pad_to_multiple_bytes = 1,
                                         .str_count_word_bytes = 4,
                                         .str_max_capacity = 82,
                                         .str_total_length = 88,
                                         .str_pad_bytes = 2};


/* Micro800 SHORT_STRING: a 1-byte count and exactly that many characters, packed with no padding. */
tag_byte_order_t cip_short_string_byte_order = {.is_allocated = 0,

                                                .int16_order = {0, 1},
                                                .int32_order = {0, 1, 2, 3},
                                                .int64_order = {0, 1, 2, 3, 4, 5, 6, 7},
                                                .float32_order = {0, 1, 2, 3},
                                                .float64_order = {0, 1, 2, 3, 4, 5, 6, 7},

                                                .str_is_defined = 1,
                                                .str_is_counted = 1,
                                                .str_is_fixed_length = 0,
                                                .str_is_zero_terminated = 0,
                                                .str_is_byte_swapped = 0,

                                                .str_pad_to_multiple_bytes = 1,
                                                .str_count_word_bytes = 1,
                                                .str_max_capacity = 255,
                                                .str_total_length = 0,
                                                .str_pad_bytes = 0};


/* Omron NJ/NX strings: a 2-byte count, then the characters, with no zero after them. */
tag_byte_order_t omron_tag_byte_order = {.is_allocated = 0,

                                         .int16_order = {0, 1},
                                         .int32_order = {0, 1, 2, 3},
                                         .int64_order = {0, 1, 2, 3, 4, 5, 6, 7},
                                         .float32_order = {0, 1, 2, 3},
                                         .float64_order = {0, 1, 2, 3, 4, 5, 6, 7},

                                         .str_is_defined = 1,
                                         .str_is_counted = 1,
                                         .str_is_fixed_length = 0,
                                         .str_is_zero_terminated = 0,
                                         .str_is_byte_swapped = 0,

                                         .str_pad_to_multiple_bytes = 1,
                                         .str_count_word_bytes = 2,
                                         .str_max_capacity = 0,
                                         .str_total_length = 0,
                                         .str_pad_bytes = 0};


/*
 * A PLC without the fragmented services (Omron NJ/NX) moves a variable too large for one packet
 * in byte ranges instead: the plain Read and Write Tag services with a Simple Data Segment, 0x80,
 * 3 words, a u32 byte offset and a u16 byte count, on the end of the path.
 */
#define CIP_DATA_SEGMENT ((uint8_t)0x80)
#define CIP_DATA_SEGMENT_WORDS ((uint8_t)0x03)
#define CIP_DATA_SEGMENT_SIZE (8)

/* the widest type info a reply carries: an abbreviated struct, A0 02 and a CRC. */
#define CIP_MAX_REPLY_TYPE_INFO_SIZE (4)

/* the largest atomic type; a segment is cut on a multiple of it so no member is split. */
#define CIP_MAX_ATOMIC_SIZE (8)

/* the ab_server simulator refuses a plain read too large for one reply with this; not confirmed on an NJ/NX. */
#define CIP_STATUS_REPLY_TOO_LARGE ((uint8_t)0x11)

#define CIP_SYMBOLIC_SEGMENT ((uint8_t)0x91)
#define CIP_ELEMENT_SEGMENT_8 ((uint8_t)0x28)
#define CIP_ELEMENT_SEGMENT_16 ((uint8_t)0x29)
#define CIP_ELEMENT_SEGMENT_32 ((uint8_t)0x2A)
#define CIP_CMD_GET_ATTRIBUTES_ALL ((uint8_t)0x01)
#define CIP_DATA_TYPE_STRING ((uint8_t)0xD0)
#define CIP_DATA_TYPE_STRUCT ((uint8_t)0xA2)
#define CIP_DATA_TYPE_ARRAY ((uint8_t)0xA3)
#define OMRON_DATA_TYPE_UNION ((uint8_t)0x0C)

/* what an NJ/NX sends for one BOOL, its value and its forced status, and the longest STRING that can be declared on one. */
#define OMRON_BOOL_SIZE (2)
#define OMRON_MAX_STRING_SIZE (1986)

/* the Logix STRING: a 4-byte count, 82 characters and 2 pad bytes. */
#define LOGIX_STRING_SIZE (88)
#define CIP_DATA_TYPE_SHORT_STRING ((uint8_t)0xDA)


/*************************************************************************
 **************************** API Functions ******************************
 ************************************************************************/


int tag_tickler_unsafe(plc_tag_p tag_arg) {
    int rc = PLCTAG_STATUS_OK;
    ab_tag_p tag = (ab_tag_p)tag_arg;

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_SPEW, tag->tag_id, "Starting.");

    rc = check_request_status_unsafe(tag);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    if(tag->read_in_progress) {
        rc = check_read_status(tag);

        tag->status = (int8_t)rc;

        /* if the operation completed, make a note so that the callback will be called. */
        if(!tag->read_in_progress) {
            /* done! */
            if(tag->first_read) {
                tag->first_read = 0;
                tag_raise_event((plc_tag_p)tag, PLCTAG_EVENT_CREATED, (int8_t)rc);
            }

            tag->read_complete = 1;
        }

        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_SPEW, tag->tag_id, "Done with status %s.", plc_tag_decode_error(rc));

        return rc;
    }

    if(tag->write_in_progress) {
        rc = check_write_status(tag);

        tag->status = (int8_t)rc;

        /* if the operation completed, make a note so that the callback will be called. */
        if(!tag->write_in_progress) { tag->write_complete = 1; }

        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_SPEW, tag->tag_id, "Done with status %s.", plc_tag_decode_error(rc));

        return rc;
    }

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_SPEW, tag->tag_id, "Done.  No operation in progress.");

    return tag->status;
}


/*
 * tag_read_start_unsafe
 *
 * This function must be called only from within one thread, or while
 * the tag's mutex is locked.
 *
 * The function starts the process of getting tag data from the PLC.
 */

int tag_read_start_unsafe(plc_tag_p tag_arg) {
    int rc = PLCTAG_STATUS_OK;
    ab_tag_p tag = (ab_tag_p)tag_arg;

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_INFO, tag->tag_id, "Starting");

    if(tag->read_in_progress || tag->write_in_progress) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Read or write operation already in flight!");
        return PLCTAG_ERR_BUSY;
    }

    /* mark the tag read in progress */
    tag->read_in_progress = 1;

    rc = build_read_request(tag, tag->offset);

    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Unable to build read request!");

        tag->read_in_progress = 0;

        return rc;
    }

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_INFO, tag->tag_id, "Done.");

    return PLCTAG_STATUS_PENDING;
}


/*
 * tag_write_start_unsafe
 *
 * This must be called from one thread alone, or while the tag mutex is
 * locked.
 *
 * The routine starts the process of writing to a tag.
 */

int tag_write_start_unsafe(plc_tag_p tag_arg) {
    int rc = PLCTAG_STATUS_OK;
    ab_tag_p tag = (ab_tag_p)tag_arg;

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_INFO, tag->tag_id, "Starting");

    if(tag->read_in_progress || tag->write_in_progress) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Read or write operation already in flight!");
        return PLCTAG_ERR_BUSY;
    }

    /* the write is now in flight */
    tag->write_in_progress = 1;

    /*
     * if the tag has not been read yet, read it.
     *
     * This gets the type data and sets up the request
     * buffers.
     */

    if(tag->first_read) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id,
               "No read has completed yet, doing pre-read to get type information.");

        tag->pre_write_read = 1;
        tag->write_in_progress = 0; /* temporarily mask this off */

        return tag_read_start_unsafe((plc_tag_p)tag);
    }


    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Unable to calculate write sizes!");
        tag->write_in_progress = 0;

        return rc;
    }

    rc = build_write_request(tag, tag->offset);

    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Unable to build write request!");
        tag->write_in_progress = 0;

        return rc;
    }

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_INFO, tag->tag_id, "Done.");

    return PLCTAG_STATUS_PENDING;
}


int build_read_request(ab_tag_p tag, int byte_offset) {
    uint8_t *data = NULL;
    ab_request_p req = NULL;
    int rc = PLCTAG_STATUS_OK;
    uint8_t read_cmd = AB_EIP_CMD_CIP_READ_FRAG;

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_INFO, tag->tag_id, "Starting.");

    /* get a request buffer */
    rc = session_reuse_request(tag->session, ab_tag_take_spare_request_unsafe(tag), tag->tag_id, &req);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_ERROR, tag->tag_id, "Unable to get new request.  rc=%d", rc);
        return rc;
    }

    /*
     * Check before writing anything: the PLC chooses the connection's size, and a long name does not fit a small one.
     * A read adds at most a data segment and the element count to the service and the name.
     */
    if(1 + tag->encoded_name_size + CIP_DATA_SEGMENT_SIZE + (int)sizeof(uint16_le) > req->request_capacity) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Encoded name of %d bytes does not fit a buffer of %d bytes!",
               tag->encoded_name_size, req->request_capacity);
        rc_dec(req); /* the new request is still only ours. */
        ab_tag_abort_request_unsafe(tag);
        return PLCTAG_ERR_TOO_LARGE;
    }

    /* the session writes the EIP and CPF framing; this is only the CIP request. */
    data = req->data;

    /*
     * set up the embedded CIP read packet
     * The format is:
     *
     * uint8_t cmd
     * LLA formatted name
     * uint16_t # of elements to read
     */

    /* without the fragmented service the whole tag comes back in one reply or not at all. */
    read_cmd = ab_plc_type_get(tag->plc_type)->fragmented ? AB_EIP_CMD_CIP_READ_FRAG : AB_EIP_CMD_CIP_READ;

    /* reply_size stays 0, unknown, unless this PLC needs it and it can be worked out. */
    if(asks_for_attributes(tag)) {
        *data++ = CIP_CMD_GET_ATTRIBUTES_ALL;
        mem_copy(data, tag->encoded_name, tag->encoded_name_size);
        data += tag->encoded_name_size;
    } else if(reads_in_segments(tag)) {
        int chunk = segment_read_budget(tag);

        if(chunk > tag->size - byte_offset) { chunk = tag->size - byte_offset; }

        /* the plain Read Tag service, the byte range in the path, and one element. */
        *data++ = AB_EIP_CMD_CIP_READ;
        data += encode_segment_path(tag, data, byte_offset, chunk);
        *((uint16_le *)data) = h2le16((uint16_t)1);
        data += sizeof(uint16_le);

        req->reply_size = (int)sizeof(cip_header) + CIP_MAX_REPLY_TYPE_INFO_SIZE + chunk;

        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "Reading a segment of %d bytes at %d.", chunk, byte_offset);
    } else {
        *data = read_cmd;
        data++;

        /* copy the tag name into the request */
        mem_copy(data, tag->encoded_name, tag->encoded_name_size);
        data += tag->encoded_name_size;

        /* add the count of elements to read. */
        *((uint16_le *)data) = h2le16((uint16_t)(tag->elem_count));
        data += sizeof(uint16_le);

        if(read_cmd == AB_EIP_CMD_CIP_READ_FRAG) {
            /* add the byte offset for this request */
            *((uint32_le *)data) = h2le32((uint32_t)byte_offset);
            data += sizeof(uint32_le);
        } else if(tag->size > 0) {
            /* a create read does not know its size, so it goes alone. */
            req->reply_size = (int)sizeof(cip_header) + CIP_MAX_REPLY_TYPE_INFO_SIZE + max_read_data_size(tag);
        }
    }


    /* Check if the payload size exceeds available space before setting request_size */
    int packet_payload_size = (int)(data - req->data);
    int available_payload = session_get_available_cip_payload_space(tag->session);

    if(packet_payload_size > available_payload) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Request payload (%d bytes) exceeds available space (%d bytes)!",
               packet_payload_size, available_payload);
        rc_dec(req); /* the new request is still only ours. */
        ab_tag_abort_request_unsafe(tag);
        return PLCTAG_ERR_TOO_LARGE;
    }

    /* set the size of the request */
    req->request_size = (int)(data - (req->data));
    req->connected = (tag->use_connected_msg != 0);

    req->allow_packing = tag->allow_packing;

    /* add the request to the session's list. */
    rc = session_add_request(tag->session, req);

    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Unable to add request to session! rc=%d", rc);
        rc_dec(req); /* the new request is still only ours. */
        ab_tag_abort_request_unsafe(tag);
        return rc;
    }

    /* save the request for later */
    tag->req = req;

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_INFO, tag->tag_id, "Done");

    return PLCTAG_STATUS_OK;
}




int build_write_bit_request(ab_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;
    uint8_t *data = NULL;
    ab_request_p req = NULL;
    int i;

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_INFO, tag->tag_id, "Starting.");

    /* the data can be smaller than the bit's element, after plc_tag_set_size() or a shorter reply. */
    if(tag->bit / 8 >= tag->size) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Bit %d is past the end of %d bytes of data!", tag->bit,
               tag->size);
        return PLCTAG_ERR_OUT_OF_BOUNDS;
    }

    /* get a request buffer */
    rc = session_reuse_request(tag->session, ab_tag_take_spare_request_unsafe(tag), tag->tag_id, &req);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_ERROR, tag->tag_id, "Unable to get new request.  rc=%d", rc);
        return rc;
    }

    rc = calculate_write_data_per_packet(tag, req);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_ERROR, tag->tag_id, "Unable to calculate valid write data per packet!.  rc=%s",
               plc_tag_decode_error(rc));
        rc_dec(req); /* the new request is still only ours. */
        return rc;
    }

    if(tag->write_data_per_packet < (tag->elem_size * 2) + 2) { /* 2 masks plus a count word. */
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_ERROR, tag->tag_id, "Insufficient space to write bit masks!");
        rc_dec(req); /* the new request is still only ours. */
        return PLCTAG_ERR_TOO_SMALL;
    }


    /* the session writes the EIP and CPF framing; this is only the CIP request. */
    data = req->data;

    /*
     * set up the embedded CIP read packet
     * The format is:
     *
     * uint8_t cmd
     * LLA formatted name
     * uint16_t # size of a mask element
     * OR mask
     * AND mask
     */

    /*
     * set up the CIP Read-Modify-Write request type.
     */
    *data = AB_EIP_CMD_CIP_RMW;
    data++;

    /* copy the tag name into the request */
    mem_copy(data, tag->encoded_name, tag->encoded_name_size);
    data += tag->encoded_name_size;

    /* write an INT of the mask size. */
    *data = (uint8_t)(tag->elem_size & 0xFF);
    data++;
    *data = (uint8_t)((tag->elem_size >> 8) & 0xFF);
    data++;

    /* write the OR mask */
    for(i = 0; i < tag->elem_size; i++) {
        if((tag->bit / 8) == i) {
            uint8_t mask = (uint8_t)(1 << (tag->bit % 8));

            /* if the bit is set, then we want to mask it on. */
            if(tag->data[tag->bit / 8] & mask) {
                *data = mask;
            } else {
                *data = (uint8_t)0;
            }

            pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "adding OR mask byte %d: %x", i, *data);

            data++;
        } else {
            /* this is not the data we care about. */
            *data = (uint8_t)0;

            pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "adding OR mask byte %d: %x", i, *data);

            data++;
        }
    }

    /* write the AND mask */
    for(i = 0; i < tag->elem_size; i++) {
        if((tag->bit / 8) == i) {
            uint8_t mask = (uint8_t)(1 << (tag->bit % 8));

            /* if the bit is set, then we want to _not_ mask it off. */
            if(tag->data[tag->bit / 8] & mask) {
                *data = (uint8_t)0xFF;
            } else {
                *data = (uint8_t)(~mask);
            }

            pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "adding AND mask byte %d: %x", i, *data);

            data++;
        } else {
            /* this is not the data we care about. */
            *data = (uint8_t)0xFF;

            pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "adding AND mask byte %d: %x", i, *data);

            data++;
        }
    }

    /* let the rest of the system know that the write is complete after this. */
    tag->offset = tag->size;


    /* set the size of the request */
    req->request_size = (int)(data - (req->data));
    req->connected = (tag->use_connected_msg != 0);
    req->write_once = !tag->write_is_automatic;

    /* allow packing if the tag allows it. */
    req->allow_packing = tag->allow_packing;

    /* a bit write reply is only its header. */
    if(!ab_plc_type_get(tag->plc_type)->fragmented) { req->reply_size = (int)sizeof(cip_header); }

    /* add the request to the session's list. */
    rc = session_add_request(tag->session, req);

    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_ERROR, tag->tag_id, "Unable to add request to session! rc=%d", rc);
        rc_dec(req); /* the new request is still only ours. */
        ab_tag_abort_request_unsafe(tag);
        return rc;
    }

    /* save the request for later */
    tag->req = req;

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_INFO, tag->tag_id, "Done");

    return PLCTAG_STATUS_OK;
}




int build_write_request(ab_tag_p tag, int byte_offset) {
    int rc = PLCTAG_STATUS_OK;
    uint8_t *data = NULL;
    ab_request_p req = NULL;
    int multiple_requests = 0;
    int write_size = 0;
    int str_pad_to_multiple_bytes = 1;
    bool segmented = false;

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_INFO, tag->tag_id, "Starting.");

    if(tag->is_bit) { return build_write_bit_request(tag); }

    /* get a request buffer */
    rc = session_reuse_request(tag->session, ab_tag_take_spare_request_unsafe(tag), tag->tag_id, &req);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_ERROR, tag->tag_id, "Unable to get new request.  rc=%d", rc);
        return rc;
    }

    rc = calculate_write_data_per_packet(tag, req);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_ERROR, tag->tag_id, "Unable to calculate valid write data per packet!.  rc=%s",
               plc_tag_decode_error(rc));
        rc_dec(req); /* the new request is still only ours. */
        return rc;
    }

    if(tag->write_data_per_packet < tag->size) { multiple_requests = 1; }

    segmented = multiple_requests && uses_segments(tag);

    if(multiple_requests && !segmented && !ab_plc_type_get(tag->plc_type)->fragmented) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Tag too large for one write and this PLC has no fragmented write!");
        rc_dec(req);
        return PLCTAG_ERR_TOO_LARGE;
    }

    /* a write reply is only its header. */
    if(!ab_plc_type_get(tag->plc_type)->fragmented) { req->reply_size = (int)sizeof(cip_header); }


    /* the session writes the EIP and CPF framing; this is only the CIP request. */
    data = req->data;

    /*
     * set up the embedded CIP read packet
     * The format is:
     *
     * uint8_t cmd
     * LLA formatted name
     * data type to write
     * uint16_t # of elements to write
     * data to write
     */

    /*
     * set up the CIP Read request type.
     * Different if more than one request.
     *
     * This handles a bug where attempting fragmented requests
     * does not appear to work with a single boolean.
     */
    *data = (multiple_requests && !segmented) ? AB_EIP_CMD_CIP_WRITE_FRAG : AB_EIP_CMD_CIP_WRITE;
    data++;

    /* how much data to write? */
    write_size = tag->size - tag->offset;

    if(write_size > tag->write_data_per_packet) { write_size = tag->write_data_per_packet; }

    /* copy the tag name into the request, with the byte range on the end for a segment. */
    if(segmented) {
        data += encode_segment_path(tag, data, byte_offset, write_size);
    } else {
        mem_copy(data, tag->encoded_name, tag->encoded_name_size);
        data += tag->encoded_name_size;
    }

    /* copy encoded type info */
    if(tag->encoded_type_info_size) {
        mem_copy(data, tag->encoded_type_info, tag->encoded_type_info_size);
        data += tag->encoded_type_info_size;
    } else {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Data type unsupported!");
        rc_dec(req); /* the new request is still only ours. */
        return PLCTAG_ERR_UNSUPPORTED;
    }

    /* copy the item count, little endian.  A segment is one element of its byte range. */
    *((uint16_le *)data) = h2le16((uint16_t)(segmented ? 1 : tag->elem_count));
    data += sizeof(uint16_le);

    if(multiple_requests && !segmented) {
        /* put in the byte offset */
        *((uint32_le *)data) = h2le32((uint32_t)(byte_offset));
        data += sizeof(uint32_le);
    }

    /* now copy the data to write */
    mem_copy(data, tag->data + tag->offset, write_size);

    /* the forced status is for the PLC to give; manual W506, 7-7-3, says to write it as 0. */
    if(is_single_bool(tag) && write_size == OMRON_BOOL_SIZE) { data[1] = 0; }

    data += write_size;
    tag->offset += write_size;

    /* need to pad data to multiple of either 1, 2 or 4 bytes */
    /* for some PLCs (OmronNJ), padding causes issues when writing counted strings as it creates a mismatch between
        the length of the string and the count integer, therefor this padding can be disabled using the str_pad_16_bits attribute
     */
    str_pad_to_multiple_bytes = (int)tag->byte_order->str_pad_to_multiple_bytes;
    if(!segmented && (str_pad_to_multiple_bytes == 2 || str_pad_to_multiple_bytes == 4) && write_size != 0) {
        if(write_size % str_pad_to_multiple_bytes != 0) {
            int pad_size = str_pad_to_multiple_bytes - (write_size % str_pad_to_multiple_bytes);
            for(int i = 0; i < pad_size; i++) {
                *data = 0;
                data++;
            }
        }
    }


    /* set the size of the request */
    req->request_size = (int)(data - (req->data));
    req->connected = (tag->use_connected_msg != 0);
    req->write_once = !tag->write_is_automatic;

    /* allow packing if the tag allows it. */
    req->allow_packing = tag->allow_packing;

    /* add the request to the session's list. */
    rc = session_add_request(tag->session, req);

    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_ERROR, tag->tag_id, "Unable to add request to session! rc=%d", rc);
        rc_dec(req); /* the new request is still only ours. */
        ab_tag_abort_request_unsafe(tag);
        return rc;
    }

    /* save the request for later */
    tag->req = req;

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_INFO, tag->tag_id, "Done");

    return PLCTAG_STATUS_OK;
}




/*
 * check_read_status
 *
 * This routine checks for any outstanding requests and copies in data
 * that has arrived.  At the end of the request, it will clean up the request
 * buffers.  This is not thread-safe!  It should be called with the tag mutex
 * locked!
 */

static int check_read_status(ab_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;
    cip_header *cip_resp;
    uint8_t *data;
    uint8_t *data_end;
    int partial_data = 0;
    bool segmented = reads_in_segments(tag);

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_SPEW, tag->tag_id, "Starting.");

    if(asks_for_attributes(tag)) { return check_attributes_status(tag); }

    /* The request is valid. */

    /* point to the data */
    cip_resp = (cip_header *)(tag->req->data);

    /* point to the start of the data */
    data = (tag->req->data) + sizeof(cip_header);

    /* point the end of the data */
    data_end = tag->req->data + tag->req->request_size;

    do {
        ptrdiff_t payload_size = 0;

        /* check the status */
        if(cip_resp->reply_service != (AB_EIP_CMD_CIP_READ_FRAG | AB_EIP_CMD_CIP_OK)
           && cip_resp->reply_service != (AB_EIP_CMD_CIP_READ | AB_EIP_CMD_CIP_OK)) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "CIP response reply service unexpected: %d",
                   cip_resp->reply_service);
            rc = PLCTAG_ERR_BAD_DATA;
            break;
        }

        /* a partial reply to a plain read cannot be continued, so it is the error it says it is. */
        if(cip_resp->status != AB_CIP_STATUS_OK
           && (cip_resp->status != AB_CIP_STATUS_FRAG || !ab_plc_type_get(tag->plc_type)->fragmented)) {
            size_t status_size = cip_error_data_size((uint8_t *)&cip_resp->status, data_end);

            pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "CIP read failed with status: 0x%x/0x%04x %s",
                   cip_resp->status, (unsigned int)cip_extended_status(&cip_resp->status, status_size),
                   decode_cip_error_short((uint8_t *)&cip_resp->status, status_size));

            rc = decode_cip_error_code((uint8_t *)&cip_resp->status, status_size);

            /* the variable is larger than the PLC said before, so the next read asks again. */
            if(cip_resp->status == CIP_STATUS_REPLY_TOO_LARGE && uses_segments(tag)) { tag->data_kind = AB_DATA_NOT_ASKED; }

            break;
        }

        /* check to see if this is a partial response. */
        partial_data = (cip_resp->status == AB_CIP_STATUS_FRAG);

        /*
         * check to see if there is any data to process.  If this is a packed
         * response, there might not be.
         */
        payload_size = (data_end - data);
        if(payload_size > 0) {
            /* we got data, so the transfer is moving again. */
            tag->fragment_retry_count = 0;

            /* skip the copy if we already have type data */
            if(tag->encoded_type_info_size == 0) {
                int type_length = 0;

                /* the first byte of the response is a type byte. */
                pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "type byte = %d (0x%02x)", (int)*data, (int)*data);

                if(cip_lookup_encoded_type_size(*data, &type_length) == PLCTAG_STATUS_OK) {
                    /* found it and we got the type data size */

                    /* some types use the second byte to indicate how many bytes more are used. */
                    if(type_length == 0) {
                        if(payload_size < 2) {
                            pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id,
                                   "Response too short to hold extended type length byte!");
                            rc = PLCTAG_ERR_TOO_SMALL;
                            break;
                        }

                        type_length = *(data + 1) + 2;
                    }

                    if(type_length <= 0 || type_length > (int)sizeof(tag->encoded_type_info)
                       || type_length > (int)payload_size) {
                        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id,
                               "Type data length %d for type byte 0x%02x is out of range (max %d, available %d)!",
                               type_length, *data, (int)sizeof(tag->encoded_type_info), (int)payload_size);
                        rc = PLCTAG_ERR_TOO_LARGE;
                        break;
                    }

                    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "Type data is %d bytes long.", type_length);
                    pdebug_dump_bytes(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, data, type_length);

                    tag->encoded_type_info_size = type_length;
                    mem_copy(tag->encoded_type_info, data, tag->encoded_type_info_size);

                    /* an element's name says that it is no array, and its reply says what it is. */
                    if(ab_plc_type_get(tag->plc_type)->describes_variables && name_ends_in_index(tag)) {
                        tag->data_kind = omron_base_kind(*data);
                    }

                    /*
                     * A BOOL array.  Rockwell sends it as DWORD with 32 BOOLs in each.  An Omron
                     * sends a whole one as BOOL with the bits packed into 2-byte words, and elements
                     * read from an index as a byte each.  Up to 16 packed BOOLs look like one BOOL.
                     */
                    if(*data == AB_CIP_DATA_DWORD
                       || (*data == AB_CIP_DATA_BIT && !name_has_index(tag) && payload_size > type_length + OMRON_BOOL_SIZE)) {
                        tag->elem_type = AB_TYPE_BOOL_ARRAY;
                    }
                } else {
                    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Unsupported data type returned, type byte=0x%02x",
                           *data);
                    rc = PLCTAG_ERR_UNSUPPORTED;
                    break;
                }
            }

            /* skip past the type data */
            data += (tag->encoded_type_info_size);

            if((intptr_t)data > (intptr_t)data_end) {
                pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id,
                       "Response too short to hold remembered type info of %d bytes!", tag->encoded_type_info_size);
                rc = PLCTAG_ERR_TOO_SMALL;
                break;
            }

            /* check payload size now that we have bumped past the data type info. */
            payload_size = (data_end - data);

            /*
             * The reply's type gives the most data that many elements can take; a PLC sending more is
             * broken or hostile.  It matters where fragments could go on forever.  An Omron sends none,
             * and sends a whole array for an element count of one.
             */
            if(ab_plc_type_get(tag->plc_type)->fragmented && max_reply_data_size(tag) > 0
               && (int64_t)payload_size + tag->offset > max_reply_data_size(tag)) {
                pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id,
                       "Reply data of %" PRId64 " bytes is more than %" PRId64 " bytes, the most %d elements of type 0x%02x can take!",
                       (int64_t)payload_size + tag->offset, max_reply_data_size(tag), tag->elem_count, tag->encoded_type_info[0]);
                rc = PLCTAG_ERR_BAD_REPLY;
                break;
            }

            /* copy the data into the tag and realloc if we need more space. */
            if(payload_size + tag->offset > tag->size) {
                /* a PLC can keep returning fragments forever.  Do not grow without bound. */
                if((payload_size + tag->offset) > (ptrdiff_t)AB_MAX_TAG_DATA_SIZE) {
                    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id,
                           "Tag data size of %d bytes is larger than the maximum of %d bytes!",
                           (int)(payload_size + tag->offset), AB_MAX_TAG_DATA_SIZE);
                    rc = PLCTAG_ERR_TOO_LARGE;
                    break;
                }

                int new_size = (int)payload_size + tag->offset;
                uint8_t *new_data = NULL;

                pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "Increasing tag buffer size to %d bytes.", new_size);

                /* on failure the tag keeps its old buffer and size. */
                new_data = (uint8_t *)mem_realloc(tag->data, tag->size, new_size);
                if(!new_data) {
                    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Unable to reallocate tag data memory!");
                    rc = PLCTAG_ERR_NO_MEM;
                    break;
                }

                tag->data = new_data;
                tag->size = new_size;
                tag->elem_size = tag->size / tag->elem_count;
            }

            pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_INFO, tag->tag_id, "Got %d bytes of data", (int)payload_size);

            /*
             * copy the data, but only if this is not
             * a pre-read for a subsequent write!  We do not
             * want to overwrite the data the upstream has
             * put into the tag's data buffer.
             */
            if(!tag->pre_write_read) { mem_copy(tag->data + tag->offset, data, (int)(payload_size)); }

            /* bump the byte offset */
            tag->offset += (int)(payload_size);

            /* a segmented transfer is partial until every byte has come back. */
            if(segmented && tag->offset < tag->size) { partial_data = 1; }
        } else {
            pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "Response returned no data and no error.");

            /* no payload means no forward progress on a fragmented transfer. */
            tag->fragment_retry_count++;

            if(segmented) { partial_data = 1; }
        }

        /* the PLC says that this was the last of the data, so it has to be all of it. */
        if(!partial_data && (tag->offset == 0 || is_atomic_data_short(tag))) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "The PLC ended the read of %d elements after only %d bytes!",
                   tag->elem_count, tag->offset);
            rc = PLCTAG_ERR_BAD_REPLY;
            break;
        }

        /* set the return code */
        rc = PLCTAG_STATUS_OK;
    } while(0);

    /* clean up the request */
    ab_tag_abort_request_only_unsafe(tag);

    /* are we actually done? */
    if(rc == PLCTAG_STATUS_OK) {
        /* skip if we are doing a pre-write read. */
        if(!tag->pre_write_read && partial_data && tag->fragment_retry_count > MAX_FRAGMENT_RETRIES) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id,
                   "Got %d fragment responses in a row with no data.  The transfer is not making progress, giving up.",
                   tag->fragment_retry_count);
            rc = PLCTAG_ERR_PARTIAL;
        } else if(!tag->pre_write_read && partial_data) {
            /* call read start again to get the next piece */
            pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "calling tag_read_start_unsafe() to get the next chunk.");
            rc = tag_read_start_unsafe((plc_tag_p)tag);
        } else {
            /*
             * The PLC's data can be smaller than last time: a packed string that got shorter.  The
             * tag takes the PLC's size, so no stale bytes are left at the end to read or write back.
             */
            if(!tag->pre_write_read && tag->offset > 0 && tag->offset < tag->size) {
                pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "Shrinking tag data from %d to %d bytes.", tag->size,
                       tag->offset);
                tag->size = tag->offset;
                tag->elem_size = tag->size / tag->elem_count;
            }

            tag->offset = 0;

            /* the transfer is over one way or the other, so start the next one clean. */
            tag->fragment_retry_count = 0;

            /* if this is a pre-read for a write, then pass off to the write routine */
            if(tag->pre_write_read) {
                pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "Restarting write call now.");
                tag->pre_write_read = 0;
                rc = tag_write_start_unsafe((plc_tag_p)tag);
            } else if(tag->is_bit && tag->bit >= tag->size * 8) {
                /* the name cannot say how wide the element is; the first read does.  A bit tag is one element. */
                pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Bit %d is past the end of a %d byte element!", tag->bit,
                       tag->size);
                rc = PLCTAG_ERR_OUT_OF_BOUNDS;
            } else {
                pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "Read complete.");
            }
        }
    }

    /* this is not an else clause because the above if could result in bad rc. */
    if(rc != PLCTAG_STATUS_PENDING) {
        if(rc != PLCTAG_STATUS_OK) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Error reading tag data! rc=%d %s", rc,
                   plc_tag_decode_error(rc));
        }

        /* clean up everything if this tag is not pending. */
        ab_tag_abort_request_unsafe(tag);
    }

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_SPEW, tag->tag_id, "Done.");

    return rc;
}




/*
 * check_write_status
 *
 * This routine must be called with the tag mutex locked.  It checks the current
 * status of a write operation.  If the write is done, it triggers the clean up.
 */

static int check_write_status(ab_tag_p tag) {
    cip_header *cip_resp;
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_SPEW, tag->tag_id, "Starting.");

    /* the request reference is valid. */

    /* point to the data */
    cip_resp = (cip_header *)(tag->req->data);

    do {
        if(cip_resp->reply_service != (AB_EIP_CMD_CIP_WRITE_FRAG | AB_EIP_CMD_CIP_OK)
           && cip_resp->reply_service != (AB_EIP_CMD_CIP_WRITE | AB_EIP_CMD_CIP_OK)
           && cip_resp->reply_service != (AB_EIP_CMD_CIP_RMW | AB_EIP_CMD_CIP_OK)) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "CIP response reply service unexpected: %d",
                   cip_resp->reply_service);
            rc = PLCTAG_ERR_BAD_DATA;
            break;
        }

        if(cip_resp->status != AB_CIP_STATUS_OK && cip_resp->status != AB_CIP_STATUS_FRAG) {
            size_t status_size = cip_error_data_size((uint8_t *)&cip_resp->status, tag->req->data + tag->req->request_size);

            pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "CIP read failed with status: 0x%x/0x%04x %s",
                   cip_resp->status, (unsigned int)cip_extended_status(&cip_resp->status, status_size),
                   decode_cip_error_short((uint8_t *)&cip_resp->status, status_size));
            rc = decode_cip_error_code((uint8_t *)&cip_resp->status, status_size);
            break;
        }
    } while(0);

    ab_tag_abort_request_only_unsafe(tag);

    if(rc == PLCTAG_STATUS_OK) {
        if(tag->offset < tag->size) {

            pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "Write not complete, triggering next round.");
            rc = tag_write_start_unsafe((plc_tag_p)tag);
        } else {
            /* only clear this if we are done. */
            tag->offset = 0;
        }
    } else {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Write failed!");

        tag->offset = 0;
    }

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_SPEW, tag->tag_id, "Done.");

    return rc;
}




int calculate_write_data_per_packet(ab_tag_p tag, ab_request_p req) {
    int overhead = 0;
    int data_per_packet = 0;
    int available_payload = 0;

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "Starting.");

    /* if we are here, then we have all the type data etc. */
    available_payload = session_get_available_cip_payload_space(tag->session);

    /* a new Forward Open can raise the payload after this request's buffer was made. */
    if(available_payload > req->request_capacity) { available_payload = req->request_capacity; }

    if(tag->use_connected_msg) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "Connected tag.");
        overhead = 1                             /* service request, one byte */
                   + tag->encoded_name_size      /* full encoded name */
                   + tag->encoded_type_info_size /* encoded type size */
                   + 2                           /* element count, 16-bit int */
                   + 4                           /* byte offset, 32-bit int */
                   + 8;                          /* MAGIC fudge factor */
    } else {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "Unconnected tag.");
        overhead = 1                             /* CIP service Unconnected Send */
                   + 1                           /* path size */
                   + 4                           /* Connection Manager 20 06 24 1 */
                   + 1                           /* seconds per tick */
                   + 1                           /* timeout ticks */
                   + 2                           /* Embedded payload size */
                   + 1                           /* service request, one byte */
                   + tag->encoded_name_size      /* full encoded name */
                   + tag->encoded_type_info_size /* encoded type size */
                   + 2                           /* element count, 16-bit int */
                   + 4                           /* byte offset, 32-bit int */
                   + 8;                          /* MAGIC fudge factor */
    }

    /* a data segment in the path takes eight bytes where the offset field took four. */
    if(!ab_plc_type_get(tag->plc_type)->fragmented) { overhead += CIP_DATA_SEGMENT_SIZE - 4; }

    /* make sure that overhead is an even number of bytes */
    if(overhead & 1) { overhead++; }

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "Write overhead is %d bytes.", overhead);

    data_per_packet = available_payload - overhead;

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id,
           "Write packet available payload is %d, write overhead is %d, and write data per packet is %d.", available_payload,
           overhead, data_per_packet);

    if(data_per_packet <= 0) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id,
               "Unable to send request.  Packet overhead, %d bytes, is too large for available payload, %d bytes!", overhead,
               available_payload);
        return PLCTAG_ERR_TOO_LARGE;
    }

    int elements_per_packet = 0;
    int element_size = 0;
    int unit_size = tag->elem_size;

    /* an Omron BOOL array is packed bits, and the write sends those bytes, so the unit is a byte. */
    if(tag->elem_type == AB_TYPE_BOOL_ARRAY && tag->encoded_type_info[0] == AB_CIP_DATA_BIT) { unit_size = 1; }

    /*
     * Otherwise elem_size is derived from the PLC's response as tag->size / tag->elem_count, so a
     * PLC that returns fewer bytes than the tag has elements drives it to zero.  It is the divisor
     * below, so check it here.
     */
    if(unit_size <= 0) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Tag element size of %d bytes is not usable!", tag->elem_size);
        return PLCTAG_ERR_BAD_PARAM;
    }

    /* if the tag size is less than 8 bytes, then use a multiple of the tag size.  Otherwise use
    8 bytes as the unit */
    if(unit_size < 8) {
        elements_per_packet = data_per_packet / unit_size;
        data_per_packet = elements_per_packet * unit_size;
        element_size = unit_size;
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "Using tag size %d bytes for element size.", element_size);
    } else {
        /* round down to the nearest multiple of 8 bytes */
        elements_per_packet = data_per_packet / 8;
        data_per_packet = elements_per_packet * 8;
        element_size = 8;
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "Using element size %d bytes.", element_size);
    }

    if(elements_per_packet < 1) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id,
               "Unable to send request.  Available payload, %d bytes, is too small to write at least %d bytes!",
               available_payload, element_size);
        return PLCTAG_ERR_TOO_LARGE;
    }

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "Write data per packet is %d bytes.", data_per_packet);

    tag->write_data_per_packet = data_per_packet;

    pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "Done.");

    return PLCTAG_STATUS_OK;
}


/*
 * Segments are for a PLC without the fragmented services, a whole variable rather than an
 * indexed element, and elements on a fixed stride.  A string array has no stride: each
 * element is a count and that many characters, so a byte range does not name elements.
 */
static bool uses_segments(ab_tag_p tag) {
    if(ab_plc_type_get(tag->plc_type)->fragmented || tag->is_bit || name_has_index(tag)) { return false; }

    return !is_counted_string(tag);
}


/* each element is a count and that many characters, so its size changes with its text. */
static bool is_counted_string(ab_tag_p tag) {
    if(tag->elem_type == AB_TYPE_STRING || tag->elem_type == AB_TYPE_SHORT_STRING) { return true; }

    return tag->encoded_type_info_size > 0
           && (tag->encoded_type_info[0] == CIP_DATA_TYPE_STRING || tag->encoded_type_info[0] == CIP_DATA_TYPE_SHORT_STRING);
}


/*
 * The most data a read of a whole Omron tag can return: the size the last read found or, for
 * strings, whose text can have grown since, the most a STRING can be declared to hold.
 */
static int max_read_data_size(ab_tag_p tag) {
    int64_t type_max = is_counted_string(tag) ? (int64_t)(2 + OMRON_MAX_STRING_SIZE) * tag->elem_count : 0;

    return (type_max > tag->size) ? (int)type_max : tag->size;
}


/* true when the encoded name addresses an array element rather than a whole variable. */
static bool name_has_index(ab_tag_p tag) {
    int i = 1; /* past the word count */

    while(i < tag->encoded_name_size) {
        int name_len = 0;

        /* anything but a symbolic segment is an element (or other) segment. */
        if(tag->encoded_name[i] != CIP_SYMBOLIC_SEGMENT || i + 1 >= tag->encoded_name_size) { return true; }

        name_len = tag->encoded_name[i + 1];
        i += 2 + name_len + (name_len & 1);
    }

    return false;
}


/* true when the encoded name is that of an array element: MyArray[3] is, MyUDTs[3].Flags is not. */
static bool name_ends_in_index(ab_tag_p tag) {
    bool ends_in_index = false;
    int32_t i = 1; /* past the word count */

    while(i + 1 < tag->encoded_name_size) {
        uint8_t segment = tag->encoded_name[i];

        ends_in_index = (segment != CIP_SYMBOLIC_SEGMENT);

        if(segment == CIP_SYMBOLIC_SEGMENT) {
            int32_t name_len = tag->encoded_name[i + 1];

            i += 2 + name_len + (name_len & 1);
        } else if(segment == CIP_ELEMENT_SEGMENT_8) {
            i += 2;
        } else if(segment == CIP_ELEMENT_SEGMENT_16) {
            i += 4;
        } else if(segment == CIP_ELEMENT_SEGMENT_32) {
            i += 6;
        } else {
            return false;
        }
    }

    return ends_in_index;
}


/* the read about to go out, or in flight, is Get Attributes All, which comes before the first read of the data. */
static bool asks_for_attributes(ab_tag_p tag) {
    return tag->data_kind == AB_DATA_NOT_ASKED && ab_plc_type_get(tag->plc_type)->describes_variables
           && !name_ends_in_index(tag);
}


/* one BOOL, whose second byte is not data.  An array of up to 16 BOOLs has the same type and size on the wire. */
static bool is_single_bool(ab_tag_p tag) {
    return tag->data_kind == AB_DATA_ATOMIC && tag->encoded_type_info[0] == AB_CIP_DATA_BIT && tag->elem_count == 1;
}


/*
 * The most data one segment can ask for: the reply has to hold it with its CIP header and type
 * info.  It is cut on the boundaries a split write uses, so no atomic member is split.
 */
static int segment_read_budget(ab_tag_p tag) {
    int split = (tag->elem_size > 0 && tag->elem_size < CIP_MAX_ATOMIC_SIZE) ? tag->elem_size : CIP_MAX_ATOMIC_SIZE;
    int budget = session_get_available_cip_payload_space(tag->session) - (int)sizeof(cip_header) - CIP_MAX_REPLY_TYPE_INFO_SIZE
                 - 8; /* MAGIC fudge factor, as for writes */

    return (budget / split) * split;
}


/*
 * The most data bytes a read reply can hold for the tag's elements, from the reply's type byte, or
 * 0 for no limit.  Atomic types are a fixed size and the counted strings hold at most what their
 * count can say.  A structure has no limit here: on Micro800 its size on the wire changes with
 * the strings in it.
 */
static int64_t max_reply_data_size(ab_tag_p tag) {
    int64_t elem_max = 0;

    if(tag->encoded_type_info_size == 0) { return 0; }

    switch(tag->encoded_type_info[0]) {
        case AB_CIP_DATA_BIT:
        case AB_CIP_DATA_SINT:
        case AB_CIP_DATA_USINT:
        case AB_CIP_DATA_BYTE: elem_max = 1; break;

        case AB_CIP_DATA_INT:
        case AB_CIP_DATA_UINT:
        case AB_CIP_DATA_WORD:
        case AB_CIP_DATA_DATE:
        case AB_CIP_DATA_ITIME:
        case AB_CIP_DATA_ENGUNIT: elem_max = 2; break;

        case AB_CIP_DATA_DINT:
        case AB_CIP_DATA_UDINT:
        case AB_CIP_DATA_DWORD:
        case AB_CIP_DATA_REAL:
        case AB_CIP_DATA_TIME_OF_DAY:
        case AB_CIP_DATA_FTIME:
        case AB_CIP_DATA_TIME: elem_max = 4; break;

        case AB_CIP_DATA_LINT:
        case AB_CIP_DATA_ULINT:
        case AB_CIP_DATA_LWORD:
        case AB_CIP_DATA_LREAL:
        case AB_CIP_DATA_STIME:
        case AB_CIP_DATA_DATE_AND_TIME:
        case AB_CIP_DATA_LTIME: elem_max = 8; break;

        case AB_CIP_DATA_SHORT_STRING: elem_max = 1 + 255; break;
        /* a 2-byte count, 82 bytes of characters and perhaps a NUL. */
        case AB_CIP_DATA_STRING: elem_max = 2 + 82 + 1; break;
        case AB_CIP_DATA_STRING2: elem_max = 2 + (2 * 65535); break;

        /* other structures have no limit by type; their size comes from the UDT definition. */
        case AB_CIP_DATA_ABREV_STRUCT:
            if(tag->plc_type == AB_PLC_LGX && tag->encoded_type_info_size >= 4
               && (uint16_t)(tag->encoded_type_info[2] | (tag->encoded_type_info[3] << 8)) == LOGIX_STRING_STRUCT_HANDLE) {
                elem_max = LOGIX_STRING_SIZE;
                break;
            }
            return 0;

        default: return 0;
    }

    return elem_max * (tag->elem_count > 0 ? tag->elem_count : 1);
}


/*
 * True if the data read is less than the elements take.  Only the types with one exact size say how much that is:
 * strings and structures can get smaller, several BOOLs could be packed, and a DATE_AND_TIME has 6 bytes, not the 8 of
 * its limit.  An Omron sends a whole variable whatever the element count is, so there the count says nothing.
 */
static bool is_atomic_data_short(ab_tag_p tag) {
    int64_t exact_size = max_reply_data_size(tag);

    if(!ab_plc_type_get(tag->plc_type)->fragmented) { return false; }

    if(exact_size > (int64_t)CIP_MAX_ATOMIC_SIZE * tag->elem_count) { return false; }

    if(tag->encoded_type_info[0] == AB_CIP_DATA_BIT || tag->encoded_type_info[0] == AB_CIP_DATA_DATE_AND_TIME) { return false; }

    return tag->offset < exact_size;
}


static bool reads_in_segments(ab_tag_p tag) { return tag->size > segment_read_budget(tag) && uses_segments(tag); }


/* the tag's encoded name with a Simple Data Segment for size bytes at byte_offset appended. */
static int encode_segment_path(ab_tag_p tag, uint8_t *dest, int byte_offset, int size) {
    uint8_t *data = dest;

    *data++ = (uint8_t)(tag->encoded_name[0] + CIP_DATA_SEGMENT_SIZE / 2);
    mem_copy(data, tag->encoded_name + 1, tag->encoded_name_size - 1);
    data += tag->encoded_name_size - 1;

    *data++ = CIP_DATA_SEGMENT;
    *data++ = CIP_DATA_SEGMENT_WORDS;
    *((uint32_le *)data) = h2le32((uint32_t)byte_offset);
    data += sizeof(uint32_le);
    *((uint16_le *)data) = h2le16((uint16_t)size);
    data += sizeof(uint16_le);

    return (int)(data - dest);
}


/*
 * The bytes a whole variable takes on the wire, from Get Attributes All: the size (4) of the
 * variable or of one array element, the type (1), the array element type (1), the number of
 * dimensions (1), a pad and each dimension (4).  A BOOL array is packed into 2-byte words.
 */
static plctag_error_code_t omron_variable_size(uint8_t *data, uint8_t *data_end, int64_t *size) {
    int64_t count = 1;
    bool is_array = false;
    uint8_t num_dims = 0;
    uint8_t elem_type = 0;

    *size = 0;

    if(data_end - data < 8) { return PLCTAG_ERR_TOO_SMALL; }

    is_array = (data[4] == CIP_DATA_TYPE_ARRAY);
    elem_type = is_array ? data[5] : data[4];
    num_dims = is_array ? data[6] : 0;

    if(data_end - data < 8 + (4 * (ptrdiff_t)num_dims)) { return PLCTAG_ERR_TOO_SMALL; }

    for(size_t i = 0; i < num_dims; i++) {
        count *= special_get_u32(data + 8 + (4 * i));

        /* no more bits than the largest tag has, so the product cannot overflow. */
        if(count > (int64_t)AB_MAX_TAG_DATA_SIZE * 8) { return PLCTAG_ERR_TOO_LARGE; }
    }

    *size = special_get_u32(data) * count;
    if(is_array && elem_type == AB_CIP_DATA_BIT) { *size = ((count + 15) / 16) * 2; }

    if(elem_type == CIP_DATA_TYPE_STRING || *size <= 0 || *size > AB_MAX_TAG_DATA_SIZE) { return PLCTAG_ERR_TOO_LARGE; }

    return PLCTAG_STATUS_OK;
}


static ab_data_kind_t omron_base_kind(uint8_t type) {
    bool is_struct = (type == CIP_DATA_TYPE_STRUCT || type == AB_CIP_DATA_ABREV_STRUCT || type == OMRON_DATA_TYPE_UNION);

    return is_struct ? AB_DATA_STRUCT : AB_DATA_ATOMIC;
}


/* what a variable is, from the same reply. */
static ab_data_kind_t omron_variable_kind(uint8_t *data, uint8_t *data_end) {
    if(data_end - data < 8) { return AB_DATA_UNKNOWN; }

    if(data[4] == CIP_DATA_TYPE_ARRAY) { return (ab_data_kind_t)(omron_base_kind(data[5]) | AB_DATA_ARRAY); }

    return omron_base_kind(data[4]);
}


/*
 * The reply to Get Attributes All on the variable; the read of its data goes next.  The size is needed first, because an
 * Omron takes a variable by name only whole, and one too large for a reply has to be read in segments.
 *
 * An NJ/NX can refuse this for a member of a structure (aphyt allows for it), so a refusal does not fail the read.
 */
static plctag_error_code_t check_attributes_status(ab_tag_p tag) {
    uint8_t *data = tag->req->data + sizeof(cip_header);
    uint8_t *data_end = tag->req->data + tag->req->request_size;
    int64_t size = 0;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    tag->data_kind = AB_DATA_UNKNOWN;

    do {
        uint8_t *new_data = NULL;

        if(cip_check_reply(tag->tag_id, tag->req->data, data_end, CIP_CMD_GET_ATTRIBUTES_ALL, NULL) != PLCTAG_STATUS_OK) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "The PLC did not describe the variable, reading it anyway.");
            break;
        }

        tag->data_kind = omron_variable_kind(data, data_end);

        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_DETAIL, tag->tag_id, "Variable is of kind 0x%02x.", (unsigned int)tag->data_kind);

        /* a string's size is its text's, which only the data gives. */
        if(!uses_segments(tag) || omron_variable_size(data, data_end, &size) != PLCTAG_STATUS_OK || size == tag->size) { break; }

        new_data = (uint8_t *)mem_realloc(tag->data, tag->size, (int32_t)size);
        if(!new_data) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Unable to reallocate tag data memory!");
            rc = PLCTAG_ERR_NO_MEM;
            break;
        }

        tag->data = new_data;
        tag->size = (int32_t)size;
        tag->elem_size = tag->size / tag->elem_count;
        tag->offset = 0;
    } while(0);

    ab_tag_abort_request_only_unsafe(tag);

    if(rc == PLCTAG_STATUS_OK) { rc = (plctag_error_code_t)tag_read_start_unsafe((plc_tag_p)tag); }

    if(rc != PLCTAG_STATUS_PENDING) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP, DEBUG_WARN, tag->tag_id, "Error reading tag data! rc=%d %s", rc, plc_tag_decode_error(rc));
        ab_tag_abort_request_unsafe(tag);
    }

    return rc;
}
