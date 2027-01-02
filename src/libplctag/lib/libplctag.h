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

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif


#if defined(_WIN32) || defined(WIN32) || defined(WIN64) || defined(_WIN64)
#    ifdef __cplusplus
#        define C_FUNC extern "C"
#    else
#        define C_FUNC
#    endif

#    if defined(LIBPLCTAGDLL_EXPORTS) && !defined(LIBPLCTAG_STATIC)
#        define LIB_EXPORT __declspec(dllexport)
#    else
#        define LIB_EXPORT extern
#    endif

#else
#    if defined(LIBPLCTAGDLL_EXPORTS) && !defined(LIBPLCTAG_STATIC)
#        define LIB_EXPORT __attribute__((visibility("default")))
#    else
#        define LIB_EXPORT extern
#    endif
#endif

/* Experimental API marker - generates compiler warnings when used */
#if defined(_MSC_VER)
/* MSVC */
#    define LIBPLCTAG_EXPERIMENTAL __declspec(deprecated("This function is experimental and may change in future releases"))
#elif defined(__GNUC__) || defined(__clang__)
/* GCC and Clang */
#    define LIBPLCTAG_EXPERIMENTAL __attribute__((deprecated("This function is experimental and may change in future releases")))
#else
/* Unknown compiler - no warning */
#    define LIBPLCTAG_EXPERIMENTAL
#endif


/* library internal status and error codes - generated from error_codes.def */
typedef enum {
    PLCTAG_STATUS_PENDING = 1,
    PLCTAG_STATUS_OK = 0,
    PLCTAG_ERR_ABORT = -1,
    PLCTAG_ERR_BAD_CONFIG = -2,
    PLCTAG_ERR_BAD_CONNECTION = -3,
    PLCTAG_ERR_BAD_DATA = -4,
    PLCTAG_ERR_BAD_DEVICE = -5,
    PLCTAG_ERR_BAD_GATEWAY = -6,
    PLCTAG_ERR_BAD_PARAM = -7,
    PLCTAG_ERR_BAD_REPLY = -8,
    PLCTAG_ERR_BAD_STATUS = -9,
    PLCTAG_ERR_CLOSE = -10,
    PLCTAG_ERR_CREATE = -11,
    PLCTAG_ERR_DUPLICATE = -12,
    PLCTAG_ERR_ENCODE = -13,
    PLCTAG_ERR_MUTEX_DESTROY = -14,
    PLCTAG_ERR_MUTEX_INIT = -15,
    PLCTAG_ERR_MUTEX_LOCK = -16,
    PLCTAG_ERR_MUTEX_UNLOCK = -17,
    PLCTAG_ERR_NOT_ALLOWED = -18,
    PLCTAG_ERR_NOT_FOUND = -19,
    PLCTAG_ERR_NOT_IMPLEMENTED = -20,
    PLCTAG_ERR_NO_DATA = -21,
    PLCTAG_ERR_NO_MATCH = -22,
    PLCTAG_ERR_NO_MEM = -23,
    PLCTAG_ERR_NO_RESOURCES = -24,
    PLCTAG_ERR_NULL_PTR = -25,
    PLCTAG_ERR_OPEN = -26,
    PLCTAG_ERR_OUT_OF_BOUNDS = -27,
    PLCTAG_ERR_READ = -28,
    PLCTAG_ERR_REMOTE_ERR = -29,
    PLCTAG_ERR_THREAD_CREATE = -30,
    PLCTAG_ERR_THREAD_JOIN = -31,
    PLCTAG_ERR_TIMEOUT = -32,
    PLCTAG_ERR_TOO_LARGE = -33,
    PLCTAG_ERR_TOO_SMALL = -34,
    PLCTAG_ERR_UNSUPPORTED = -35,
    PLCTAG_ERR_WINSOCK = -36,
    PLCTAG_ERR_WRITE = -37,
    PLCTAG_ERR_PARTIAL = -38,
    PLCTAG_ERR_BUSY = -39
} plctag_error_code_t;


/**
 * @brief Convert error code to human-readable string.
 *
 * Takes one of the error codes and turns it into a const char * suitable
 * for printing.
 *
 * @param err Error code to decode.
 * @return Human-readable error string.
 */

LIB_EXPORT const char *plc_tag_decode_error(int err);


/**
 * @brief Debug Level Definitions.
 *
 * This is the canonical list of debug levels used throughout the library.
 * Debug levels control the verbosity of library output.
 * This is the canonical list of debug levels used throughout the library.
 * From this list the debug level name strings used in the debug functions are derived.
 */

