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
 * Read one bit or boolean, flip it, write it and read it back.
 *
 *     bits --tag=<tag string>
 *
 * For example, against bit 17 of a DINT in ab_server:
 *
 *     ab_server --plc=ControlLogix --path=1,0 --tag=TestDINTArray:DINT[10]
 *     bits '--tag=protocol=ab-eip&gateway=127.0.0.1&path=1,0&plc=ControlLogix&name=TestDINTArray[3].17'
 *
 * The value is bit 0 of the tag's buffer for each of these, so one plc_tag_get_bit() and one
 * plc_tag_set_bit() at offset 0 cover all of them:
 *
 *   - a bit tag: a bit picked out of a word by its name, MyDINT.17 on Logix, Micro800 or Omron,
 *     B3:0/4 or N7:0/4 on PLC/5, SLC 500 and MicroLogix.  The tag holds that one bit, and a write
 *     changes only that bit in the PLC.  Through a ControlLogix's PCCC mapping (plc=lgx-pccc) a
 *     write sends the whole word; see "Bits and Booleans" on the wiki.
 *   - a Logix BOOL.
 *   - a BOOL of a Logix BOOL array.  The PLC has 32 of them in each element, so BOOL 37 is bit 5 of
 *     element 1: MyBOOLArray[1].5.  This is a bit tag too.
 *   - a Modbus coil, co5.  A write changes only that coil.
 *
 * README.txt has tag strings for each.  This WRITES to the PLC: do not point it at a bit that
 * controls anything.
 */

#include <libplctag/lib/libplctag.h>
#include <stdio.h>
#include <string.h>

#define REQUIRED_VERSION 2, 4, 0

#define DATA_TIMEOUT (5000)


int main(int argc, char **argv) {
    const char *tag_string = NULL;
    int32_t tag = 0;
    int32_t rc = PLCTAG_STATUS_OK;
    int32_t bit = 0;

    if(plc_tag_check_lib_version(REQUIRED_VERSION) != PLCTAG_STATUS_OK) {
        fprintf(stderr, "Required compatible library version %d.%d.%d not available!\n", REQUIRED_VERSION);
        return 1;
    }

    for(int32_t i = 1; i < argc; i++) {
        if(strncmp(argv[i], "--tag=", 6) == 0) {
            tag_string = argv[i] + 6;
        } else {
            tag_string = NULL;
            break;
        }
    }

    if(!tag_string) {
        fprintf(stderr, "Usage: %s --tag=<tag string>\n", argv[0]);
        return 1;
    }

    tag = plc_tag_create(tag_string, DATA_TIMEOUT);
    if(tag < 0) {
        fprintf(stderr, "ERROR %s: could not create the tag!\n", plc_tag_decode_error(tag));
        return 1;
    }

    do {
        rc = plc_tag_read(tag, DATA_TIMEOUT);
        if(rc != PLCTAG_STATUS_OK) {
            fprintf(stderr, "ERROR %s: could not read the tag!\n", plc_tag_decode_error(rc));
            break;
        }

        /* the tag holds just the one bit, so it is always at offset 0. */
        bit = plc_tag_get_bit(tag, 0);
        if(bit < 0) {
            rc = bit;
            fprintf(stderr, "ERROR %s: could not get the bit!\n", plc_tag_decode_error(rc));
            break;
        }

        printf("The bit is %d; setting it to %d.\n", (int)bit, (int)!bit);

        rc = plc_tag_set_bit(tag, 0, !bit);
        if(rc != PLCTAG_STATUS_OK) {
            fprintf(stderr, "ERROR %s: could not set the bit!\n", plc_tag_decode_error(rc));
            break;
        }

        rc = plc_tag_write(tag, DATA_TIMEOUT);
        if(rc != PLCTAG_STATUS_OK) {
            fprintf(stderr, "ERROR %s: could not write the tag!\n", plc_tag_decode_error(rc));
            break;
        }

        rc = plc_tag_read(tag, DATA_TIMEOUT);
        if(rc != PLCTAG_STATUS_OK) {
            fprintf(stderr, "ERROR %s: could not read the tag again!\n", plc_tag_decode_error(rc));
            break;
        }

        printf("The PLC now has %d.\n", (int)plc_tag_get_bit(tag, 0));
    } while(0);

    plc_tag_destroy(tag);

    return (rc == PLCTAG_STATUS_OK) ? 0 : 1;
}
