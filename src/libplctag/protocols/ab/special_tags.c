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

/* @tags and PROGRAM:x.@tags: the Logix and Micro800 tag listing. */

#include <ctype.h>
#include <inttypes.h>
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
#include <stdio.h>
#include <utils/attr.h>
#include <utils/debug.h>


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


/* listing tag functions. */
static int listing_tag_read_start_unsafe(plc_tag_p tag_arg);
static int listing_tag_tickler_unsafe(plc_tag_p tag_arg);
// static int listing_tag_write_start(ab_tag_p tag);
static int listing_tag_check_read_status(ab_tag_p tag);
static int listing_tag_build_read_request(ab_tag_p tag);
static plctag_error_code_t scan_listing_fragment(ab_tag_p tag, const uint8_t *data, const uint8_t *data_end);
static int list_next_program(ab_tag_p tag);
static int32_t find_program_entry(ab_tag_p tag, int32_t offset);
static bool is_program_name(const uint8_t *name, int32_t name_len);
static int start_program_listing(ab_tag_p tag, int32_t entry_offset);
static int prefix_program_entries(ab_tag_p tag);
static int drop_program_entries(ab_tag_p tag, int error);
static int32_t entry_size(const uint8_t *entry);
static int32_t checked_entry_size(const uint8_t *data, int32_t size, int32_t offset);
static int32_t parse_entry(const uint8_t *data, int32_t size, int32_t offset, special_tag_entry_t *entry);
static void append_dims(json_buf_t *buf, const uint32_t *dims, uint16_t num_dims);
static bool fits_tag_string(const uint8_t *name, int32_t name_len);


/* each listing entry: instance (4), type (2), element size (2), three dimensions (4 each), name length (2), name. */
#define ENTRY_HEADER_SIZE ((int32_t)22)
#define ENTRY_TYPE_OFFSET (4)
#define ENTRY_ELEM_SIZE_OFFSET (6)
#define ENTRY_DIMS_OFFSET (8)
#define ENTRY_NAME_LEN_OFFSET (20)
/* what the listing request adds to the encoded name: service, path size, class and instance, and the four attributes. */
#define LISTING_REQUEST_FIXED_SIZE (18)
#define TYPE_BIT_SHIFT (8)
#define TYPE_BIT_MASK ((uint16_t)0x7)


/* define the vtable for listing tag type. */
struct tag_vtable_t listing_tag_vtable = {
    .abort = ab_tag_vtable_abort_unsafe,
    .read = listing_tag_read_start_unsafe,
    .status = ab_tag_status_unsafe,
    .tickler = listing_tag_tickler_unsafe,
    .write = NULL,
    .wake_plc = NULL,
    .tag_data_written = NULL,

    /* attribute accessors */
    .attribs = ab_attribs,
};


tag_byte_order_t listing_tag_logix_byte_order = {.is_allocated = 0,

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
 * Handle tag listing tag set up.
 *
 * There are two main cases here: 1) a bare tag listing, 2) a program tag listing.
 * We know that we got here because the string "@tags" was in the name.
 */

int setup_tag_listing_tag(ab_tag_p tag, const char *name) {
    int rc = PLCTAG_STATUS_OK;
    char **tag_parts = NULL;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Starting.");

    do {
        /* is it a bare tag listing? */
        if(str_cmp_i(name, "@tags") == 0) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Tag is a bare tag listing tag.");
            tag->list_programs = true; /* only with data_format=json. */
            break;
        }

        /* is it a program tag listing request? */
        if(str_length(name) >= str_length("PROGRAM:x.@tags")) {
            tag_parts = str_split(name, ".");

            /* check to make sure that we have at least one part. */
            if(!tag_parts) {
                pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Tag %s is not a tag listing request.", name);
                rc = PLCTAG_ERR_BAD_PARAM;
                break;
            }

            /* check that we have exactly two parts. */
            if(tag_parts[0] != NULL && tag_parts[1] != NULL && tag_parts[2] == NULL) {
                /* we have exactly two parts. Make sure the last part is "@tags" */
                if(str_cmp_i(tag_parts[1], "@tags") != 0) {
                    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Tag %s is not a tag listing request.",
                           name);
                    rc = PLCTAG_ERR_BAD_PARAM;
                    break;
                }

                if(str_length(tag_parts[0]) <= str_length("PROGRAM:x")) {
                    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Tag %s is not a tag listing request.",
                           name);
                    rc = PLCTAG_ERR_BAD_PARAM;
                    break;
                }

                /* make sure the first part is "PROGRAM:" */
                if(str_cmp_i_n(tag_parts[0], "PROGRAM:", str_length("PROGRAM:"))) {
                    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Tag %s is not a tag listing request.",
                           name);
                    rc = PLCTAG_ERR_NOT_FOUND;
                    break;
                }

                /* we have a program tag request! */
                if(cip_encode_tag_name(tag, tag_parts[0]) != PLCTAG_STATUS_OK) {
                    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
                           "Tag %s program listing is not able to be encoded!", name);
                    rc = PLCTAG_ERR_BAD_PARAM;
                    break;
                }
            } else {
                pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Tag %s is not a tag listing request.", name);
                rc = PLCTAG_ERR_NOT_FOUND;
                break;
            }
        } else {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Program tag %s listing tag string malformed.",
                   name);
            rc = PLCTAG_ERR_BAD_PARAM;
            break;
        }
    } while(0);

    /* clean up */
    if(tag_parts) { mem_free(tag_parts); }

    /* did we find a listing tag? */
    if(rc == PLCTAG_STATUS_OK) {
        /* yes we did */
        tag->special_tag = 1;
        tag->elem_type = AB_TYPE_TAG_ENTRY;
        tag->elem_count = 1;
        tag->elem_size = 1;

        tag->byte_order = &listing_tag_logix_byte_order;

        tag->vtable = &listing_tag_vtable;

        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_INFO, tag->tag_id, "Done. Found tag listing tag name %s.", name);
    } else {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
               "Done. Tag %s is not a well-formed tag listing name, error %s.", name, plc_tag_decode_error(rc));
    }

    return rc;
}


