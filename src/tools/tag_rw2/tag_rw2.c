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


#include "compat_utils.h"
#include <ctype.h>
#include <inttypes.h>
#include <libplctag/lib/libplctag.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef enum {
    TYPE_BIT,
    TYPE_I8,
    TYPE_U8,
    TYPE_I16,
    TYPE_U16,
    TYPE_I32,
    TYPE_U32,
    TYPE_I64,
    TYPE_U64,
    TYPE_F32,
    TYPE_F64,
    TYPE_STRING,
    TYPE_META,
    TYPE_RAW,
    TYPE_IDENTITY,
    TYPE_TEXT
} element_type_t;

struct run_args {
    char *tag_string;
    int32_t tag;
    int timeout;
    int debug;
    int element_type;
    int write_val_count;
    union {
        int8_t *i8;
        uint8_t *u8;
        int16_t *i16;
        uint16_t *u16;
        int32_t *i32;
        uint32_t *u32;
        int64_t *i64;
        uint64_t *u64;
        float *f32;
        double *f64;
        char **string;
        void *dummy;
    } write_vals;

    /*
     * --check=N asserts the value read back after the write.  Without it a bit write is
     * only checked for a non-error return, which is not enough: a masked write can be
     * accepted and still change the wrong bit.  -1 means no check was asked for.
     */
    int check_val;

    /*
     * --check with no value asserts that every value read back after the write matches what
     * --write asked for, for any type.  Without it a write is only checked for a non-error
     * return, so a device that accepted the write and stored something else, or stored it at
     * the wrong offset, still passes.
     */
    bool check_written;
};

#define REQUIRED_VERSION 2, 2, 1
#define DEFAULT_TIMEOUT (5000)


static void usage(void);
static void parse_args(int argc, char **argv, struct run_args *args);
static void parse_type(char *type_str, struct run_args *args);
static void parse_write_vals(char *write_vals, struct run_args *args);
static uint64_t read_int(struct run_args *args, const char *str, int32_t bits, bool is_signed);
static bool parse_int(const char *str, int32_t bits, bool is_signed, uint64_t *val);
static void dump_values(struct run_args *args);
static void dump_text(struct run_args *args);
static void cleanup(struct run_args *args);
static void update_values(struct run_args *args);
static int verify_values(struct run_args *args);


int main(int argc, char **argv) {
    int rc = PLCTAG_STATUS_OK;
    struct run_args args;

    /* zero out all the bytes of args. */
    // NOLINTNEXTLINE
    memset(&args, 0, sizeof(args));

    /* zero is a legal value to check for, so "no check" cannot be zero. */
    args.check_val = -1;

    /* make sure we have the required library version */
    if(plc_tag_check_lib_version(REQUIRED_VERSION) != PLCTAG_STATUS_OK) {
        printf("Library version %d.%d.%d requested, but linked library version is not compatible!\n", REQUIRED_VERSION);
        exit(1);
    }

    /* output the version we are using. */
    fprintf(stderr, "Library version %d.%d.%d.\n", plc_tag_get_int_attribute(0, "version_major", 0),
           plc_tag_get_int_attribute(0, "version_minor", 0), plc_tag_get_int_attribute(0, "version_patch", 0));

    /* parse the argument list. */
    parse_args(argc, argv, &args);

    /* set the debug level if it was set in the command line parameters. */
    if(args.debug > 0) { plc_tag_set_debug_level(args.debug); }

    /* set up a scope to fake local exceptions. */
    do {
        args.tag = plc_tag_create(args.tag_string, args.timeout);
        if(plc_tag_status(args.tag) != PLCTAG_STATUS_OK) {
            printf("ERROR: Error creating tag %s!\n", plc_tag_decode_error(args.tag));
            rc = args.tag;
            break;
        }

        /* start with a read. */
        if(args.element_type != TYPE_RAW && args.element_type != TYPE_IDENTITY) {
            rc = plc_tag_read(args.tag, args.timeout);
            if(rc != PLCTAG_STATUS_OK) {
                printf("ERROR: Error returned while trying to read tag %s!\n", plc_tag_decode_error(rc));
                break;
            }

            /* dump out the tag values. */
            dump_values(&args);
        } else if(args.element_type == TYPE_IDENTITY) {
            /* For identity tags, we need to read them. */
            rc = plc_tag_read(args.tag, args.timeout);
            if(rc != PLCTAG_STATUS_OK) {
                printf("ERROR: Error returned while trying to read identity tag %s!\n", plc_tag_decode_error(rc));
                break;
            }

            /* dump out the identity information. */
            dump_values(&args);
        }

        /* is there something to write? */
        if(args.write_val_count > 0) {
            if(args.element_type == TYPE_RAW) {
                rc = plc_tag_set_size(args.tag, args.write_val_count);
                if(rc != PLCTAG_STATUS_OK) {
                    printf("ERROR: Error returned while trying to set tag size %s!\n", plc_tag_decode_error(rc));
                    break;
                }
            }

            update_values(&args);

            rc = plc_tag_write(args.tag, args.timeout);
            if(rc != PLCTAG_STATUS_OK) {
                printf("ERROR: Error returned while trying to write tag %s!\n", plc_tag_decode_error(rc));
                break;
            }

            if(args.element_type != TYPE_RAW) {
                printf("New values written to tag.\n");

                /* read it back in and dump the values. */
                rc = plc_tag_read(args.tag, args.timeout);
                if(rc != PLCTAG_STATUS_OK) {
                    printf("ERROR: Error returned while trying to read tag %s!\n", plc_tag_decode_error(rc));
                    break;
                }
            }

            /* dump out the tag values. */
            dump_values(&args);
        }

        if(args.check_val >= 0) {
            int actual = 0;

            if(args.element_type != TYPE_BIT) {
                printf("ERROR: --check=<bit> is only supported for --type=bit!  Use --check with no value.\n");
                rc = 1;
                break;
            }

            actual = plc_tag_get_bit(args.tag, 0);

            if(actual != args.check_val) {
                printf("ERROR: expected bit value %d but read back %d!\n", args.check_val, actual);
                rc = 1;
                break;
            }

            printf("Checked: bit value is %d as expected.\n", args.check_val);
        }

        if(args.check_written) {
            if(args.write_val_count <= 0) {
                printf("ERROR: --check needs --write to have something to compare against!\n");
                rc = 1;
                break;
            }

            rc = verify_values(&args);
            if(rc != PLCTAG_STATUS_OK) { break; }
        }
    } while(0);

    cleanup(&args);

    return rc;
}


