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

#include "compat.h"

#include <stdbool.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(IS_WINDOWS)
#    include <windows.h>
#else
/* assume it is POSIX of some sort... */
#    include <signal.h>
#    include <strings.h>
#endif

#include "args.h"
#include "cip.h"
#include "eip.h"
#include "err.h"
#include "fairness.h"
#include "fault.h"
#include "mutex.h"
#include "omron.h"
#include "plc.h"
#include "tcp_server.h"
#include <libplctag/lib/libplctag.h>
#include <utils/byte_slice.h>
#include "udp_server.h"
#include "utils.h"
#include "mutex.h"
#include "log.h"

static void usage(void);
static void process_args(int32_t argc, const char **argv, plc_s *plc);
static bool set_plc_type(const char *plc_type_str, plc_s *plc, bool *needs_path);
static void parse_path(const char *path, plc_s *plc);
static void parse_pccc_tag(const char *tag, plc_s *plc);
static void parse_cip_tag(const char *tag, plc_s *plc);
static bool lookup_atomic_type(const char *type_str, tag_type_t *type, size_t *size);
static int parse_dimensions(const char *dim_str, plc_s *plc, tag_def_s *tag);
static void parse_udt(const char *udt_str, plc_s *plc);
static uint16_t udt_crc(udt_def_s *udt);
static void fill_random(plc_s *plc, uint32_t seed);
static byte_slice_t request_handler(byte_slice_t input, byte_slice_t output, byte_slice_t *reply, void *plc);

/* tcp_server.c gives every accepted connection its own memcpy'd copy of the
 * plc_s context (see plc_s.dup_conn_id_tries), so the ForwardOpen-rejection
 * countdown must live outside that struct to persist across the client
 * reconnecting with a new TCP session on every retry. Every copy's
 * dup_conn_id_tries pointer points back at this one instance. */
static atomic_int32_t g_dup_conn_id_tries;
static atomic_int32_t g_empty_frag_count;
static atomic_int32_t g_no_reply_count;
static atomic_int32_t g_requests_seen;
static atomic_int32_t g_reject_size_count;
static atomic_int32_t g_link_offline_count;
static atomic_int32_t g_out_of_conn_count;
static atomic_int64_t g_delay_applied_us;
static atomic_int64_t g_delay_count;

/* one per fault_kind_t, shared the same way -- see plc_s.fault_counts. */
static atomic_int32_t g_fault_counts[FAULT_MAX];


#ifdef IS_WINDOWS

typedef volatile int32_t sig_flag_t;

sig_flag_t done = 0;

/* straight from MS' web site :-) */
int WINAPI CtrlHandler(DWORD fdwCtrlType) {
    switch(fdwCtrlType) {
            /* Handle the CTRL-C signal. */
        case CTRL_C_EVENT:
            log_info("^C event");
            done = 1;
            return TRUE;

            /* CTRL-CLOSE: confirm that the user wants to exit. */
        case CTRL_CLOSE_EVENT:
            log_info("Close event");
            done = 1;
            return TRUE;

            /* Pass other signals to the next handler. */
        case CTRL_BREAK_EVENT:
            log_info("^Break event");
            done = 1;
            return TRUE;

        case CTRL_LOGOFF_EVENT:
            log_info("Logoff event");
            done = 1;
            return TRUE;

        case CTRL_SHUTDOWN_EVENT:
            log_info("Shutdown event");
            done = 1;
            return TRUE;

        default: log_info("Default Event: %d", fdwCtrlType); return FALSE;
    }
}


void setup_break_handler(void) {
    if(!SetConsoleCtrlHandler(CtrlHandler, TRUE)) {
        printf("\nERROR: Could not set control handler!\n");
        usage();
    }
}

#else

typedef volatile sig_atomic_t sig_flag_t;

sig_flag_t done = 0;

void SIGINT_handler(int not_used) {
    (void)not_used;

    done = 1;
}

void setup_break_handler(void) {
    struct sigaction act;

    /* set up signal handler. */
    /* NOLINTNEXTLINE */
    memset(&act, 0, sizeof(act));
    act.sa_handler = SIGINT_handler;
    sigaction(SIGINT, &act, NULL);
}

#endif


int main(int argc, const char **argv) {
    tcp_server_p server = NULL;
    udp_server_p udp_server = NULL;
    plc_s plc;

    /* set up handler for ^C etc. */
    setup_break_handler();

    /* clear out context to make sure we do not get gremlins */
    /* NOLINTNEXTLINE */
    memset(&plc, 0, sizeof(plc));

    /* shared across every connection's copy of plc -- see plc_s.dup_conn_id_tries. */
    plc.dup_conn_id_tries = &g_dup_conn_id_tries;
    plc.empty_frag_count = &g_empty_frag_count;
    plc.no_reply_count = &g_no_reply_count;
    plc.requests_seen = &g_requests_seen;
    plc.reject_size_count = &g_reject_size_count;
    plc.link_offline_count = &g_link_offline_count;
    plc.out_of_conn_count = &g_out_of_conn_count;
    plc.delay_applied_us = &g_delay_applied_us;
    plc.delay_count = &g_delay_count;
    for(int32_t fault = FAULT_NONE + 1; fault < FAULT_MAX; fault++) { plc.fault_counts[fault] = &g_fault_counts[fault]; }

    /* set the random seed. */
    srand((unsigned int)time(NULL));

    process_args(argc, argv, &plc);

    /* open a server connection and listen on the right port. */
    server = tcp_server_create("0.0.0.0", (plc.port_str ? plc.port_str : "44818"), request_handler, &plc, sizeof(plc));
    if(!server) {
        /* tcp_server_create() already logged the specific reason. */
        log_error("ERROR: Unable to start the server, exiting!");
        return 1;
    }

    /* discovery: ListIdentity over UDP on the same port. */
    udp_server = udp_server_start((plc.port_str ? plc.port_str : "44818"), &plc, &done);
    if(!udp_server) { log_error("Unable to answer ListIdentity over UDP; continuing without it."); }

    tcp_server_set_startup_close_ms(server, plc.startup_close_ms);
    tcp_server_start(server, &done);

    udp_server_destroy(udp_server);

    /* Dump fairness statistics before shutdown */
    dump_fairness_stats(&plc);

    if(plc.response_delay_us > 0) {
        int64_t count = atomic_load_int64(plc.delay_count);
        int64_t applied = atomic_load_int64(plc.delay_applied_us);

        log_info_always("Response delay: requested %" PRId64 " us, applied mean %" PRId64 " us over %" PRId64 " responses.",
                        plc.response_delay_us, (count > 0 ? applied / count : 0), count);
    }

    tcp_server_destroy(server);

    return 0;
}