/*
 * listing_tag_read_start_unsafe
 *
 * This function must be called only from within one thread, or while
 * the tag's mutex is locked.
 *
 * The function starts the process of getting tag data from the PLC.
 */

int listing_tag_read_start_unsafe(plc_tag_p tag_arg) {
    ab_tag_p tag = (ab_tag_p)tag_arg;
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_INFO, tag->tag_id, "Starting");

    if(tag->write_in_progress) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "A write is in progress on a listing tag!");
        return PLCTAG_ERR_BAD_STATUS;
    }

    if(tag->read_in_progress) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Read or write operation already in flight!");
        return PLCTAG_ERR_BUSY;
    }

    /* mark the tag read in progress */
    tag->read_in_progress = 1;

    /* a new read lists from the first tag: elem_count is the entries in this listing alone. */
    tag->elem_count = 0;
    tag->size = 0;
    tag->offset = 0;
    tag->next_id = 0;
    tag->string_udts = 0;

    /* a program walk starts back at the controller, whose request has no name. */
    tag->controller_end = -1;
    tag->program_entry = -1;
    if(tag->list_programs) { tag->encoded_name_size = 0; }

    /* build the new request */
    rc = listing_tag_build_read_request(tag);

    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Unable to build read request!");

        tag->read_in_progress = 0;

        return rc;
    }

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_INFO, tag->tag_id, "Done.");

    return PLCTAG_STATUS_PENDING;
}