void usage(void) {
    printf(
        "Usage:\n "
        "tag_rw2 --type=<type> --tag=<tag string> [--write=<vals>] [--check[=<bit>]] [--timeout=<timeout>] "
        "[--debug=<debug>] \n"
        "\n"
        "  <type>    - type is one of 'bit', 'uint8', 'sint8', 'uint16', 'sint16', \n "
        "              'uint32', 'sint32', 'real32', 'real64', 'string', 'metadata', \n"
        "              'raw', 'identity', or 'text'.  The type is the type of the data to be \n"
        "              read/written to the named tag.  The types starting with 'u' are \n"
        "              unsigned and with 's' are signed.  For floating point, use \n"
        "              'real32' or 'real64'.  The 'metadata' type returns information \n"
        "              about the raw (device) tag type data, the size of a single element \n"
        "              and the number of elements that were requested, not the actual size \n"
        "              of the tag in the device!  The 'identity' type is used with CIP \n"
        "              identity tags (@identity) on generic CIP devices to display device \n"
        "              information.  The 'text' type prints the tag's data as plain text: \n"
        "              the JSON from a tag with data_format=json, such as @tags, or the \n"
        "              strings of a string tag, one per line.  It is read only.\n"
        "\n"
        "  <tag string> - The path to the device containing the named data.  This value may need to\n"
        "              be quoted.   Use double quotes on Windows and single quotes on Unix-like systems.\n"
        "\n"
        "  <vals>    - The value(s) to write.  Must be formatted appropriately\n"
        "              for the data type.  Multiple values are comma separated. Optional.\n"
        "              Whole numbers are hexadecimal if they start with 0x, and decimal if not,\n"
        "              for 'raw' too.\n"
        "\n"
        "  --check   - With no value, assert that every value read back after the write matches\n"
        "              what --write asked for, and exit non-zero if any does not.  Works for\n"
        "              every type but 'raw' and 'identity'.  A string too long for the tag is an\n"
        "              error, and nothing is written.  Requires --write.  Optional.\n"
        "\n"
        "  <bit>     - Assert that the bit reads back as this value, 0 or 1, and exit non-zero if\n"
        "              it does not.  Only valid with --type=bit.  Optional.\n"
        "\n"
        "  <timeout> - Set the timeout to this number of milliseconds.  Default is 5000.  Optional.\n"
        "\n"
        "  <debug>   - Set the debug level.   Values 1-5.\n"
        "              1 - output debug info only on fatal errors.\n"
        "              2 - output debug info for warnings and errors.\n"
        "              3 - output debug info for informative messages, warnings and errors.\n"
        "              4 - output debug info for detailed status messages, informative messages, warnings and errors.\n"
        "              5 - turn on all debugging output.  Not recommended.\n"
        "              This field is optional.\n"
        "\n"
        "Example: tag_rw2 --type=uint32 '--tag=protocol=ab_eip&gateway=10.206.1.39&path=1,0&cpu=ControlLogix&elem_count=2&name=pcomm_test_dint_array' --debug=4 --write=12,34 --timeout=1000\n"
        "Note: Use double quotes \"\" for the attribute string in Windows.\n");

    exit(1);
}


void parse_args(int argc, char **argv, struct run_args *args) {
    int i = 0;
    bool has_type = false;
    bool has_tag = false;
    bool has_debug = false;
    bool has_timeout = false;
    bool has_write_vals = false;
    char *write_vals = NULL;

    /* argv[0] is the tag_rw2 command itself. */
    for(i = 1; i < argc; i++) {

        /* DEBUG */
        fprintf(stderr, "Processing argument %d \"%s\".\n", i, argv[i]);

        if(strncmp(argv[i], "--type=", 7) == 0) {
            /* type argument. */

            if(has_type) {
                printf("ERROR: The type argument can only appear once!\n");
                cleanup(args);
                usage();
            }

            has_type = true;

            parse_type(&(argv[i][7]), args);
        } else if(strncmp(argv[i], "--tag=", 6) == 0) {
            if(has_tag) {
                printf("ERROR: Only one tag argument may be present!\n");
                cleanup(args);
                usage();
            }

            args->tag_string = &(argv[i][6]);

            has_tag = true;
        } else if(strncmp(argv[i], "--debug=", 8) == 0) {
            if(has_debug) {
                printf("ERROR: Only one debug argument may be present!\n");
                cleanup(args);
                usage();
            }

            args->debug = atoi(&(argv[i][8]));

            has_debug = true;
        } else if(strncmp(argv[i], "--timeout=", 10) == 0) {
            if(has_timeout) {
                printf("ERROR: Only one timeout argument may be present!\n");
                cleanup(args);
                usage();
            }

            args->timeout = atoi(&(argv[i][10]));

            if(args->timeout <= 0) {
                printf("ERROR: timeout value must be greater than zero and is in milliseconds!\n");
                cleanup(args);
                usage();
            }

            has_timeout = true;
        } else if(strcmp(argv[i], "--check") == 0) {
            args->check_written = true;

            printf("Will check that the values read back match the values written.\n");
        } else if(strncmp(argv[i], "--check=", 8) == 0) {
            args->check_val = atoi(&(argv[i][8]));

            if(args->check_val < 0 || args->check_val > 1) {
                printf("ERROR: --check requires a bit value of 0 or 1!\n");
                cleanup(args);
                usage();
            }

            printf("Will check that the bit reads back as %d.\n", args->check_val);
        } else if(strncmp(argv[i], "--write=", 8) == 0) {
            if(has_write_vals) {
                printf("ERROR: Only one write value(s) argument may be present!\n");
                cleanup(args);
                usage();
            }

            write_vals = &(argv[i][8]);

            has_write_vals = true;
        } else {
            printf("Warning: Unknown argument \"%s\"!\n", argv[i]);
        }
    }

    /* check the args we got. */
    if(!has_tag) {
        printf("ERROR: you must have a tag argument!\n");
        cleanup(args);
        usage();
    }

    if(!has_type) {
        printf("ERROR: you must have a type argument!\n");
        cleanup(args);
        usage();
    }

    if(!has_debug) { args->debug = 0; }

    if(!has_timeout) { args->timeout = DEFAULT_TIMEOUT; }

    /* handle any write arguments */
    if(has_write_vals) {
        parse_write_vals(write_vals, args);
    } else {
        args->write_val_count = 0;
    }

    /* double check the types.  Bits can _not_ be arrays. */
    if(args->element_type == TYPE_BIT && args->write_val_count > 1) {
        printf("ERROR: You may not treat a bit tag as an array!\n");
        cleanup(args);
        usage();
    }
}