/** Debug level constants - generated from debug_levels.def */
typedef enum {
    PLCTAG_DEBUG_NONE = 0,
    PLCTAG_DEBUG_ERROR = 1,
    PLCTAG_DEBUG_WARN = 2,
    PLCTAG_DEBUG_INFO = 3,
    PLCTAG_DEBUG_DETAIL = 4,
    PLCTAG_DEBUG_SPEW = 5
} plctag_debug_level_t;

LIB_EXPORT void plc_tag_set_debug_level(int debug_level);


/**
 * @brief Debug Module Definitions.
 *
 * The following module IDs can be used with the module-specific debug functions.
 * Each module represents a different subsystem within libplctag and can have its
 * own independent debug level setting.
 *
 * This is the canonical list of module IDs used throughout the library.
 *
 * @note Do not rely on these values remaining constant between library versions
 *       as they will likely be added to in future releases.
 */

/* Debug module IDs - sequential integer values, used as array indices */
typedef enum {
    PLCTAG_MODULE_LIB = 0,
    PLCTAG_MODULE_INIT = 1,
    PLCTAG_MODULE_VERSION = 2,
    PLCTAG_MODULE_UTILS = 3,
    PLCTAG_MODULE_AB_SESSION = 4,
    PLCTAG_MODULE_AB_PCCC = 5,
    PLCTAG_MODULE_AB_CIP = 6,
    PLCTAG_MODULE_AB_COMMON = 7,
    PLCTAG_MODULE_AB_EIP_CIP = 8,
    PLCTAG_MODULE_AB_EIP_CIP_SPECIAL = 9,
    PLCTAG_MODULE_AB_EIP_LGX_PCCC = 10,
    PLCTAG_MODULE_AB_EIP_PLC5_PCCC = 11,
    PLCTAG_MODULE_AB_EIP_PLC5_DHP = 12,
    PLCTAG_MODULE_AB_EIP_SLC_PCCC = 13,
    PLCTAG_MODULE_AB_EIP_SLC_DHP = 14,
    PLCTAG_MODULE_AB_ERROR = 15,
    PLCTAG_MODULE_OMRON_CONN = 16,
    PLCTAG_MODULE_OMRON_CIP = 17,
    PLCTAG_MODULE_OMRON_COMMON = 18,
    PLCTAG_MODULE_OMRON_STANDARD_TAG = 19,
    PLCTAG_MODULE_OMRON_RAW_TAG = 20,
    PLCTAG_MODULE_MODBUS = 21,
    PLCTAG_MODULE_SYSTEM = 22,
    PLCTAG_MODULE_PLATFORM = 23,
    PLCTAG_MODULE_AB_CONNECTION = 24,
    PLCTAG_MODULE_MB_CONNECTION = 25,
    PLCTAG_MODULE_OMRON_CONNECTION = 26
} plctag_debug_module_t;


/**
 * @brief Set debug level for a specific module.
 *
 * Allows fine-grained control over debug output by setting the debug level
 * for a specific module independently of the global debug level.
 *
 * @param module Module ID from the plctag_debug_module_t enum.
 * @param debug_level Debug level value (same as plc_tag_set_debug_level()).
 * @return PLCTAG_STATUS_OK on success, PLCTAG_ERR_BAD_PARAM if arguments are out of range.
 */
LIB_EXPORT int plc_tag_set_debug_module_level(plctag_debug_module_t module, int debug_level);


/**
 * @brief Get the debug level for a specific module.
 *
 * @param module Module ID from the plctag_debug_module_t enum.
 * @return Current debug level for the specified module.
 */
LIB_EXPORT int plc_tag_get_debug_module_level(plctag_debug_module_t module);


/**
 * @brief Get the current global debug level.
 *
 * @return Current global debug level set by plc_tag_set_debug_level().
 */
LIB_EXPORT int plc_tag_get_debug_level(void);


/**
 * @brief Check that the library supports the required API version.
 *
 * The version is passed as integers with the following semantics:
 * - ver_major: major version of the library (must be an exact match).
 * - ver_minor: minor version (library version must be >= requested).
 * - ver_patch: patch version (must be >= requested if minor matches; any patch is accepted if library minor > requested).
 *
 * @param req_major Required major version number.
 * @param req_minor Required minor version number.
 * @param req_patch Required patch version number.
 * @return PLCTAG_STATUS_OK if version is compatible, PLCTAG_ERR_UNSUPPORTED if not.
 *
 * @note Example: To check for version 2.1.4, call plc_tag_check_lib_version(2, 1, 4).
 */

LIB_EXPORT int plc_tag_check_lib_version(int req_major, int req_minor, int req_patch);