int listing_tag_tickler_unsafe(plc_tag_p tag_arg) {
    ab_tag_p tag = (ab_tag_p)tag_arg;
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_SPEW, tag->tag_id, "Starting.");

    rc = check_request_status_unsafe(tag);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    if(tag->write_in_progress) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
               "Something started a write on a listing tag.   This is not supported!");

        ab_tag_abort_request_unsafe(tag);

        /* fire the event anyway. */
        tag->write_complete = 1;

        return PLCTAG_ERR_UNSUPPORTED;
    }

    if(tag->read_in_progress) {

        rc = (tag->string_udts > 0) ? check_udt_reply(tag) : listing_tag_check_read_status(tag);

        tag->status = (int8_t)rc;

        /* if the operation completed, make a note so that the callback will be called. */
        if(!tag->read_in_progress) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Read complete.");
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
 * listing_tag_check_read_status
 *
 * This routine checks for any outstanding tag list requests.  It will
 * terminate when there is no data in the response and the error is not "more data".
 *
 * This is not thread-safe!  It should be called with the tag mutex
 * locked!
 */

int listing_tag_check_read_status(ab_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;
    uint8_t *data;
    uint8_t *data_end;
    bool partial_data = false;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_SPEW, tag->tag_id, "Starting.");

    /* if we got here then we have a request and it was processed correctly. */

    /* point to the start of the data */
    data = (tag->req->data) + sizeof(cip_header);

    /* point the end of the data */
    data_end = tag->req->data + tag->req->request_size;

    /* check the status */
    do {
        ptrdiff_t payload_size = (data_end - data);

        rc = cip_check_reply(tag->tag_id, tag->req->data, data_end, AB_EIP_CMD_CIP_LIST_TAGS, &partial_data);
        if(rc != PLCTAG_STATUS_OK) { break; }

        /*
         * check to see if there is any data to process.  If this is a packed
         * response, there might not be.
         */
        if(payload_size > 0) {
            /* we got data, so the transfer is moving again. */
            tag->fragment_retry_count = 0;

            int new_size = (int)payload_size + tag->offset;

            /* a PLC can keep returning fragments forever.  Do not grow without bound. */
            if((payload_size + tag->offset) > (ptrdiff_t)AB_MAX_TAG_DATA_SIZE) {
                pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
                       "Tag list data size of %d bytes is larger than the maximum of %d bytes!",
                       (int)(payload_size + tag->offset), AB_MAX_TAG_DATA_SIZE);
                rc = PLCTAG_ERR_TOO_LARGE;
                break;
            }

            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Received %d bytes of tag list data.  Partial: %s",
                   (int)payload_size, partial_data ? "yes" : "no");
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "new size: %d", new_size);
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "current tag size: %d", tag->size);
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "current offset: %d", tag->offset);

            /* copy the data into the tag and realloc if we need more space. */

            if(new_size > tag->size) {
                uint8_t *new_buffer = NULL;

                pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Increasing tag buffer size to %d bytes.",
                       new_size);

                new_buffer = (uint8_t *)mem_realloc(tag->data, tag->size, new_size);
                if(!new_buffer) {
                    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Unable to reallocate tag data memory!");
                    rc = PLCTAG_ERR_NO_MEM;
                    break;
                }

                tag->data = new_buffer;
                /* tag->elem_count = */ tag->size = new_size;
            }

            /* copy the data into the tag's data buffer. */
            mem_copy(tag->data + tag->offset, data, (int)payload_size);

            tag->offset += (int)payload_size;

            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "current offset %d", tag->offset);

            /* scan through the data to get the next ID to use. */
            rc = scan_listing_fragment(tag, data, data_end);
        } else {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Response returned no data and no error.");

            /* no payload means no forward progress on a fragmented transfer. */
            tag->fragment_retry_count++;
        }
    } while(0);

    /* clean up the request as we are done with it. */
    ab_tag_abort_request_only_unsafe(tag);

    /* a program that cannot be listed is left out with a warning, and the walk goes on. */
    if(rc_is_error(rc) && tag->program_entry >= 0) {
        rc = drop_program_entries(tag, rc);
        partial_data = false;
    }

    /* are we actually done? */
    if(rc == PLCTAG_STATUS_OK) {
        /* keep going if we are not done yet, unless we are getting nowhere. */
        if(partial_data && tag->fragment_retry_count > MAX_FRAGMENT_RETRIES) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
                   "Got %d partial responses in a row with no data.  The transfer is not making progress, giving up.",
                   tag->fragment_retry_count);
            rc = PLCTAG_ERR_PARTIAL;
        } else if(partial_data) {
            /* call read start again to get the next piece */
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id,
                   "calling listing_tag_build_read_request() to get the next chunk.");
            rc = listing_tag_build_read_request(tag);
        } else if((rc = list_next_program(tag)) == PLCTAG_STATUS_PENDING) {
            /* the next program's tags are on their way. */
            rc = PLCTAG_STATUS_OK;
        } else if(rc == PLCTAG_STATUS_OK) {
            /* done!  Start the next transfer with a clean progress counter. */
            tag->fragment_retry_count = 0;

            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Done reading tag list data!");

            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "total symbols: %d", tag->elem_count);

            // tag->elem_count = tag->offset;

            tag->first_read = 0;
            tag->offset = 0;
            tag->next_id = 0;

            rc = find_string_udts(tag);
        }
    }

    /* this is not an else clause because the above if could result in bad rc. */
    if(rc_is_error(rc)) {
        /* error ! */
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Error received: %s!", plc_tag_decode_error(rc));

        tag->offset = 0;
        tag->next_id = 0;

        /* clean up everything in case we left something dangling. */
        ab_tag_abort_request_unsafe(tag);
    }

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_SPEW, tag->tag_id, "Done.");

    return rc;
}


/*
 * Check every entry in one reply fragment and take the next instance ID from them.  The
 * fragment must hold whole entries only: a header split across two fragments is never seen
 * whole here, and everything that walks the listing later trusts the entries' name lengths.
 */