void parse_type(char *type_str, struct run_args *args) {
    if(compat_strcasecmp(type_str, "bit") == 0) {
        args->element_type = TYPE_BIT;
    } else if(compat_strcasecmp(type_str, "sint8") == 0) {
        args->element_type = TYPE_I8;
    } else if(compat_strcasecmp(type_str, "uint8") == 0) {
        args->element_type = TYPE_U8;
    } else if(compat_strcasecmp(type_str, "sint16") == 0) {
        args->element_type = TYPE_I16;
    } else if(compat_strcasecmp(type_str, "uint16") == 0) {
        args->element_type = TYPE_U16;
    } else if(compat_strcasecmp(type_str, "sint32") == 0) {
        args->element_type = TYPE_I32;
    } else if(compat_strcasecmp(type_str, "uint32") == 0) {
        args->element_type = TYPE_U32;
    } else if(compat_strcasecmp(type_str, "sint64") == 0) {
        args->element_type = TYPE_I64;
    } else if(compat_strcasecmp(type_str, "uint64") == 0) {
        args->element_type = TYPE_U64;
    } else if(compat_strcasecmp(type_str, "real32") == 0) {
        args->element_type = TYPE_F32;
    } else if(compat_strcasecmp(type_str, "real64") == 0) {
        args->element_type = TYPE_F64;
    } else if(compat_strcasecmp(type_str, "string") == 0) {

        /* DEBUG */
        printf("Setting type to TYPE_STRING.\n");

        args->element_type = TYPE_STRING;
    } else if(compat_strcasecmp(type_str, "metadata") == 0) {
        args->element_type = TYPE_META;
    } else if(compat_strcasecmp(type_str, "raw") == 0) {
        args->element_type = TYPE_RAW;
    } else if(compat_strcasecmp(type_str, "identity") == 0) {
        args->element_type = TYPE_IDENTITY;
    } else if(compat_strcasecmp(type_str, "text") == 0) {
        args->element_type = TYPE_TEXT;
    } else {
        printf("ERROR: Unknown type %s!\n", type_str);
        cleanup(args);
        usage();
    }
}


void parse_write_vals(char *write_vals, struct run_args *args) {
    int num_vals = 0;
    int len = 0;
    int val_start = -1;
    int elem_index = 0;
    char *tmp_vals = NULL;
    char **fields = NULL;

    /* check the value string */
    if(!write_vals || strlen(write_vals) == 0) {
        printf("ERROR: String of values to write must not be zero-length!\n");
        cleanup(args);
        usage();
    }

    tmp_vals = compat_strdup(write_vals);
    if(!tmp_vals) {
        printf("ERROR: Unable to copy write value(s) string!\n");
        cleanup(args);
        exit(1);
    }

    /*
     * count the number of elements. At the same time, zero terminate
     * each value string.
     */
    len = (int)(unsigned int)strlen(tmp_vals);
    num_vals = 1; /* there is one to start, then a comma before all the others. */
    val_start = -1;
    for(int i = 0; i < len; i++) {
        if(tmp_vals[i] == ',') {
            num_vals++;
            tmp_vals[i] = 0; /* terminate that value string */
        } else {
            /* see if we have noted the first part of the string. */
            if(val_start == -1) { val_start = i; }
        }
    }

    /* DEBUG */
    printf("Number of write args %d.\n", num_vals);

    args->write_val_count = num_vals;

    /*
     * Point at each value in turn.  The commas above were overwritten with terminators, so the
     * values are now consecutive strings in tmp_vals and an empty one is just a leading
     * terminator.  Walking them by index this way is what makes "1,,3" put a value in slot 2
     * rather than slot 1 -- the old scan skipped empty values entirely, which both shifted
     * every later value down and left the tail of the array as the NULLs calloc() supplied.
     */
    fields = calloc((size_t)(unsigned int)num_vals, sizeof(char *));
    if(!fields) {
        printf("ERROR: Unable to allocate the write value index!\n");
        free(tmp_vals);
        cleanup(args);
        exit(1);
    }

    {
        int field_start = 0;

        for(int i = 0; i < num_vals; i++) {
            fields[i] = &tmp_vals[field_start];
            field_start += (int)(unsigned int)strlen(fields[i]) + 1;
        }
    }

    /* now that we know the number of arguments, we can process them. */
    switch(args->element_type) {
        case TYPE_BIT:
        case TYPE_RAW:
        case TYPE_U8:
            args->write_vals.u8 = calloc((size_t)(unsigned int)args->write_val_count, sizeof(uint8_t));
            if(!args->write_vals.u8) {
                printf("ERROR: Unable to allocate value array for write values!");
                cleanup(args);
                exit(1);
            }

            for(elem_index = 0; elem_index < num_vals; elem_index++) {
                args->write_vals.u8[elem_index] = (uint8_t)read_int(args, fields[elem_index], 8, false);
            }

            break;

        case TYPE_I8:
            args->write_vals.i8 = calloc((size_t)(unsigned int)args->write_val_count, sizeof(int8_t));
            if(!args->write_vals.i8) {
                printf("ERROR: Unable to allocate value array for write values!");
                cleanup(args);
                exit(1);
            }

            for(elem_index = 0; elem_index < num_vals; elem_index++) {
                args->write_vals.i8[elem_index] = (int8_t)read_int(args, fields[elem_index], 8, true);
            }

            break;

        case TYPE_U16:
            args->write_vals.u16 = calloc((size_t)(unsigned int)args->write_val_count, sizeof(uint16_t));
            if(!args->write_vals.u16) {
                printf("ERROR: Unable to allocate value array for write values!");
                cleanup(args);
                exit(1);
            }

            for(elem_index = 0; elem_index < num_vals; elem_index++) {
                args->write_vals.u16[elem_index] = (uint16_t)read_int(args, fields[elem_index], 16, false);
            }

            break;

        case TYPE_I16:
            args->write_vals.i16 = calloc((size_t)(unsigned int)args->write_val_count, sizeof(int16_t));
            if(!args->write_vals.i16) {
                printf("ERROR: Unable to allocate value array for write values!");
                cleanup(args);
                exit(1);
            }

            for(elem_index = 0; elem_index < num_vals; elem_index++) {
                args->write_vals.i16[elem_index] = (int16_t)read_int(args, fields[elem_index], 16, true);
            }

            break;

        case TYPE_U32:
            args->write_vals.u32 = calloc((size_t)(unsigned int)args->write_val_count, sizeof(uint32_t));
            if(!args->write_vals.u32) {
                printf("ERROR: Unable to allocate value array for write values!");
                cleanup(args);
                exit(1);
            }

            for(elem_index = 0; elem_index < num_vals; elem_index++) {
                args->write_vals.u32[elem_index] = (uint32_t)read_int(args, fields[elem_index], 32, false);
            }

            break;

        case TYPE_I32:
            args->write_vals.i32 = calloc((size_t)(unsigned int)args->write_val_count, sizeof(int32_t));
            if(!args->write_vals.i32) {
                printf("ERROR: Unable to allocate value array for write values!");
                cleanup(args);
                exit(1);
            }

            for(elem_index = 0; elem_index < num_vals; elem_index++) {
                args->write_vals.i32[elem_index] = (int32_t)read_int(args, fields[elem_index], 32, true);
            }

            break;

        case TYPE_U64:
            args->write_vals.u64 = calloc((size_t)(unsigned int)args->write_val_count, sizeof(uint64_t));
            if(!args->write_vals.u64) {
                printf("ERROR: Unable to allocate value array for write values!");
                cleanup(args);
                exit(1);
            }

            for(elem_index = 0; elem_index < num_vals; elem_index++) {
                args->write_vals.u64[elem_index] = read_int(args, fields[elem_index], 64, false);
            }

            break;

        case TYPE_I64:
            args->write_vals.i64 = calloc((size_t)(unsigned int)args->write_val_count, sizeof(int64_t));
            if(!args->write_vals.i64) {
                printf("ERROR: Unable to allocate value array for write values!");
                cleanup(args);
                exit(1);
            }

            for(elem_index = 0; elem_index < num_vals; elem_index++) {
                args->write_vals.i64[elem_index] = (int64_t)read_int(args, fields[elem_index], 64, true);
            }

            break;

        case TYPE_F32:
            args->write_vals.f32 = calloc((size_t)(unsigned int)args->write_val_count, sizeof(float));
            if(!args->write_vals.f32) {
                printf("ERROR: Unable to allocate value array for write values!");
                cleanup(args);
                exit(1);
            }

            for(elem_index = 0; elem_index < num_vals; elem_index++) {

                // NOLINTNEXTLINE
                if(compat_sscanf(fields[elem_index], "%f", &(args->write_vals.f32[elem_index])) != 1) {
                    printf("ERROR: bad format for 32-bit floating point value.\n");
                    cleanup(args);
                    usage();
                }
            }

            break;

        case TYPE_F64:
            args->write_vals.f64 = calloc((size_t)(unsigned int)args->write_val_count, sizeof(double));
            if(!args->write_vals.f64) {
                printf("ERROR: Unable to allocate value array for write values!");
                cleanup(args);
                exit(1);
            }

            for(elem_index = 0; elem_index < num_vals; elem_index++) {

                // NOLINTNEXTLINE
                if(compat_sscanf(fields[elem_index], "%lf", &(args->write_vals.f64[elem_index])) != 1) {
                    printf("ERROR: bad format for 64-bit floating point value.\n");
                    cleanup(args);
                    usage();
                }
            }

            break;

        case TYPE_STRING:
            args->write_vals.string = calloc((size_t)(unsigned int)args->write_val_count, sizeof(char *));
            if(!args->write_vals.string) {
                printf("ERROR: Unable to allocate value array for write values!\n");
                cleanup(args);
                exit(1);
            }

            /* go through the strings. */
            for(elem_index = 0; elem_index < num_vals; elem_index++) {

                if((args->write_vals.string[elem_index] = compat_strdup(fields[elem_index])) == NULL) {
                    printf("ERROR: Unable to allocate string copy for write argument %d!\n", elem_index);
                    cleanup(args);
                    usage();
                }
            }

            break;

        case TYPE_META:
            printf("ERROR: Cannot write tag metadata!\n");
            cleanup(args);
            exit(1);

            break;

        case TYPE_TEXT:
            printf("ERROR: Cannot write as text!  Use --type=string to write strings.\n");
            cleanup(args);
            exit(1);

            break;

        default:
            printf("ERROR: Unknown data type (%d)!\n", args->element_type);
            cleanup(args);
            usage();
            break;
    }

    if(fields) { free(fields); }

    if(tmp_vals) { free(tmp_vals); }
}