void usage(void) {
    /* NOLINTNEXTLINE */
    fprintf(stderr, "Usage: ab_server --plc=<plc_type> [--path=<path>] [--port=<port>] [--debug] --tag=<tag>\n"
                    "   <plc type> = one of the CIP PLCs: \"ControlLogix\", \"Micro800\" or \"Omron\",\n"
                    "                or one of the PCCC PLCs: \"PLC/5\", \"SLC500\", \"Micrologix\" or\n"
                    "                \"LgxPccc\" (a ControlLogix addressed through its PCCC mapping).\n"
                    "\n"
                    "   <path> = (required for ControlLogix and LgxPccc) internal path to CPU in PLC.  E.g. \"1,0\".\n"
                    "\n"
                    "   <port> = TCP port to listen on.  Defaults to 44818.\n"
                    "\n"
                    "   --debug = turn on debug logging.\n"
                    "\n"
                    "    PCCC-based PLC tags are in the format: <file>[<size>] where:\n"
                    "        <file> is the data file, only the following are supported:\n"
                    "            B3   - 1-bit boolean value (as unsigned 16-bit integer).\n"
                    "            N7   - 2-byte signed integer.\n"
                    "            F8   - 4-byte floating point number.\n"
                    "            ST18 - 82-byte ASCII string.\n"
                    "            L19  - 4-byte signed integer.\n"
                    "\n"
                    "        <size> field is the length of the data file.\n"
                    "\n"
                    "    CIP-based PLC tags are in the format: <name>:<type>[<sizes>] where:\n"
                    "        <name> is alphanumeric, starting with an alpha character.\n"
                    "        <type> is one of:\n"
                    "            SINT   - 1-byte signed integer.  Requires array size(s).\n"
                    "            INT    - 2-byte signed integer.  Requires array size(s).\n"
                    "            DINT   - 4-byte signed integer.  Requires array size(s).\n"
                    "            LINT   - 8-byte signed integer.  Requires array size(s).\n"
                    "            REAL   - 4-byte floating point number.  Requires array size(s).\n"
                    "            LREAL  - 8-byte floating point number.  Requires array size(s).\n"
                    "            STRING - the PLC's string.  Requires array size(s).  ControlLogix: the\n"
                    "                     88-byte STRING UDT; Micro800: SHORT_STRINGs packed at their\n"
                    "                     length; Omron: up to 256 characters.\n"
                    "            BOOL   - boolean value.  Requires array size(s).  On ControlLogix\n"
                    "                     and Micro800 an array is DWORD (0xD3), 32 BOOLs in each; on\n"
                    "                     Omron the bits are packed into 2-byte words.\n"
                    "\n"
                    "        <sizes> field is one or more (up to 3) numbers separated by commas.\n"
                    "\n"
                    "\n");

    /*
     * A second call rather than more of the same literal: C99 only guarantees 4095 characters
     * in one string literal and the first half is already at that limit.
     */
    /* NOLINTNEXTLINE */
    fprintf(stderr, "        More types: USINT, UINT, UDINT, ULINT, BYTE, WORD, DWORD, LWORD and, on Omron,\n"
                    "        ENUM, DATE, TIME, DATE_AND_TIME and TIME_OF_DAY.  A size on Omron can be\n"
                    "        <first>..<last> index, as in Tag:BOOL[1..192].\n"
                    "\n"
                    "    Test data:\n"
                    "        --random-fill=<seed>   start every numeric tag with pseudo-random bytes from <seed>\n"
                    "                               instead of zeros, to find tests that expect zeros.  String\n"
                    "                               and structure tags stay zero.  0, the default, is off.\n"
                    "\n");
    /* NOLINTNEXTLINE */
    fprintf(stderr, "    Fault injection, for testing client error handling:\n"
                    "        --dup-conn-id-tries=<n>\n"
                    "                               fail the next <n> ForwardOpen requests with a duplicate\n"
                    "                               connection ID error.\n"
                    "        --reject_size=<n>      fail the next <n> ForwardOpen requests with extended status\n"
                    "                               0x0109, \"connection size not supported\", offering a smaller\n"
                    "                               size for the client to retry with.\n"
                    "        --supported_size=<n>   the size offered by --reject_size.  Defaults to 508.\n"
                    "        --max-conn-size=<n>    refuse every ForwardOpen for a connection of more than <n>\n"
                    "                               bytes with extended status 0x0109, offering <n>.  1 to\n"
                    "                               4002; 0, the default, is no limit.\n"
                    "        --no_large_fo          refuse every Large Forward Open with 0x08, service not\n"
                    "                               supported.\n");
    /* NOLINTNEXTLINE */
    fprintf(stderr, "        --close-every=<n>      close the connection without answering on every <n>th\n"
                    "                               CIP data request, connected or unconnected.  Session\n"
                    "                               setup and ForwardOpen go through, so the client was\n"
                    "                               connected.\n"
                    "        --startup-close-ms=<ms> for <ms> milliseconds after startup, accept every\n"
                    "                               connection and close it at once, as some PLCs do while\n"
                    "                               they start up.\n"
                    "        --link_offline=<n>     fail the next <n> ForwardOpen requests with extended status\n"
                    "                               0x0800, \"network link offline\".\n"
                    "        --out_of_connections=<n> fail the next <n> ForwardOpen requests with extended\n"
                    "                               status 0x0113, \"out of connections\".\n"
                    "        --no_reply=<n>         accept the next <n> connected CIP requests and never answer\n"
                    "                               them, leaving the connection open.  Session setup and\n"
                    "                               ForwardOpen are untouched.\n"
                    "        --empty_frag=<n>       answer the next <n> read requests with a partial transfer\n"
                    "                               status and no data.  This is what a real PLC sends when\n"
                    "                               packed requests leave no room, and it makes no progress,\n"
                    "                               so a client must not retry it forever.\n"
                    "        --delay-ms=<ms>        delay every response by <ms> milliseconds.  Fractions\n"
                    "                               are allowed: 0.3 is about 300us.  The mean delay\n"
                    "                               actually applied is logged at exit (on SIGINT).\n"
                    "        --corrupt=<kind>[:<n>] send the next <n> responses (default 1) deliberately\n"
                    "                               malformed, to exercise the client's response checks.\n"
                    "                               May be repeated.  <kind> is one of:\n"
                    "                                 cpf_count  - CPF item count other than two.\n"
                    "                                 cpf_type   - unrecognized CPF address item type.\n"
                    "                                 conn_id    - wrong connection ID on a connected send.\n"
                    "                                 item_len   - CPF data item length that disagrees with\n"
                    "                                              the packet.\n"
                    "                                 short_cpf  - no CIP payload at all.\n"
                    "                                 short_cip  - CIP payload too short for a CIP header.\n"
                    "                                 eip_cmd    - wrong EIP command in the reply.\n"
                    "                                 session    - wrong EIP session handle.\n"
                    "                                 context    - wrong sender context echoed back.\n"
                    "                                 pccc_reply - unexpected PCCC reply code.\n"
                    "                                 pccc_tns   - PCCC transaction number we never sent.\n"
                    "                                 endless_frag - never-ending fragmented read.\n"
                    "                                 no_attrs   - Omron variable that is not described.\n"
                    "\n"
                    "    UDTs (Omron, ControlLogix and Micro800):\n"
                    "        --udt=<name>:<member>:<type>,<member>:<type>...\n"
                    "                               define a structure of atomic members.  A member\n"
                    "                               can be an array, <type>[<count>], except on Omron.\n"
                    "                               A tag of type <name> is then one, e.g.\n"
                    "                               --tag=P:Point[1].\n"
                    "                               A tag with one dimension of 1 is a scalar.\n"
                    "                               Omron, ControlLogix and Micro800 also list their\n"
                    "                               tags (@tags) and UDTs (@udt/N).  A Micro800 does\n"
                    "                               not list its BOOL arrays.\n"
                    "\n"
                    "Example: ab_server --plc=ControlLogix --path=1,0 --tag=MyTag:DINT[10,10]\n"
                    "         ab_server --plc=Omron --udt=Point:x:DINT,y:REAL --tag=P:Point[1]\n"
                    "         ab_server --plc=Micrologix --tag=B3[10] --tag=N7[10] --tag=L19[10]\n"
                    "         ab_server --plc=LgxPccc --path=1,0 --tag=N7[10]\n");

    exit(1);
}


/*
 * Flag table.  Replaces the old hand-rolled strncmp() chain; args_parse() handles the
 * name/value splitting, type conversion, duplicate detection and unknown-flag rejection that
 * the chain did not.  Note that "tag" is ARGS_MULTIPLE -- everything else is once-only.
 */