static plctag_error_code_t scan_listing_fragment(ab_tag_p tag, const uint8_t *data, const uint8_t *data_end) {
    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Scanning through data for next ID.");

    while((data_end - data) >= (ptrdiff_t)sizeof(tag_list_entry)) {
        const tag_list_entry *current_entry = (const tag_list_entry *)data;
        ptrdiff_t size = (ptrdiff_t)sizeof(*current_entry) + (ptrdiff_t)le2h16(current_entry->string_len);
        uint32_t next_instance_id = 0;

        if(size > (data_end - data)) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
                   "Tag list entry name length runs past the end of the response!");
            return PLCTAG_ERR_OUT_OF_BOUNDS;
        }

        /*
         * First element is the symbol instance ID.
         *
         * The listing protocol reports a 32-bit instance ID but the request that asks
         * for the next chunk can only carry 16 bits of it, so increment in 32 bits and
         * check before narrowing.  Truncating instead would wrap the ID back to a low
         * value and restart the listing from the beginning, forever -- and a controller
         * with enough tags to reach that point is doing nothing wrong.
         */
        /*
         * tag->next_id is the instance this fragment was asked from, then one past each entry.
         * Instances come in increasing order, so one below it is a duplicate or goes backward,
         * and a PLC that did that could make the listing go on forever.
         */
        if(le2h32(current_entry->instance_id) < tag->next_id) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
                   "Symbol instance ID %" PRIu32 " is not after the previous one, expected at least %" PRIu32 "!",
                   le2h32(current_entry->instance_id), tag->next_id);
            return PLCTAG_ERR_BAD_REPLY;
        }

        next_instance_id = le2h32(current_entry->instance_id) + 1;

        if(next_instance_id > UINT16_MAX) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
                   "Symbol instance ID %" PRIu32 " is too large to request the next chunk of the tag listing!",
                   next_instance_id);
            return PLCTAG_ERR_OUT_OF_BOUNDS;
        }

        tag->next_id = next_instance_id;

        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Next ID: %d", tag->next_id);

        /* skip past to the next instance. */
        data += size;

        tag->elem_count++;
    }

    if(data != data_end) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
               "Tag list response ends with %d bytes of a partial entry!", (int32_t)(data_end - data));
        return PLCTAG_ERR_OUT_OF_BOUNDS;
    }

    return PLCTAG_STATUS_OK;
}


int listing_tag_build_read_request(ab_tag_p tag) {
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

    /* a program's name can be longer than the buffer: the PLC chooses the connection's size. */
    if(LISTING_REQUEST_FIXED_SIZE + tag->encoded_name_size > req->request_capacity) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
               "Encoded name of %d bytes does not fit a buffer of %d bytes!", tag->encoded_name_size, req->request_capacity);
        rc_dec(req); /* the new request is still only ours. */
        ab_tag_abort_request_unsafe(tag);
        return PLCTAG_ERR_TOO_LARGE;
    }

    /* point the request struct at the buffer */

    /* point to the end of the struct */
    data_start = data = req->data;

    /*
     * set up the embedded CIP tag list request packet
        uint8_t request_service;    AB_EIP_CMD_CIP_LIST_TAGS=0x55
        uint8_t request_path_size;  3 word = 6 bytes
        uint8_t request_path[6];        0x20    get class
                                        0x6B    tag info/symbol class
                                        0x25    get instance (16-bit)
                                        0x00    padding
                                        0x00    instance byte 0
                                        0x00    instance byte 1
        uint16_le instance_id;      NOTE! this is the last two bytes above for convenience!
        uint16_le num_attributes;   0x04    number of attributes to get
        uint16_le requested_attributes[4];      0x02 attribute #2 - symbol type
                                                0x07 attribute #7 - base type size (array element) in bytes
                                                0x08    attribute #8 - array dimensions (3xu32)
                                                0x01    attribute #1 - symbol name
    */

    *data = AB_EIP_CMD_CIP_LIST_TAGS;
    data++;

    /* request path size, in 16-bit words */
    *data = (uint8_t)(3 + ((tag->encoded_name_size - 1) / 2)); /* size in words of routing header + routing and instance ID. */
    data++;

    /* add in the encoded name, but without the leading word count byte! */
    if(tag->encoded_name_size > 1) {
        mem_copy(data, &tag->encoded_name[1], (tag->encoded_name_size - 1));
        data += (tag->encoded_name_size - 1);
    }

    /* add in the routing header . */

    /* first the fixed part. */
    data[0] = 0x20; /* class type */
    data[1] = 0x6B; /* tag info/symbol class */
    data[2] = 0x25; /* 16-bit instance ID type */
    data[3] = 0x00; /* padding */
    data += 4;

    /* now the instance ID */
    tmp_u16 = h2le16((uint16_t)tag->next_id);
    mem_copy(data, &tmp_u16, (int)sizeof(tmp_u16));
    data += (int)sizeof(tmp_u16);

    /* set up the request itself.  We are asking for a number of attributes. */

    /* set up the request attributes, first the number of attributes. */
    tmp_u16 = h2le16((uint16_t)4); /* MAGIC, we have four attributes we want. */
    mem_copy(data, &tmp_u16, (int)sizeof(tmp_u16));
    data += (int)sizeof(tmp_u16);

    /* first attribute: symbol type */
    tmp_u16 = h2le16((uint16_t)0x02); /* MAGIC, symbol type. */
    mem_copy(data, &tmp_u16, (int)sizeof(tmp_u16));
    data += (int)sizeof(tmp_u16);

    /* second attribute: base type size in bytes */
    tmp_u16 = h2le16((uint16_t)0x07); /* MAGIC, element size in bytes. */
    mem_copy(data, &tmp_u16, (int)sizeof(tmp_u16));
    data += (int)sizeof(tmp_u16);

    /* third attribute: tag array dimensions */
    tmp_u16 = h2le16((uint16_t)0x08); /* MAGIC, array dimensions. */
    mem_copy(data, &tmp_u16, (int)sizeof(tmp_u16));
    data += (int)sizeof(tmp_u16);

    /* fourth attribute: symbol/tag name */
    tmp_u16 = h2le16((uint16_t)0x01); /* MAGIC, symbol name. */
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
    tag->read_in_progress = 1;
    rc = session_add_request(tag->session, req);

    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_ERROR, tag->tag_id, "Unable to add request to session! rc=%d", rc);
        rc_dec(req); /* the new request is still only ours. */
        ab_tag_abort_request_unsafe(tag);
        return rc;
    }

    /* save the request for later */
    tag->req = req;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_INFO, tag->tag_id, "Done");

    return PLCTAG_STATUS_OK;
}