/**
 * @defgroup Tag_Operations Tag Operations.
 * @brief Public API for tag operations.
 *
 * These functions are implemented in a protocol-specific manner.
 *
 * Timeouts.  plc_tag_create(), plc_tag_create_ex(), plc_tag_create_from_tag(), plc_tag_read()
 * and plc_tag_write() take a timeout in milliseconds:
 *
 *   < 0  error: PLCTAG_ERR_BAD_PARAM, nothing is started.
 *   = 0  start the operation and return at once.  The result is usually PLCTAG_STATUS_PENDING;
 *        the application tracks completion by polling plc_tag_status() or with a callback.
 *   > 0  start the operation and wait up to timeout ms for it to complete.  Returns its result,
 *        or PLCTAG_ERR_TIMEOUT if it has not completed by then: a timed-out read or write is
 *        aborted, and a timed-out create destroys the new tag.
 *
 * The attribute connection_max_reply_wait_ms is another limit, for the connection: the longest wait for
 * it to open and for the device's reply to each request, 10 seconds by default.  If it passes, the
 * library drops the connection and connects again.  Reads and writes that got no reply end with
 * PLCTAG_ERR_BAD_CONNECTION, also in a call whose timeout is longer.  A create goes on.
 *
 * A timeout greater than zero is refused with PLCTAG_ERR_NOT_ALLOWED inside a tag callback or
 * the logger callback.
 * @{
 */

/**
 * @brief Create a new tag based on an attribute string.
 *
 * Creates a new tag based on the passed attribute string. The attributes
 * are protocol-specific. The only required part of the string is the key-value pair
 * "protocol=XXX" where XXX is one of the supported protocol types.
 *
 * With a timeout greater than zero, the function waits up to that many milliseconds for the
 * tag to finish being created.  With a timeout of zero it returns the handle at once; the
 * application polls plc_tag_status() while it is PLCTAG_STATUS_PENDING, until it changes to
 * PLCTAG_STATUS_OK or a PLCTAG_ERR_xyz error code, or waits for PLCTAG_EVENT_CREATED.
 * A negative timeout is an error.
 *
 * A timed create that fails, PLCTAG_ERR_TIMEOUT included, returns only the error: there is no
 * handle, and the callback (plc_tag_create_ex()) is never called.  A timed create that succeeds
 * delivers PLCTAG_EVENT_CREATED before it returns.
 *
 * @param attrib_str Protocol-specific attribute string (must include "protocol=XXX").  It ends in a
 *                   zero byte and has at most 65535 characters; a longer one is PLCTAG_ERR_TOO_LARGE.
 * @param timeout Milliseconds to wait for creation: <0 error, 0 return at once, >0 wait.
 * @return Opaque tag handle (>0 on success, <0 on error with PLCTAG_ERR_xyz code).
 */

LIB_EXPORT int32_t plc_tag_create(const char *attrib_str, int timeout);


/**
 * @brief Create a new tag with callback support.
 *
 * Extended version of plc_tag_create() with the addition of a callback function
 * and user-supplied data pointer.
 *
 * The callback will be set as early as possible in the creation process,
 * allowing early creation-time events to be sent to user code.
 *
 * @param attrib_str Protocol-specific attribute string, as for plc_tag_create().
 * @param tag_callback_func Callback function for tag events.
 * @param userdata User-supplied data pointer passed to callback.
 * @param timeout Milliseconds to wait for creation: <0 error, 0 return at once, >0 wait.
 * @return Opaque tag handle (>0 on success, <0 on error with PLCTAG_ERR_xyz code).
 */

LIB_EXPORT int32_t plc_tag_create_ex(const char *attrib_str,
                                     void (*tag_callback_func)(int32_t tag_id, int event, int status, void *userdata),
                                     void *userdata, int timeout);


/**
 * @brief Create a new tag based on an existing tag.
 *
 * The new tag reuses the source tag's underlying connection.  The source can be a data tag or an
 * "@connection" tag.  Connection attributes (protocol, gateway, path, plc, connection_group_id) and
 * the connection's own settings, such as connection_inactivity_timeout_ms, come from that connection.
 * They are ignored in attrib_str, even if they differ.  Only use_connected_msg is checked: a value
 * that does not match the connection fails the create with PLCTAG_ERR_BAD_PARAM.  Left out, it has its
 * default value, so repeat use_connected_msg=0 if the source's connection was created with it.
 *
 * @param src_tag_id Source tag ID to copy attributes from.
 * @param attrib_str additional attributes for a tag based on the protocol and device of the source tag.
 *                   The same length limit applies as for plc_tag_create().
 * @param tag_callback_func Callback function for tag events.
 * @param userdata User-supplied data pointer passed to callback.
 * @param timeout Milliseconds to wait for creation: <0 error, 0 return at once, >0 wait.
 * @return Opaque tag handle (>0 on success, <0 on error with PLCTAG_ERR_xyz code).
 */
