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

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "compat.h"
#include "mutex.h"

typedef uint16_t tag_type_t;

/* CIP data types. */
#define TAG_CIP_TYPE_BOOL ((tag_type_t)0x00C1)  /* 8-bit boolean value */
#define TAG_CIP_TYPE_SINT ((tag_type_t)0x00C2)  /* Signed 8–bit integer value */
#define TAG_CIP_TYPE_INT ((tag_type_t)0x00C3)   /* Signed 16–bit integer value */
#define TAG_CIP_TYPE_DINT ((tag_type_t)0x00C4)  /* Signed 32–bit integer value */
#define TAG_CIP_TYPE_LINT ((tag_type_t)0x00C5)  /* Signed 64–bit integer value */
#define TAG_CIP_TYPE_REAL ((tag_type_t)0x00CA)  /* 32–bit floating point value, IEEE format */
#define TAG_CIP_TYPE_LREAL ((tag_type_t)0x00CB) /* 64–bit floating point value, IEEE format */
#define TAG_CIP_TYPE_USINT ((tag_type_t)0x00C6) /* unsigned 8, 16, 32 and 64-bit integers */
#define TAG_CIP_TYPE_UINT ((tag_type_t)0x00C7)
#define TAG_CIP_TYPE_UDINT ((tag_type_t)0x00C8)
#define TAG_CIP_TYPE_ULINT ((tag_type_t)0x00C9)
#define TAG_CIP_TYPE_BYTE ((tag_type_t)0x00D1) /* 8, 16 and 64-bit bit strings */
#define TAG_CIP_TYPE_WORD ((tag_type_t)0x00D2)
#define TAG_CIP_TYPE_LWORD ((tag_type_t)0x00D4)
#define TAG_CIP_TYPE_DWORD ((tag_type_t)0x00D3) /* 32-bit bit string: what Logix makes a BOOL array of. */
#define TAG_CIP_TYPE_STRING ((tag_type_t)0x00D0) /* CIP STRING: a 2-byte count word and that many characters. */

/* Omron's own. */
#define TAG_OMRON_TYPE_ENUM ((tag_type_t)0x0007)
#define TAG_OMRON_TYPE_DATE ((tag_type_t)0x0008)
#define TAG_OMRON_TYPE_TIME ((tag_type_t)0x0009)
#define TAG_OMRON_TYPE_DATE_AND_TIME ((tag_type_t)0x000A)
#define TAG_OMRON_TYPE_TIME_OF_DAY ((tag_type_t)0x000B)

/*
 * SHORT_STRING is a 1-byte count followed by that many characters, and it is *not* fixed
 * length: a real Micro800 returns only the count byte and the valid characters, so the size on
 * the wire varies per string.  The count is one byte, so 255 characters is the hard ceiling
 * (the PLC's own internal limit is lower but undocumented).  This simulator packs them the same
 * way.
 */
#define TAG_CIP_TYPE_SHORT_STRING ((tag_type_t)0x00DA)

/*
 * Logix "STRING" is not a CIP type at all -- it is a UDT, and the wire encoding is a structure
 * marker rather than a type code:
 *
 *     A0 02 CE 0F
 *      |  |  \--/-- struct handle, 0x0FCE, which is also the UDT's CIP object ID.
 *      |  \-------- two bytes of handle follow.
 *      \----------- this is an abbreviated struct type.
 *
 * The UDT is { DINT LEN at offset 0; SINT DATA[82] at offset 4 } == 88 bytes.  Control- and
 * CompactLogix use this; Micro800 uses SHORT_STRING and Omron uses the CIP STRING above.
 */
#define TAG_CIP_TYPE_ABBREV_STRUCT ((uint8_t)0xA0)
#define TAG_CIP_STRUCT_HANDLE_STRING ((uint16_t)0x0FCE)


/*
 * An Omron STRING: a two-byte count, then exactly that many characters on the wire, with no NUL
 * and no padding.  The size is the one a variable gets if its declaration gives none.
 */
