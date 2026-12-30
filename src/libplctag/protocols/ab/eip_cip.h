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

#ifndef __LIBPLCTAG_AB_EIP_CIP_H__
#define __LIBPLCTAG_AB_EIP_CIP_H__

#include <libplctag/protocols/ab/ab_common.h>

/*
 * The structure handle and the UDT ID of what the Logix IDE calls STRING.  It is a UDT, not the CIP STRING, and the PLC
 * names it ASCIISTRING82 or STRING, depending on the firmware.  A user's UDT has an ID from 0x100 to 0xEFF.
 */
#define LOGIX_STRING_STRUCT_HANDLE ((uint16_t)0x0FCE)

extern struct tag_vtable_t eip_cip_vtable;
extern tag_byte_order_t logix_tag_byte_order;
extern tag_byte_order_t cip_short_string_byte_order;
extern tag_byte_order_t omron_tag_byte_order;

/* tag listing helpers */
extern int setup_tag_listing(ab_tag_p tag, const char *name);


#endif