LIB_EXPORT int32_t plc_tag_create_from_tag(int32_t src_tag_id, const char *attrib_str,
                                           void (*tag_callback_func)(int32_t tag_id, int event, int status, void *userdata),
                                           void *userdata, int timeout);


/**
 * @brief Shut down the library and release all resources.
 *
 * Some systems may not call the atexit() handlers. In those cases, wrappers should
 * call this function before unloading the library or terminating. Most OSes cleanly
 * recover all system resources when a process terminates, so this may not be necessary.
 *
 * Tags still open are destroyed; each one's callback gets PLCTAG_EVENT_DESTROYED.
 *
 * Refused with PLCTAG_ERR_NOT_ALLOWED from inside a tag callback or the logger callback.
 *
 * @note Normally you do not need to call this function. This is only for certain
 *       wrappers or operating environments that prevent normal exit handlers from working.
 *
 * @return PLCTAG_STATUS_OK, or a PLCTAG_ERR_xyz code.
 */

LIB_EXPORT int32_t plc_tag_shutdown(void);


/**
 * @brief Data types, the same for every PLC type.
 *
 * The "data_type" of a tag or a UDT field in the JSON of @tags and @udt/N is one of these names
 * without the PLCTAG_TYPE_ prefix, such as "INT32".  The numbers do not change; new types go at the end.
 */
typedef enum {
    PLCTAG_TYPE_UNKNOWN = 0,     /* The library has no type for what the PLC reported */
    PLCTAG_TYPE_BOOL = 1,        /* One BOOL */
    PLCTAG_TYPE_BOOL_ARRAY = 2,  /* An array of BOOL; how the bits are packed depends on the PLC */
    PLCTAG_TYPE_INT8 = 3,        /* Signed 8-bit integer */
    PLCTAG_TYPE_INT16 = 4,       /* Signed 16-bit integer */
    PLCTAG_TYPE_INT32 = 5,       /* Signed 32-bit integer, or an enumeration */
    PLCTAG_TYPE_INT64 = 6,       /* Signed 64-bit integer */
    PLCTAG_TYPE_UINT8 = 7,       /* Unsigned 8-bit integer or 8-bit string of bits */
    PLCTAG_TYPE_UINT16 = 8,      /* Unsigned 16-bit integer or 16-bit string of bits */
    PLCTAG_TYPE_UINT32 = 9,      /* Unsigned 32-bit integer or 32-bit string of bits */
    PLCTAG_TYPE_UINT64 = 10,     /* Unsigned 64-bit integer or 64-bit string of bits */
    PLCTAG_TYPE_FLOAT32 = 11,    /* 32-bit floating point */
    PLCTAG_TYPE_FLOAT64 = 12,    /* 64-bit floating point */
    PLCTAG_TYPE_STRING = 13,     /* A string; the layout is given by the str_* attributes */
    PLCTAG_TYPE_DATE = 14,       /* A date */
    PLCTAG_TYPE_TIME = 15,       /* A length of time */
    PLCTAG_TYPE_TIME_OF_DAY = 16, /* A time of day */
    PLCTAG_TYPE_DATE_TIME = 17,  /* A date and time of day */
    PLCTAG_TYPE_UDT = 18,        /* A structure */
    PLCTAG_TYPE_UNION = 19,      /* A union */
    PLCTAG_TYPE_BCD16 = 20,      /* 4 BCD digits in 16 bits */
    PLCTAG_TYPE_BCD32 = 21,      /* 8 BCD digits in 32 bits */
    PLCTAG_TYPE_BCD64 = 22       /* 16 BCD digits in 64 bits */
} plctag_type_t;

/**
 * @brief Connection Status Values.
 *
 * Values returned by plc_tag_get_int_attribute() when querying
 * the "connection_status" attribute on a tag.
 */
typedef enum {
    PLCTAG_CONN_STATUS_UP = 0,            /* Connected and ready for operations */
    PLCTAG_CONN_STATUS_DOWN = 1,          /* Not connected */
    PLCTAG_CONN_STATUS_DISCONNECTING = 2, /* In process of disconnecting */
    PLCTAG_CONN_STATUS_CONNECTING = 3,    /* In process of connecting */
    PLCTAG_CONN_STATUS_IDLE_WAIT = 4,     /* Waiting to reconnect after idle disconnect */
    PLCTAG_CONN_STATUS_ERR_WAIT = 5       /* Waiting to reconnect after error */
} plc_tag_conn_status_t;