/*
 * A JSON @tags lists each program's tags after the controller's, named Program:X.Tag.  Called
 * when a listing is in.  PENDING means the next program's listing was requested; OK means there
 * is nothing more to list.  The raw listing never does this.
 */
static int list_next_program(ab_tag_p tag) {
    int32_t search_from = 0;
    int32_t found = 0;
    int rc = PLCTAG_STATUS_OK;

    if(!tag->list_programs || tag->data_format != AB_DATA_FORMAT_JSON) { return PLCTAG_STATUS_OK; }

    if(tag->controller_end < 0) { tag->controller_end = tag->size; }

    if(tag->program_entry >= 0) {
        rc = prefix_program_entries(tag);
        search_from = tag->program_entry + entry_size(tag->data + tag->program_entry);
    }

    if(rc != PLCTAG_STATUS_OK) { return rc; }

    found = find_program_entry(tag, search_from);

    if(found < 0) { return PLCTAG_ERR_BAD_DATA; }

    if(found >= tag->controller_end) { return PLCTAG_STATUS_OK; }

    return start_program_listing(tag, found);
}


/*
 * The offset of the first controller entry at or after offset named Program:..., or
 * controller_end, or -1 if an entry runs past controller_end.  The entry found is whole, so
 * the program helpers below can read its name.
 */
static int32_t find_program_entry(ab_tag_p tag, int32_t offset) {
    while(offset < tag->controller_end) {
        int32_t size = checked_entry_size(tag->data, tag->controller_end, offset);

        if(size < 0) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
                   "Tag list entry at offset %d runs past the end of the controller listing of %d bytes!", offset,
                   tag->controller_end);
            return -1;
        }

        if(is_program_name(tag->data + offset + ENTRY_HEADER_SIZE, size - ENTRY_HEADER_SIZE)) { return offset; }

        offset += size;
    }

    return tag->controller_end;
}


/* Program:X, in any case.  Listing names are not zero-terminated. */
static bool is_program_name(const uint8_t *name, int32_t name_len) {
    static const char prefix[] = "program:";
    int32_t prefix_len = (int32_t)sizeof(prefix) - 1;

    if(name_len <= prefix_len) { return false; }

    for(int32_t i = 0; i < prefix_len; i++) {
        if(tolower(name[i]) != prefix[i]) { return false; }
    }

    return true;
}


