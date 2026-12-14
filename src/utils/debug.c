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
 * Logging (docs/MVP_architecture.md A30).
 *
 * Each call builds one line in a stack buffer and writes it with one fputs(), so lines from different threads
 * do not interleave.  The prefix is formatted first and the caller's message after it, so text passed as an
 * argument is never part of a format string.
 */

#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <utils/debug.h>
#include <libplctag/lib/libplctag.h>
#include <utils/native.h>
#include <utils/byte_slice.h>


/* longest log line; a longer one is cut and ends with "..." */
#define DEBUG_LINE_MAX (1024)

/* bytes per line of debug_dump_bytes() */
#define DEBUG_DUMP_ROW (16)

/* the modules of plctag_debug_module_t */
#define DEBUG_MODULE_COUNT (PLCTAG_MODULE_OMRON_CONNECTION + 1)

/* logger_state: register claims NONE -> BUSY and publishes ON; unregister claims ON -> BUSY and drains */
typedef enum { LOGGER_NONE = 0, LOGGER_ON, LOGGER_BUSY } logger_state_t;


/*
 * The one atomic of the library (A2): read by every thread, with and without the lock.  Taking the lock to
 * read it would make logging under the lock a second take.
 */
static atomic_i32_t debug_level = DEBUG_NONE;

/*
 * Set and read without the lock, like the level.  No module tags its log lines, so a module's level is kept
 * for the API and does not filter.
 * ponytail: module levels have no effect on output; tag pdebug() calls with modules if anyone needs them.
 */
static atomic_i32_t debug_module_levels[DEBUG_MODULE_COUNT];

/*
 * The logger, without the lock: log lines are written with the library lock held.  logger_fn is written only
 * while logger_state is BUSY with no call in flight, and read only after logger_state was seen ON with the call
 * counted in logger_active, so the atomics order every access to it.
 */
static atomic_i32_t logger_state = LOGGER_NONE;
static atomic_i32_t logger_active = 0;
static debug_logger_t logger_fn = NULL;

/* a line logged from inside the logger goes to stderr, so the logger is never re-entered */
static THREAD_LOCAL bool debug_in_logger = false;

static THREAD_LOCAL const char *debug_thread_name = NULL;

/* where lines go; NULL means stderr.  Only the unit tests, which #include this file, change it. */
static FILE *debug_out = NULL;

static const char *debug_level_names[] = {"NONE", "ERROR", "WARN", "INFO", "DETAIL", "SPEW"};


static size_t format_prefix(char *buf, size_t size, const char *file, const char *func, int32_t line, debug_level_t level,
                            int32_t tag_id);
static void wall_time(struct tm *tm_out, int32_t *usec_out);
static const char *base_name(const char *path);
static void write_line(char *buf, size_t used, int32_t tag_id, debug_level_t level);
static bool call_logger(int32_t tag_id, debug_level_t level, const char *line);


extern debug_level_t debug_get_level(void) { return (debug_level_t)atomic_i32_load(&debug_level); }


extern plctag_error_code_t debug_set_level(int32_t level)
{
    if(level < DEBUG_NONE || level > DEBUG_SPEW) { return PLCTAG_ERR_OUT_OF_BOUNDS; }

    atomic_i32_store(&debug_level, level);

    for(int32_t i = 0; i < DEBUG_MODULE_COUNT; i++) { atomic_i32_store(&debug_module_levels[i], level); }

    return PLCTAG_STATUS_OK;
}


extern plctag_error_code_t debug_set_module_level(int32_t module, int32_t level)
{
    if(module < 0 || module >= DEBUG_MODULE_COUNT || level < DEBUG_NONE || level > DEBUG_SPEW) { return PLCTAG_ERR_BAD_PARAM; }

    atomic_i32_store(&debug_module_levels[module], level);

    return PLCTAG_STATUS_OK;
}


extern int32_t debug_get_module_level(int32_t module)
{
    if(module < 0 || module >= DEBUG_MODULE_COUNT) { return PLCTAG_ERR_BAD_PARAM; }

    return atomic_i32_load(&debug_module_levels[module]);
}


extern plctag_error_code_t debug_register_logger(debug_logger_t fn)
{
    if(!fn) { return PLCTAG_ERR_NULL_PTR; }

    if(!atomic_i32_cas(&logger_state, LOGGER_NONE, LOGGER_BUSY)) { return PLCTAG_ERR_DUPLICATE; }

    logger_fn = fn;
    atomic_i32_store(&logger_state, LOGGER_ON);

    return PLCTAG_STATUS_OK;
}


/* from inside the logger, it waits only for the calls on other threads */
extern plctag_error_code_t debug_unregister_logger(void)
{
    int32_t own = debug_in_logger ? 1 : 0;

    if(!atomic_i32_cas(&logger_state, LOGGER_ON, LOGGER_BUSY)) { return PLCTAG_ERR_NOT_FOUND; }

    while(atomic_i32_load(&logger_active) > own) { sleep_ms(1); }

    logger_fn = NULL;
    atomic_i32_store(&logger_state, LOGGER_NONE);

    return PLCTAG_STATUS_OK;
}


