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
 * Connections and the IO pass (docs/MVP_architecture.md A10 to A14, A16).  Everything here runs under the
 * library lock; io_pass_locked() releases it only around poll().
 */

#include <stdbool.h>

#include <libplctag/lib/libplctag.h>
#include <utils/native.h>


struct conn_t;

/* a new connection with no socket; create allocates it before taking the lock (A18) */
extern struct conn_t *conn_new(void);

/* closes the socket, if any, and frees; for a connection that was never linked or was just unlinked */
extern void conn_free(struct conn_t *c);

/* the linked connection whose key matches attrs; none: links *c_new, sets *c_new to NULL and returns it (A10) */
extern struct conn_t *conn_get_locked(const char *attrs, struct conn_t **c_new);

/* one pass of the IO loop (A16); mu is the library lock, held on entry and on return */
extern void io_pass_locked(mutex_t *mu);

/* closes and frees every connection; at shutdown, after the last pass */
extern void io_close_all_locked(void);

/* the IO thread's loop (A16): passes while running() is true, then closes every connection */
extern void io_run_locked(mutex_t *mu, bool (*running)(void));
