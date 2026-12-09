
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
 * The only list of attributes (docs/MVP_architecture.md A28).  Expanded twice: into attr_id_t in attr.h and into
 * attr_defs[] in attr.c.  No #pragma once: included once per expansion.
 *
 * Names are canonical: ASCII lowercase, no '_' (R17).  INT: min, max and def are the value range and the value
 * when absent.  STR: min and max are the length range.  CHOICE: the value is the index into choices.
 * gateway, path and name are checked again by their own parsers (cip_attr_check()); the lengths here only bound
 * what those parsers read.
 */

/*   id             name             type    choices           min  max        def  flags */
ATTR(PROTOCOL,      "protocol",      CHOICE, protocol_choices, 0,   0,         0,   ATTR_IN_STRING | ATTR_REQUIRED)
ATTR(PLC,           "plc",           CHOICE, plc_choices,      0,   0,         0,   ATTR_IN_STRING | ATTR_REQUIRED)
ATTR(GATEWAY,       "gateway",       STR,    NULL,             1,   255,       0,   ATTR_IN_STRING | ATTR_REQUIRED)
ATTR(PATH,          "path",          STR,    NULL,             1,   255,       0,   ATTR_IN_STRING | ATTR_REQUIRED)
ATTR(NAME,          "name",          STR,    NULL,             1,   255,       0,   ATTR_IN_STRING | ATTR_REQUIRED)
ATTR(ELEM_COUNT,    "elemcount",     INT,    NULL,             1,   65535,     1,   ATTR_IN_STRING | ATTR_READABLE)
ATTR(ELEM_SIZE,     "elemsize",      INT,    NULL,             0,   0,         0,   ATTR_IN_STRING | ATTR_IGNORED | ATTR_READABLE)
ATTR(SIZE,          "size",          INT,    NULL,             0,   INT32_MAX, 0,   ATTR_READABLE)
ATTR(DEBUG,         "debug",         INT,    NULL,             0,   5,         0,   ATTR_IN_STRING | ATTR_READABLE | ATTR_RUNTIME | ATTR_LIBRARY)
ATTR(VERSION_MAJOR, "versionmajor",  INT,    NULL,             0,   INT32_MAX, 0,   ATTR_READABLE | ATTR_LIBRARY)
ATTR(VERSION_MINOR, "versionminor",  INT,    NULL,             0,   INT32_MAX, 0,   ATTR_READABLE | ATTR_LIBRARY)
ATTR(VERSION_PATCH, "versionpatch",  INT,    NULL,             0,   INT32_MAX, 0,   ATTR_READABLE | ATTR_LIBRARY)