#define TAG_OMRON_STRING_CAPACITY (256)
#define TAG_CIP_STRING_COUNT_WORD_BYTES (2)
#define TAG_CIP_SHORT_STRING_COUNT_WORD_BYTES (1)
#define TAG_CIP_SIZE_LOGIX_STRING (88)

/* longest encoded type is the 4-byte abbreviated struct above. */
#define TAG_TYPE_INFO_MAX (4)

/* PCCC data types.   FIXME */
#define TAG_PCCC_TYPE_BIT ((uint8_t)0x85)    /* 1-bit boolean value as unsigned 16-bit integer */
#define TAG_PCCC_TYPE_INT ((uint8_t)0x89)    /* Signed 16–bit integer value */
#define TAG_PCCC_TYPE_DINT ((uint8_t)0x91)   /* Signed 32–bit integer value */
#define TAG_PCCC_TYPE_REAL ((uint8_t)0x8a)   /* 32–bit floating point value, IEEE format */
/*
 * The PCCC/DF1 string is its own type, unrelated to the CIP STRING above: a 2-byte count word
 * followed by 82 characters, 84 bytes in all, and the characters are byte-swapped within each
 * word.  The library's matching definition is in eip_plc5_pccc.c / eip_slc_pccc.c, and the
 * field layout is the ST file in pccc.c's file-type table.
 */
#define TAG_PCCC_TYPE_STRING ((uint8_t)0x8d)
#define TAG_PCCC_SIZE_STRING (84)

/*
 * Deliberate corruption of outgoing responses, so the client's response-validation code can be
 * tested.  The other fault-injection flags (--dup-conn-id-tries, --reject_size, --empty_frag, --delay-ms)
 * all send well-formed responses that merely say "no"; these send malformed ones.  The
 * machinery that arms and fires them lives in fault.c; the enum is here because plc_s below
 * needs one counter per kind.
 *
 * Note what is *not* here: there is no way to make the packet shorter than an EIP header.  The
 * client sizes its second read from the encapsulation length field, so a response that is
 * simply cut short leaves the client waiting for bytes that never arrive and it times out
 * rather than rejecting anything.  Every corruption below therefore keeps the packet coherent
 * at every layer outside the one being attacked -- see FAULT_SHORT_CPF and FAULT_SHORT_CIP,
 * which shrink the response but fix up the lengths around it.
 */
typedef enum {
    FAULT_NONE = 0,
    FAULT_CPF_COUNT,  /* claim a CPF item count other than two. */
    FAULT_CPF_TYPE,   /* claim an address item type that is neither CAI nor NAI. */
    FAULT_CONN_ID,    /* answer a connected send with the wrong connection ID. */
    FAULT_ITEM_LEN,   /* declare a CPF data item length that disagrees with the packet. */
    FAULT_SHORT_CPF,  /* end the response right after the CPF header, lengths adjusted to match. */
    FAULT_SHORT_CIP,  /* leave a CIP payload too short to hold a CIP response header. */
    FAULT_EIP_CMD,    /* answer with a different EIP command than the one sent. */
    FAULT_SESSION,    /* answer with a session handle other than the registered one. */
    FAULT_CONTEXT,    /* echo back a sender context other than the one that was sent. */
    FAULT_PCCC_REPLY, /* answer a PCCC request with an unexpected reply code. */
    FAULT_PCCC_TNS,   /* answer a PCCC request with a transaction number we never sent. */
    /*
     * Answer every read with a partial-transfer status and a full payload, however much the
     * client has already taken.  Unlike the empty fragments behind empty_frag_count this makes
     * apparent forward progress every time, so a client that only guards against fragments
     * carrying no data will keep asking for the next chunk and growing its buffer forever.
     */
    FAULT_ENDLESS_FRAG,
    FAULT_NO_ATTRS, /* refuse Get Attributes All on an Omron variable, as an NJ/NX may for a structure member. */
    FAULT_MAX
} fault_kind_t;