/**
 * @brief Tag event type enumeration.
 *
 * Event types that trigger tag callbacks:
 * - PLCTAG_EVENT_READ_STARTED: Tag read operation has started.
 * - PLCTAG_EVENT_READ_COMPLETED: Tag read operation has completed.
 * - PLCTAG_EVENT_WRITE_STARTED: Tag write operation has started.
 * - PLCTAG_EVENT_WRITE_COMPLETED: Tag write operation has completed.
 * - PLCTAG_EVENT_ABORTED: Deprecated and no longer raised.  An aborted operation raises its COMPLETED event
 *   with PLCTAG_ERR_ABORT.
 * - PLCTAG_EVENT_DESTROYED: Tag is being destroyed.  The last event of a tag.
 * - PLCTAG_EVENT_CREATED: The tag's create has ended, with its result.  Raised once per tag, and not
 *   to a callback registered after the create ended.
 *
 * Reads and writes, from plc_tag_read() and plc_tag_write() or automatic (auto_sync_read_ms,
 * auto_sync_write_ms):
 * - An operation that starts raises one READ_STARTED/WRITE_STARTED with PLCTAG_STATUS_OK and later
 *   one READ_COMPLETED/WRITE_COMPLETED with its result: PLCTAG_STATUS_OK, an error,
 *   PLCTAG_ERR_TIMEOUT if a timed call ran out of time, PLCTAG_ERR_ABORT if it was aborted by
 *   plc_tag_abort() or from the STARTED callback, or PLCTAG_ERR_BUSY for a read ended by new data
 *   for an automatic write.  A read answered from the read cache starts and completes at once.
 * - A call refused before anything starts (a bad timeout, a timed call from a callback, a tag whose
 *   create failed, another operation in flight) raises one STARTED carrying the error, and no
 *   COMPLETED.  The call returns the same error.
 */

typedef enum {
    PLCTAG_EVENT_READ_STARTED = 1,    /* Read operation started */
    PLCTAG_EVENT_READ_COMPLETED = 2,  /* Read operation completed */
    PLCTAG_EVENT_WRITE_STARTED = 3,   /* Write operation started */
    PLCTAG_EVENT_WRITE_COMPLETED = 4, /* Write operation completed */
    PLCTAG_EVENT_ABORTED = 5,         /* Deprecated, no longer raised: see the COMPLETED event's PLCTAG_ERR_ABORT */
    PLCTAG_EVENT_DESTROYED = 6,       /* Tag destroyed */
    PLCTAG_EVENT_CREATED = 7,         /* Tag created */

    /* Connection status events */
    /* Connection status events: PLCTAG_EVENT_CONN_STATUS_OFFSET plus the plc_tag_conn_status_t value.
     * A new connection status needs its event here, and PLCTAG_EVENT_MAX moved to it. */
    PLCTAG_EVENT_CONN_STATUS_OFFSET = 100, /* Base offset for connection status change events */
    PLCTAG_EVENT_CONN_STATUS_UP = PLCTAG_EVENT_CONN_STATUS_OFFSET + PLCTAG_CONN_STATUS_UP,
    PLCTAG_EVENT_CONN_STATUS_DOWN = PLCTAG_EVENT_CONN_STATUS_OFFSET + PLCTAG_CONN_STATUS_DOWN,
    PLCTAG_EVENT_CONN_STATUS_DISCONNECTING = PLCTAG_EVENT_CONN_STATUS_OFFSET + PLCTAG_CONN_STATUS_DISCONNECTING,
    PLCTAG_EVENT_CONN_STATUS_CONNECTING = PLCTAG_EVENT_CONN_STATUS_OFFSET + PLCTAG_CONN_STATUS_CONNECTING,
    PLCTAG_EVENT_CONN_STATUS_IDLE_WAIT = PLCTAG_EVENT_CONN_STATUS_OFFSET + PLCTAG_CONN_STATUS_IDLE_WAIT,
    PLCTAG_EVENT_CONN_STATUS_ERR_WAIT = PLCTAG_EVENT_CONN_STATUS_OFFSET + PLCTAG_CONN_STATUS_ERR_WAIT,

    PLCTAG_EVENT_MAX = PLCTAG_EVENT_CONN_STATUS_ERR_WAIT /* Maximum event type value */
} plctag_event_t;