/* ask for the tags of the program whose controller entry is at entry_offset. */
static int start_program_listing(ab_tag_p tag, int32_t entry_offset) {
    uint8_t *entry = tag->data + entry_offset;
    int32_t name_len = special_get_u16(entry + ENTRY_NAME_LEN_OFFSET);
    char name[MAX_TAG_NAME] = {0};
    int rc = PLCTAG_STATUS_OK;

    if(name_len >= MAX_TAG_NAME) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Program name of %d bytes is too long!", name_len);
        return PLCTAG_ERR_TOO_LARGE;
    }

    mem_copy(name, entry + ENTRY_HEADER_SIZE, name_len);

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_DETAIL, tag->tag_id, "Listing the tags of %s.", name);

    rc = cip_encode_tag_name(tag, name);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    tag->program_entry = entry_offset;
    tag->program_start = tag->size;
    tag->program_elem_count = tag->elem_count;
    tag->next_id = 0;
    tag->fragment_retry_count = 0;

    rc = listing_tag_build_read_request(tag);

    return (rc == PLCTAG_STATUS_OK) ? PLCTAG_STATUS_PENDING : rc;
}


/*
 * Rename the entries of the program just listed, from program_start to the end, to
 * Program:X.Tag.  They are copied into a new buffer with room for the prefixes.
 */
static int prefix_program_entries(ab_tag_p tag) {
    uint8_t *program = tag->data + tag->program_entry;
    int32_t prefix_len = special_get_u16(program + ENTRY_NAME_LEN_OFFSET) + 1; /* Program:X. */
    int32_t count = 0;
    int32_t new_size = 0;
    int32_t in = tag->program_start;
    int32_t out = tag->program_start;
    uint8_t *new_data = NULL;

    for(int32_t offset = tag->program_start; offset < tag->size;) {
        int32_t size = checked_entry_size(tag->data, tag->size, offset);

        if(size < 0) {
            pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
                   "Program tag list entry at offset %d runs past the end of the listing of %d bytes!", offset, tag->size);
            return PLCTAG_ERR_BAD_DATA;
        }

        offset += size;
        count++;
    }

    if(count == 0) { return PLCTAG_STATUS_OK; }

    new_size = tag->size + (count * prefix_len);

    if(new_size > AB_MAX_TAG_DATA_SIZE) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Tag list data of %d bytes is larger than the maximum of %d bytes!",
               new_size, AB_MAX_TAG_DATA_SIZE);
        return PLCTAG_ERR_TOO_LARGE;
    }

    new_data = (uint8_t *)mem_alloc(new_size);
    if(!new_data) { return PLCTAG_ERR_NO_MEM; }

    mem_copy(new_data, tag->data, tag->program_start);

    while(in < tag->size) {
        int32_t name_len = special_get_u16(tag->data + in + ENTRY_NAME_LEN_OFFSET);
        int32_t full_len = prefix_len + name_len;

        mem_copy(new_data + out, tag->data + in, ENTRY_NAME_LEN_OFFSET);
        new_data[out + ENTRY_NAME_LEN_OFFSET] = (uint8_t)(full_len & 0xFF);
        new_data[out + ENTRY_NAME_LEN_OFFSET + 1] = (uint8_t)(full_len >> 8);
        mem_copy(new_data + out + ENTRY_HEADER_SIZE, program + ENTRY_HEADER_SIZE, prefix_len - 1);
        new_data[out + ENTRY_HEADER_SIZE + prefix_len - 1] = '.';
        mem_copy(new_data + out + ENTRY_HEADER_SIZE + prefix_len, tag->data + in + ENTRY_HEADER_SIZE, name_len);

        in += ENTRY_HEADER_SIZE + name_len;
        out += ENTRY_HEADER_SIZE + full_len;
    }

    mem_free(tag->data);
    tag->data = new_data;
    tag->size = new_size;
    tag->offset = new_size; /* the next program's entries go on the end. */

    return PLCTAG_STATUS_OK;
}


/* forget what came in for the program being listed. */
static int drop_program_entries(ab_tag_p tag, int error) {
    const uint8_t *program = tag->data + tag->program_entry;

    pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Unable to list the tags of %.*s, error %s!  Leaving them out.",
           (int)special_get_u16(program + ENTRY_NAME_LEN_OFFSET), (const char *)program + ENTRY_HEADER_SIZE,
           plc_tag_decode_error(error));

    tag->size = tag->program_start;
    tag->offset = tag->program_start;
    tag->elem_count = tag->program_elem_count;
    tag->next_id = 0;

    return PLCTAG_STATUS_OK;
}


/* the header and the name, of an entry already checked with checked_entry_size(). */
static int32_t entry_size(const uint8_t *entry) { return ENTRY_HEADER_SIZE + special_get_u16(entry + ENTRY_NAME_LEN_OFFSET); }


/* the header and the name of the entry at offset, or -1 if it does not fit in size bytes. */
static int32_t checked_entry_size(const uint8_t *data, int32_t size, int32_t offset) {
    int32_t name_len = 0;

    if(offset < 0 || size - offset < ENTRY_HEADER_SIZE) { return -1; }

    name_len = special_get_u16(data + offset + ENTRY_NAME_LEN_OFFSET);

    if(size - offset - ENTRY_HEADER_SIZE < name_len) { return -1; }

    return ENTRY_HEADER_SIZE + name_len;
}