/*
 * An Omron UDT from --udt: a flat structure of atomic members.  Omron describes it through the
 * Variable Type Object (class 0x6C): one instance for the structure itself at vto_id, then one
 * per member at vto_id + 1 + i, linked in member order.
 */
#define UDT_MAX_MEMBERS (32) /* ponytail: fixed table, grow it if a test needs a wider UDT. */
#define TAG_CIP_TYPE_STRUCT ((tag_type_t)0x00A2)
#define TAG_CIP_TYPE_ARRAY ((uint8_t)0xA3)

typedef struct {
    char *name;
    tag_type_t type;
    size_t size;
    size_t offset;
} udt_member_s;

typedef struct udt_def_s {
    struct udt_def_s *next_udt;
    char *name;
    uint16_t crc; /* sent as the additional info on reads and checked on writes, as an Omron does. */
    size_t size;
    uint32_t vto_id;
    size_t num_members;
    udt_member_s members[UDT_MAX_MEMBERS];
} udt_def_s;

struct tag_def_s {
    struct tag_def_s *next_tag;

    /* the UDT when tag_type is TAG_CIP_TYPE_STRUCT, else NULL. */
    udt_def_s *udt;

    char *name;
    tag_type_t tag_type;

    /*
     * The encoded type exactly as it goes on the wire, because it is not always derivable from
     * tag_type: an atomic type is its type byte plus a pad byte, but a structure is a 4-byte
     * abbreviated-struct descriptor with no single type code.  Read responses emit these bytes
     * and write requests must match them.  Unused by the PCCC tags, which have their own types.
     */
    uint8_t type_info[TAG_TYPE_INFO_MAX];
    size_t type_info_size;

    size_t elem_size;
    size_t elem_count;

    /*
     * True when the elements are packed at their own lengths rather than a fixed stride, so
     * elem_size means nothing and data_size holds the real extent of data.  See
     * TAG_CIP_STRING_COUNT_WORD_BYTES above.
     */
    bool variable_elements;

    /*
     * An Omron BOOL array: the bits are packed into bytes and a read returns them in whole 2-byte
     * words, 6 BOOLs in 2 bytes, 17 in 4.  data_size is that packed size.
     */
    bool packed_bits;
    size_t data_size;

    /* width of the count word ahead of each element when variable_elements is set. */
    size_t count_word_bytes;

    size_t data_file_num;
    size_t num_dimensions;
    size_t dimensions[3];
    uint32_t first_indexes[3]; /* of each dimension; only an Omron array can start at other than 0. */
    uint8_t *data;
    /* Note we make a big simplifying assumption that the only access to the tag requiring thread
       protection, is to the data. The rest of the fields (the list itself, and the tags' names
       and types) are expected to be created once, in a single thread. From then on those fields
       are expected to be read-only (even if by multiple threads). */
    mutex_p data_mutex;

    /* Fairness tracking - per-request latency statistics */
    atomic_int32_t request_count;
    atomic_int64_t total_latency_us;     /* sum of all request latencies in microseconds */
    atomic_int64_t min_latency_us;       /* minimum request latency */
    atomic_int64_t max_latency_us;       /* maximum request latency */
};

typedef struct tag_def_s tag_def_s;

/*
 * PLC_LGX_PCCC is a ControlLogix reached through the PCCC mapping: CIP framing and a CIP
 * routing path to the CPU, but PCCC data files and PCCC typed read/write commands on top.
 */
typedef enum { PLC_CONTROL_LOGIX, PLC_MICRO800, PLC_OMRON, PLC_PLC5, PLC_SLC, PLC_MICROLOGIX, PLC_LGX_PCCC } plc_type_t;