/* one integer from --write.  Exits if it is not one, or if it does not fit. */
static uint64_t read_int(struct run_args *args, const char *str, int32_t bits, bool is_signed) {
    uint64_t val = 0;

    if(!parse_int(str, bits, is_signed, &val)) {
        printf("ERROR: \"%s\" is not a whole number that fits the type!  Hexadecimal numbers start with 0x.\n", str);
        cleanup(args);
        exit(1);
    }

    return val;
}


/*
 * A whole number, hexadecimal if it starts with 0x and decimal if not.  False if it does not fit in that many bits.
 * A negative one is stored as its two's complement.
 */
static bool parse_int(const char *str, int32_t bits, bool is_signed, uint64_t *val) {
    uint64_t max = UINT64_MAX >> (64 - bits + (is_signed ? 1 : 0));
    uint64_t result = 0;
    uint64_t base = 10;
    bool negative = false;
    bool has_digit = false;

    while(*str == ' ') { str++; }

    if(*str == '-' || *str == '+') {
        negative = (*str == '-');
        str++;
    }

    if(str[0] == '0' && (str[1] == 'x' || str[1] == 'X')) {
        base = 16;
        str += 2;
    }

    for(; isxdigit((unsigned char)*str); str++) {
        uint64_t digit = 0;

        if(isdigit((unsigned char)*str)) {
            digit = (uint64_t)(*str - '0');
        } else {
            digit = (uint64_t)(tolower((unsigned char)*str) - 'a') + 10;
        }

        if(digit >= base || result > (UINT64_MAX - digit) / base) { return false; }

        result = (result * base) + digit;
        has_digit = true;
    }

    while(*str == ' ') { str++; }

    if(!has_digit || *str != '\0') { return false; }

    if(negative) { max = is_signed ? max + 1 : 0; }
    if(result > max) { return false; }

    *val = negative ? (0 - result) : result;

    return true;
}


static int filter_printable_u8_data(uint8_t val) {
    if(val >= 0x20 && val <= 0x7E) {
        return (int)val;
    } else {
        return (int)' ';
    }
}