static const args_flag_def_t arg_flags[] = {
    {"plc",
     ARGS_TYPE_STRING,
     ARGS_REQUIRED,
     ARGS_ONCE,
     "plc",
     "PLC type to simulate: ControlLogix, Micro800, Omron, PLC/5, SLC500, Micrologix or LgxPccc",
     {.has_default = false}},
    {"path",
     ARGS_TYPE_STRING,
     ARGS_OPTIONAL,
     ARGS_ONCE,
     "path",
     "Internal path to the CPU, e.g. \"1,0\".  Required for ControlLogix and LgxPccc",
     {.has_default = false}},
    {"port",
     ARGS_TYPE_STRING,
     ARGS_OPTIONAL,
     ARGS_ONCE,
     "port",
     "TCP port to listen on.  Defaults to 44818",
     {.has_default = false}},
    {"tag", ARGS_TYPE_STRING, ARGS_REQUIRED, ARGS_MULTIPLE, "tag", "Tag definition.  May be repeated", {.has_default = false}},
    {"udt",
     ARGS_TYPE_STRING,
     ARGS_OPTIONAL,
     ARGS_MULTIPLE,
     "udt",
     "Omron, ControlLogix or Micro800 UDT definition, <name>:<member>:<type>,<member>:<type>...  May be repeated",
     {.has_default = false}},
    {"debug", ARGS_TYPE_BOOL, ARGS_OPTIONAL, ARGS_ONCE, "debug", "Turn on debug logging", {.has_default = false}},
    {"dup-conn-id-tries",
     ARGS_TYPE_INT,
     ARGS_OPTIONAL,
     ARGS_ONCE,
     "dup-conn-id-tries",
     "Reject the first <count> ForwardOpen requests",
     {.has_default = true, .value.int_val = 0}},
    {"empty_frag",
     ARGS_TYPE_INT,
     ARGS_OPTIONAL,
     ARGS_ONCE,
     "empty_frag",
     "Answer the first <count> read requests with a partial-transfer status and no data",
     {.has_default = true, .value.int_val = 0}},
    {"close-every",
     ARGS_TYPE_INT,
     ARGS_OPTIONAL,
     ARGS_ONCE,
     "close-every",
     "Close the connection without answering on every Nth CIP data request, connected or unconnected",
     {.has_default = true, .value.int_val = 0}},
    {"startup-close-ms",
     ARGS_TYPE_INT,
     ARGS_OPTIONAL,
     ARGS_ONCE,
     "startup-close-ms",
     "For <ms> milliseconds after startup, accept every connection and close it at once",
     {.has_default = true, .value.int_val = 0}},
    {"max-conn-size",
     ARGS_TYPE_INT,
     ARGS_OPTIONAL,
     ARGS_ONCE,
     "max-conn-size",
     "Refuse ForwardOpen requests for a larger connection with extended status 0x0109; 0 is no limit",
     {.has_default = true, .value.int_val = 0}},
    {"no_large_fo",
     ARGS_TYPE_BOOL,
     ARGS_OPTIONAL,
     ARGS_ONCE,
     "no_large_fo",
     "Refuse every Large Forward Open with 0x08",
     {.has_default = false}},
    {"no_reply",
     ARGS_TYPE_INT,
     ARGS_OPTIONAL,
     ARGS_ONCE,
     "no_reply",
     "Silently drop the responses to the first <count> connected CIP requests",
     {.has_default = true, .value.int_val = 0}},
    {"reject_size",
     ARGS_TYPE_INT,
     ARGS_OPTIONAL,
     ARGS_ONCE,
     "reject_size",
     "Reject the first <count> ForwardOpen requests with extended status 0x0109",
     {.has_default = true, .value.int_val = 0}},
    {"link_offline",
     ARGS_TYPE_INT,
     ARGS_OPTIONAL,
     ARGS_ONCE,
     "link_offline",
     "Reject the first <count> ForwardOpen requests with extended status 0x0800",
     {.has_default = true, .value.int_val = 0}},
    {"out_of_connections",
     ARGS_TYPE_INT,
     ARGS_OPTIONAL,
     ARGS_ONCE,
     "out_of_connections",
     "Reject the first <count> ForwardOpen requests with extended status 0x0113",
     {.has_default = true, .value.int_val = 0}},
    {"supported_size",
     ARGS_TYPE_INT,
     ARGS_OPTIONAL,
     ARGS_ONCE,
     "supported_size",
     "Connection size to offer with a 0x0109 rejection",
     {.has_default = true, .value.int_val = 508}},
    {"random-fill",
     ARGS_TYPE_INT,
     ARGS_OPTIONAL,
     ARGS_ONCE,
     "random-fill",
     "Start numeric tags with pseudo-random bytes from this seed; 0 leaves them zero",
     {.has_default = true, .value.int_val = 0}},
    {"delay-ms",
     ARGS_TYPE_FLOAT,
     ARGS_OPTIONAL,
     ARGS_ONCE,
     "delay-ms",
     "Delay every response by <ms> milliseconds, fractions allowed",
     {.has_default = true, .value.float_val = 0.0}},
    {"corrupt",
     ARGS_TYPE_STRING,
     ARGS_OPTIONAL,
     ARGS_MULTIPLE,
     "corrupt",
     "Corrupt the next <count> responses in the named way, as <kind>[:<count>].  May be repeated",
     {.has_default = false}},
};

#define NUM_ARG_FLAGS (sizeof(arg_flags) / sizeof(arg_flags[0]))


