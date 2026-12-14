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
 * Logging (docs/MVP_architecture.md A30): one line per call, to the app's logger if one is registered, else to
 * stderr; filtered by one global level.  No rate limiting.
 */

#include <stdint.h>

#include <libplctag/lib/libplctag.h>
#include <utils/byte_slice.h>


typedef enum { DEBUG_NONE = 0, DEBUG_ERROR, DEBUG_WARN, DEBUG_INFO, DEBUG_DETAIL, DEBUG_SPEW } debug_level_t;

/* calls above this level are removed at compile time; set by CMake from MAX_DEBUG_LEVEL */
#ifndef PLCTAG_COMPILE_DEBUG_LEVEL
#    define PLCTAG_COMPILE_DEBUG_LEVEL DEBUG_SPEW
#endif

#if defined(__GNUC__) || defined(__clang__)
#    define DEBUG_PRINTF_CHECK(fmt_arg, first_arg) __attribute__((format(printf, fmt_arg, first_arg)))
#else
#    define DEBUG_PRINTF_CHECK(fmt_arg, first_arg)
#endif

#define pdebug(level, tag_id, ...)                                                    \
    do {                                                                              \
        if((level) <= PLCTAG_COMPILE_DEBUG_LEVEL && (level) <= debug_get_level()) {   \
            debug_log(__FILE__, __func__, __LINE__, (level), (tag_id), __VA_ARGS__);  \
        }                                                                             \
    } while(0)

#define pdebug_dump_bytes(level, tag_id, slice)                                            \
    do {                                                                                   \
        if((level) <= PLCTAG_COMPILE_DEBUG_LEVEL && (level) <= debug_get_level()) {        \
            debug_dump_bytes(__FILE__, __func__, __LINE__, (level), (tag_id), (slice));    \
        }                                                                                  \
    } while(0)


/* the app's logger, as plc_tag_register_logger() takes it */
typedef void (*debug_logger_t)(int32_t tag_id, int32_t level, const char *message);


extern debug_level_t debug_get_level(void);

/* 0 to 5, else PLCTAG_ERR_OUT_OF_BOUNDS and the level is unchanged; sets every module's level too */
extern plctag_error_code_t debug_set_level(int32_t level);

/* PLCTAG_ERR_BAD_PARAM for a module or level out of range; get returns the level */
extern plctag_error_code_t debug_set_module_level(int32_t module, int32_t level);
extern int32_t debug_get_module_level(int32_t module);

/*
 * One logger: a second register is PLCTAG_ERR_DUPLICATE, an unregister with none PLCTAG_ERR_NOT_FOUND.  When
 * unregister returns, the logger is not running on any other thread and is never called again (R10).
 */
extern plctag_error_code_t debug_register_logger(debug_logger_t fn);
extern plctag_error_code_t debug_unregister_logger(void);

/* the name this thread's log lines show; "app" until set (A1) */
extern void debug_set_thread_name(const char *name);

extern void debug_log(const char *file, const char *func, int32_t line, debug_level_t level, int32_t tag_id, const char *fmt,
                      ...) DEBUG_PRINTF_CHECK(6, 7);

/* the slice's bytes as hex, 16 to a line, each line prefixed with its offset */
extern void debug_dump_bytes(const char *file, const char *func, int32_t line, debug_level_t level, int32_t tag_id,
                             byte_slice_t slice);