void dump_values(struct run_args *args) {
    int item_index = 0;
    int offset = 0;
    int32_t tag = args->tag;
    uint8_t tmp_u8;

    /* display the data */
    if(args->element_type == TYPE_BIT) {
        int rc = plc_tag_get_bit(tag, 0);
        int bit_num = plc_tag_get_int_attribute(tag, "bit_num", -1);

        if(rc < 0) {
            printf("Error received trying to read bit tag: %s!\n", plc_tag_decode_error(rc));
            cleanup(args);
            exit(1);
        } else {
            printf("bit %d = %d\n", bit_num, rc);
        }
    } else if(args->element_type == TYPE_TEXT) {
        dump_text(args);
    } else {
        int len = plc_tag_get_size(tag);

        item_index = 0;
        offset = 0;
        while(offset < len) {
            switch(args->element_type) {
                case TYPE_RAW:
                case TYPE_U8:
                    tmp_u8 = plc_tag_get_uint8(tag, offset);
                    printf("data[%d]=%" PRIu8 " (0x%02" PRIx8 ") '%c'\n", item_index, tmp_u8, tmp_u8,
                           filter_printable_u8_data(tmp_u8));
                    offset += 1;
                    break;

                case TYPE_U16:
                    printf("data[%d]=%" PRIu16 " (0x%04" PRIx16 ")\n", item_index, plc_tag_get_uint16(tag, offset),
                           plc_tag_get_uint16(tag, offset));
                    offset += 2;
                    break;

                case TYPE_U32:
                    printf("data[%d]=%" PRIu32 " (0x%08" PRIx32 ")\n", item_index, plc_tag_get_uint32(tag, offset),
                           plc_tag_get_uint32(tag, offset));
                    offset += 4;
                    break;

                case TYPE_U64:
                    printf("data[%d]=%" PRIu64 " (0x%016" PRIx64 ")\n", item_index, plc_tag_get_uint64(tag, offset),
                           plc_tag_get_uint64(tag, offset));
                    offset += 8;
                    break;

                case TYPE_I8:
                    printf("data[%d]=%" PRId8 " (0x02%" PRIx8 ")\n", item_index, plc_tag_get_int8(tag, offset),
                           plc_tag_get_int8(tag, offset));
                    offset += 1;
                    break;

                case TYPE_I16:
                    printf("data[%d]=%" PRId16 " (0x%04" PRIx16 ")\n", item_index, plc_tag_get_int16(tag, offset),
                           plc_tag_get_int16(tag, offset));
                    offset += 2;
                    break;

                case TYPE_I32:
                    printf("data[%d]=%" PRId32 " (0x%08" PRIx32 ")\n", item_index, plc_tag_get_int32(tag, offset),
                           plc_tag_get_int32(tag, offset));
                    offset += 4;
                    break;

                case TYPE_I64:
                    printf("data[%d]=%" PRId64 " (0x%016" PRIx64 ")\n", item_index, plc_tag_get_int64(tag, offset),
                           plc_tag_get_int64(tag, offset));
                    offset += 8;
                    break;

                case TYPE_F32:
                    printf("data[%d]=%f\n", item_index, plc_tag_get_float32(tag, offset));
                    offset += 4;
                    break;

                case TYPE_F64:
                    printf("data[%d]=%lf\n", item_index, plc_tag_get_float64(tag, offset));
                    offset += 8;
                    break;

                case TYPE_STRING: {
                    int str_len = plc_tag_get_string_length(tag, offset);
                    int total_len = plc_tag_get_string_total_length(tag, offset);
                    char *str = NULL;
                    int rc = PLCTAG_STATUS_OK;

                    if(str_len < 0 || total_len <= 0) {
                        printf("ERROR: error %s getting the string at offset %d!\n",
                               plc_tag_decode_error(str_len < 0 ? str_len : total_len), offset);
                        cleanup(args);
                        exit(1);
                    }

                    if(str_len > 0) {
                        str = calloc((size_t)(unsigned int)(str_len + 1), sizeof(char));
                        if(!str) {
                            printf("ERROR: Unable to allocate temporary buffer to output string!\n");
                            cleanup(args);
                            exit(1);
                        }

                        rc = plc_tag_get_string(tag, offset, str, str_len + 1);
                        if(rc != PLCTAG_STATUS_OK) {
                            printf("ERROR: Unable to get string %d, error: %s!\n", item_index, plc_tag_decode_error(rc));
                            cleanup(args);
                            exit(1);
                        }

                        printf("data[%d]=\"%s\"\n", item_index, str);

                        free(str);
                    } else {
                        printf("data[%d]=\"\"\n", item_index);
                    }

                    offset += total_len;
                } break;

                case TYPE_META: {
                    int element_size = plc_tag_get_int_attribute(tag, "elem_size", 0);
                    int element_count = plc_tag_get_int_attribute(tag, "elem_count", 0);
                    uint8_t *tag_type_data = NULL;
                    int copied = 0;

                    /* ask how large the value is, allocate that, then fetch it. */
                    int type_data_size = plc_tag_get_attribute_size(tag, "raw_tag_type_bytes");

                    if(type_data_size < 0) {
                        printf("ERROR: error %s getting the size of the tag type information!\n",
                               plc_tag_decode_error(type_data_size));
                        cleanup(args);
                        exit(1);
                    }

                    tag_type_data = malloc((size_t)(unsigned int)type_data_size);
                    if(!tag_type_data) {
                        printf("ERROR: unable to allocate %d bytes for the tag type information!\n", type_data_size);
                        cleanup(args);
                        exit(1);
                    }

                    copied = plc_tag_get_byte_array_attribute(tag, "raw_tag_type_bytes", tag_type_data, type_data_size);

                    if(copied < 0) {
                        printf("ERROR: error %s getting tag type information!\n", plc_tag_decode_error(copied));
                        free(tag_type_data);
                        cleanup(args);
                        exit(1);
                    }

                    printf("Tag raw type data: ");
                    for(int i = 0; i < copied; i++) { printf(" 0x%02x", tag_type_data[i]); }
                    printf("\nTag element size: %d\nTag element count: %d\n", element_size, element_count);

                    free(tag_type_data);
                }

                    /* skip the whole tag. */
                    offset += plc_tag_get_size(tag);

                    break;

                case TYPE_IDENTITY: {
                    int size = plc_tag_get_size(tag);
                    int offset_id = 0;

                    if(size < 14) {
                        printf("ERROR: Identity response too small to contain identity data (got %d bytes, need at least 14)\n",
                               size);
                        cleanup(args);
                        exit(1);
                    }

                    printf("=== CIP Identity Object ===\n\n");

                    /* Vendor ID (UINT, 2 bytes) */
                    uint16_t vendor_id = plc_tag_get_uint16(tag, offset_id);
                    offset_id += 2;
                    printf("Vendor ID: %u (0x%04X)\n", vendor_id, vendor_id);

                    /* Device Type (UINT, 2 bytes) */
                    uint16_t device_type = plc_tag_get_uint16(tag, offset_id);
                    offset_id += 2;
                    printf("Device Type: %u (0x%04X)\n", device_type, device_type);

                    /* Product Code (UINT, 2 bytes) */
                    uint16_t product_code = plc_tag_get_uint16(tag, offset_id);
                    offset_id += 2;
                    printf("Product Code: %u (0x%04X)\n", product_code, product_code);

                    /* Revision (2 bytes: major.minor) */
                    uint8_t revision_major = plc_tag_get_uint8(tag, offset_id);
                    offset_id += 1;
                    uint8_t revision_minor = plc_tag_get_uint8(tag, offset_id);
                    offset_id += 1;
                    printf("Revision: %u.%u\n", revision_major, revision_minor);

                    /* Status Word (WORD, 2 bytes) */
                    uint16_t status_word = plc_tag_get_uint16(tag, offset_id);
                    offset_id += 2;
                    printf("Status: 0x%04X\n", status_word);

                    /* Serial Number (UDINT, 4 bytes) */
                    uint32_t serial_number = plc_tag_get_uint32(tag, offset_id);
                    offset_id += 4;
                    printf("Serial Number: %u (0x%08X)\n", serial_number, serial_number);

                    /* Product Name (SHORT_STRING: 1 byte length + N bytes string) */
                    if(offset_id < size) {
                        uint8_t name_length = plc_tag_get_uint8(tag, offset_id);
                        offset_id += 1;

                        if(offset_id + (int)name_length <= size) {
                            char product_name[256];
                            int name_idx;

                            /* Copy the product name */
                            for(name_idx = 0; name_idx < (int)name_length && name_idx < 255; name_idx++) {
                                product_name[name_idx] = (char)plc_tag_get_uint8(tag, offset_id + name_idx);
                            }
                            product_name[name_idx] = '\0';
                            offset_id += (int)name_length;

                            printf("Product Name: %s\n", product_name);
                        } else {
                            printf("Product Name: <truncated or invalid>\n");
                        }
                    }

                    /* State (USINT, 1 byte) - optional, may not be present in all devices */
                    if(offset_id < size) {
                        uint8_t state = plc_tag_get_uint8(tag, offset_id);
                        offset_id += 1;
                        printf("State: %u (0x%02X)\n", state, state);
                    }

                    /* Print raw data for debugging */
                    printf("\n=== Raw Data ===\n");
                    for(int i = 0; i < size; i++) {
                        uint8_t data = plc_tag_get_uint8(tag, i);
                        printf("%02X ", (unsigned int)data);
                        if((i + 1) % 16 == 0) { printf("\n"); }
                    }

                    if(size % 16 != 0) { printf("\n"); }

                    /* skip the whole tag. */
                    offset += size;
                }

                break;

                default:
                    printf("ERROR: Unsupported tag type %d!\n", args->element_type);
                    cleanup(args);
                    exit(1);
                    break;
            }

            item_index++;
        }
    }
}