extern int special_tags_set_tag_string_base(ab_tag_p tag, attr attribs) {
    const cip_plc_type_t *plc = ab_plc_type_get(tag->plc_type);
    const char *protocol = attr_get_str(attribs, "protocol", "ab-eip");
    const char *gateway = attr_get_str(attribs, "gateway", "");
    const char *path = attr_get_str(attribs, "path", "");
    const char *path_attr = (str_length(path) > 0) ? "&path=" : "";
    int32_t size = 0;

    if(!plc) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "No PLC type for the tag strings!");
        return PLCTAG_ERR_BAD_CONFIG;
    }

    size = str_length("protocol=&gateway=&plc=") + str_length(protocol) + str_length(gateway) + str_length(path_attr)
           + str_length(path) + str_length(plc->aliases[0]) + 1;

    tag->tag_string_base = (char *)mem_alloc(size);
    if(!tag->tag_string_base) { return PLCTAG_ERR_NO_MEM; }

    /* the first alias is how plc= reads back. */
    snprintf_platform(tag->tag_string_base, (size_t)size, "protocol=%s&gateway=%s%s%s&plc=%s", protocol, gateway, path_attr, path,
                      plc->aliases[0]);

    return PLCTAG_STATUS_OK;
}


/*
 * With data_format=json, rewrite a finished listing as
 * {"format":"libplctag.tags","version":1,"tags":[{"name":...,"instance_id":...,"type":{...},
 * "data_type":...,"elem_size":...,"dims":[...],"dim_starts":[...],"tag_string":...},...]}.  elem_count stays the
 * number of entries.  dim_starts is the first index of each dimension, always 0 on Logix.  tag_string is null for a name
 * that cannot be put in one.
 */
extern int special_tags_to_json(ab_tag_p tag) {
    json_buf_t buf = {0};
    int32_t end = (tag->string_udts > 0) ? tag->string_udts : (int32_t)tag->size;
    int32_t offset = 0;
    const uint8_t **udts = NULL;

    if(tag->data_format != AB_DATA_FORMAT_JSON) { return PLCTAG_STATUS_OK; }

    udts = index_udt_records(tag, end);
    if(!udts) { return PLCTAG_ERR_NO_MEM; }

    special_tags_json_start(&buf);

    while(offset < end && buf.rc == PLCTAG_STATUS_OK) {
        special_tag_entry_t entry = {0};
        tag_byte_order_t layout = {0};
        int32_t next = parse_entry(tag->data, end, offset, &entry);

        if(next < 0) {
            buf.rc = PLCTAG_ERR_BAD_DATA;
            break;
        }

        if(find_string_layout(tag, udts, entry.type, entry.udt_id, entry.elem_size, false, &layout)) { entry.string = &layout; }

        special_tags_json_append(&buf, tag, &entry, offset == 0);
        offset = next;
    }

    mem_free(udts);

    return special_tags_json_finish(tag, &buf);
}


extern uint32_t special_tags_next_string_udt(ab_tag_p tag) {
    uint32_t next_id = 0;

    for(int32_t offset = 0; offset < tag->string_udts;) {
        special_tag_entry_t entry = {0};

        offset = parse_entry(tag->data, tag->string_udts, offset, &entry);
        if(offset < 0) { break; }

        next_id = lower_string_udt(tag, entry.type, next_id);
    }

    return next_id;
}


extern void special_tags_json_start(json_buf_t *buf) {
    json_append_text(buf, "{\"format\":\"libplctag.tags\",\"version\":1,\"tags\":[");
}


