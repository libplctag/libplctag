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

#ifndef __PLCTAG_AB_TAG_H__
#    define __PLCTAG_AB_TAG_H__ 1

/* do these first */
#    define MAX_TAG_NAME (260)
#    define MAX_TAG_TYPE_INFO (64)

/* they are used in some of these includes */
#    include <libplctag/lib/libplctag.h>
#    include <libplctag/lib/tag.h>
#    include <libplctag/protocols/ab/ab_common.h>
#    include <libplctag/protocols/ab/pccc.h>
#    include <libplctag/protocols/ab/session.h>
#    include <stdbool.h>
#    include <stdint.h>

typedef enum {
    AB_TYPE_BOOL,
    AB_TYPE_BOOL_ARRAY,
    AB_TYPE_CONTROL,
    AB_TYPE_COUNTER,
    AB_TYPE_FLOAT32,
    AB_TYPE_FLOAT64,
    AB_TYPE_INT8,
    AB_TYPE_INT16,
    AB_TYPE_INT32,
    AB_TYPE_INT64,
    AB_TYPE_STRING,
    AB_TYPE_SHORT_STRING,
    AB_TYPE_TIMER,
    AB_TYPE_TAG_ENTRY,   /* not a real AB type, but a pseudo type for AB's internal tag entry. */
    AB_TYPE_TAG_UDT,     /* as above, but for UDTs. */
    AB_TYPE_TAG_RAW,     /* raw CIP tag */
    AB_TYPE_TAG_IDENTITY /* CIP Identity Object data */
} elem_type_t;

/*
 * What a tag's data is: one of the base kinds, and AB_DATA_ARRAY with it for an array of that.  Only a PLC that describes
 * its variables (cip_plc_type_t) says so; on any other it stays AB_DATA_NOT_ASKED.
 */
typedef uint8_t ab_data_kind_t;

#define AB_DATA_NOT_ASKED ((ab_data_kind_t)0x00)
#define AB_DATA_UNKNOWN ((ab_data_kind_t)0x01) /* asked, but the PLC did not say. */
#define AB_DATA_ATOMIC ((ab_data_kind_t)0x02)  /* a number, BOOL, string or time. */
#define AB_DATA_STRUCT ((ab_data_kind_t)0x03)  /* a structure or union. */
#define AB_DATA_ARRAY ((ab_data_kind_t)0x10)

/*
 * How a @tags, @udts or @udt/N tag lays out its data.  Raw is binary and deprecated, though still the default of @tags
 * and @udt/N.  A new special tag gives only JSON, as @udts does.
 */
typedef enum { AB_DATA_FORMAT_RAW, AB_DATA_FORMAT_JSON } ab_data_format_t;


struct ab_tag_t {
    /*struct plc_tag_t p_tag;*/
    TAG_BASE_STRUCT;

    /* how do we talk to this device? */
    plc_type_t plc_type;

    /* a copy of the attributes while the tag waits for identify to name the PLC type. */
    attr deferred_attribs;

    /* pointers back to session */
    cip_conn_p session;
    int use_connected_msg;

    /* this contains the encoded name */
    uint8_t encoded_name[MAX_TAG_NAME];
    int encoded_name_size;

    //    const char *read_group;

    /* storage for the encoded type. */
    uint8_t encoded_type_info[MAX_TAG_TYPE_INFO];
    int encoded_type_info_size;

    /*
     * TNS of the PCCC request we last put on the wire.  The response has to carry the same
     * one, otherwise a late reply to a request that already timed out gets applied to
     * whatever operation is in flight now.
     */
    uint16_t req_pccc_seq_num;

    /*
     * The parsed PCCC address.  A tag too large for one request is moved in several, each
     * addressed at the element where the one before it stopped.
     */
    pccc_addr_t pccc_addr;

    /* number of elements and size of each in the tag. */
    pccc_file_t file_type;
    elem_type_t elem_type;

    int elem_count;
    int elem_size;

    int special_tag;

    /* Used for standard tags. How much data can we send per packet? */
    int write_data_per_packet;

    /* used for listing tags. */
    uint32_t next_id;

    /* used for UDT tags. */
    uint16_t udt_get_fields;
    uint16_t udt_id;

    /*
     * @udts reads every UDT in one go: udt_id goes up to last_udt_id, and the UDT being read starts
     * at udt_start in the data, after the finished ones.  udt_start stays 0 for N itself in @udt/N.
     */
    bool all_udts;
    uint32_t last_udt_id;
    int32_t udt_start;

    /*
     * @udts on Rockwell: the PLC's list of UDT IDs, 2 bytes each and in order, takes this much of the start
     * of the data.  0 if it gave no list; then every ID is tried.
     */
    int32_t udt_ids_size;

    /* the N of a Logix @udt/N; udt_id goes on to other UDTs. */
    uint16_t asked_udt_id;

    /*
     * JSON @tags and @udt/N on Logix: once the PLC's answer is in, the UDTs it refers to are read to find
     * the strings.  They start here in the data, after the answer.  0 before that.
     */
    int32_t string_udts;

    /* data_format, set at create. */
    ab_data_format_t data_format;

    /* JSON @tags: protocol, gateway, path and plc, the start of every entry's tag string. */
    char *tag_string_base;

    /*
     * JSON controller @tags also lists each program's tags.  Offsets into the listing data:
     * where the controller entries end (-1 until they are in), the program entry being listed
     * (-1 before the first) and where that program's entries start; and the entry count before
     * them, so a program that cannot be listed can be dropped.
     */
    bool list_programs;
    int32_t controller_end;
    int32_t program_entry;
    int32_t program_start;
    int program_elem_count;

    /*
     * Consecutive fragment responses that carried no payload.
     *
     * A partial-transfer status with zero bytes is legitimate: when several requests are
     * packed into one packet the earlier ones can consume all the room, leaving the later
     * ones only a bare CIP header.  It is also what a PLC would send forever to keep us
     * asking for the same fragment, so count them and give up rather than loop.  Reset
     * whenever a response actually delivers data.
     */
    int fragment_retry_count;

    ab_data_kind_t data_kind;

    /* requests */
    // int abort_requested;
    int pre_write_read;
    int first_read;
    ab_request_p req;
    /* the last finished request, kept so the next one does not allocate. */
    ab_request_p spare_req;
    int offset;

    int allow_packing;

    /* flags for operations */
    int read_in_progress;
    int write_in_progress;
    /*int connect_in_progress;*/
};


#endif