void process_args(int32_t argc, const char **argv, plc_s *plc) {
    args_result_t args;
    bool needs_path = false;
    double delay_ms = 0.0;
    const char *path_str = NULL;
    const char *plc_type_str = NULL;
    size_t num_tags = 0;
    size_t num_corruptions = 0;

    /* make sure that the fault injection counts are zero. */
    atomic_store_int32(plc->dup_conn_id_tries, 0);
    atomic_store_int32(plc->empty_frag_count, 0);
    atomic_store_int32(plc->no_reply_count, 0);
    atomic_store_int32(plc->requests_seen, 0);
    atomic_store_int32(plc->reject_size_count, 0);
    atomic_store_int32(plc->link_offline_count, 0);
    atomic_store_int32(plc->out_of_conn_count, 0);
    for(int32_t fault = FAULT_NONE + 1; fault < FAULT_MAX; fault++) { atomic_store_int32(plc->fault_counts[fault], 0); }

    if(args_parse(argc, argv, arg_flags, NUM_ARG_FLAGS, &args) != UTIL_OK) {
        int32_t bad_flag = args_get_error_flag_index(&args);

        /*
         * Name the flag the way the user typed it.  For a known flag the table has the name; for
         * an unrecognized one there is no table entry, so args_parse() hands back the offending
         * argv entry instead.
         */
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Error processing arguments: %s (%s)\n", args_get_error_detail(&args),
                (bad_flag >= 0 && (size_t)bad_flag < NUM_ARG_FLAGS)
                    ? arg_flags[bad_flag].name
                    : (args_get_error_debug_name(&args) ? args_get_error_debug_name(&args) : "?"));
        args_free(&args);
        usage();
        return;
    }

    /*
     * Everything is parsed before anything is acted on, so the PLC type can be applied first
     * regardless of where --plc appeared on the command line.  The tag definitions depend on
     * it: "STRING" means a different CIP type on Logix, Micro800 and Omron, so the tags cannot
     * be parsed until the PLC type is known.
     */
    plc_type_str = args_get_string(&args, "plc");
    if(!plc_type_str || !set_plc_type(plc_type_str, plc, &needs_path)) {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Unsupported PLC type %s!\n", plc_type_str ? plc_type_str : "(none)");
        args_free(&args);
        usage();
        return;
    }

    /* debug output needs to be on before anything interesting is logged. */
    if(args_get_bool(&args, "debug")) { log_set_level(LOG_LEVEL_DETAIL); }

    path_str = args_get_string(&args, "path");
    if(path_str) {
        parse_path(path_str, plc);
    } else if(needs_path) {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "This PLC type requires a path argument.\n");
        args_free(&args);
        usage();
        return;
    }

    if(args_get_string(&args, "port")) { plc->port_str = args_get_string(&args, "port"); }

    /* UDTs before tags, so a tag can name one. */
    for(size_t i = 0; i < args_get_count(&args, "udt"); i++) {
        args_value_t udt_val = args_get_at(&args, "udt", i);

        if(!udt_val.present || !udt_val.value.string_val) { continue; }

        if(plc->plc_type != PLC_OMRON && plc->plc_type != PLC_CONTROL_LOGIX && plc->plc_type != PLC_MICRO800) {
            /* NOLINTNEXTLINE */
            fprintf(stderr, "--udt is only supported for Omron, ControlLogix and Micro800.\n");
            args_free(&args);
            usage();
            return;
        }

        parse_udt(udt_val.value.string_val, plc);
    }

    /* now that the PLC type is known, the tags can be interpreted. */
    num_tags = args_get_count(&args, "tag");
    for(size_t i = 0; i < num_tags; i++) {
        args_value_t tag_val = args_get_at(&args, "tag", i);

        if(!tag_val.present || !tag_val.value.string_val) { continue; }

        if(plc->plc_type == PLC_PLC5 || plc->plc_type == PLC_SLC || plc->plc_type == PLC_MICROLOGIX
           || plc->plc_type == PLC_LGX_PCCC) {
            parse_pccc_tag(tag_val.value.string_val, plc);
        } else {
            parse_cip_tag(tag_val.value.string_val, plc);
        }
    }

    if(num_tags == 0) {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "You must define at least one tag.\n");
        args_free(&args);
        usage();
        return;
    }

    /* fault injection. */
    if(args_get_int(&args, "dup-conn-id-tries") != 0) {
        log_info("Failing the next %d ForwardOpen requests with a duplicate connection ID.",
                 (int)args_get_int(&args, "dup-conn-id-tries"));
        atomic_store_int32(plc->dup_conn_id_tries, (int32_t)args_get_int(&args, "dup-conn-id-tries"));
    }

    if(args_get_int(&args, "empty_frag") != 0) {
        log_info("Setting empty fragment response count to %d.", (int)args_get_int(&args, "empty_frag"));
        atomic_store_int32(plc->empty_frag_count, (int32_t)args_get_int(&args, "empty_frag"));
    }

    if(args_get_int(&args, "reject_size") != 0) {
        log_info("Setting reject connection size count to %d.", (int)args_get_int(&args, "reject_size"));
        atomic_store_int32(plc->reject_size_count, (int32_t)args_get_int(&args, "reject_size"));
    }

    if(args_get_int(&args, "link_offline") != 0) {
        log_info("Setting link offline count to %d.", (int)args_get_int(&args, "link_offline"));
        atomic_store_int32(plc->link_offline_count, (int32_t)args_get_int(&args, "link_offline"));
    }

    if(args_get_int(&args, "out_of_connections") != 0) {
        log_info("Setting out of connections count to %d.", (int)args_get_int(&args, "out_of_connections"));
        atomic_store_int32(plc->out_of_conn_count, (int32_t)args_get_int(&args, "out_of_connections"));
    }

    if(args_get_int(&args, "max-conn-size") < 0 || args_get_int(&args, "max-conn-size") > 4002) {
        log_error("The largest connection size must be from 0 to 4002 bytes.");
        usage();
    }

    plc->max_conn_size = (uint16_t)args_get_int(&args, "max-conn-size");
    plc->no_large_fo = args_get_bool(&args, "no_large_fo");
    plc->startup_close_ms = args_get_int(&args, "startup-close-ms");
    plc->close_every = (int32_t)args_get_int(&args, "close-every");

    log_info("Setting the size offered with a 0x0109 rejection to %d.", (int)args_get_int(&args, "supported_size"));
    plc->reject_size_supported = (uint16_t)args_get_int(&args, "supported_size");

    if(args_get_int(&args, "no_reply") != 0) {
        log_info("Dropping the responses to the next %d connected CIP requests.", (int)args_get_int(&args, "no_reply"));
        atomic_store_int32(plc->no_reply_count, (int32_t)args_get_int(&args, "no_reply"));
    }

    if(args_get_int(&args, "random-fill") != 0) { fill_random(plc, (uint32_t)args_get_int(&args, "random-fill")); }

    delay_ms = args_get_float(&args, "delay-ms");
    if(!(delay_ms >= 0.0 && delay_ms <= 3600000.0)) {
        log_error("The response delay must be from 0 to 3600000 milliseconds.");
        usage();
    }

    plc->response_delay_us = (int64_t)((delay_ms * 1000.0) + 0.5);

    if(plc->response_delay_us > 0) { log_info("Setting response delay to %" PRId64 " us.", plc->response_delay_us); }

    num_corruptions = args_get_count(&args, "corrupt");
    for(size_t i = 0; i < num_corruptions; i++) {
        args_value_t corrupt_val = args_get_at(&args, "corrupt", i);

        if(!corrupt_val.present || !corrupt_val.value.string_val) { continue; }

        if(!fault_parse(corrupt_val.value.string_val, plc)) {
            /* NOLINTNEXTLINE */
            fprintf(stderr, "Unrecognized --corrupt value \"%s\".\n", corrupt_val.value.string_val);
            args_free(&args);
            usage();
            return;
        }
    }

    /*
     * The string values above point into argv, which outlives this call, so freeing the result
     * bookkeeping here does not invalidate anything kept in plc.
     */
    args_free(&args);
}


/* returns false if the PLC type is not recognized. */
bool set_plc_type(const char *plc_type_str, plc_s *plc, bool *needs_path) {
    if(str_cmp_i(plc_type_str, "ControlLogix") == 0) {
        log_info_always("Selecting ControlLogix simulator.");
        plc->plc_type = PLC_CONTROL_LOGIX;
        plc->path[0] = (uint8_t)0x00; /* filled in later. */
        plc->path[1] = (uint8_t)0x00; /* filled in later. */
        plc->path[2] = (uint8_t)0x20;
        plc->path[3] = (uint8_t)0x02;
        plc->path[4] = (uint8_t)0x24;
        plc->path[5] = (uint8_t)0x01;
        plc->path_len = 6;
        plc->client_to_server_max_packet = 504;
        plc->server_to_client_max_packet = 504;
        *needs_path = true;
    } else if(str_cmp_i(plc_type_str, "LgxPccc") == 0) {
        log_info_always("Selecting PCCC-mapped ControlLogix simulator.");
        plc->plc_type = PLC_LGX_PCCC;
        plc->path[0] = (uint8_t)0x00; /* filled in later. */
        plc->path[1] = (uint8_t)0x00; /* filled in later. */
        plc->path[2] = (uint8_t)0x20;
        plc->path[3] = (uint8_t)0x02;
        plc->path[4] = (uint8_t)0x24;
        plc->path[5] = (uint8_t)0x01;
        plc->path_len = 6;
        /* MAX_CIP_LGX_PCCC_MSG_SIZE in the library's session.c. */
        plc->client_to_server_max_packet = 244;
        plc->server_to_client_max_packet = 244;
        *needs_path = true;
    } else if(str_cmp_i(plc_type_str, "Micro800") == 0) {
        log_info_always("Selecting Micro8xx simulator.");
        plc->plc_type = PLC_MICRO800;
        plc->path[0] = (uint8_t)0x20;
        plc->path[1] = (uint8_t)0x02;
        plc->path[2] = (uint8_t)0x24;
        plc->path[3] = (uint8_t)0x01;
        plc->path_len = 4;
        plc->client_to_server_max_packet = 504;
        plc->server_to_client_max_packet = 504;
        *needs_path = false;
    } else if(str_cmp_i(plc_type_str, "Omron") == 0) {
        log_info_always("Selecting Omron NJ/NX simulator.");
        plc->plc_type = PLC_OMRON;
        plc->path[0] = (uint8_t)0x12;  /* Extended segment, port A */
        plc->path[1] = (uint8_t)0x09;  /* 9 bytes length. */
        plc->path[2] = (uint8_t)0x31;  /* '1' */
        plc->path[3] = (uint8_t)0x32;  /* '2' */
        plc->path[4] = (uint8_t)0x37;  /* '7' */
        plc->path[5] = (uint8_t)0x2e;  /* '.' */
        plc->path[6] = (uint8_t)0x30;  /* '0' */
        plc->path[7] = (uint8_t)0x2e;  /* '.' */
        plc->path[8] = (uint8_t)0x30;  /* '0' */
        plc->path[9] = (uint8_t)0x2e;  /* '.' */
        plc->path[10] = (uint8_t)0x31; /* '1' */
        plc->path[11] = (uint8_t)0x00; /* padding */
        plc->path[12] = (uint8_t)0x20;
        plc->path[13] = (uint8_t)0x02;
        plc->path[14] = (uint8_t)0x24;
        plc->path[15] = (uint8_t)0x01;
        plc->path_len = 16;
        /*
         * Unconnected (UCMM) messages carry up to 502 bytes of CIP, and aphyt reads in chunks that
         * fill that.  This limit covers the whole EIP packet, so add the 24-byte EIP header and the
         * 16 bytes of interface handle, timeout and CPF items.  A Forward Open replaces it.
         */
        plc->client_to_server_max_packet = 24 + 16 + 504;
        plc->server_to_client_max_packet = 24 + 16 + 504;
        *needs_path = false;
    } else if(str_cmp_i(plc_type_str, "PLC/5") == 0) {
        log_info_always("Selecting PLC/5 simulator.");
        plc->plc_type = PLC_PLC5;
        plc->path[0] = (uint8_t)0x20;
        plc->path[1] = (uint8_t)0x02;
        plc->path[2] = (uint8_t)0x24;
        plc->path[3] = (uint8_t)0x01;
        plc->path_len = 4;
        /* 244 bytes of CIP, as the PLC takes; the limit covers the whole EIP packet. */
        plc->client_to_server_max_packet = 24 + 16 + 244;
        plc->server_to_client_max_packet = 24 + 16 + 244;
        *needs_path = false;
    } else if(str_cmp_i(plc_type_str, "SLC500") == 0) {
        log_info_always("Selecting SLC 500 simulator.");
        plc->plc_type = PLC_SLC;
        plc->path[0] = (uint8_t)0x20;
        plc->path[1] = (uint8_t)0x02;
        plc->path[2] = (uint8_t)0x24;
        plc->path[3] = (uint8_t)0x01;
        plc->path_len = 4;
        /* 244 bytes of CIP, as the PLC takes; the limit covers the whole EIP packet. */
        plc->client_to_server_max_packet = 24 + 16 + 244;
        plc->server_to_client_max_packet = 24 + 16 + 244;
        *needs_path = false;
    } else if(str_cmp_i(plc_type_str, "Micrologix") == 0) {
        log_info_always("Selecting Micrologix simulator.");
        plc->plc_type = PLC_MICROLOGIX;
        plc->path[0] = (uint8_t)0x20;
        plc->path[1] = (uint8_t)0x02;
        plc->path[2] = (uint8_t)0x24;
        plc->path[3] = (uint8_t)0x01;
        plc->path_len = 4;
        /* 244 bytes of CIP, as the PLC takes; the limit covers the whole EIP packet. */
        plc->client_to_server_max_packet = 24 + 16 + 244;
        plc->server_to_client_max_packet = 24 + 16 + 244;
        *needs_path = false;
    } else {
        return false;
    }

    return true;
}