/*
 * The tag's data as plain text, with nothing around it.  A tag read with data_format=json is
 * JSON text with no terminating zero, and goes out as it is.  Any other tag is read as strings,
 * one per line.
 */
void dump_text(struct run_args *args) {
    int32_t tag = args->tag;
    int32_t len = plc_tag_get_size(tag);
    int32_t offset = 0;
    uint8_t data_format[8] = {0};
    char *text = NULL;

    if(len < 0) {
        printf("ERROR: error %s getting the tag size!\n", plc_tag_decode_error(len));
        cleanup(args);
        exit(1);
    }

    /* a tag without data_format, like any non-AB tag, fails here and is read as strings. */
    plc_tag_get_byte_array_attribute(tag, "data_format", data_format, (int)sizeof(data_format) - 1);

    if(compat_strcasecmp((const char *)data_format, "json") == 0) {
        text = calloc((size_t)len + 1, sizeof(char));
        if(!text) {
            printf("ERROR: Unable to allocate %d bytes for the tag text!\n", len);
            cleanup(args);
            exit(1);
        }

        plc_tag_get_raw_bytes(tag, 0, (uint8_t *)text, len);
        printf("%s\n", text);
        free(text);

        return;
    }

    while(offset < len) {
        int32_t str_len = plc_tag_get_string_length(tag, offset);
        int32_t total_len = plc_tag_get_string_total_length(tag, offset);
        int32_t rc = PLCTAG_STATUS_OK;

        if(str_len < 0 || total_len <= 0) {
            printf("ERROR: error %s getting the string at offset %d!\n", plc_tag_decode_error(str_len < 0 ? str_len : total_len),
                   offset);
            cleanup(args);
            exit(1);
        }

        text = calloc((size_t)str_len + 1, sizeof(char));
        if(!text) {
            printf("ERROR: Unable to allocate %d bytes for the string at offset %d!\n", str_len + 1, offset);
            cleanup(args);
            exit(1);
        }

        rc = plc_tag_get_string(tag, offset, text, str_len + 1);
        if(rc != PLCTAG_STATUS_OK) {
            printf("ERROR: error %s getting the string at offset %d!\n", plc_tag_decode_error(rc), offset);
            free(text);
            cleanup(args);
            exit(1);
        }

        printf("%s\n", text);
        free(text);

        offset += total_len;
    }
}


void cleanup(struct run_args *args) {
    plc_tag_destroy(args->tag);
    args->tag = 0;

    if(args->write_val_count > 0) {
        if(args->element_type == TYPE_STRING && args->write_vals.string) {
            for(int i = 0; i < args->write_val_count; i++) {
                free(args->write_vals.string[i]);
                args->write_vals.string[i] = NULL;
            }

            free(args->write_vals.string);
            args->write_vals.string = NULL;
        } else {
            if(args->write_vals.dummy) {
                free(args->write_vals.dummy);
                args->write_vals.dummy = NULL;
            }
        }

        args->write_val_count = 0;
    }
}