extern void debug_set_thread_name(const char *name) { debug_thread_name = name; }


extern void debug_log(const char *file, const char *func, int32_t line, debug_level_t level, int32_t tag_id, const char *fmt,
                      ...)
{
    char buf[DEBUG_LINE_MAX];
    size_t used = format_prefix(buf, sizeof(buf), file, func, line, level, tag_id);
    va_list args;

    va_start(args, fmt);
    (void)vsnprintf(buf + used, sizeof(buf) - used, fmt, args);
    va_end(args);

    write_line(buf, strlen(buf), tag_id, level);
}


extern void debug_dump_bytes(const char *file, const char *func, int32_t line, debug_level_t level, int32_t tag_id,
                             byte_slice_t slice)
{
    uint8_t *data = byte_slice_get_data(slice);
    int32_t len = byte_slice_len(slice);

    for(int32_t row = 0; row < len; row += DEBUG_DUMP_ROW) {
        /* "00016" then " xx" per byte, and a NUL */
        char text[5 + (3 * DEBUG_DUMP_ROW) + 1];
        size_t used = 0;

        (void)snprintf(text, sizeof(text), "%05" PRId32, row);
        used = strlen(text);

        for(int32_t i = row; i < len && i < row + DEBUG_DUMP_ROW; i++) {
            (void)snprintf(text + used, sizeof(text) - used, " %02x", (unsigned)data[i]);
            used += 3;
        }

        debug_log(file, func, line, level, tag_id, "%s", text);
    }
}


/* "2026-12-09 10:11:12.123456 io tag(5) DETAIL io.c:send_next_op:212 "; returns the bytes written */
static size_t format_prefix(char *buf, size_t size, const char *file, const char *func, int32_t line, debug_level_t level,
                            int32_t tag_id)
{
    struct tm tm;
    int32_t usec = 0;
    const char *name = debug_thread_name ? debug_thread_name : "app";
    int n = 0;

    wall_time(&tm, &usec);

    n = snprintf(buf, size, "%04d-%02d-%02d %02d:%02d:%02d.%06" PRId32 " %s tag(%" PRId32 ") %s %s:%s:%" PRId32 " ",
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, usec, name, tag_id,
                 debug_level_names[level], base_name(file), func, line);

    if(n < 0) { n = 0; }
    if((size_t)n >= size) { n = (int)(size - 1); }

    return (size_t)n;
}


/* local wall-clock time with microseconds */
static void wall_time(struct tm *tm_out, int32_t *usec_out)
{
#ifdef _WIN32
    FILETIME ft;
    FILETIME local_ft;
    SYSTEMTIME st;
    ULARGE_INTEGER ticks;

    GetSystemTimePreciseAsFileTime(&ft);
    FileTimeToLocalFileTime(&ft, &local_ft);
    FileTimeToSystemTime(&local_ft, &st);

    ticks.LowPart = local_ft.dwLowDateTime;
    ticks.HighPart = local_ft.dwHighDateTime;

    memset(tm_out, 0, sizeof(*tm_out));
    tm_out->tm_year = st.wYear - 1900;
    tm_out->tm_mon = st.wMonth - 1;
    tm_out->tm_mday = st.wDay;
    tm_out->tm_hour = st.wHour;
    tm_out->tm_min = st.wMinute;
    tm_out->tm_sec = st.wSecond;

    /* FILETIME counts 100 ns ticks */
    *usec_out = (int32_t)((ticks.QuadPart % 10000000ULL) / 10ULL);
#else
    struct timespec ts;
    time_t secs;

    clock_gettime(CLOCK_REALTIME, &ts);
    secs = ts.tv_sec;
    localtime_r(&secs, tm_out);

    *usec_out = (int32_t)(ts.tv_nsec / 1000);
#endif
}


static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    const char *backslash = strrchr(path, '\\');

    if(backslash > slash) { slash = backslash; }

    return slash ? slash + 1 : path;
}


/* ends the line with "...\n" when it filled the buffer, else "\n", and gives it to the logger or writes it */
static void write_line(char *buf, size_t used, int32_t tag_id, debug_level_t level)
{
    FILE *out = debug_out ? debug_out : stderr;

    if(used >= DEBUG_LINE_MAX - 1) {
        memcpy(buf + DEBUG_LINE_MAX - 5, "...\n", 5);
    } else {
        buf[used] = '\n';
        buf[used + 1] = 0;
    }

    if(call_logger(tag_id, level, buf)) { return; }

    fputs(buf, out);
    fflush(out);
}


/* counted in logger_active before logger_state is read, so unregister's drain sees every call that reads logger_fn */
static bool call_logger(int32_t tag_id, debug_level_t level, const char *line)
{
    bool called = false;

    if(debug_in_logger) { return false; }

    atomic_i32_add(&logger_active, 1);

    if(atomic_i32_load(&logger_state) == LOGGER_ON) {
        debug_in_logger = true;
        logger_fn(tag_id, (int32_t)level, line);
        debug_in_logger = false;
        called = true;
    }

    atomic_i32_add(&logger_active, -1);

    return called;
}