void parse_path(const char *path_str, plc_s *plc) {
    int32_t tmp_path[2];

    /* NOLINTNEXTLINE */
    if(str_scanf(path_str, "%" SCNd32 ",%" SCNd32, &tmp_path[0], &tmp_path[1]) == 2) {
        plc->path[0] = (uint8_t)tmp_path[0];
        plc->path[1] = (uint8_t)tmp_path[1];

        log_info("Processed path %d,%d.", plc->path[0], plc->path[1]);
    } else {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Error processing path \"%s\"!  Path must be two numbers separated by a comma.\n", path_str);
        usage();
    }
}


/*
 * PCCC tags are in the format:
 *    <data file>[<size>]
 *
 * Where data file is one of the following:
 *     N7 - 2 byte signed integer.  Requires size.
 *     F8 - 4-byte floating point number.   Requires size.
 *     ST18 - 82-byte string with 2-byte count word.
 *     L19 - 4 byte signed integer.   Requires size.
 *
 * The size field is a single positive integer.
 */

void parse_pccc_tag(const char *tag_str, plc_s *plc) {
    tag_def_s *tag = calloc(1, sizeof(*tag));
    char data_file_name[200] = {0};
    char size_str[200] = {0};
    int32_t num_dims = 0;
    size_t start = 0;
    size_t len = 0;

    log_info("Starting.");

    if(!tag) {
        log_error("Unable to allocate memory for new tag!");
        return;
    }

    /* create the tag data mutex */
    if(mutex_create(&(tag->data_mutex)) != PLCTAG_STATUS_OK) { log_error("Unable to create tag data mutex!"); }

    /* try to match the two parts of a tag definition string. */

    log_info("Match data file.");

    /* first match the data file. */
    start = 0;
    len = strspn(tag_str + start, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789");
    if(!len) {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Unable to parse tag definition string, cannot find tag name in \"%s\"!\n", tag_str);
        usage();
    } else {
        /* copy the string. */
        /* leave room for the terminating nul, str_cmp_i() below needs the string terminated. */
        for(size_t i = 0; i < len && i < sizeof(data_file_name) - 1; i++) { data_file_name[i] = tag_str[start + i]; }

        /* check data file for a match. */
        if(str_cmp_i(data_file_name, "B3") == 0) {
            log_info("Found B3 data file.");
            tag->tag_type = TAG_PCCC_TYPE_BIT;
            tag->elem_size = 2;
            tag->data_file_num = 3;
        } else if(str_cmp_i(data_file_name, "N7") == 0) {
            log_info("Found N7 data file.");
            tag->tag_type = TAG_PCCC_TYPE_INT;
            tag->elem_size = 2;
            tag->data_file_num = 7;
        } else if(str_cmp_i(data_file_name, "F8") == 0) {
            log_info("Found F8 data file.");
            tag->tag_type = TAG_PCCC_TYPE_REAL;
            tag->elem_size = 4;
            tag->data_file_num = 8;
        } else if(str_cmp_i(data_file_name, "ST18") == 0) {
            log_info("Found ST18 data file.");
            tag->tag_type = TAG_PCCC_TYPE_STRING;
            tag->elem_size = TAG_PCCC_SIZE_STRING;
            tag->data_file_num = 18;
        } else if(str_cmp_i(data_file_name, "L19") == 0) {
            log_info("Found L19 data file.");
            tag->tag_type = TAG_PCCC_TYPE_DINT;
            tag->elem_size = 4;
            tag->data_file_num = 19;
        } else {
            /* NOLINTNEXTLINE */
            fprintf(stderr, "Unknown data file %s, unable to create tag!", data_file_name);
            usage();
        }

        start += len;
    }

    /* get the array size delimiter. */
    if(tag_str[start] != '[') {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Unable to parse tag definition string, cannot find starting square bracket after data file in \"%s\"!\n",
                tag_str);
        usage();
    } else {
        start++;
    }

    /* get the size field */
    len = strspn(tag_str + start, "0123456789");
    if(!len) {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Unable to parse tag definition string, cannot match array size in \"%s\"!\n", tag_str);
        usage();
    } else {
        /* copy the string. */
        /* leave room for the terminating nul, str_cmp_i() below needs the string terminated. */
        for(size_t i = 0; i < len && i < sizeof(size_str) - 1; i++) { size_str[i] = tag_str[start + i]; }

        start += len;
    }

    if(tag_str[start] != ']') {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Unable to parse tag definition string, cannot find ending square bracket after size in \"%s\"!\n",
                tag_str);
        usage();
    }

    /* make sure all the dimensions are defaulted to something sane. */
    tag->dimensions[0] = 1;
    tag->dimensions[1] = 1;
    tag->dimensions[2] = 1;

    /* match the size. */
    /* NOLINTNEXTLINE */
    num_dims = str_scanf(size_str, "%zu", &tag->dimensions[0]);
    if(num_dims != 1) {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Unable to parse tag size in \"%s\"!\n", tag_str);
        usage();
    }

    /* check the size. */
    if(tag->dimensions[0] <= 0) {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "The array size must least 1 and may not be negative!\n");
        usage();
    } else {
        tag->elem_count = tag->dimensions[0];
        tag->num_dimensions = 1;
    }

    /* copy the tag name */
    tag->name = strdup(data_file_name);
    if(!tag->name) {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Unable to allocate a copy of the data file \"%s\"!\n", data_file_name);
        exit(1);
    }

    /* allocate the tag data array. */
    log_info("allocating %zu elements of %zu bytes each.", tag->elem_count, tag->elem_size);
    tag->data_size = tag->elem_count * tag->elem_size;
    tag->data = calloc(tag->elem_count, (size_t)tag->elem_size);
    if(!tag->data) {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Unable to allocate tag data buffer!\n");
        free(tag->name);
        exit(1);
    }

    log_info("Processed \"%s\" into tag %s of type %x with dimensions (%zu, %zu, %zu).", tag_str, tag->name, tag->tag_type,
             tag->dimensions[0], tag->dimensions[1], tag->dimensions[2]);

    /* add the tag to the list. */
    tag->next_tag = plc->tags;
    plc->tags = tag;
}