void update_values(struct run_args *args) {
    int item_index = 0;
    int offset = 0;
    int rc = PLCTAG_STATUS_OK;
    int32_t tag = args->tag;

    /* update the data */
    if(args->element_type == TYPE_BIT) {
        rc = plc_tag_set_bit(tag, offset, (int)(unsigned int)args->write_vals.u8[0]);

        if(rc < 0) {
            printf("Error received trying to write bit tag: %s!\n", plc_tag_decode_error(rc));
            cleanup(args);
            exit(1);
        }
    } else {
        int len = plc_tag_get_size(tag);

        item_index = 0;
        offset = 0;

        while(offset < len && item_index < args->write_val_count) {
            switch(args->element_type) {
                case TYPE_RAW:
                case TYPE_U8:
                    rc = plc_tag_set_uint8(tag, offset, args->write_vals.u8[item_index]);
                    if(rc != PLCTAG_STATUS_OK) {
                        printf("Error returned while trying to write unsigned 8-bit value of entry %d!\n", item_index);
                        cleanup(args);
                        exit(1);
                    }
                    offset += 1;
                    break;

                case TYPE_U16:
                    rc = plc_tag_set_uint16(tag, offset, args->write_vals.u16[item_index]);
                    if(rc != PLCTAG_STATUS_OK) {
                        printf("Error returned while trying to write unsigned 16-bit value of entry %d!\n", item_index);
                        cleanup(args);
                        exit(1);
                    }
                    offset += 2;
                    break;

                case TYPE_U32:
                    rc = plc_tag_set_uint32(tag, offset, args->write_vals.u32[item_index]);
                    if(rc != PLCTAG_STATUS_OK) {
                        printf("Error returned while trying to write unsigned 32-bit value of entry %d!\n", item_index);
                        cleanup(args);
                        exit(1);
                    }
                    offset += 4;
                    break;

                case TYPE_U64:
                    rc = plc_tag_set_uint64(tag, offset, args->write_vals.u64[item_index]);
                    if(rc != PLCTAG_STATUS_OK) {
                        printf("Error returned while trying to write unsigned 64-bit value of entry %d!\n", item_index);
                        cleanup(args);
                        exit(1);
                    }
                    offset += 8;
                    break;

                case TYPE_I8:
                    rc = plc_tag_set_int8(tag, offset, args->write_vals.i8[item_index]);
                    if(rc != PLCTAG_STATUS_OK) {
                        printf("Error returned while trying to write signed 8-bit value of entry %d!\n", item_index);
                        cleanup(args);
                        exit(1);
                    }
                    offset += 1;
                    break;

                case TYPE_I16:
                    rc = plc_tag_set_int16(tag, offset, args->write_vals.i16[item_index]);
                    if(rc != PLCTAG_STATUS_OK) {
                        printf("Error returned while trying to write signed 16-bit value of entry %d!\n", item_index);
                        cleanup(args);
                        exit(1);
                    }
                    offset += 2;
                    break;

                case TYPE_I32:
                    rc = plc_tag_set_int32(tag, offset, args->write_vals.i32[item_index]);
                    if(rc != PLCTAG_STATUS_OK) {
                        printf("Error returned while trying to write signed 32-bit value of entry %d!\n", item_index);
                        cleanup(args);
                        exit(1);
                    }
                    offset += 4;
                    break;

                case TYPE_I64:
                    rc = plc_tag_set_int64(tag, offset, args->write_vals.i64[item_index]);
                    if(rc != PLCTAG_STATUS_OK) {
                        printf("Error returned while trying to write signed 64-bit value of entry %d!\n", item_index);
                        cleanup(args);
                        exit(1);
                    }
                    offset += 8;
                    break;

                case TYPE_F32:
                    rc = plc_tag_set_float32(tag, offset, args->write_vals.f32[item_index]);
                    if(rc != PLCTAG_STATUS_OK) {
                        printf("Error returned while trying to write 32-bit floating point value of entry %d!\n", item_index);
                        cleanup(args);
                        exit(1);
                    }
                    offset += 4;
                    break;

                case TYPE_F64:
                    rc = plc_tag_set_float64(tag, offset, args->write_vals.f64[item_index]);
                    if(rc != PLCTAG_STATUS_OK) {
                        printf("Error returned while trying to write 64-bit floating point value of entry %d!\n", item_index);
                        cleanup(args);
                        exit(1);
                    }
                    offset += 8;
                    break;

                case TYPE_STRING: {
                    int str_len = (int)(unsigned int)strlen(args->write_vals.string[item_index]);
                    int str_capacity = plc_tag_get_string_capacity(tag, offset);
                    int total_len = 0;

                    if(str_capacity < 0) {
                        printf("ERROR: error %s getting the capacity of string %d!\n", plc_tag_decode_error(str_capacity),
                               item_index);
                        cleanup(args);
                        exit(1);
                    }

                    /* clamp the length. */
                    if(str_len > str_capacity) {
                        /* cut text is not what was asked for, so there is nothing right to write or check. */
                        if(args->check_written) {
                            printf("ERROR: string %d, \"%s\", is longer than the tag's capacity of %d, nothing written!\n",
                                   item_index, args->write_vals.string[item_index], str_capacity);
                            cleanup(args);
                            exit(1);
                        }

                        printf("Warning: truncating string %d, \"%s\", to fit fixed string capacity!\n", item_index,
                               args->write_vals.string[item_index]);
                        str_len = str_capacity;

                        /* zero terminate it at the new shorter length */
                        args->write_vals.string[item_index][str_len] = 0;
                    }

                    /* set the string. */
                    rc = plc_tag_set_string(tag, offset, args->write_vals.string[item_index]);
                    if(rc != PLCTAG_STATUS_OK) {
                        printf("Error while setting the string %d, error: %s!\n", item_index, plc_tag_decode_error(rc));
                        cleanup(args);
                        exit(1);
                    }

                    total_len = plc_tag_get_string_total_length(tag, offset);
                    if(total_len <= 0) {
                        printf("ERROR: error %s getting the size of string %d!\n", plc_tag_decode_error(total_len), item_index);
                        cleanup(args);
                        exit(1);
                    }

                    offset += total_len;
                } break;

                case TYPE_META:
                    printf("ERROR: Metadata cannot be written!\n");
                    cleanup(args);
                    exit(1);

                    break;

                default:
                    printf("ERROR: Unsupported tag type %d!\n", args->element_type);
                    cleanup(args);
                    exit(1);
                    break;
            }

            item_index++;
        }
    }
}


/*
 * Assert that everything --write asked for came back on the following read.
 *
 * Mirrors update_values()'s walk exactly, so a value written at one offset is compared at
 * the same offset.  Any difference is reported rather than returned on the first mismatch:
 * knowing that elements 3 through 9 are all wrong says something different about the defect
 * than knowing element 3 is.
 *
 * Floating point is compared for equality deliberately.  The same accessor wrote the value
 * and reads it back, so a correct round trip is bit-exact and any rounding is corruption.
 */