/* Define the context that is passed around. */
typedef struct plc_s {
    plc_type_t plc_type;
    const char *port_str;
    uint8_t path[20];
    uint8_t path_len;

    /* connection info. */
    uint32_t session_handle;
    uint64_t sender_context;
    uint32_t server_connection_id;
    uint32_t server_to_client_rpi;
    uint32_t client_connection_id;
    uint16_t client_connection_serial_number;
    uint16_t client_vendor_id;
    uint32_t client_serial_number;
    uint32_t client_to_server_rpi;

    uint32_t client_to_server_max_packet;
    uint32_t server_to_client_max_packet;

    /*
     * debugging. Points at a single atomic_int32_t shared by every
     * connection's copy of this struct (see tcp_server.c: each accepted
     * connection gets its own memcpy'd plc_s), so the count of remaining
     * ForwardOpen rejections persists across the client reconnecting with a
     * new TCP session on every retry, instead of resetting to the original
     * CLI value each time.
     */
    atomic_int32_t *dup_conn_id_tries;

    /*
     * As above: shared across every connection's copy of this struct.
     *
     * empty_frag_count makes the next N read responses come back with a partial-transfer
     * status and no payload at all.  That is what a real PLC sends when several requests are
     * packed into one packet and the earlier ones consume all the room, so it exercises the
     * client's handling of a legitimate response that makes no forward progress.
     *
     * reject_size_count makes the next N ForwardOpen requests fail with extended status
     * 0x0109 (connection size not supported) and offer a smaller size, which is how a real
     * PLC negotiates the client down.
     *
     * link_offline_count makes the next N ForwardOpen requests fail with extended status
     * 0x0800 (network link offline): the route exists but the link to the target is down, as
     * when a PLC is out for maintenance.
     *
     * out_of_conn_count makes the next N ForwardOpen requests fail with extended status
     * 0x0113 (out of connections): the PLC has no connection free until another closes.
     */
    atomic_int32_t *empty_frag_count;
    atomic_int32_t *reject_size_count;
    atomic_int32_t *link_offline_count;
    atomic_int32_t *out_of_conn_count;

    /*
     * As above.  no_reply_count swallows the next N connected CIP requests whole: the response is
     * built and then dropped, and the connection is left open as though the packet were
     * still arriving.  A client sees a request that is never answered and never refused,
     * which no other fault here produces -- empty_frag_count and the corruptions all send
     * something back.  It is what an auto-sync read needs to be wedged on demand.
     */
    atomic_int32_t *no_reply_count;

    /* size offered back with the 0x0109 rejection above. */
    uint16_t reject_size_supported;

    /* refuse every Large Forward Open (0x5B) with 0x08, service not supported. */
    bool no_large_fo;

    /* --max-conn-size: refuse a Forward Open for more than this, and offer it instead.  0 is no limit. */
    uint16_t max_conn_size;

    /* for this many milliseconds after startup, accept every connection and close it at once. */
    int64_t startup_close_ms;

    /*
     * --close-every: close the connection, unanswered, on every Nth CIP data request (0 = never):
     * connected sends, and unconnected sends carrying an Unconnected Send.  Session setup and
     * ForwardOpen go through, so the client has a working session or connection when it is
     * dropped.  The count is shared, as above.
     */
    int32_t close_every;
    atomic_int32_t *requests_seen;

    /*
     * One counter per fault_kind_t, for the deliberate response corruptions behind --corrupt.
     * Shared across every connection's copy of this struct, as above.
     */
    atomic_int32_t *fault_counts[FAULT_MAX];

    /*
     * Response delay from --delay-ms.  The delay each response actually got is
     * summed into the shared totals, so the server can report it at exit.
     */
    int64_t response_delay_us;
    atomic_int64_t *delay_applied_us;
    atomic_int64_t *delay_count;

    /*
     * The local IPv4 address, host order, that the ListIdentity reply advertises.  The UDP
     * listener sets it per request to the interface facing the sender; 0 otherwise.
     */
    uint32_t local_ip;

    /* list of tags served by this "PLC" */
    struct tag_def_s *tags;

    /* Omron UDTs, and the highest Variable Type Object instance they use. */
    udt_def_s *udts;
    uint32_t max_vto_id;
} plc_s;