/*
 * CIP tags are in the format:
 *    <name>:<type>[<sizes>]
 *
 * Where name is alphanumeric, starting with an alpha character.
 *
 * Type is one of:
 *     INT - 2-byte signed integer.  Requires array size(s).
 *     DINT - 4-byte signed integer.  Requires array size(s).
 *     LINT - 8-byte signed integer.  Requires array size(s).
 *     REAL - 4-byte floating point number.  Requires array size(s).
 *     LREAL - 8-byte floating point number.  Requires array size(s).
 *     STRING - 82-byte string with 4-byte count word and 2 bytes of padding.
 *
 * Array size field is one or more (up to 3) numbers separated by commas.
 */

void parse_cip_tag(const char *tag_str, plc_s *plc) {
    tag_def_s *tag = calloc(1, sizeof(*tag));
    char tag_name[200] = {0};
    char type_str[200] = {0};
    char dim_str[200] = {0};
    int32_t num_dims = 0;
    size_t start = 0;
    size_t len = 0;

    if(!tag) {
        log_error("Unable to allocate memory for new tag!");
        return;
    }

    /* create the tag data mutex */
    if(mutex_create(&(tag->data_mutex)) != PLCTAG_STATUS_OK) { log_error("Unable to create tag data mutex!"); }


    /* create the tag data mutex */
    if(mutex_create(&(tag->data_mutex)) != PLCTAG_STATUS_OK) { log_error("Unable to create tag data mutex!"); }


    /* try to match the three parts of a tag definition string. */

    /* first match the name. */
    start = 0;
    len = strspn(tag_str + start, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_");
    if(!len) {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Unable to parse tag definition string, cannot find tag name in \"%s\"!\n", tag_str);
        usage();
    } else {
        /* copy the string. */
        /* leave room for the terminating nul, str_cmp_i() below needs the string terminated. */
        for(size_t i = 0; i < len && i < sizeof(tag_name) - 1; i++) { tag_name[i] = tag_str[start + i]; }

        start += len;
    }

    if(tag_str[start] != ':') {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Unable to parse tag definition string, cannot find colon after tag name in \"%s\"!\n", tag_str);
        usage();
    } else {
        start++;
    }

    /* get the type field, which may name a UDT. */
    len = strspn(tag_str + start, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_");
    if(!len) {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Unable to parse tag definition string, cannot match tag type in \"%s\"!\n", tag_str);
        usage();
    } else {
        /* copy the string. */
        /* leave room for the terminating nul, str_cmp_i() below needs the string terminated. */
        for(size_t i = 0; i < len && i < sizeof(type_str) - 1; i++) { type_str[i] = tag_str[start + i]; }

        start += len;
    }

    if(tag_str[start] != '[') {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Unable to parse tag definition string, cannot find starting square bracket after tag type in \"%s\"!\n",
                tag_str);
        usage();
    } else {
        start++;
    }

    /* get the dimension field */
    len = strspn(tag_str + start, "0123456789,.");
    if(!len) {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Unable to parse tag definition string, cannot match dimension in \"%s\"!\n", tag_str);
        usage();
    } else {
        /* copy the string. */
        /* leave room for the terminating nul, str_cmp_i() below needs the string terminated. */
        for(size_t i = 0; i < len && i < sizeof(dim_str) - 1; i++) { dim_str[i] = tag_str[start + i]; }

        start += len;
    }

    if(tag_str[start] != ']') {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Unable to parse tag definition string, cannot find ending square bracket after tag type in \"%s\"!\n",
                tag_str);
        usage();
    }

    /* match the type. */
    if(lookup_atomic_type(type_str, &tag->tag_type, &tag->elem_size)) {
        /* nothing more to do. */
    } else if(str_cmp_i(type_str, "STRING") == 0) {
        /*
         * "STRING" means a different thing on each PLC family, so this needs the PLC type to
         * already be set -- process_args() applies --plc before parsing any tag for that reason.
         */
        switch(plc->plc_type) {
            case PLC_CONTROL_LOGIX:
                /* Logix's STRING is a UDT, sent as an abbreviated struct rather than a type code. */
                tag->tag_type = TAG_CIP_STRUCT_HANDLE_STRING;
                tag->elem_size = TAG_CIP_SIZE_LOGIX_STRING;
                break;

            case PLC_MICRO800:
                /* a real Micro800 packs its strings: see VSHORTSTRING below. */
                tag->tag_type = TAG_CIP_TYPE_SHORT_STRING;
                tag->elem_size = 0;
                tag->variable_elements = true;
                tag->count_word_bytes = TAG_CIP_SHORT_STRING_COUNT_WORD_BYTES;
                break;

            default:
                /* Omron and anything else: the original CIP STRING. */
                tag->tag_type = TAG_CIP_TYPE_STRING;
                tag->elem_size = TAG_CIP_STRING_COUNT_WORD_BYTES + TAG_OMRON_STRING_CAPACITY;
                break;
        }
    } else if(str_cmp_i(type_str, "VSHORTSTRING") == 0) {
        /*
         * A CIP SHORT_STRING packed at its actual length: a one-byte count and exactly that
         * many characters, with no terminator and no padding out to a capacity.  This is what
         * a real Micro800 returns, and what STRING above gives on a Micro800.
         */
        tag->tag_type = TAG_CIP_TYPE_SHORT_STRING;
        tag->elem_size = 0;
        tag->variable_elements = true;
        tag->count_word_bytes = TAG_CIP_SHORT_STRING_COUNT_WORD_BYTES;
    } else {
        for(tag->udt = plc->udts; tag->udt; tag->udt = tag->udt->next_udt) {
            if(str_cmp_i(type_str, tag->udt->name) == 0) { break; }
        }

        if(!tag->udt) {
            /* NOLINTNEXTLINE */
            fprintf(stderr, "Unsupported tag type \"%s\"!", type_str);
            usage();
        }

        tag->tag_type = TAG_CIP_TYPE_STRUCT;
        tag->elem_size = tag->udt->size;
    }

    /* build the encoded type as it will appear on the wire. */
    if(tag->udt) {
        /* an Omron structure goes out as an abbreviated struct carrying the UDT's CRC. */
        tag->type_info[0] = TAG_CIP_TYPE_ABBREV_STRUCT;
        tag->type_info[1] = 2;
        tag->type_info[2] = (uint8_t)(tag->udt->crc & 0xFF);
        tag->type_info[3] = (uint8_t)((tag->udt->crc >> 8) & 0xFF);
        tag->type_info_size = 4;
    } else if(tag->tag_type == TAG_CIP_STRUCT_HANDLE_STRING) {
        tag->type_info[0] = TAG_CIP_TYPE_ABBREV_STRUCT;
        tag->type_info[1] = 2; /* two bytes of struct handle follow. */
        tag->type_info[2] = (uint8_t)(TAG_CIP_STRUCT_HANDLE_STRING & 0xFF);
        tag->type_info[3] = (uint8_t)((TAG_CIP_STRUCT_HANDLE_STRING >> 8) & 0xFF);
        tag->type_info_size = 4;
    } else {
        tag->type_info[0] = (uint8_t)(tag->tag_type & 0xFF);
        tag->type_info[1] = 0; /* pad */
        tag->type_info_size = 2;
    }

    /* match the dimensions. */
    tag->dimensions[0] = 0;
    tag->dimensions[1] = 0;
    tag->dimensions[2] = 0;

    /* NOLINTNEXTLINE */
    num_dims = parse_dimensions(dim_str, plc, tag);
    if(num_dims < 1 || num_dims > 3) {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Tag dimensions must have at least one dimension non-zero and no more than three dimensions.");
        usage();
    }

    /* check the dimensions. */
    if(tag->dimensions[0] <= 0) {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "The first tag dimension must be at least 1 and may not be negative!\n");
        usage();
    } else {
        tag->elem_count = tag->dimensions[0];
        tag->num_dimensions = 1;
    }

    if(tag->dimensions[1] > 0) {
        tag->elem_count *= tag->dimensions[1];
        tag->num_dimensions = 2;
    } else {
        tag->dimensions[1] = 1;
    }

    if(tag->dimensions[2] > 0) {
        tag->elem_count *= tag->dimensions[2];
        tag->num_dimensions = 3;
    } else {
        tag->dimensions[2] = 1;
    }

    /*
     * A Rockwell BOOL[N] is an array of DWORD (0xD3) with 32 BOOLs in each, and it is listed and
     * indexed that way (1756-PM020; Micro800 assumed the same).  It has one dimension.  An
     * Omron BOOL[N] is type 0xC1 with the bits packed.  NAME:BOOL[1] stays a scalar BOOL, which
     * takes two bytes on an Omron; BOOL[1..1] is an array there.
     */
    if(tag->tag_type == TAG_CIP_TYPE_BOOL && plc->plc_type == PLC_OMRON) { tag->elem_size = 2; }

    if(tag->tag_type == TAG_CIP_TYPE_BOOL && !omron_is_scalar(tag)) {
        if(plc->plc_type == PLC_CONTROL_LOGIX || plc->plc_type == PLC_MICRO800) {
            if(tag->num_dimensions > 1) {
                /* NOLINTNEXTLINE */
                fprintf(stderr, "The BOOL array \"%s\" must have one dimension!\n", tag_name);
                usage();
            }

            tag->dimensions[0] = (tag->dimensions[0] + 31) / 32;
            tag->elem_count = tag->dimensions[0];
            tag->tag_type = TAG_CIP_TYPE_DWORD;
            tag->elem_size = 4;
            tag->type_info[0] = (uint8_t)(TAG_CIP_TYPE_DWORD & 0xFF);
        } else if(plc->plc_type == PLC_OMRON) {
            tag->packed_bits = true;
        }
    }

    /* copy the tag name */
    tag->name = strdup(tag_name);
    if(!tag->name) {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Unable to allocate a copy of the tag name \"%s\"!\n", tag_name);
        exit(1);
    }

    /* allocate the tag data array. */
    if(tag->variable_elements) {
        /*
         * Seed each element with a string of a different length, so the array genuinely has no
         * stride and a client that assumes one reads the wrong bytes.  Element i holds i+1
         * copies of 'a'+i: short, deterministic and easy to assert against.
         */
        size_t offset = 0;

        tag->data_size = 0;
        for(size_t i = 0; i < tag->elem_count; i++) { tag->data_size += tag->count_word_bytes + i + 1; }

        tag->data = calloc(tag->data_size, 1);
        if(!tag->data) {
            /* NOLINTNEXTLINE */
            fprintf(stderr, "Unable to allocate tag data buffer!\n");
            free(tag->name);
            exit(1);
        }

        for(size_t i = 0; i < tag->elem_count; i++) {
            size_t len = i + 1;

            tag->data[offset] = (uint8_t)(len & 0xFF);
            if(tag->count_word_bytes == 2) { tag->data[offset + 1] = (uint8_t)((len >> 8) & 0xFF); }
            offset += tag->count_word_bytes;

            for(size_t j = 0; j < len; j++) { tag->data[offset + j] = (uint8_t)('a' + (i % 26)); }

            offset += len;
        }

        log_info("allocated %zu bytes for %zu variable-length string elements.", tag->data_size, tag->elem_count);
    } else {
        log_info("allocating %zu elements of %zu bytes each.", tag->elem_count, tag->elem_size);
        tag->data_size = tag->elem_count * tag->elem_size;
        tag->data = calloc(tag->elem_count, (size_t)tag->elem_size);
        if(!tag->data) {
            /* NOLINTNEXTLINE */
            fprintf(stderr, "Unable to allocate tag data buffer!\n");
            free(tag->name);
            exit(1);
        }

        /* ponytail: the buffer keeps two bytes per BOOL; only the packed size is ever used. */
        if(tag->packed_bits) { tag->data_size = ((tag->elem_count + 15) / 16) * 2; }
    }

    log_info("Processed \"%s\" into tag %s of type %x with dimensions (%zu, %zu, %zu).", tag_str, tag->name, tag->tag_type,
             tag->dimensions[0], tag->dimensions[1], tag->dimensions[2]);

    /* add the tag to the list. */
    tag->next_tag = plc->tags;
    plc->tags = tag;
}


