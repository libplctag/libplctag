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

/*
 * Limits of the generic CIP code (docs/MVP_architecture.md, Limits).  The library-wide limits are in
 * libplctag/lib/mvp_limits.h.  Tag data needs no limit of its own: it must fit in one
 * reply (M4), so CIP_CONN_SIZE bounds it.
 */

/* the connection size asked for in the Large Forward Open: the largest CIP request or reply on a connection */
#define CIP_CONN_SIZE (4000)

/* SendUnitData around the CIP data: EIP header 24, CPF interface, timeout and count 8, address item 8, data item 4, sequence 2 */
#define CIP_FRAME_OVERHEAD (46)

/* the largest EtherNet/IP frame sent or received; the size of a connection's tx and rx */
#define MVP_FRAME_MAX (CIP_FRAME_OVERHEAD + CIP_CONN_SIZE)

/* a request or setup step with no reply by then fails the connection (A12) */
#define MVP_REQUEST_TIMEOUT_MS (5000)

/* delay before reconnecting after a connection failure (A12) */
#define MVP_RETRY_MS (5000)

/* the IO thread's poll() timeout (A16) */
#define MVP_TICK_MS (10)