extern void special_tags_json_append(json_buf_t *buf, ab_tag_p tag, const special_tag_entry_t *entry, bool first) {
    json_append_text(buf, first ? "{\"name\":" : ",{\"name\":");
    json_append_string(buf, entry->name, entry->name_len);
    json_append_text(buf, ",\"instance_id\":");
    json_append_uint(buf, entry->instance_id);
    json_append_text(buf, ",");
    json_append_type(buf, tag->plc_type, entry->type, entry->udt_id, entry->string);

    /* a Logix BOOL tag's type word is 0x0nC1, n the bit of its byte. */
    if(tag->plc_type != AB_PLC_OMRON_NJNX && !(entry->type & SPECIAL_TYPE_STRUCT)
       && (entry->type & SPECIAL_TYPE_ATOMIC_MASK) == SPECIAL_TYPE_BOOL) {
        json_append_text(buf, ",\"bit\":");
        json_append_uint(buf, (entry->type >> TYPE_BIT_SHIFT) & TYPE_BIT_MASK);
    }

    json_append_text(buf, ",\"elem_size\":");
    json_append_uint(buf, entry->elem_size);
    json_append_text(buf, ",\"dims\":");
    append_dims(buf, entry->dims, entry->num_dims);
    json_append_text(buf, ",\"dim_starts\":");
    append_dims(buf, entry->dim_starts, entry->num_dims);

    if(!fits_tag_string(entry->name, entry->name_len)) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id,
               "The name of the tag with instance ID %" PRIu32 " cannot go in a tag string!", entry->instance_id);
        json_append_text(buf, ",\"tag_string\":null}");
        return;
    }

    json_append_text(buf, ",\"tag_string\":\"");
    json_append_escaped(buf, (const uint8_t *)tag->tag_string_base, str_length(tag->tag_string_base));

    /* a user's string on a Logix differs from the default, the built-in STRING, only in these. */
    if(entry->string && (entry->type & SPECIAL_TYPE_STRUCT) && entry->udt_id != LOGIX_STRING_STRUCT_HANDLE) {
        json_append_text(buf, "&str_max_capacity=");
        json_append_uint(buf, entry->string->str_max_capacity);
        json_append_text(buf, "&str_pad_bytes=");
        json_append_uint(buf, entry->string->str_pad_bytes);
        json_append_text(buf, "&str_total_length=");
        json_append_uint(buf, entry->string->str_total_length);
    }

    json_append_text(buf, "&elem_count=");
    json_append_uint(buf, entry->read_count);
    json_append_text(buf, "&name=");
    json_append_escaped(buf, entry->name, entry->name_len);
    json_append_text(buf, "\"}");
}


/* the JSON becomes the tag's data, unless it could not be built. */
extern int special_tags_json_finish(ab_tag_p tag, json_buf_t *buf) {
    json_append_text(buf, "]}");

    if(buf->rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_AB_EIP_CIP_SPECIAL, DEBUG_WARN, tag->tag_id, "Unable to encode the tag listing as JSON, error %s!",
               plc_tag_decode_error(buf->rc));
    }

    return json_replace_tag_data(tag, buf);
}


/*
 * Read the entry at offset and return the offset of the next, or -1 if it runs past the end.
 *
 * Logix lists a BOOL array as DWORD (0xD3) with its size in 32-bit words, so the product of the
 * dimensions is the word count that reads it whole (seen on hardware).
 */
static int32_t parse_entry(const uint8_t *data, int32_t size, int32_t offset, special_tag_entry_t *entry) {
    const uint8_t *raw = data + offset;
    int32_t entry_bytes = checked_entry_size(data, size, offset);

    if(entry_bytes < 0) { return -1; }

    entry->name = raw + ENTRY_HEADER_SIZE;
    entry->name_len = entry_bytes - ENTRY_HEADER_SIZE;
    entry->instance_id = special_get_u32(raw);
    entry->type = special_get_u16(raw + ENTRY_TYPE_OFFSET);
    entry->udt_id = entry->type & SPECIAL_TYPE_UDT_ID_MASK;
    entry->elem_size = special_get_u16(raw + ENTRY_ELEM_SIZE_OFFSET);
    entry->num_dims = (uint16_t)((entry->type >> SPECIAL_TYPE_DIMS_SHIFT) & SPECIAL_TYPE_DIMS_MASK);
    entry->read_count = 1;

    for(uint16_t i = 0; i < entry->num_dims; i++) {
        entry->dims[i] = special_get_u32(raw + ENTRY_DIMS_OFFSET + (4 * i));
        entry->read_count *= entry->dims[i];
    }

    return offset + entry_bytes;
}


/* [] for a scalar, else the first num_dims values. */
static void append_dims(json_buf_t *buf, const uint32_t *dims, uint16_t num_dims) {
    json_append_text(buf, "[");

    for(uint16_t i = 0; i < num_dims; i++) {
        json_append_text(buf, (i > 0) ? "," : "");
        json_append_uint(buf, dims[i]);
    }

    json_append_text(buf, "]");
}


/*
 * A tag string has no escaping, and the last value of an attribute wins.  A name from the PLC with a & in it could so set any
 * attribute, the gateway too, and one with a zero byte could name another tag.
 */
static bool fits_tag_string(const uint8_t *name, int32_t name_len) {
    for(int32_t i = 0; i < name_len; i++) {
        if(name[i] == '&' || name[i] < ' ') { return false; }
    }

    return true;
}