/*
 * Up to three dimensions, each a number of elements or, for an Omron, FIRST..LAST index.  Returns
 * how many there are, or 0 if the text is not that.
 */
int parse_dimensions(const char *dim_str, plc_s *plc, tag_def_s *tag) {
    int num_dims = 0;

    for(;;) {
        char *end = NULL;
        unsigned long value = strtoul(dim_str, &end, 10);

        if(end == dim_str || num_dims == 3) { return 0; }

        tag->dimensions[num_dims] = (size_t)value;

        if(strncmp(end, "..", 2) == 0) {
            unsigned long last = 0;

            dim_str = end + 2;
            last = strtoul(dim_str, &end, 10);

            if(end == dim_str || last < value || plc->plc_type != PLC_OMRON) { return 0; }

            tag->first_indexes[num_dims] = (uint32_t)value;
            tag->dimensions[num_dims] = (size_t)(last - value) + 1;
        }

        num_dims++;

        if(*end == 0) { return num_dims; }
        if(*end != ',') { return 0; }

        dim_str = end + 1;
    }
}


/* the fixed-size CIP types a tag or UDT member can have. */
bool lookup_atomic_type(const char *type_str, tag_type_t *type, size_t *size) {
    static const struct {
        const char *name;
        tag_type_t type;
        size_t size;
    } atomic_types[] = {
        {"SINT", TAG_CIP_TYPE_SINT, 1},
        {"INT", TAG_CIP_TYPE_INT, 2},
        {"DINT", TAG_CIP_TYPE_DINT, 4},
        {"LINT", TAG_CIP_TYPE_LINT, 8},
        {"REAL", TAG_CIP_TYPE_REAL, 4},
        {"LREAL", TAG_CIP_TYPE_LREAL, 8},
        {"BOOL", TAG_CIP_TYPE_BOOL, 1},
        {"USINT", TAG_CIP_TYPE_USINT, 1},
        {"UINT", TAG_CIP_TYPE_UINT, 2},
        {"UDINT", TAG_CIP_TYPE_UDINT, 4},
        {"ULINT", TAG_CIP_TYPE_ULINT, 8},
        {"BYTE", TAG_CIP_TYPE_BYTE, 1},
        {"WORD", TAG_CIP_TYPE_WORD, 2},
        {"DWORD", TAG_CIP_TYPE_DWORD, 4},
        {"LWORD", TAG_CIP_TYPE_LWORD, 8},
        /* Omron's own */
        {"ENUM", TAG_OMRON_TYPE_ENUM, 4},
        {"DATE", TAG_OMRON_TYPE_DATE, 8},
        {"TIME", TAG_OMRON_TYPE_TIME, 8},
        {"DATE_AND_TIME", TAG_OMRON_TYPE_DATE_AND_TIME, 8},
        {"TIME_OF_DAY", TAG_OMRON_TYPE_TIME_OF_DAY, 8},
    };

    for(size_t i = 0; i < sizeof(atomic_types) / sizeof(atomic_types[0]); i++) {
        if(str_cmp_i(type_str, atomic_types[i].name) == 0) {
            *type = atomic_types[i].type;
            *size = atomic_types[i].size;
            return true;
        }
    }

    return false;
}


/*
 * Omron UDTs are in the format:
 *    <name>:<member>:<type>,<member>:<type>...
 *
 * Members are atomic types laid out at their natural alignment, and the UDT's size is rounded
 * up to its widest member, which is how aphyt unpacks them.  A BOOL member takes two bytes, as
 * it does on an Omron.
 */