/**
 * @brief Register a callback function for tag events.
 *
 * Registers the passed callback function with the tag. Only one callback function
 * may be registered on a tag at a time.
 *
 * Once registered, the callback will be invoked for these events:
 * - PLCTAG_EVENT_READ_STARTED: When a tag read operation starts.
 * - PLCTAG_EVENT_READ_COMPLETED: When a tag read operation completes.
 * - PLCTAG_EVENT_WRITE_STARTED: When a tag write operation starts.
 * - PLCTAG_EVENT_WRITE_COMPLETED: When a tag write operation completes.
 * - PLCTAG_EVENT_ABORTED: Deprecated and no longer raised.
 * - PLCTAG_EVENT_DESTROYED: When a tag is being destroyed.
 * - PLCTAG_EVENT_CREATED: When a tag is created.
 *
 * @warning The callback is called with the tag's internal mutex held, on a library thread or on
 *          an application thread that is inside an API call. The mutex keeps another thread from
 *          removing the callback or its user data while it runs: plc_tag_unregister_callback()
 *          and plc_tag_destroy() on another thread wait for it to return. YOU are responsible for
 *          ensuring all client application data structures accessed by the callback are
 *          thread-safe.
 *
 * @warning Do not perform blocking operations in the callback. This will degrade
 *          library performance or cause failures. The callback may call functions on its own
 *          tag, but plc_tag_lock(), plc_tag_shutdown(), and creates, reads and writes with a
 *          timeout greater than zero return PLCTAG_ERR_NOT_ALLOWED. Do not wait for a lock or a
 *          thread that may be waiting for this tag: that is a deadlock.
 *
 * @warning When the callback is called with PLCTAG_EVENT_DESTROYED, do not call
 *          any tag functions as they are not guaranteed to work and may hang or fail.
 *
 * @param tag_id The tag ID handle returned by plc_tag_create().
 * @param tag_callback_func Callback function pointer.
 * @return PLCTAG_STATUS_OK on success, PLCTAG_ERR_DUPLICATE if a callback is already registered.
 */

LIB_EXPORT int plc_tag_register_callback(int32_t tag_id, void (*tag_callback_func)(int32_t tag_id, int event, int status));

/**
 * @brief Register a callback function for tag events with user data.
 *
 * Extended version of plc_tag_register_callback() that includes a user-supplied
 * data pointer passed to the callback function.
 *
 * @param tag_id The tag ID handle returned by plc_tag_create().
 * @param tag_callback_func Callback function pointer.
 * @param userdata User-supplied data pointer passed to callback.
 * @return PLCTAG_STATUS_OK on success, PLCTAG_ERR_DUPLICATE if a callback is already registered.
 *
 * @see plc_tag_register_callback()
 */

LIB_EXPORT int plc_tag_register_callback_ex(int32_t tag_id,
                                            void (*tag_callback_func)(int32_t tag_id, int event, int status, void *userdata),
                                            void *userdata);


/*
 * plc_tag_unregister_callback
 *
 * This function removes the callback already registered on the tag.
 *
 * Return values:
 *
 * The function returns PLCTAG_STATUS_OK if there was a registered callback and removing it went well.
 * An error of PLCTAG_ERR_NOT_FOUND is returned if there was no registered callback.
 */

LIB_EXPORT int plc_tag_unregister_callback(int32_t tag_id);


/*
 * plc_tag_register_logger
 *
 * This function registers the passed callback function with the library.  Only one callback function
 * may be registered with the library at a time!
 *
 * Once registered, the function will be called with any logging message that is normally printed due
 * to the current log level setting.
 *
 * WARNING: the callback will usually be called when the internal tag API mutex is held.   You cannot
 * call any tag functions within the callback!
 *
 * Return values:
 *
 * If there is already a callback registered, the function will return PLCTAG_ERR_DUPLICATE.   Only one callback
 * function may be registered at a time on each tag.
 *
 * If all is successful, the function will return PLCTAG_STATUS_OK.
 */

LIB_EXPORT int plc_tag_register_logger(void (*log_callback_func)(int32_t tag_id, int debug_level, const char *message));


/*
 * plc_tag_unregister_logger
 *
 * This function removes the logger callback already registered for the library.
 *
 * Return values:
 *
 * The function returns PLCTAG_STATUS_OK if there was a registered callback and removing it went well.
 * An error of PLCTAG_ERR_NOT_FOUND is returned if there was no registered callback.
 * PLCTAG_ERR_NOT_ALLOWED is returned when called from inside the logger callback, as is
 * plc_tag_register_logger().
 */

LIB_EXPORT int plc_tag_unregister_logger(void);


