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
 * The public header compiles as C++ and its functions link from C++ against the C library.  A missing
 * extern "C" in libplctag.h shows up here as a link error, so building this is most of the test.
 */

#include <cstdio>
#include <libplctag/lib/libplctag.h>


int main() {
    int32_t major = plc_tag_get_int_attribute(0, "version_major", -1);
    const char *ok_name = plc_tag_decode_error(PLCTAG_STATUS_OK);

    if(major < 2 || !ok_name) {
        std::fprintf(stderr, "The library did not answer from C++: version_major %d.\n", (int)major);
        return 1;
    }

    std::printf("C++ API OK: library %d.%d.%d, status OK is %s.\n", (int)major,
                (int)plc_tag_get_int_attribute(0, "version_minor", -1), (int)plc_tag_get_int_attribute(0, "version_patch", -1),
                ok_name);

    return 0;
}