int verify_values(struct run_args *args) {
    int item_index = 0;
    int offset = 0;
    int len = 0;
    int mismatches = 0;
    int32_t tag = args->tag;

    if(args->element_type == TYPE_RAW || args->element_type == TYPE_IDENTITY) {
        printf("ERROR: --check is not supported for --type=raw or --type=identity!\n");
        return 1;
    }

    if(args->element_type == TYPE_BIT) {
        int wanted = (int)(unsigned int)args->write_vals.u8[0];
        int actual = plc_tag_get_bit(tag, 0);

        if(actual != wanted) {
            printf("ERROR: wrote bit value %d but read back %d!\n", wanted, actual);
            return 1;
        }

        printf("Checked: bit value is %d as written.\n", wanted);

        return PLCTAG_STATUS_OK;
    }

    len = plc_tag_get_size(tag);

    while(offset < len && item_index < args->write_val_count) {
        switch(args->element_type) {
            case TYPE_I8: {
                int8_t actual = plc_tag_get_int8(tag, offset);

                if(actual != args->write_vals.i8[item_index]) {
                    printf("ERROR: element %d: wrote %" PRId8 " but read back %" PRId8 "!\n", item_index,
                           args->write_vals.i8[item_index], actual);
                    mismatches++;
                }

                offset += 1;
            } break;

            case TYPE_U8: {
                uint8_t actual = plc_tag_get_uint8(tag, offset);

                if(actual != args->write_vals.u8[item_index]) {
                    printf("ERROR: element %d: wrote %" PRIu8 " but read back %" PRIu8 "!\n", item_index,
                           args->write_vals.u8[item_index], actual);
                    mismatches++;
                }

                offset += 1;
            } break;

            case TYPE_I16: {
                int16_t actual = plc_tag_get_int16(tag, offset);

                if(actual != args->write_vals.i16[item_index]) {
                    printf("ERROR: element %d: wrote %" PRId16 " but read back %" PRId16 "!\n", item_index,
                           args->write_vals.i16[item_index], actual);
                    mismatches++;
                }

                offset += 2;
            } break;

            case TYPE_U16: {
                uint16_t actual = plc_tag_get_uint16(tag, offset);

                if(actual != args->write_vals.u16[item_index]) {
                    printf("ERROR: element %d: wrote %" PRIu16 " but read back %" PRIu16 "!\n", item_index,
                           args->write_vals.u16[item_index], actual);
                    mismatches++;
                }

                offset += 2;
            } break;

            case TYPE_I32: {
                int32_t actual = plc_tag_get_int32(tag, offset);

                if(actual != args->write_vals.i32[item_index]) {
                    printf("ERROR: element %d: wrote %" PRId32 " but read back %" PRId32 "!\n", item_index,
                           args->write_vals.i32[item_index], actual);
                    mismatches++;
                }

                offset += 4;
            } break;

            case TYPE_U32: {
                uint32_t actual = plc_tag_get_uint32(tag, offset);

                if(actual != args->write_vals.u32[item_index]) {
                    printf("ERROR: element %d: wrote %" PRIu32 " but read back %" PRIu32 "!\n", item_index,
                           args->write_vals.u32[item_index], actual);
                    mismatches++;
                }

                offset += 4;
            } break;

            case TYPE_I64: {
                int64_t actual = plc_tag_get_int64(tag, offset);

                if(actual != args->write_vals.i64[item_index]) {
                    printf("ERROR: element %d: wrote %" PRId64 " but read back %" PRId64 "!\n", item_index,
                           args->write_vals.i64[item_index], actual);
                    mismatches++;
                }

                offset += 8;
            } break;

            case TYPE_U64: {
                uint64_t actual = plc_tag_get_uint64(tag, offset);

                if(actual != args->write_vals.u64[item_index]) {
                    printf("ERROR: element %d: wrote %" PRIu64 " but read back %" PRIu64 "!\n", item_index,
                           args->write_vals.u64[item_index], actual);
                    mismatches++;
                }

                offset += 8;
            } break;

            case TYPE_F32: {
                float actual = plc_tag_get_float32(tag, offset);

                if(actual != args->write_vals.f32[item_index]) {
                    printf("ERROR: element %d: wrote %f but read back %f!\n", item_index,
                           (double)args->write_vals.f32[item_index], (double)actual);
                    mismatches++;
                }

                offset += 4;
            } break;

            case TYPE_F64: {
                double actual = plc_tag_get_float64(tag, offset);

                if(actual != args->write_vals.f64[item_index]) {
                    printf("ERROR: element %d: wrote %f but read back %f!\n", item_index, args->write_vals.f64[item_index],
                           actual);
                    mismatches++;
                }

                offset += 8;
            } break;

            case TYPE_STRING: {
                int str_len = plc_tag_get_string_length(tag, offset);
                int total_len = plc_tag_get_string_total_length(tag, offset);
                char *actual = NULL;

                if(str_len < 0 || total_len <= 0) {
                    printf("ERROR: element %d: error %s reading back the string!\n", item_index,
                           plc_tag_decode_error(str_len < 0 ? str_len : total_len));
                    return 1;
                }

                actual = calloc((size_t)(unsigned int)(str_len + 1), sizeof(char));
                if(!actual) {
                    printf("ERROR: Unable to allocate temporary buffer to check string!\n");
                    return 1;
                }

                if(str_len > 0 && plc_tag_get_string(tag, offset, actual, str_len + 1) != PLCTAG_STATUS_OK) {
                    printf("ERROR: element %d: unable to read back the string!\n", item_index);
                    mismatches++;
                } else if(strcmp(actual, args->write_vals.string[item_index]) != 0) {
                    printf("ERROR: element %d: wrote \"%s\" but read back \"%s\"!\n", item_index,
                           args->write_vals.string[item_index], actual);
                    mismatches++;
                }

                free(actual);

                offset += total_len;
            } break;

            default:
                printf("ERROR: --check does not know how to compare this type!\n");
                return 1;
        }

        item_index++;
    }

    if(item_index < args->write_val_count) {
        printf("ERROR: only %d of %d written values fit in the tag, so the rest were never checked!\n", item_index,
               args->write_val_count);
        return 1;
    }

    if(mismatches > 0) {
        printf("ERROR: %d of %d values did not read back as written!\n", mismatches, args->write_val_count);
        return 1;
    }

    printf("Checked: all %d values read back as written.\n", args->write_val_count);

    return PLCTAG_STATUS_OK;
}