/*
 * plc_tag_lock
 *
 * Deprecated.  In new code, put a lock of your own, such as a mutex, around the calls that belong together.
 *
 * Lock the tag against use by other threads.  Because operations on a tag are
 * very much asynchronous, actions like getting and extracting the data from
 * a tag take more than one API call.  If more than one thread is using the same tag,
 * then the internal state of the tag will get broken and you will probably experience
 * a crash.
 *
 * This should be used to initially lock a tag when starting operations with it
 * followed by a call to plc_tag_unlock when you have everything you need from the tag.
 *
 * Refused with PLCTAG_ERR_NOT_ALLOWED on a tag with destroy_tag_after_idle_sec set: the
 * library destroys such a tag on its own, and the lock would go with it without the
 * application knowing.  Also refused inside a tag callback or the logger callback.
 *
 * A call waiting for a lock that another thread holds returns PLCTAG_ERR_NOT_FOUND if the
 * tag is destroyed meanwhile.
 */


LIB_EXPORT int plc_tag_lock(int32_t tag);


/*
 * plc_tag_unlock
 *
 * Deprecated, see plc_tag_lock().
 *
 * The opposite action of plc_tag_unlock.  This allows other threads to access the
 * tag.
 */

LIB_EXPORT int plc_tag_unlock(int32_t tag);


/*
 * plc_tag_abort
 *
 * Abort any outstanding IO to the PLC.  If there is something in flight, then
 * it is marked invalid.  Note that this does not abort anything that might
 * be still processing in the report PLC.
 *
 * A read or write in flight ends with its COMPLETED event and PLCTAG_ERR_ABORT.  With nothing in
 * flight, nothing happens: no event, and the status is PLCTAG_STATUS_OK.
 *
 * This is a function provided by the underlying protocol implementation.
 */
LIB_EXPORT int plc_tag_abort(int32_t tag);


/*
 * plc_tag_destroy
 *
 * This frees all resources associated with the tag.  Internally, it may result in closed
 * connections etc.   This calls through to a protocol-specific function.
 *
 * This is a function provided by the underlying protocol implementation.
 */
LIB_EXPORT int plc_tag_destroy(int32_t tag);


/*
 * plc_tag_read
 *
 * Start a read.  A negative timeout is an error (PLCTAG_ERR_BAD_PARAM).  With a timeout of
 * zero, return at once, normally with PLCTAG_STATUS_PENDING; the application tracks completion
 * with plc_tag_status() or PLCTAG_EVENT_READ_COMPLETED.  With a timeout greater than zero, wait
 * until the read completes or the timeout passes, whichever is first, and return the result or
 * PLCTAG_ERR_TIMEOUT.  A read that times out is aborted.
 *
 * If the device does not answer within connection_max_reply_wait_ms, the read ends with
 * PLCTAG_ERR_BAD_CONNECTION.  If the connection fails for another reason, the read is sent again.
 *
 * This is a function provided by the underlying protocol implementation.
 */
LIB_EXPORT int plc_tag_read(int32_t tag, int timeout);


/*
 * plc_tag_status
 *
 * Return the current status of the tag.  This will be PLCTAG_STATUS_PENDING if there is
 * an uncompleted IO operation.  It will be PLCTAG_STATUS_OK if everything is fine.  Other
 * errors will be returned as appropriate.
 *
 * This is a function provided by the underlying protocol implementation.
 */
LIB_EXPORT int plc_tag_status(int32_t tag);


/*
 * plc_tag_write
 *
 * Start a write.  A negative timeout is an error (PLCTAG_ERR_BAD_PARAM).  With a timeout of
 * zero, return at once, normally with PLCTAG_STATUS_PENDING; the application tracks completion
 * with plc_tag_status() or PLCTAG_EVENT_WRITE_COMPLETED.  With a timeout greater than zero, wait
 * until the write completes or the timeout passes, whichever is first, and return the result or
 * PLCTAG_ERR_TIMEOUT.  A write that times out is aborted.  The write is complete when the device
 * has acknowledged it.
 *
 * If the connection fails when the device can already have the write, the write ends with
 * PLCTAG_ERR_BAD_CONNECTION and is not sent again: the device may have done it, or a part of it.  The
 * same is true after PLCTAG_ERR_TIMEOUT and PLCTAG_ERR_ABORT.  Read the value back before writing
 * again.  A write that did not reach the device goes out when the device can be reached again, until it
 * times out or is aborted: with a timeout of zero, that can be much later.  This is best effort: in rare
 * cases a device can still get a write twice.  With a timeout that is not longer than
 * connection_max_reply_wait_ms, a missing reply never makes the library send the write again.
 *
 * Automatic writes (auto_sync_write_ms) are sent again until the device answers, always with the newest
 * data of the tag.  The device can get a value more than once, or late.
 *
 * This is a function provided by the underlying protocol implementation.
 */