void parse_udt(const char *udt_str, plc_s *plc) {
    udt_def_s *udt = calloc(1, sizeof(*udt));
    char *copy = strdup(udt_str);
    char *member_list = NULL;
    char *member = NULL;
    char *next_member = NULL;
    size_t align = 1;

    if(!udt || !copy) {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "Unable to allocate memory for UDT \"%s\"!\n", udt_str);
        exit(1);
    }

    member_list = strchr(copy, ':');
    if(!member_list || member_list == copy) {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "UDT definition \"%s\" must be <name>:<member>:<type>,...!\n", udt_str);
        usage();
    }

    *member_list = 0;
    member_list++;
    udt->name = strdup(copy);

    for(member = member_list; member; member = next_member) {
        char *type_str = NULL;
        char *count_str = NULL;
        size_t count = 1;
        udt_member_s *m = &udt->members[udt->num_members];

        next_member = strchr(member, ',');
        if(next_member) { *next_member++ = 0; }

        type_str = strchr(member, ':');

        if(!type_str || type_str == member || udt->num_members >= UDT_MAX_MEMBERS) {
            /* NOLINTNEXTLINE */
            fprintf(stderr, "Bad member \"%s\" in UDT \"%s\", or more than %d members!\n", member, udt_str, UDT_MAX_MEMBERS);
            usage();
        }

        *type_str = 0;
        type_str++;

        count_str = strchr(type_str, '[');
        if(count_str) {
            *count_str++ = 0;
            count = (size_t)strtoul(count_str, NULL, 10);
        }

        if(count < 1 || count > UINT16_MAX || (count_str && plc->plc_type == PLC_OMRON)) {
            /* NOLINTNEXTLINE */
            fprintf(stderr, "Bad array size in UDT \"%s\", or an array in an Omron UDT!\n", udt_str);
            usage();
        }

        if(!lookup_atomic_type(type_str, &m->type, &m->size)) {
            /* NOLINTNEXTLINE */
            fprintf(stderr, "UDT member type \"%s\" must be an atomic type!\n", type_str);
            usage();
        }

        if(m->type == TAG_CIP_TYPE_BOOL) { m->size = 2; }

        m->name = strdup(member);
        m->offset = (udt->size + m->size - 1) / m->size * m->size;
        if(m->size > align) { align = m->size; }
        m->size *= count;
        udt->size = m->offset + m->size;

        udt->num_members++;
    }

    if(udt->num_members == 0) {
        /* NOLINTNEXTLINE */
        fprintf(stderr, "UDT \"%s\" has no members!\n", udt_str);
        usage();
    }

    udt->size = (udt->size + align - 1) / align * align;
    udt->crc = udt_crc(udt);
    udt->vto_id = plc->max_vto_id + 1;
    plc->max_vto_id = udt->vto_id + (uint32_t)udt->num_members;

    free(copy);

    log_info("Processed UDT %s: %zu members, %zu bytes, CRC %04x, type instance %u.", udt->name, udt->num_members, udt->size,
             udt->crc, udt->vto_id);

    udt->next_udt = plc->udts;
    plc->udts = udt;
}


/*
 * Omron's CRC is over the type definition and its algorithm is not public, so any stable hash
 * of the definition stands in: a client only echoes it back.  FNV-1a folded to 16 bits.
 */
uint16_t udt_crc(udt_def_s *udt) {
    uint32_t hash = 2166136261u;

    for(size_t i = 0; i < udt->num_members; i++) {
        for(const char *c = udt->members[i].name; *c; c++) { hash = (hash ^ (uint8_t)*c) * 16777619u; }
        hash = (hash ^ (uint8_t)(udt->members[i].type & 0xFF)) * 16777619u;
    }

    return (uint16_t)((hash >> 16) ^ (hash & 0xFFFF));
}


/*
 * Process each request.  Dispatch to the correct
 * request type handler.
 */

byte_slice_t request_handler(byte_slice_t input, byte_slice_t output, byte_slice_t *reply, void *plc_arg) {
    /*
     * Remember that we get a copy of the plc_arg/context contents. So values are frozen
     * in time, but references are to a shared resource and must be mutex'ed.
     */
    plc_s *plc = (plc_s *)plc_arg;
    byte_slice_t packet = {0};
    byte_slice_t rest = {0};
    uint16_t eip_command = 0;
    uint16_t eip_len = 0;
    uint8_t cip_service = 0;
    byte_slice_t resp = {0};

    byte_slice_cut(output, 0, reply, NULL);

    /* no whole packet yet: use nothing. */
    if(byte_slice_len(input) < EIP_HEADER_SIZE) { return input; }

    byte_slice_read_u16_le(byte_slice_read_u16_le(input, &eip_command), &eip_len);

    rest = byte_slice_take(input, EIP_HEADER_SIZE + eip_len, &packet);
    if(byte_slice_has_error(rest)) { return input; }

    /*
     * --close-every: drop the connection before the request is acted on.  A data request is a
     * connected send, or an unconnected send carrying an Unconnected Send: the CIP service is the
     * first byte after the CPF prefix and its two item headers, 16 bytes past the EIP header.
     */
    byte_slice_read_u8(byte_slice_skip(packet, EIP_HEADER_SIZE + 16), &cip_service);

    if(plc->close_every > 0
       && (eip_command == EIP_CONNECTED_SEND || (eip_command == EIP_UNCONNECTED_SEND && cip_service == CIP_SRV_UNCONNECTED_SEND))) {
        int32_t seen = atomic_inc_int32(plc->requests_seen);

        if(seen % plc->close_every == 0) {
            log_info("Fault: closing the connection unanswered on request %d.", (int)seen);
            return byte_slice_fail(rest, PLCTAG_ERR_CLOSE);
        }
    }

    resp = eip_dispatch_request(packet, output, plc);

    /* PLCTAG_ERR_CLOSE after UnregisterSession: close. */
    if(byte_slice_has_error(resp)) { return byte_slice_fail(rest, byte_slice_get_error(resp)); }

    /* if there is a response delay requested, then wait a bit. */
    if(plc->response_delay_us > 0) {
        atomic_add_int64(plc->delay_applied_us, util_sleep_us(plc->response_delay_us));
        atomic_add_int64(plc->delay_count, 1);
    }

    /*
     * --no_reply: use the packet and send nothing, which leaves the connection open and the
     * client waiting.
     *
     * Connected sends only.  Session registration and ForwardOpen both arrive as
     * unconnected sends, and swallowing one of those wedges the client before it has
     * a connection to read over -- which it recovers from by retrying, so it proves
     * nothing.  The target is a read on an established connection.
     */
    if(eip_command == EIP_CONNECTED_SEND && atomic_dec_int32(plc->no_reply_count) > 0) {
        log_info("Dropping the response to this request.");
    } else {
        *reply = resp;
    }

    return rest;
}


/*
 * --random-fill: every numeric tag starts with pseudo-random bytes from the seed, so a test
 * that reads before it writes cannot pass by expecting zeros.  Strings and structures keep
 * their zeros, because a random length word is not something a PLC would hold.
 */
void fill_random(plc_s *plc, uint32_t seed) {
    uint32_t state = seed;

    log_info("Filling the numeric tags with pseudo-random bytes from seed %u.", (unsigned int)seed);

    for(tag_def_s *tag = plc->tags; tag; tag = tag->next_tag) {
        size_t size = tag->elem_count * tag->elem_size;

        if(tag->variable_elements || tag->udt || tag->tag_type == TAG_CIP_TYPE_STRING || tag->tag_type == TAG_CIP_TYPE_SHORT_STRING
           || tag->tag_type == TAG_CIP_STRUCT_HANDLE_STRING || tag->tag_type == TAG_CIP_TYPE_STRUCT
           || tag->tag_type == TAG_PCCC_TYPE_STRING) {
            continue;
        }

        for(size_t i = 0; i < size; i++) {
            /* xorshift32; the seed is never 0 here, so neither is the state. */
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            tag->data[i] = (uint8_t)state;
        }
    }
}