LIB_EXPORT int plc_tag_write(int32_t tag, int timeout);


/*
 * Tag data accessors.
 */

/*
 * attributes
 *
 * An attribute name ends in a zero byte and has at most 255 characters.  For a longer one these calls
 * return PLCTAG_ERR_TOO_LARGE, or default_value if they take one.
 */
LIB_EXPORT int plc_tag_get_int_attribute(int32_t tag, const char *attrib_name, int default_value);
LIB_EXPORT int plc_tag_set_int_attribute(int32_t tag, const char *attrib_name, int new_value);

/*
 * Return the value of a 64-bit integer attribute, or default_value if the attribute is unknown or
 * is not a 64-bit integer.  32-bit integer attributes are read with plc_tag_get_int_attribute().
 */
LIB_EXPORT int64_t plc_tag_get_int64_attribute(int32_t tag, const char *attrib_name, int64_t default_value);

LIB_EXPORT int plc_tag_get_byte_array_attribute(int32_t tag, const char *attrib_name, uint8_t *buffer, int buffer_length);

/*
 * Return the size in bytes of an attribute's value, or a negative error code.  An integer
 * attribute reports the width of its integer: 4, or 8 for a 64-bit one.  A byte array attribute reports its current
 * length, which is the buffer size to pass to plc_tag_get_byte_array_attribute().
 */
LIB_EXPORT int plc_tag_get_attribute_size(int32_t tag, const char *attrib_name);

LIB_EXPORT int plc_tag_get_size(int32_t tag);
/* return the old size or negative for errors. */
LIB_EXPORT int plc_tag_set_size(int32_t tag, int new_size);

LIB_EXPORT int plc_tag_get_bit(int32_t tag, int offset_bit);
LIB_EXPORT int plc_tag_set_bit(int32_t tag, int offset_bit, int val);

LIB_EXPORT uint64_t plc_tag_get_uint64(int32_t tag, int offset);
LIB_EXPORT int plc_tag_set_uint64(int32_t tag, int offset, uint64_t val);

LIB_EXPORT int64_t plc_tag_get_int64(int32_t tag, int offset);
LIB_EXPORT int plc_tag_set_int64(int32_t, int offset, int64_t val);


LIB_EXPORT uint32_t plc_tag_get_uint32(int32_t tag, int offset);
LIB_EXPORT int plc_tag_set_uint32(int32_t tag, int offset, uint32_t val);

LIB_EXPORT int32_t plc_tag_get_int32(int32_t tag, int offset);
LIB_EXPORT int plc_tag_set_int32(int32_t, int offset, int32_t val);


LIB_EXPORT uint16_t plc_tag_get_uint16(int32_t tag, int offset);
LIB_EXPORT int plc_tag_set_uint16(int32_t tag, int offset, uint16_t val);

LIB_EXPORT int16_t plc_tag_get_int16(int32_t tag, int offset);
LIB_EXPORT int plc_tag_set_int16(int32_t, int offset, int16_t val);


LIB_EXPORT uint8_t plc_tag_get_uint8(int32_t tag, int offset);
LIB_EXPORT int plc_tag_set_uint8(int32_t tag, int offset, uint8_t val);

LIB_EXPORT int8_t plc_tag_get_int8(int32_t tag, int offset);
LIB_EXPORT int plc_tag_set_int8(int32_t, int offset, int8_t val);


LIB_EXPORT double plc_tag_get_float64(int32_t tag, int offset);
LIB_EXPORT int plc_tag_set_float64(int32_t tag, int offset, double val);

LIB_EXPORT float plc_tag_get_float32(int32_t tag, int offset);
LIB_EXPORT int plc_tag_set_float32(int32_t tag, int offset, float val);

/* raw byte bulk access */
LIB_EXPORT int plc_tag_set_raw_bytes(int32_t id, int offset, uint8_t *buffer, int buffer_length);
LIB_EXPORT int plc_tag_get_raw_bytes(int32_t id, int offset, uint8_t *buffer, int buffer_length);

/* string accessors */

LIB_EXPORT int plc_tag_get_string(int32_t tag_id, int string_start_offset, char *buffer, int buffer_length);
LIB_EXPORT int plc_tag_set_string(int32_t tag_id, int string_start_offset, const char *string_val);
LIB_EXPORT int plc_tag_get_string_length(int32_t tag_id, int string_start_offset);
LIB_EXPORT int plc_tag_get_string_capacity(int32_t tag_id, int string_start_offset);
LIB_EXPORT int plc_tag_get_string_total_length(int32_t tag_id, int string_start_offset);

#ifdef __cplusplus
}
#endif
