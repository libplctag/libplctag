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

#define LIBPLCTAGDLL_EXPORTS (1)

#include <libplctag/lib/libplctag.h>

#include <ctype.h>
#include <float.h>
#include <inttypes.h>
#include <libplctag/lib/init.h>
#include <libplctag/lib/tag.h>
#include <libplctag/lib/version.h>
#include <libplctag/protocols/ab/ab.h>
#include <libplctag/protocols/mb/modbus.h>
#include <limits.h>
#include <platform.h>
#include <stdlib.h>
#include <string.h>
#include <utils/atomic_utils.h>
#include <utils/attr.h>
#include <utils/debug.h>
#include <utils/hash.h>
#include <utils/hashtable.h>
#include <utils/random_utils.h>
#include <utils/rc.h>
#include <utils/vector.h>
#include <utils/time_utils.h>


#define INITIAL_TAG_TABLE_SIZE (201)

/* IDs use the whole positive int32_t range, so a wrap takes 2^31 creates (#681). */
#define TAG_ID_MASK (INT32_MAX)

/* these are only internal to the file */

/* next_tag_id deliberately lives outside lib_instance_t and is never reset by
 * lib_init(): it must keep counting monotonically across shutdown/restart cycles
 * so that a stale tag handle from a previous instance reliably misses the
 * hashtable of the new one, rather than colliding with a live tag. */
static volatile int32_t next_tag_id = 10; /* MAGIC */

/* The library-scoped instance: the tag hashtable, its lookup mutex, and the tag
 * tickler thread/condvar. Allocated with rc_alloc() so its lifetime can be shared
 * safely between "the library is running" (current_instance holds the genesis
 * reference) and "a tag that outlives shutdown still needs it"
 * (tag->instance holds one per tag). */
struct lib_instance_t {
    hashtable_p tags;
    /* hash64() of the tag string -> tag, for tags created with find_or_create_tag=1.  Under tag_lookup_mutex. */
    hashtable_p reuse;
    mutex_t tag_lookup_mutex;
    cond_p tag_tickler_wait;
    thread_p tag_tickler_thread;
    /* set by shutdown before its sweep; a create that finishes later cannot publish.  Under tag_lookup_mutex. */
    bool closing;
};

/* Guards current_instance and building_instance/shutting_down_instance below. Must
 * be a spinlock, not a real mutex: it needs no runtime construction, so it is valid
 * before any other library state exists and after all of it is gone. */
static lock_t instance_lock = LOCK_INIT;

/* The single published instance. NULL means "not running" -- this is the entire
 * gate lib_instance_acquire() checks. Set by lib_instance_publish(), cleared by
 * plc_tag_shutdown(). */
static lib_instance_p current_instance = NULL;

/* Staging for an instance between lib_init() building it and initialize_modules()
 * either publishing it (lib_instance_publish(), once ab_init()/mb_init()
 * have also succeeded) or discarding it (lib_instance_discard_pending(), if one of
 * those fails). Not protected by instance_lock: only initialize_modules() touches
 * it, and only while it is the sole thread inside the library's startup CAS. */
static lib_instance_p building_instance = NULL;

/* Staging for the instance between plc_tag_shutdown() clearing current_instance
 * and lib_teardown() (called later, via destroy_modules()) dropping the last
 * ("genesis") reference. Not protected by instance_lock for the same reason as
 * building_instance: only the single thread running shutdown ever touches it. */
static lib_instance_p shutting_down_instance = NULL;

atomic_bool lib_active = false;

#define TAG_TICKLER_TIMEOUT_MS (100)
#define TAG_TICKLER_TIMEOUT_MIN_MS (10)
static int64_t tag_tickler_wait_timeout_end = 0;


/* helper functions. */
static plc_tag_p lookup_tag(int32_t id);
static int add_tag_lookup(plc_tag_p tag, const char *reuse_str, plc_tag_p *existing);
static int64_t reuse_hash(const char *reuse_str);
static plc_tag_p find_reusable_unsafe(lib_instance_p inst, const char *reuse_str);
static void forget_reusable_unsafe(lib_instance_p inst, plc_tag_p tag);
static plc_tag_p remove_tag_unsafe(lib_instance_p inst, int64_t tag_id);
static int32_t reuse_existing(plc_tag_p tag, int timeout,
                              void (*tag_callback_func)(int32_t tag_id, int event, int status, void *userdata), void *userdata);
static int32_t create_failed(plc_tag_p tag, int32_t rc);
static void destroy_tag_common(plc_tag_p tag);
static bool tag_idle_expired_unsafe(plc_tag_p tag, int64_t now);
static void schedule_next_read_unsafe(plc_tag_p tag, int64_t now);
static void auto_destroy_tag(lib_instance_p inst, plc_tag_p tag);
static int tag_id_inc(int id);
static THREAD_FUNC(tag_tickler_func);
static int plc_tag_abort_impl(plc_tag_p tag);
static int plc_tag_abort_impl_unsafe(plc_tag_p tag);
static int32_t refuse_operation(plc_tag_p tag, int event, int32_t rc);
static int inherit_byte_order(plc_tag_p tag, plc_tag_p src_tag);
static int set_tag_byte_order(plc_tag_p tag, attr attribs);
static int check_byte_order_str(const char *byte_order, int length, int32_t tag_id);
static plctag_error_code_t check_attrib_name(int32_t id, const char *attrib_name);
static plctag_error_code_t check_can_get_unsafe(plc_tag_p tag);
static plctag_error_code_t check_can_set_unsafe(plc_tag_p tag);
static int32_t check_string_access_unsafe(plc_tag_p tag, int string_start_offset);
static int32_t check_raw_bytes_access_unsafe(plc_tag_p tag, int offset, int count);
/*
 * Upper bound on the string size attributes (str_max_capacity, str_total_length,
 * str_pad_bytes).
 *
 * These come from the application's attribute string and used to accept anything up to
 * INT_MAX.  They are stored as unsigned int and then summed to validate str_total_length,
 * so two large values wrapped that sum and let a nonsensical string definition through.
 * Real string formats are tiny -- a Logix STRING is 82 characters plus a 4-byte count --
 * so this cap is far above anything legitimate while keeping the sum from overflowing.
 */
#define MAX_STR_SIZE_PARAM (65536)

/* the most bytes, with the nul, that the library reads of a string from the application.  See libplctag.h. */
#define MAX_TAG_STRING_SIZE (65536)
#define MAX_ATTRIB_NAME_SIZE (256)

/* how often a create waiting on a shared tag's create checks it. */
#define REUSE_WAIT_POLL_MS (5)

static int get_string_total_length_unsafe(plc_tag_p tag, int string_start_offset);
static int get_string_length_unsafe(plc_tag_p tag, int offset);
static int resize_tag_buffer_at_offset_unsafe(plc_tag_p tag, int old_split_index, int new_split_index);
static int resize_tag_buffer_unsafe(plc_tag_p tag, int new_size);
static int get_new_string_total_length_unsafe(plc_tag_p tag, unsigned int string_length);
static int32_t plc_tag_create_impl(const char *attrib_str,
                                   void (*tag_callback_func)(int32_t tag_id, int event, int status, void *userdata),
                                   void *userdata, int timeout, plc_tag_p src_tag);


#if defined(LIBPLCTAGDLL_EXPORTS) && !defined(LIBPLCTAG_STATIC)
#    if defined(_WIN32) || defined(_WIN64)
#        include <process.h>
BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    switch(fdwReason) {
        case DLL_PROCESS_ATTACH:
            // fprintf(stderr, "DllMain called with DLL_PROCESS_ATTACH\n");
            break;

        case DLL_PROCESS_DETACH:
            // fprintf(stderr, "DllMain called with DLL_PROCESS_DETACH\n");
            /*
             * Only tear down on an explicit FreeLibrary() (lpvReserved == NULL),
             * where the process is still alive and our worker threads can be
             * joined. When lpvReserved != NULL the process is terminating: the
             * loader has already killed every other thread, so plc_tag_shutdown()
             * would block forever waiting on them. Applications should still call
             * plc_tag_shutdown() explicitly during orderly shutdown rather than
             * rely on this path.
             */
            if(lpvReserved == NULL) { plc_tag_shutdown(); }
            break;

        case DLL_THREAD_ATTACH:
            // fprintf(stderr, "DllMain called with DLL_THREAD_ATTACH\n");
            break;

        case DLL_THREAD_DETACH:
            // fprintf(stderr, "DllMain called with DLL_THREAD_DETACH\n");
            break;

        default:
            // fprintf(stderr, "DllMain called with unexpected code %d!\n", fdwReason);
            break;
    }

    return TRUE;
}
#    endif
#endif

/* rc_alloc() destructor for lib_instance_t. By the time this runs, tag_tickler_thread
 * is already NULL: plc_tag_shutdown() joins and destroys it itself, before protocol
 * modules are torn down (the tickler calls into their vtables), which is well
 * before this destructor's reference (the last one) is ever dropped. */
static void lib_instance_destructor(void *arg) {
    lib_instance_p inst = (lib_instance_p)arg;

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Starting.");

    if(inst->tag_tickler_wait) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "About to destroy tag tickler condition var.");
        cond_destroy(&inst->tag_tickler_wait);
        pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Tag tickler condition var destroyed.");
    }

    if(inst->tag_lookup_mutex.initialized) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "About to destroy tag lookup mutex.");
        mutex_destroy(&inst->tag_lookup_mutex);
        pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Tag lookup mutex destroyed.");
    }

    if(inst->tags) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "About to destroy tag hashtable.");
        hashtable_destroy(inst->tags);
        pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Tag hashtable destroyed.");
    }

    if(inst->reuse) { hashtable_destroy(inst->reuse); }

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Done.");
}


lib_instance_p lib_instance_acquire(void) {
    lib_instance_p inst = NULL;

    spin_block(&instance_lock) {
        if(current_instance) { inst = rc_inc(current_instance); }
    }

    return inst;
}


void lib_instance_discard_pending(void) {
    if(building_instance) {
        rc_dec(building_instance);
        building_instance = NULL;
    }
}


void lib_instance_publish(void) {
    lib_instance_p inst = building_instance;

    building_instance = NULL;

    if(!inst) {
        /* Only reachable if lib_init() never actually built an instance -- e.g. a
         * unit test that mocks lib_init() itself out. Nothing to publish. */
        return;
    }

    spin_block(&instance_lock) { current_instance = inst; }

    atomic_set_bool(&lib_active, true);

    /*
     * Start the tickler last.  Its "keep running" condition is "there are tags, or the
     * library is RUNNING".  There are no tags yet here, and library_state does not reach
     * RUNNING until this function returns, so a thread started earlier exits on its first
     * check.
     */
    if(thread_create(&inst->tag_tickler_thread, tag_tickler_func, 32 * 1024, inst) != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_ERROR, 0, "Unable to create tag tickler thread! Automatic tag operations will not run.");
    }
}


/*
 * Initialize the library.  This is called in a threadsafe manner and
 * only called once.
 *
 * Builds the tag hashtable, its lookup mutex, and the tag tickler condition
 * variable, and stages the result in building_instance for initialize_modules()
 * to either publish (lib_instance_publish(), once ab_init()/mb_init()
 * have also succeeded) or discard (lib_instance_discard_pending(), if one of them
 * fails). Deliberately does not start the tickler thread -- see the comment on
 * lib_instance_publish() above.
 */

int lib_init(void) {
    int rc = PLCTAG_STATUS_OK;
    lib_instance_p inst = NULL;

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Starting.");

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Setting up global library data.");

    inst = rc_alloc(sizeof(struct lib_instance_t), lib_instance_destructor);
    if(!inst) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_ERROR, 0, "Unable to allocate library instance!");
        return PLCTAG_ERR_NO_MEM;
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Creating tag hashtable.");
    if((inst->tags = hashtable_create(INITIAL_TAG_TABLE_SIZE)) == NULL) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_ERROR, 0, "Unable to create tag hashtable!");
        rc_dec(inst);
        return PLCTAG_ERR_NO_MEM;
    }

    if((inst->reuse = hashtable_create(INITIAL_TAG_TABLE_SIZE)) == NULL) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_ERROR, 0, "Unable to create tag reuse hashtable!");
        rc_dec(inst);
        return PLCTAG_ERR_NO_MEM;
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Creating tag hashtable mutex.");
    rc = mutex_init(&(inst->tag_lookup_mutex));
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_ERROR, 0, "Unable to create tag hashtable mutex!");
        rc_dec(inst);
        return rc;
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Creating tag condition variable.");
    rc = cond_create(&(inst->tag_tickler_wait));
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_ERROR, 0, "Unable to create tag condition var!");
        rc_dec(inst);
        return rc;
    }

    building_instance = inst;

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Done.");

    return PLCTAG_STATUS_OK;
}


/* Drops the last ("genesis") reference to the instance plc_tag_shutdown() staged
 * here after clearing current_instance and joining the tickler thread. By this
 * point (called from destroy_modules(), after refcount_teardown() has already
 * drained the cleanup queue and stopped the RC thread) every tag's own reference
 * is already gone, so this rc_dec() is the last one: it runs
 * lib_instance_destructor() synchronously, inline, on the calling thread. */
void lib_teardown(void) {
    lib_instance_p inst = shutting_down_instance;

    shutting_down_instance = NULL;

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Tearing down library.");

    if(inst) { rc_dec(inst); }

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Library teardown complete.");
}


int plc_tag_tickler_wake_impl(const char *func, int line_num) {
    int rc = PLCTAG_STATUS_OK;
    lib_instance_p inst = lib_instance_acquire();

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, 0, "Starting. Called from %s:%d.", func, line_num);

    if(!inst) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "Called from %s:%d when library is not running!", func, line_num);
        return PLCTAG_ERR_NULL_PTR;
    }

    if(!inst->tag_tickler_wait) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "Called from %s:%d when tag tickler condition var is NULL!", func, line_num);
        rc_dec(inst);
        return PLCTAG_ERR_NULL_PTR;
    }

    rc = cond_signal(inst->tag_tickler_wait);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "Error %s trying to signal condition variable in call from %s:%d",
               plc_tag_decode_error(rc), func, line_num);
    }

    rc_dec(inst);

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, 0, "Done. Called from %s:%d.", func, line_num);

    return rc;
}


int plc_tag_generic_wake_tag_impl(const char *func, int line_num, plc_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "Called from %s:%d when tag is NULL!", func, line_num);
        return PLCTAG_ERR_NULL_PTR;
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, tag->tag_id, "Starting. Called from %s:%d.", func, line_num);

    if(!tag->tag_cond_wait) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Called from %s:%d when tag condition var is NULL!", func, line_num);
        return PLCTAG_ERR_NULL_PTR;
    }

    rc = cond_signal(tag->tag_cond_wait);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Error %s trying to signal condition variable in call from %s:%d",
               plc_tag_decode_error(rc), func, line_num);
        return rc;
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, tag->tag_id, "Done. Called from %s:%d.", func, line_num);

    return rc;
}


/*
 * Move the time of the next automatic read past now.
 *
 * Note that there will be some jitter.  In that case we want to skip to the next read time that is a whole multiple of
 * the read period.  This keeps the jitter from slowly moving the polling cycle.
 */
static void schedule_next_read_unsafe(plc_tag_p tag, int64_t now) {
    /* round up to the next period. */
    int64_t periods = (now - tag->auto_sync_next_read + (tag->auto_sync_read_ms - 1)) / tag->auto_sync_read_ms;

    /* warn if we need to skip more than one period. */
    if(periods > 1) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Skipping %" PRId64 " periods of %" PRId32 "ms.", periods,
               tag->auto_sync_read_ms);
    }

    tag->auto_sync_next_read += (periods * tag->auto_sync_read_ms);
    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Scheduling next read at time %" PRId64 ".", tag->auto_sync_next_read);
}


/*
 * plc_tag_generic_tickler
 *
 * This implements the protocol-independent tickling functions such as handling
 * automatic tag operations and callbacks.
 */

void plc_tag_generic_tickler(plc_tag_p tag) {
    if(tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Tickling tag %d.", tag->tag_id);

        /* an abort ends what is in flight with its COMPLETED event, whichever thread gets here first. */
        if(atomic_get_bool(&tag->abort_requested)) {
            plc_tag_abort_impl_unsafe(tag);
            return;
        }

        /* if this tag has automatic writes, then there are many things we should check */
        if(tag->auto_sync_write_ms > 0) {
            /* has the tag been written to? */
            if(tag->tag_is_dirty) {
                /*
                 * A read in flight would overwrite the new data: end it with BUSY, the error a new read
                 * gets now.  The tag is idle, with data waiting, until the write starts.
                 */
                if(tag->read_in_flight) {
                    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Ending in-flight read for new data!");

                    if(tag->vtable && tag->vtable->abort) { tag->vtable->abort(tag); }

                    tag_finish_read_unsafe(tag, PLCTAG_ERR_BUSY);
                    tag->status = PLCTAG_STATUS_OK;

                    cond_signal(tag->tag_cond_wait);
                }

                /* have we already done something about automatic reads? */
                if(!tag->auto_sync_next_write) {
                    /* we need to queue up a new write. */
                    tag->auto_sync_next_write = time_ms() + tag->auto_sync_write_ms;

                    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Queueing up automatic write in %dms.",
                           tag->auto_sync_write_ms);
                } else if(!tag->write_in_flight && tag->auto_sync_next_write <= time_ms()) {
                    int32_t rc = PLCTAG_ERR_NOT_IMPLEMENTED;

                    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Triggering automatic write start.");

                    tag->tag_is_dirty = 0;
                    tag->write_in_flight = 1;
                    tag->write_is_automatic = 1;
                    tag->status = PLCTAG_STATUS_PENDING;
                    tag->auto_sync_next_write = 0;

                    tag_raise_event(tag, PLCTAG_EVENT_WRITE_STARTED, PLCTAG_STATUS_OK);

                    if(tag->vtable && tag->vtable->write) { rc = tag->vtable->write(tag); }

                    /* ended at once. */
                    if(rc != PLCTAG_STATUS_PENDING) {
                        if(rc != PLCTAG_STATUS_OK && tag->vtable && tag->vtable->abort) { tag->vtable->abort(tag); }

                        tag_finish_write_unsafe(tag, rc);
                    }
                }
            }
        }

        /* if this tag has automatic reads, we need to check that state too. */
        if(tag->auto_sync_read_ms > 0) {
            int64_t current_time = time_ms();

            // /* spread these out randomly to avoid too much clustering. */
            // if(tag->auto_sync_next_read == 0) {
            //     tag->auto_sync_next_read = current_time - (rand() % tag->auto_sync_read_ms);
            // }

            /* do we need to read? */
            if(tag->auto_sync_next_read < current_time) {
                /* make sure that we do not have an outstanding read or write. */
                if(!tag->read_in_flight && !tag->tag_is_dirty && !tag->write_in_flight) {
                    int32_t rc = PLCTAG_ERR_NOT_IMPLEMENTED;

                    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Triggering automatic read start.");

                    tag->read_in_flight = 1;
                    tag->status = PLCTAG_STATUS_PENDING;

                    tag_raise_event(tag, PLCTAG_EVENT_READ_STARTED, PLCTAG_STATUS_OK);

                    if(tag->vtable && tag->vtable->read) { rc = tag->vtable->read(tag); }

                    /* ended at once. */
                    if(rc != PLCTAG_STATUS_PENDING) {
                        if(rc != PLCTAG_STATUS_OK && tag->vtable && tag->vtable->abort) { tag->vtable->abort(tag); }

                        tag_finish_read_unsafe(tag, rc);
                    }

                    schedule_next_read_unsafe(tag, current_time);
                } else {
                    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, tag->tag_id,
                           "Unable to start auto read tag->read_in_flight=%d, tag->tag_is_dirty=%d, tag->write_in_flight=%d!",
                           tag->read_in_flight, tag->tag_is_dirty, tag->write_in_flight);

                    /* a read that takes longer than its period skips reads: they do not run back to back. */
                    if(tag->read_in_flight) { schedule_next_read_unsafe(tag, current_time); }
                }
            }
        }
    } else {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Called with null tag pointer!");
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Done.");
}


bool tag_event_push(plc_tag_p tag, int event, int status) {
    /* do not stack up events if there is no callback. */
    if(!tag->callback) { return true; }

    /* the last slot is kept for DESTROYED, which releases the callback. */
    if(tag->event_count >= ((event == PLCTAG_EVENT_DESTROYED) ? TAG_EVENT_RING_SIZE : TAG_EVENT_RING_SIZE - 1)) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_ERROR, tag->tag_id, "Event ring full, dropping event %d with status %s!", event,
               plc_tag_decode_error(status));
        return false;
    }

    tag->events[(tag->event_head + tag->event_count) & TAG_EVENT_RING_MASK] =
        (tag_event_t){.event = (uint8_t)event, .status = (int8_t)status};
    tag->event_count++;

    return true;
}


bool tag_push_conn_event(plc_tag_p tag, int32_t event_type, int32_t status, bool io_events) {
    int event = 0;

    switch(event_type) {
        case TAG_CONN_EVENT_SEND_REQUEST_STARTED: event = PLCTAG_EVENT_WRITE_STARTED; break;
        case TAG_CONN_EVENT_SEND_REQUEST_COMPLETED: event = PLCTAG_EVENT_WRITE_COMPLETED; break;
        case TAG_CONN_EVENT_RECEIVE_RESPONSE_STARTED: event = PLCTAG_EVENT_READ_STARTED; break;
        case TAG_CONN_EVENT_RECEIVE_RESPONSE_COMPLETED: event = PLCTAG_EVENT_READ_COMPLETED; break;
        default:
            if(event_type < PLCTAG_EVENT_CONN_STATUS_OFFSET) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Unsupported connection event type %d.", (int)event_type);
                return true;
            }
            return tag_event_push(tag, (int)event_type, PLCTAG_STATUS_OK);
    }

    if(!io_events) { return true; }

    return tag_event_push(tag, event, (int)status);
}


/* Run the callback for each queued event, oldest first.  Takes the API mutex: callbacks run with it held. */
void plc_tag_generic_handle_event_callbacks(plc_tag_p tag) {
    if(!tag) { return; }

    critical_block(&tag->api_mutex) { plc_tag_generic_handle_event_callbacks_unsafe(tag); }
}


/*
 * How many tag callbacks this thread is inside (a callback can call another tag, whose callback
 * runs nested).  Callbacks run on the library's own threads too, and plc_tag_shutdown() joins
 * those, so it refuses while this is non-zero.
 */
static THREAD_LOCAL int tag_callback_depth = 0;


/*
 * True while this thread runs a tag callback or the logger callback.  Anything that would wait
 * is refused there with PLCTAG_ERR_NOT_ALLOWED: a callback holds the tag's API mutex and may run
 * on one of the library's own threads, so a wait can stall that thread or never end.  Best
 * effort: it catches the waits the API can see, not the application's own.
 */
static bool in_user_callback(void) { return tag_callback_depth > 0 || debug_in_logger_callback(); }


/* As plc_tag_generic_handle_event_callbacks(), for a caller that holds the API mutex. */
void plc_tag_generic_handle_event_callbacks_unsafe(plc_tag_p tag) {
    /*
     * Under the API mutex, not before: plc_tag_destroy() clears the callback under this same
     * mutex, and a handler thread holding its own reference can get here after that.
     * A callback may queue more events, or unregister itself; the loop sees both.
     */
    /* called from a callback: the outer loop delivers these after it returns. */
    if(tag->dispatching) { return; }

    /* a timed create still running delivers nothing yet. */
    if(tag->hold_events) { return; }

    tag->dispatching = true;

    while(tag->event_count > 0) {
        tag_event_t event = tag->events[tag->event_head];

        if(!tag->callback) {
            tag->event_count = 0;
            break;
        }

        tag->event_head = (uint8_t)((tag->event_head + 1) & TAG_EVENT_RING_MASK);
        tag->event_count--;

        if(event.event == PLCTAG_EVENT_CREATED) { tag->event_creation_complete = 0; }

        pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Dispatching event %d with status %s.", (int)event.event,
               plc_tag_decode_error(event.status));

        tag_callback_depth++;
        tag->callback(tag->tag_id, (int)event.event, (int)event.status, tag->userdata);
        tag_callback_depth--;

        /* DESTROYED is last; userdata may already be freed. */
        if(event.event == PLCTAG_EVENT_DESTROYED) {
            tag->callback = NULL;
            tag->userdata = NULL;
            tag->event_count = 0;
        }
    }

    tag->dispatching = false;
}


int plc_tag_generic_init_tag(plc_tag_p tag, attr attribs,
                             void (*tag_callback_func)(int32_t tag_id, int event, int status, void *userdata), void *userdata) {
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag->tag_id, "Starting.");

    /* get the connection group ID here rather than in each PLC specific tag type. */
    tag->connection_group_id = attr_get_int(attribs, "connection_group_id", 0);
    if(tag->connection_group_id < 0 || tag->connection_group_id > 32767) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
               "Connection group ID must be between 0 and 32767, inclusive, but was %d!", tag->connection_group_id);
        return PLCTAG_ERR_OUT_OF_BOUNDS;
    }

    rc = mutex_init(&(tag->api_mutex));
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Unable to create tag API mutex!");
        return PLCTAG_ERR_CREATE;
    }

    rc = cond_create(&(tag->tag_cond_wait));
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Unable to create tag condition variable!");
        return PLCTAG_ERR_CREATE;
    }

    /* do this early so that events can be raised early. */
    tag->callback = tag_callback_func;
    tag->userdata = userdata;

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag->tag_id, "Done.");

    return rc;
}


static THREAD_LOCAL vector_p active_tags = NULL;


THREAD_FUNC(tag_tickler_func) {
    lib_instance_p inst = (lib_instance_p)arg;

    if(!active_tags) { active_tags = vector_create(100, 100); }

    if(!active_tags) {
        /* ERROR! This is terminal.*/
        pdebug(DEBUG_MODULE_LIB, DEBUG_ERROR, 0, "Unable to create active tags vector for tag tickler thread!");

        /* shut down the app, can't call plc_tag_shutdown() */
        exit(1);
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Starting.");

    while(atomic_get_bool(&lib_active)) {
        int max_index = 0;
        int64_t timeout_wait_ms = TAG_TICKLER_TIMEOUT_MS;

        /* what is the maximum time we will wait until */
        /* one clock read per pass: the idle check below runs once per tag, thousands of times. */
        int64_t pass_start_ms = time_ms();

        tag_tickler_wait_timeout_end = pass_start_ms + timeout_wait_ms;

        critical_block(&inst->tag_lookup_mutex) {
            max_index = hashtable_capacity(inst->tags);

            for(int i = 0; i < max_index; i++) {
                plc_tag_p tag = hashtable_get_index(inst->tags, i);

                /* a tag that skips the tickler has its own thread, which also checks auto-destroy. */
                if(tag && !atomic_get_bool(&tag->skip_tickler) && rc_inc(tag) != NULL) {
                    vector_insert(active_tags, vector_length(active_tags), tag);
                }
            }
        }

        pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, 0, "Tickling %d active tags.", vector_length(active_tags));

        int num_active_tags = vector_length(active_tags);

        /*
         * Start each pass at a random tag.  The tags first in a pass queue their requests first,
         * and when a round trip takes longer than a pass those go out a whole exchange ahead of
         * the rest.  A fixed order gives the same tags that lead on every pass; a random start
         * spreads it evenly however many tags there are.
         */
        int first_index = num_active_tags > 0 ? (int)random_u64((uint64_t)num_active_tags) : 0;

        for(int pass_index = 0; pass_index < num_active_tags; pass_index++) {
            int tag_index = (first_index + pass_index) % num_active_tags;
            plc_tag_p tag = vector_get(active_tags, tag_index);
            bool idle_expired = false;

            if(mutex_try_lock(&tag->api_mutex) == PLCTAG_STATUS_OK) {
                bool op_completed = false;

                pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "calling generic tag tickler.");

                plc_tag_generic_tickler(tag);

                /* call the tickler function if we can. */
                if(tag->vtable && tag->vtable->tickler) { tag->vtable->tickler(tag); }

                if(tag->read_complete) {
                    tag->read_complete = 0;
                    tag->read_in_flight = 0;
                    op_completed = true;
                    tag->reads_done++;
                    tag->last_read_rc = tag->status;
                    if(tag->status == PLCTAG_STATUS_OK) { tag->read_cache_expire = time_ms() + tag->read_cache_ms; }

                    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Raising read complete event.");

                    // tag->event_read_complete = 1;
                    tag_raise_event(tag, PLCTAG_EVENT_READ_COMPLETED, tag->status);

                    /* wake immediately */
                    // plc_tag_tickler_wake();
                    cond_signal(tag->tag_cond_wait);
                }

                if(tag->write_complete) {
                    tag->write_complete = 0;
                    tag->write_in_flight = 0;
                    op_completed = true;
                    tag->writes_done++;
                    tag->last_write_rc = tag->status;
                    tag->auto_sync_next_write = 0;

                    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Raising write complete event.");

                    // tag->event_write_complete = 1;
                    tag_raise_event(tag, PLCTAG_EVENT_WRITE_COMPLETED, tag->status);

                    /* wake immediately */
                    //  plc_tag_tickler_wake();
                    cond_signal(tag->tag_cond_wait);
                }

                /* an operation that just completed lets a due auto read or write start in this visit, not the next pass. */
                if(op_completed) { plc_tag_generic_tickler(tag); }

                /* wake up earlier if the time until the next write wake up is sooner. */
                if(tag->auto_sync_next_write && tag->auto_sync_next_write < tag_tickler_wait_timeout_end) {
                    tag_tickler_wait_timeout_end = tag->auto_sync_next_write;
                }

                /*
                 * wake up earlier if the next read is sooner, but only for a tag that could start it.  A tag
                 * with an operation in flight waits for the IO thread's wake when it completes; its overdue
                 * read time would otherwise hold the tickler at its minimum wait.  So would the time left behind
                 * on a tag whose automatic reads were turned off.
                 */
                if(tag->auto_sync_read_ms > 0 && tag->auto_sync_next_read
                   && tag->auto_sync_next_read < tag_tickler_wait_timeout_end && !tag->read_in_flight && !tag->write_in_flight
                   && !tag->tag_is_dirty) {
                    tag_tickler_wait_timeout_end = tag->auto_sync_next_read;
                }

                idle_expired = tag_idle_expired_unsafe(tag, pass_start_ms);

                /* we are done with the tag API mutex now. */
                mutex_unlock(&tag->api_mutex);

                /* call callbacks */
                plc_tag_generic_handle_event_callbacks(tag);
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Skipping tag as it is already locked.");
            }

            if(idle_expired) { auto_destroy_tag(inst, tag); }

            if(tag) { rc_dec(tag); }
        }

        /* clear the active tags vector */
        vector_reset(active_tags);

        if(inst->tag_tickler_wait) {
            int64_t time_to_wait = tag_tickler_wait_timeout_end - time_ms();
            int wait_rc = PLCTAG_STATUS_OK;

            if(time_to_wait < TAG_TICKLER_TIMEOUT_MIN_MS) { time_to_wait = TAG_TICKLER_TIMEOUT_MIN_MS; }

            pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, 0, "Waiting for %" PRId64 "ms until next tickler wake up.", time_to_wait);

            wait_rc = cond_wait(inst->tag_tickler_wait, (int)time_to_wait);
            if(wait_rc == PLCTAG_ERR_TIMEOUT) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, 0, "Tag tickler thread timed out waiting for something to do.");
            }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Terminating.");

    vector_destroy(active_tags);
    active_tags = NULL;

    THREAD_RETURN(0);
}


/* Abort the tag's operation.  Takes the API mutex; the callbacks run after. */
static int plc_tag_abort_impl(plc_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag->tag_id, "Starting.");

    /*
     * flag an abort request before we wait on the mutex.
     * Otherwise we will wait until any long running operation
     * completes (such as a plc_tag_read() call with a wait).
     */
    atomic_set_bool(&tag->abort_requested, true);

    /* wake the tag tickler */
    plc_tag_tickler_wake();

    /*
     * this blocks until we get the mutex by which time any
     * long running operation is done.
     */
    critical_block(&tag->api_mutex) { rc = plc_tag_abort_impl_unsafe(tag); }

    plc_tag_generic_handle_event_callbacks(tag);

    return rc;
}


/* The abort itself, if abort_requested is still set.  The caller sets it, holds the API mutex and runs the callbacks afterwards. */
static int plc_tag_abort_impl_unsafe(plc_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;

    tag->read_cache_expire = (uint64_t)0;
    tag->abort_count = (uint8_t)(tag->abort_count + 1); /* wraps; only a change matters. */

    /* an abort before the create ended fails the create for good.  The create has ended: CREATED says so. */
    if(!tag->create_done) {
        tag->create_done = true;
        tag->create_result = PLCTAG_ERR_ABORT;
        tag_raise_event(tag, PLCTAG_EVENT_CREATED, PLCTAG_ERR_ABORT);
    }

    /* Is the abort flag still set? This may be synchronous. */
    if(atomic_get_bool(&tag->abort_requested)) {
        /* Clear the abort flag so the tickler won't process it again */
        atomic_set_bool(&tag->abort_requested, false);

        bool was_in_flight = (tag->read_in_flight || tag->write_in_flight);

        /* the read start left the status PENDING, and no protocol abort resets it. */
        if(was_in_flight) { tag->status = PLCTAG_ERR_ABORT; }

        /*
         * Operation-aware cleanup of in-flight flags.
         *
         * Handle flags BEFORE calling protocol abort, since the protocol
         * abort function may modify these flags. We need to know what
         * was in flight at the time of the abort.
         *
         * An aborted operation is finished here.  The complete flags are cleared, not
         * set: a set flag outlives the abort and "completes" the next operation the
         * moment it starts (#687).  A blocking read waits on reads_done, a blocking
         * write on writes_done, so both wake on the signal below.
         */
        if(tag->read_in_flight) {
            tag->reads_done++;
            tag->last_read_rc = PLCTAG_ERR_ABORT;
            tag_raise_event(tag, PLCTAG_EVENT_READ_COMPLETED, PLCTAG_ERR_ABORT);
        }

        if(tag->write_in_flight) {
            tag->writes_done++;
            tag->last_write_rc = PLCTAG_ERR_ABORT;
            tag_raise_event(tag, PLCTAG_EVENT_WRITE_COMPLETED, PLCTAG_ERR_ABORT);
        }

        tag->read_in_flight = 0;
        tag->read_complete = 0;
        tag->write_in_flight = 0;
        tag->write_complete = 0;

        /*
         * Protocol-specific cleanup.  With nothing in flight there was nothing to abort: OK, and no
         * event (PLCTAG_EVENT_ABORTED is deprecated and no longer raised).
         */
        if(tag->vtable && tag->vtable->abort) {
            int32_t abort_rc = tag->vtable->abort(tag);

            if(was_in_flight) { rc = abort_rc; }
        } else if(was_in_flight) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Tag does not have an abort function.");
            rc = PLCTAG_ERR_NOT_IMPLEMENTED;
        }

        /* Signal any waiting threads */
        cond_signal(tag->tag_cond_wait);
    } else {
        /*
         * The abort was already handled by the tickler or PLC thread.
         * Do not touch the flags - a new operation may have started.
         */
        pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag->tag_id, "Abort flag is not set, so abort already completed.");
        rc = PLCTAG_STATUS_OK;
    }

    /* a tag without a tickler has a PLC thread to wake.  Under api_mutex: a deferred CIP tag swaps its vtable. */
    if(tag->vtable && tag->vtable->wake_plc) { (void)tag->vtable->wake_plc(tag); }

    return rc;
}


static int plc_tag_status_impl(plc_tag_p tag) {
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, tag->tag_id, "Starting.");

    critical_block(&tag->api_mutex) {
        if(tag->vtable && tag->vtable->tickler) { tag->vtable->tickler(tag); }

        /* If the vtable tickler just completed a read or write, finalize it
         * here rather than waiting for the background tickler thread to wake
         * up and do it.  This mirrors what tag_tickler_func does after calling
         * both ticklers, and is what allows async polling via plc_tag_status()
         * to observe completion in the same call instead of paying an extra OS
         * scheduling round-trip. */
        if(tag->read_complete) {
            tag->read_complete = 0;
            tag->read_in_flight = 0;
            tag->reads_done++;
            tag->last_read_rc = tag->status;
            if(tag->status == PLCTAG_STATUS_OK) { tag->read_cache_expire = time_ms() + tag->read_cache_ms; }
            pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Raising read complete event.");
            tag_raise_event(tag, PLCTAG_EVENT_READ_COMPLETED, tag->status);
            cond_signal(tag->tag_cond_wait);
        }

        if(tag->write_complete) {
            tag->write_complete = 0;
            tag->write_in_flight = 0;
            tag->writes_done++;
            tag->last_write_rc = tag->status;
            pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Raising write complete event.");
            tag_raise_event(tag, PLCTAG_EVENT_WRITE_COMPLETED, tag->status);
            cond_signal(tag->tag_cond_wait);
        }

        if(tag->vtable && tag->vtable->status) {
            rc = tag->vtable->status(tag);
            pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag->tag_id, "vtable->status returned %d (%s)", rc, plc_tag_decode_error(rc));
        } else {
            rc = PLCTAG_ERR_NOT_IMPLEMENTED;
        }

        /* a failed create stays failed, whatever the tag does afterwards. */
        if(tag->create_done && tag->create_result != PLCTAG_STATUS_OK) { rc = tag->create_result; }

        if(rc == PLCTAG_STATUS_OK) {
            if(tag->read_in_flight || tag->write_in_flight) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag->tag_id,
                       "rc was OK but read_in_flight=%d write_in_flight=%d, changing to PENDING", tag->read_in_flight,
                       tag->write_in_flight);
                rc = PLCTAG_STATUS_PENDING;
            }
        }
        pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag->tag_id, "final rc=%d (%s)", rc, plc_tag_decode_error(rc));
    }

    plc_tag_generic_handle_event_callbacks(tag);

    return rc;
}


/**************************************************************************
 ***************************  API Functions  ******************************
 **************************************************************************/


/*
 * plc_tag_decode_error()
 *
 * This takes an integer error value and turns it into a printable string.
 *
 * Returns a pointer to a static string.
 */


LIB_EXPORT const char *plc_tag_decode_error(int rc) {
    switch(rc) {
        case PLCTAG_STATUS_PENDING: return "PLCTAG_STATUS_PENDING";
        case PLCTAG_STATUS_OK: return "PLCTAG_STATUS_OK";
        case PLCTAG_ERR_ABORT: return "PLCTAG_ERR_ABORT";
        case PLCTAG_ERR_BAD_CONFIG: return "PLCTAG_ERR_BAD_CONFIG";
        case PLCTAG_ERR_BAD_CONNECTION: return "PLCTAG_ERR_BAD_CONNECTION";
        case PLCTAG_ERR_BAD_DATA: return "PLCTAG_ERR_BAD_DATA";
        case PLCTAG_ERR_BAD_DEVICE: return "PLCTAG_ERR_BAD_DEVICE";
        case PLCTAG_ERR_BAD_GATEWAY: return "PLCTAG_ERR_BAD_GATEWAY";
        case PLCTAG_ERR_BAD_PARAM: return "PLCTAG_ERR_BAD_PARAM";
        case PLCTAG_ERR_BAD_REPLY: return "PLCTAG_ERR_BAD_REPLY";
        case PLCTAG_ERR_BAD_STATUS: return "PLCTAG_ERR_BAD_STATUS";
        case PLCTAG_ERR_CLOSE: return "PLCTAG_ERR_CLOSE";
        case PLCTAG_ERR_CREATE: return "PLCTAG_ERR_CREATE";
        case PLCTAG_ERR_DUPLICATE: return "PLCTAG_ERR_DUPLICATE";
        case PLCTAG_ERR_ENCODE: return "PLCTAG_ERR_ENCODE";
        case PLCTAG_ERR_MUTEX_DESTROY: return "PLCTAG_ERR_MUTEX_DESTROY";
        case PLCTAG_ERR_MUTEX_INIT: return "PLCTAG_ERR_MUTEX_INIT";
        case PLCTAG_ERR_MUTEX_LOCK: return "PLCTAG_ERR_MUTEX_LOCK";
        case PLCTAG_ERR_MUTEX_UNLOCK: return "PLCTAG_ERR_MUTEX_UNLOCK";
        case PLCTAG_ERR_NOT_ALLOWED: return "PLCTAG_ERR_NOT_ALLOWED";
        case PLCTAG_ERR_NOT_FOUND: return "PLCTAG_ERR_NOT_FOUND";
        case PLCTAG_ERR_NOT_IMPLEMENTED: return "PLCTAG_ERR_NOT_IMPLEMENTED";
        case PLCTAG_ERR_NO_DATA: return "PLCTAG_ERR_NO_DATA";
        case PLCTAG_ERR_NO_MATCH: return "PLCTAG_ERR_NO_MATCH";
        case PLCTAG_ERR_NO_MEM: return "PLCTAG_ERR_NO_MEM";
        case PLCTAG_ERR_NO_RESOURCES: return "PLCTAG_ERR_NO_RESOURCES";
        case PLCTAG_ERR_NULL_PTR: return "PLCTAG_ERR_NULL_PTR";
        case PLCTAG_ERR_OPEN: return "PLCTAG_ERR_OPEN";
        case PLCTAG_ERR_OUT_OF_BOUNDS: return "PLCTAG_ERR_OUT_OF_BOUNDS";
        case PLCTAG_ERR_READ: return "PLCTAG_ERR_READ";
        case PLCTAG_ERR_REMOTE_ERR: return "PLCTAG_ERR_REMOTE_ERR";
        case PLCTAG_ERR_THREAD_CREATE: return "PLCTAG_ERR_THREAD_CREATE";
        case PLCTAG_ERR_THREAD_JOIN: return "PLCTAG_ERR_THREAD_JOIN";
        case PLCTAG_ERR_TIMEOUT: return "PLCTAG_ERR_TIMEOUT";
        case PLCTAG_ERR_TOO_LARGE: return "PLCTAG_ERR_TOO_LARGE";
        case PLCTAG_ERR_TOO_SMALL: return "PLCTAG_ERR_TOO_SMALL";
        case PLCTAG_ERR_UNSUPPORTED: return "PLCTAG_ERR_UNSUPPORTED";
        case PLCTAG_ERR_WINSOCK: return "PLCTAG_ERR_WINSOCK";
        case PLCTAG_ERR_WRITE: return "PLCTAG_ERR_WRITE";
        case PLCTAG_ERR_PARTIAL: return "PLCTAG_ERR_PARTIAL";
        case PLCTAG_ERR_BUSY: return "PLCTAG_ERR_BUSY";

        default: return "Unknown error."; break;
    }

    return "Unknown error.";
}


/*
 * Set the debug level.
 *
 * This function takes values from the defined debug levels.  It sets
 * the debug level to the passed value.  Higher numbers output increasing amounts
 * of information.   Input values not defined will be ignored.
 */

LIB_EXPORT void plc_tag_set_debug_level(int debug_level) {
    if(debug_level >= PLCTAG_DEBUG_NONE && debug_level <= PLCTAG_DEBUG_SPEW) { set_debug_level(debug_level); }
}


LIB_EXPORT int plc_tag_set_debug_module_level(plctag_debug_module_t module, int debug_level) {
    if(debug_level < PLCTAG_DEBUG_NONE || debug_level > PLCTAG_DEBUG_SPEW) { return PLCTAG_ERR_BAD_PARAM; }
    debug_module_set_level((debug_module_t)module, debug_level);
    return PLCTAG_STATUS_OK;
}


LIB_EXPORT int plc_tag_get_debug_module_level(plctag_debug_module_t module) {
    return debug_module_get_level((debug_module_t)module);
}


LIB_EXPORT int plc_tag_get_debug_level(void) { return get_debug_level(); }


/*
 * Check that the library supports the required API version.
 *
 * PLCTAG_STATUS_OK is returned if the version matches.  If it does not,
 * PLCTAG_ERR_UNSUPPORTED is returned.
 */

LIB_EXPORT int plc_tag_check_lib_version(int req_major, int req_minor, int req_patch) {
    /* encode these with 16-bits per version part. */
    uint64_t lib_encoded_version =
        (((uint64_t)version_major) << 32u) + (((uint64_t)version_minor) << 16u) + (uint64_t)version_patch;

    uint64_t req_encoded_version = (((uint64_t)req_major) << 32u) + (((uint64_t)req_minor) << 16u) + (uint64_t)req_patch;

    if(version_major == (uint64_t)req_major && lib_encoded_version >= req_encoded_version) {
        return PLCTAG_STATUS_OK;
    } else {
        return PLCTAG_ERR_UNSUPPORTED;
    }
}


/*
 * plc_tag_create()
 *
 * This is where the dispatch occurs to the protocol specific implementation.
 */

LIB_EXPORT int32_t plc_tag_create(const char *attrib_str, int timeout) {
    return plc_tag_create_impl(attrib_str, NULL, NULL, timeout, NULL);
}


LIB_EXPORT int32_t plc_tag_create_ex(const char *attrib_str,
                                     void (*tag_callback_func)(int32_t tag_id, int event, int status, void *userdata),
                                     void *userdata, int timeout) {
    return plc_tag_create_impl(attrib_str, tag_callback_func, userdata, timeout, NULL);
}


LIB_EXPORT int32_t plc_tag_create_from_tag(int32_t src_tag_id, const char *attrib_str,
                                           void (*tag_callback_func)(int32_t tag_id, int event, int status, void *userdata),
                                           void *userdata, int timeout) {
    plc_tag_p src_tag = NULL;
    int32_t rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, src_tag_id, "Starting create-from-tag.");

    if(src_tag_id <= 0) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, src_tag_id, "Source tag ID is invalid.");
        return PLCTAG_ERR_BAD_PARAM;
    }

    src_tag = lookup_tag(src_tag_id);
    if(!src_tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, src_tag_id, "Source tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    /* a system tag, or a tag whose connection failed, has nothing to share. */
    if(!src_tag->conn || !src_tag->create_func) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, src_tag_id, "Source tag has no connection to share.");
        rc_dec(src_tag);
        return PLCTAG_ERR_NOT_ALLOWED;
    }

    rc = plc_tag_create_impl(attrib_str, tag_callback_func, userdata, timeout, src_tag);
    rc_dec(src_tag);

    return rc;
}


static int32_t plc_tag_create_impl(const char *attrib_str,
                                   void (*tag_callback_func)(int32_t tag_id, int event, int status, void *userdata),
                                   void *userdata, int timeout, plc_tag_p src_tag) {
    plc_tag_p tag = PLC_TAG_P_NULL;
    int id = PLCTAG_ERR_OUT_OF_BOUNDS;
    attr attribs = NULL;
    int rc = PLCTAG_STATUS_OK;
    int read_cache_ms = 0;
    int32_t destroy_idle_sec = 0;
    tag_create_function tag_constructor;
    int debug_level = -1;
    int32_t reuse = -1;
    plc_tag_p existing = NULL;
    lib_instance_p inst = NULL;

    /* we are creating a tag, there is no ID yet. */
    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Starting");

    /* a create that waits is not allowed in a callback; one with no timeout is. */
    if(timeout > 0 && in_user_callback()) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "Create with a timeout called from a callback. Refused.");
        return PLCTAG_ERR_NOT_ALLOWED;
    }

    // /* check to see if the library is initialized. */
    // if(!atomic_get_bool(&lib_active)) {
    //     pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, "The plctag library is in the process of shutting down!");
    //     return PLCTAG_ERR_NOT_ALLOWED;
    // }

    /* make sure that all modules are initialized. */
    if((rc = initialize_modules()) != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_ERROR, 0, "Unable to initialize the internal library state!");
        return rc;
    }

    /* check the arguments */

    if(timeout < 0) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "Timeout must not be negative!");
        return PLCTAG_ERR_BAD_PARAM;
    }

    if(!attrib_str) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "Tag attribute string is null!");
        return PLCTAG_ERR_NULL_PTR;
    }

    if(attrib_str[0] == 0) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "Tag attribute string is zero length!");
        return PLCTAG_ERR_TOO_SMALL;
    }

    if(strnlen(attrib_str, MAX_TAG_STRING_SIZE) == MAX_TAG_STRING_SIZE) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "Tag attribute string is longer than %d characters!", MAX_TAG_STRING_SIZE - 1);
        return PLCTAG_ERR_TOO_LARGE;
    }

    attribs = attr_create_from_str(attrib_str);
    if(!attribs) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "Unable to parse attribute string!");
        return PLCTAG_ERR_BAD_DATA;
    }

    /* set debug level */
    debug_level = attr_get_int(attribs, "debug", -1);
    if(debug_level > DEBUG_NONE) { set_debug_level(debug_level); }

    /* -1 tells a missing attribute from an explicit 0. */
    reuse = attr_get_int(attribs, "find_or_create_tag", -1);
    if(reuse < -1 || reuse > 1) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "find_or_create_tag must be 0 or 1!");
        attr_destroy(attribs);
        return PLCTAG_ERR_BAD_PARAM;
    }

    /* a clone is a new tag by design. */
    if(reuse == 1 && src_tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "find_or_create_tag cannot be used with plc_tag_create_from_tag()!");
        attr_destroy(attribs);
        return PLCTAG_ERR_NOT_ALLOWED;
    }

    /* Acquire a reference to the running instance and transfer it into tag->instance
     * below once the tag exists. initialize_modules() above guarantees one was
     * published, but a shutdown can race in between -- lib_instance_acquire()
     * returning NULL here means exactly that. */
    inst = lib_instance_acquire();
    if(!inst) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "Library is shutting down, cannot create tag.");
        attr_destroy(attribs);
        return PLCTAG_ERR_NOT_ALLOWED;
    }

    if(reuse == 1) {
        /* the key has canonical names, so strings that differ only in how names are spelled share a tag. */
        char *reuse_key = attr_canonical_str(attrib_str);

        if(!reuse_key) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_ERROR, 0, "Unable to allocate the find_or_create_tag key!");
            attr_destroy(attribs);
            rc_dec(inst);
            return PLCTAG_ERR_NO_MEM;
        }

        critical_block(&inst->tag_lookup_mutex) { existing = find_reusable_unsafe(inst, reuse_key); }

        mem_free(reuse_key);

        if(existing) {
            attr_destroy(attribs);
            rc_dec(inst);
            return reuse_existing(existing, timeout, tag_callback_func, userdata);
        }
    }

    /*
     * create the tag, this is protocol specific.
     *
     * If this routine wants to keep the attributes around, it needs
     * to clone them.  A clone uses its source's constructor, which reads src_tag->conn.
     */
    tag_constructor = src_tag ? src_tag->create_func : find_tag_create_func(attribs);

    if(!tag_constructor) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "Tag creation failed, no tag constructor found for tag type!");
        attr_destroy(attribs);
        rc_dec(inst);
        return src_tag ? PLCTAG_ERR_NOT_ALLOWED : PLCTAG_ERR_BAD_PARAM;
    }

    tag = tag_constructor(attribs, tag_callback_func, userdata, src_tag);

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "Tag creation failed, skipping mutex creation and other generic setup.");
        attr_destroy(attribs);
        rc_dec(inst);
        return PLCTAG_ERR_CREATE;
    }

    /* Transfer the acquired reference into the tag; the tag's own destructor
     * releases it (see each protocol destructor's rc_dec(tag->instance)). Every
     * failure path below this point already routes through rc_dec(tag), so it does
     * not need its own rc_dec(inst) -- that would double-release. */
    tag->instance = inst;
    inst = NULL;

    if(tag->status != PLCTAG_STATUS_OK && tag->status != PLCTAG_STATUS_PENDING) {
        int tag_status = tag->status;

        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "Warning, %s error found while creating tag!", plc_tag_decode_error(tag_status));

        attr_destroy(attribs);
        rc_dec(tag);

        return tag_status;
    }

    /* set up the read cache config. */
    read_cache_ms = attr_get_int(attribs, "read_cache_ms", 0);
    if(read_cache_ms < 0) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "read_cache_ms value must be positive, using zero.");
        read_cache_ms = 0;
    }

    tag->read_cache_expire = (int64_t)0;
    tag->read_cache_ms = (int64_t)read_cache_ms;

    /* set up any automatic read/write */
    tag->auto_sync_read_ms = attr_get_int(attribs, "auto_sync_read_ms", 0);
    if(tag->auto_sync_read_ms < 0) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "auto_sync_read_ms value must be positive!");
        attr_destroy(attribs);
        rc_dec(tag);
        return PLCTAG_ERR_BAD_PARAM;
    } else if(tag->auto_sync_read_ms > 0) {
        /* how many periods did we already pass? */
        // int64_t periods = (time_ms() / tag->auto_sync_read_ms);
        // tag->auto_sync_next_read = (periods + 1) * tag->auto_sync_read_ms;
        /* start some time in the future, but with random jitter. */
        tag->auto_sync_next_read = time_ms() + (int64_t)(random_u64((uint64_t)tag->auto_sync_read_ms));
    }

    tag->auto_sync_write_ms = attr_get_int(attribs, "auto_sync_write_ms", 0);
    if(tag->auto_sync_write_ms < 0) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "auto_sync_write_ms value must be positive!");
        attr_destroy(attribs);
        rc_dec(tag);
        return PLCTAG_ERR_BAD_PARAM;
    } else {
        tag->auto_sync_next_write = 0;
    }

    tag_drop_unsupported_auto_sync_unsafe(tag);

    destroy_idle_sec = attr_get_int(attribs, "destroy_tag_after_idle_sec", 0);
    if(destroy_idle_sec != 0 && !tag_can_auto_destroy(tag)) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
               "Ignoring destroy_tag_after_idle_sec: it is not supported on this kind of tag.");
        destroy_idle_sec = 0;
    }

    if(destroy_idle_sec < 0 || (destroy_idle_sec > 0 && destroy_idle_sec < TAG_AUTO_DESTROY_MIN_SEC)) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "destroy_tag_after_idle_sec must be zero or at least %d!",
               TAG_AUTO_DESTROY_MIN_SEC);
        attr_destroy(attribs);
        rc_dec(tag);
        return PLCTAG_ERR_OUT_OF_BOUNDS;
    }

    if(destroy_idle_sec > 0 && (tag->auto_sync_read_ms > 0 || tag->auto_sync_write_ms > 0)) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "destroy_tag_after_idle_sec cannot be used with auto-sync!");
        attr_destroy(attribs);
        rc_dec(tag);
        return PLCTAG_ERR_BAD_PARAM;
    }

    /* not yet in the lookup table, so the tickler cannot see it. */
    tag->last_activity_ms = time_ms();
    atomic_set_int32(&tag->destroy_idle_sec, destroy_idle_sec);

    tag->find_or_create_tag = (reuse == 1);

    /* See if we are allowed to resize fields */
    tag->allow_field_resize = (uint8_t)(attr_get_int(attribs, "allow_field_resize", 0) ? 1 : 0);

    /* a clone starts with its source's data encoding; its own tag string overrides any of it below. */
    if(src_tag && (rc = inherit_byte_order(tag, src_tag)) != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "Unable to copy the source tag's byte order: %s!", plc_tag_decode_error(rc));
        attr_destroy(attribs);
        rc_dec(tag);
        return rc;
    }

    /* set up the tag byte order if there are any overrides. */
    rc = set_tag_byte_order(tag, attribs);
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "Unable to correctly set tag data byte order: %s!", plc_tag_decode_error(rc));
        attr_destroy(attribs);
        rc_dec(tag);
        return rc;
    }

    /*
     * Release memory for attributes
     */
    attr_destroy(attribs);

    /*
     * The reference the tag was made with goes to the lookup table when it is published.  Take
     * the creator's own first: a racing plc_tag_shutdown() can take the tag out and drop the
     * table's reference while this function still uses the tag.
     */
    rc_inc(tag);

    /* a timed create delivers no event until it returns: a failed one returns only its error. */
    if(timeout > 0) { tag->hold_events = 1; }

    /* map the tag to a tag ID */
    if(reuse == 1) {
        char *reuse_key = attr_canonical_str(attrib_str);

        id = (reuse_key ? add_tag_lookup(tag, reuse_key, &existing) : PLCTAG_ERR_NO_MEM);

        mem_free(reuse_key);
    } else {
        id = add_tag_lookup(tag, NULL, &existing);
    }

    /* if the mapping failed, then punt */
    if(id < 0) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_ERROR, 0, "Unable to map tag %p to lookup table entry, rc=%s", (void *)tag,
               plc_tag_decode_error(id));
        rc_dec(tag);
        rc_dec(tag);
        return id;
    }

    /* another create entered the same string first; this tag was never published. */
    if(existing) {
        rc_dec(tag);
        rc_dec(tag);
        return reuse_existing(existing, timeout, tag_callback_func, userdata);
    }

    /* tag->tag_id is already set (add_tag_lookup() sets it under tag_lookup_mutex,
     * in the same critical section that publishes the tag into the hashtable --
     * see the comment there). */
    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag->tag_id, "Returning mapped tag ID %d", id);

    /* Let protocols with their own worker-thread publishing step (e.g. Modbus) do it
     * now that every generic field above is set. See the comment on activate in
     * tag.h for why this can't happen earlier, inside the protocol's tag_create_function.
     *
     * The tag is already published into the hashtable (add_tag_lookup() above), so the
     * PLC handler thread can already find and tickle it -- activate() must take api_mutex
     * like status()/abort() below do, or its reads/writes of tag fields (e.g. tag->op in
     * mb_activate_unsafe/mb_read_start_unsafe) race the handler thread's tickle_tag(), which changes
     * tag->op under api_mutex + plc->mutex (see modbus.c tickle_all_tags). */
    critical_block(&tag->api_mutex) {
        if(tag->vtable && tag->vtable->activate) { tag->vtable->activate(tag); }

        /* wake up tag's PLC here. */
        if(tag->vtable && tag->vtable->wake_plc) { tag->vtable->wake_plc(tag); }

        /* get the tag status. */
        if(tag->vtable && tag->vtable->status) { rc = tag->vtable->status(tag); }
    }

    /* check to see if there was an error during tag creation. */
    if(rc != PLCTAG_STATUS_OK && rc != PLCTAG_STATUS_PENDING) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Error %s while trying to create tag!", plc_tag_decode_error(rc));
        return create_failed(tag, rc);
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Tag status after creation is %s.", plc_tag_decode_error(rc));

    /*
     * if there is a timeout, then wait until we get
     * an error or we timeout.
     */
    if(timeout > 0 && rc == PLCTAG_STATUS_PENDING) {
        int64_t start_time = time_ms();
        int64_t end_time = start_time + timeout;

        /* wake up the tickler in case it is needed to create the tag. */
        plc_tag_tickler_wake();

        /* we loop as long as we have time left to wait. */
        do {
            int64_t timeout_left = end_time - time_ms();

            /*
             * clamp the value so that we do not wait some rediculous time.
             * FIXME - should this return a BAD_PARAM error?  Or some sort of out of range error. A value like this is
             * almost certainly a logic bug or a wrapping error.
             */
            if(timeout_left > INT_MAX) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Timeout left %" PRId64 " is too large, clamping to 100ms.",
                       timeout_left);
                timeout_left = 100; /* MAGIC, only wait 100ms in this weird case. */
            }

            /* wait for something to happen */
            rc = cond_wait(tag->tag_cond_wait, (int)timeout_left);
            if(rc != PLCTAG_STATUS_OK) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Error %s while waiting for tag creation to complete!",
                       plc_tag_decode_error(rc));
                return create_failed(tag, rc);
            }

            /*
             * get the tag status.  A create that has ended says so: the protocol status stays
             * PENDING while automatic reads run back to back.
             */
            critical_block(&tag->api_mutex) {
                if(tag->create_done) {
                    rc = tag->create_result;
                } else if(tag->vtable && tag->vtable->status) {
                    rc = tag->vtable->status(tag);
                } else {
                    pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Tag does not have a status function!");
                }
            }

            /*
             * Out of time.  Decided under the mutex: a create that ended OK in the meantime stands, and
             * once this one has failed, a late end of the create cannot undo it.
             */
            if(rc == PLCTAG_STATUS_PENDING && time_ms() >= end_time) {
                critical_block(&tag->api_mutex) {
                    if(tag->create_done) {
                        rc = tag->create_result;
                    } else {
                        rc = PLCTAG_ERR_TIMEOUT;
                        tag->create_done = true;
                        tag->create_result = (int8_t)rc;
                    }
                }
            }
        } while(rc == PLCTAG_STATUS_PENDING);

        /* check to see if there was an error during tag creation. */
        if(rc != PLCTAG_STATUS_OK) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Error %s while trying to create tag!", plc_tag_decode_error(rc));
            return create_failed(tag, rc);
        }

        /* clear up any remaining flags.  This should be refactored. */
        critical_block(&tag->api_mutex) {
            /* an automatic read may already be in flight; leave it. */
            if(!tag->vtable || !tag->vtable->status || tag->vtable->status(tag) != PLCTAG_STATUS_PENDING) {
                tag->read_in_flight = 0;
                tag->write_in_flight = 0;
            }

            tag->create_done = true;
            tag->create_result = (int8_t)PLCTAG_STATUS_OK;

            /* raise create event. */
            tag_raise_event(tag, PLCTAG_EVENT_CREATED, (int8_t)rc);
        }

        pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag->tag_id, "tag set up elapsed time %" PRId64 "ms", (time_ms() - start_time));
    }

    /* the create succeeded: deliver what was held, CREATED first. */
    critical_block(&tag->api_mutex) { tag->hold_events = 0; }

    /* dispatch any outstanding events. */
    plc_tag_generic_handle_event_callbacks(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag->tag_id, "Done.");

    /* the creator's own reference; the lookup table keeps its own. */
    rc_dec(tag);

    return id;
}


/*
 * plc_tag_shutdown
 *
 * Some systems may not be able to call atexit() handlers.  In those cases, wrappers should
 * call this function before unloading the library or terminating.   Most OSes will cleanly
 * recover all system resources when a process is terminated and this will not be necessary.
 */

LIB_EXPORT int32_t plc_tag_shutdown(void) {
    int tag_table_entries = 0;
    lib_instance_p inst = NULL;

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Starting.");

    /*
     * Not from a callback.  A callback may run on the tag tickler or a Modbus handler thread,
     * which shutdown joins: a thread cannot wait for itself to exit.  From an application thread
     * it would destroy the tag whose callback is still running.
     */
    if(in_user_callback()) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "plc_tag_shutdown() called from a callback. Refused.");
        return PLCTAG_ERR_NOT_ALLOWED;
    }

    /* Atomically close the gate: exactly one caller -- concurrent or repeated --
     * can ever observe current_instance non-NULL and clear it. Every other caller
     * sees NULL and returns immediately. This replaces the old two-load
     * "if(!tags || !lib_active)" guard, which could let concurrent or repeated
     * plc_tag_shutdown() calls both proceed. */
    spin_block(&instance_lock) {
        inst = current_instance;
        current_instance = NULL;
    }

    if(!inst) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0,
               "plc_tag_shutdown() called after previous shutdown, or library not running. Ignoring.");
        return PLCTAG_STATUS_OK;
    }

    /* terminate anything waiting on the library and prevent any tags from being created. */
    atomic_set_bool(&lib_active, false);

    /* close all tags. */
    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Closing all tags.");

    /* a create that passed the gate before it closed must not publish behind the sweep. */
    critical_block(&inst->tag_lookup_mutex) {
        inst->closing = true;
        tag_table_entries = hashtable_capacity(inst->tags);
    }

    for(int i = 0; i < tag_table_entries; i++) {
        plc_tag_p tag = NULL;

        critical_block(&inst->tag_lookup_mutex) {
            tag_table_entries = hashtable_capacity(inst->tags);

            if(i < tag_table_entries && tag_table_entries >= 0) {
                tag = hashtable_get_index(inst->tags, i);

                /* make sure the tag does not go away while we are using the pointer. */
                if(tag) {
                    /* this returns NULL if the existing ref-count is zero. */
                    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "rc_inc: Acquiring reference to tag %" PRId32 ".",
                           tag->tag_id);
                    tag = rc_inc(tag);
                }
            }
        }

        /* do this outside the mutex. */
        if(tag) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag->tag_id, "Destroying tag %" PRId32 ".", tag->tag_id);

            /* Remove from the hashtable and run the common destroy tail ourselves,
             * using the instance we already hold, rather than going through the
             * public plc_tag_destroy(): its lib_instance_acquire() would correctly
             * (and unhelpfully) fail here, since the gate is deliberately already
             * closed by this point to stop any *new* tag creation. */
            critical_block(&inst->tag_lookup_mutex) { remove_tag_unsafe(inst, (int64_t)tag->tag_id); }
            destroy_tag_common(tag);

            pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag->tag_id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
            rc_dec(tag);
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "All tags closed.");

    /* Join the tag tickler thread now, before destroy_modules() below runs the deferred
     * destructors: the tickler calls into protocol vtable functions for every active tag. */
    if(inst->tag_tickler_thread) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Waiting for tag tickler thread to exit.");
        cond_signal(inst->tag_tickler_wait);
        thread_join(inst->tag_tickler_thread);
        thread_destroy(&inst->tag_tickler_thread);
        pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Tag tickler thread exited.");
    }

    /* Stage the instance for lib_teardown() (called via destroy_modules() below) to
     * drop the last ("genesis") reference, once refcount_teardown() has drained
     * every tag's own reference too. */
    shutting_down_instance = inst;

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Cleaning up library resources.");

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "About to destroy modules.");
    destroy_modules();
    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Modules destroyed successfully.");

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, 0, "Done.");

    return PLCTAG_STATUS_OK;
}


/*
 * plc_tag_register_callback
 *
 * This function registers the passed callback function with the tag.  Only one callback function
 * may be registered on a tag at a time!
 *
 * Once registered, any of the following operations on or in the tag will result in the callback
 * being called:
 *
 *      * a tag handle finishing creation.
 *      * starting a tag read operation.
 *      * a tag read operation ending.
 *      * a tag read being aborted.
 *      * starting a tag write operation.
 *      * a tag write operation ending.
 *      * a tag write being aborted.
 *      * a tag being destroyed
 *
 * The callback is called with the internal tag mutex held.  Callbacks run on the library's threads and on
 * application threads that are inside an API call; without the mutex another thread could remove the callback
 * and its user data while it runs.  It may call tag functions on its own tag, but not ones that wait.
 * YOU are responsible for making sure that all client application data structures the callback function
 * touches are safe to access by the callback!
 *
 * Do not do any operations in the callback that block for any significant time.   This will cause library
 * performance to be poor or even to start failing!
 *
 * When the callback is called with the PLCTAG_EVENT_DESTROYED, do not call any tag functions.  It is
 * not guaranteed that they will work and they will possibly hang or fail.
 *
 * Return values:
 *void (*tag_callback_func)(int32_t tag_id, uint32_t event, int status)
 * If there is already a callback registered, the function will return PLCTAG_ERR_DUPLICATE.   Only one callback
 * function may be registered at a time on each tag.
 *
 * If all is successful, the function will return PLCTAG_STATUS_OK.
 *
 * Also see plc_tag_register_callback_ex.
 */


/* there needs to be a better way to make the cast clean than this! */
#ifndef _MSC_VER
#    pragma GCC diagnostic push
#    pragma GCC diagnostic ignored "-Wcast-function-type"
#endif

LIB_EXPORT int plc_tag_register_callback(int32_t tag_id, tag_callback_func callback_func) {
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag_id, "Starting.");

    rc = plc_tag_register_callback_ex(tag_id, (tag_extended_callback_func)callback_func, NULL);

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag_id, "Done.");

    return rc;
}

#ifndef _MSC_VER
#    pragma GCC diagnostic pop
#endif

/*
 * plc_tag_register_callback_ex
 *
 * This function registers the passed callback function and user data with the tag.  Only one callback function
 * may be registered on a tag at a time!
 *
 * Once registered, any of the following operations on or in the tag will result in the callback
 * being called:
 *
 *      * a tag handle finishing creation.
 *      * starting a tag read operation.
 *      * a tag read operation ending.
 *      * a tag read being aborted.
 *      * starting a tag write operation.
 *      * a tag write operation ending.
 *      * a tag write being aborted.
 *      * a tag being destroyed
 *
 * The callback is called with the internal tag mutex held.  Callbacks run on the library's threads and on
 * application threads that are inside an API call; without the mutex another thread could remove the callback
 * and its user data while it runs.  It may call tag functions on its own tag, but not ones that wait.
 * YOU are responsible for making sure that all client application data structures the callback function
 * touches are safe to access by the callback!
 *
 * Do not do any operations in the callback that block for any significant time.   This will cause library
 * performance to be poor or even to start failing!
 *
 * When the callback is called with the PLCTAG_EVENT_DESTROYED, do not call any tag functions.  It is
 * not guaranteed that they will work and they will possibly hang or fail.
 *
 * Return values:
 *
 * If there is already a callback registered, the function will return PLCTAG_ERR_DUPLICATE.   Only one callback
 * function may be registered at a time on each tag.
 *
 * If all is successful, the function will return PLCTAG_STATUS_OK.
 *
 * Also see plc_tag_register_callback.
 */

LIB_EXPORT int plc_tag_register_callback_ex(int32_t tag_id, tag_extended_callback_func callback_func, void *userdata) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(tag_id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag_id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if(tag->callback) {
            rc = PLCTAG_ERR_DUPLICATE;
        } else {
            if(callback_func) {
                tag->callback = callback_func;
                tag->userdata = userdata;
            } else {
                tag->callback = NULL;
                tag->userdata = NULL;
            }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag_id, "Done.");

    return rc;
}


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

LIB_EXPORT int plc_tag_unregister_callback(int32_t tag_id) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(tag_id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag_id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if(tag->callback) {
            rc = PLCTAG_STATUS_OK;
            tag->callback = NULL;
            tag->userdata = NULL;

            /* the events not delivered yet, a CREATED included, are not for the next callback. */
            tag->event_count = 0;
            tag->event_creation_complete = 0;
        } else {
            rc = PLCTAG_ERR_NOT_FOUND;
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag_id, "Done.");

    return rc;
}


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

LIB_EXPORT int plc_tag_register_logger(void (*log_callback_func)(int32_t tag_id, int debug_level, const char *message)) {
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, 0, "Starting.");

    rc = debug_register_logger(log_callback_func);

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, 0, "Done.");

    return rc;
}


/*
 * plc_tag_unregister_logger
 *
 * This function removes the logger callback already registered for the library.
 *
 * Return values:
 *
 * The function returns PLCTAG_STATUS_OK if there was a registered callback and removing it went well.
 * An error of PLCTAG_ERR_NOT_FOUND is returned if there was no registered callback.
 */

LIB_EXPORT int plc_tag_unregister_logger(void) {
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, 0, "Starting");

    rc = debug_unregister_logger();

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, 0, "Done.");

    return rc;
}


/*
 * plc_tag_lock
 *
 * Lock the tag against use by other threads.  Because operations on a tag are
 * very much asynchronous, actions like getting and extracting the data from
 * a tag take more than one API call.  If more than one thread is using the same tag,
 * then the internal state of the tag will get broken and you will probably experience
 * a crash.
 *
 * This should be used to initially lock a tag when starting operations with it
 * followed by a call to plc_tag_unlock when you have everything you need from the tag.
 */

LIB_EXPORT int plc_tag_lock(int32_t id) {
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, id, "Starting.");

    /* it waits, with no timeout, for whoever holds the lock. */
    if(in_user_callback()) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "plc_tag_lock() called from a callback. Refused.");
        return PLCTAG_ERR_NOT_ALLOWED;
    }

    /*
     * Look the tag up on every try.  A tag destroyed while another thread holds its lock can
     * never be unlocked (that thread's plc_tag_unlock() no longer finds it), so a waiter that
     * kept one reference for the whole wait would wait for ever and keep the tag alive.  Each
     * try takes and drops its own reference, and the wait ends with PLCTAG_ERR_NOT_FOUND once
     * the tag is gone.
     */
    do {
        plc_tag_p tag = lookup_tag(id);

        if(!tag) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
            return PLCTAG_ERR_NOT_FOUND;
        }

        critical_block(&tag->api_mutex) {
            /* the library destroys an auto-destroy tag on its own: the lock would be lost without the application knowing. */
            if(atomic_get_int32(&tag->destroy_idle_sec) > 0) {
                rc = PLCTAG_ERR_NOT_ALLOWED;
                break;
            }

            /* the owner can lock it again. */
            if(tag->ext_lock_count == 0 || tag->ext_lock_owner == debug_get_thread_id()) {
                tag->ext_lock_owner = debug_get_thread_id();
                tag->ext_lock_count++;
                rc = PLCTAG_STATUS_OK;
            } else {
                rc = PLCTAG_ERR_MUTEX_LOCK;
            }
        }

        rc_dec(tag);

        if(rc == PLCTAG_ERR_MUTEX_LOCK) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Tag already locked, wait and retry.");
            sleep_ms(10);
        }
    } while(rc == PLCTAG_ERR_MUTEX_LOCK);

    if(rc == PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Tag locked.");
    } else {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Error %s trying to lock the tag!", plc_tag_decode_error(rc));
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, id, "Done.");

    return rc;
}


/*
 * plc_tag_unlock
 *
 * The opposite action of plc_tag_unlock.  This allows other threads to access the
 * tag.
 */

LIB_EXPORT int plc_tag_unlock(int32_t id) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if(tag->ext_lock_count > 0 && tag->ext_lock_owner == debug_get_thread_id()) {
            tag->ext_lock_count--;
        } else {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "This thread does not hold the lock!");
            rc = PLCTAG_ERR_MUTEX_UNLOCK;
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, id, "Done.");

    return rc;
}


/*
 * plc_tag_abort()
 *
 * This function calls through the vtable in the passed tag to call
 * the protocol-specific implementation.
 *
 * The implementation must do whatever is necessary to abort any
 * ongoing IO.
 *
 * The status of the operation is returned.
 */

LIB_EXPORT int plc_tag_abort(int32_t id) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    rc = plc_tag_abort_impl(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, id, "Done.");

    return rc;
}


/*
 * plc_tag_destroy()
 *
 * Remove all implementation specific details about a tag and clear its
 * memory.
 */


/*
 * True when an auto-destroy tag has gone its idle time without a read or write.  A read, write
 * or create still in progress is activity, so the idle time counts from when it ends.
 */
static bool tag_idle_expired_unsafe(plc_tag_p tag, int64_t now) {
    int32_t idle_sec = atomic_get_int32(&tag->destroy_idle_sec);

    if(idle_sec <= 0) { return false; }

    if(tag->read_in_flight || tag->write_in_flight || tag->status == PLCTAG_STATUS_PENDING) {
        tag->last_activity_ms = now;
        return false;
    }

    return (now - tag->last_activity_ms) >= ((int64_t)idle_sec * 1000);
}


/*
 * Destroy an idle tag from the tickler.  Removing it from the lookup table decides who destroys
 * it: if the application or shutdown got there first, the remove finds nothing.
 */
static void auto_destroy_tag(lib_instance_p inst, plc_tag_p tag) {
    plc_tag_p removed = NULL;

    critical_block(&inst->tag_lookup_mutex) { removed = remove_tag_unsafe(inst, (int64_t)tag->tag_id); }

    if(!removed) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Idle tag is already being destroyed.");
        return;
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag->tag_id, "Destroying tag after %" PRId32 " s idle.",
           atomic_get_int32(&tag->destroy_idle_sec));

    destroy_tag_common(removed);
}


extern void plc_tag_generic_auto_destroy(plc_tag_p tag) {
    if(!tag || !tag->instance) { return; }

    auto_destroy_tag(tag->instance, tag);
}


/* Common tail of tag destruction, given a tag already found and already removed
 * from the tag hashtable. Factored out so plc_tag_shutdown()'s own tag-destroy
 * loop -- which already holds the instance and does its own hashtable_remove --
 * does not have to go through plc_tag_destroy()'s fresh lib_instance_acquire(),
 * which by that point in shutdown correctly (and unhelpfully) returns NULL: the
 * gate is deliberately closed before that loop runs, to stop new tags being
 * created, but tags already found by the loop are not "new". */
static void destroy_tag_common(plc_tag_p tag) {
    int32_t tag_id = tag->tag_id;

    /* no automatic read or write starts between the abort and DESTROYED: it would have no COMPLETED event. */
    critical_block(&tag->api_mutex) {
        tag->auto_sync_read_ms = 0;
        tag->auto_sync_write_ms = 0;
    }

    /* abort anything in flight */
    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag_id, "Aborting any in-flight operations.");

    plc_tag_abort_impl(tag);

    /*
     * Delivering DESTROYED releases the callback.  From inside one of this tag's callbacks the
     * delivery waits for that callback to return, in the dispatch loop that called it.  A handler
     * thread can still hold a reference and queue an event after this; with no callback it is
     * dropped.
     */
    critical_block(&tag->api_mutex) {
        /* destroyed while its timed create runs (shutdown): the create returns the id, so deliver. */
        tag->hold_events = 0;
        tag_raise_event(tag, PLCTAG_EVENT_DESTROYED, PLCTAG_STATUS_OK);
        plc_tag_generic_handle_event_callbacks_unsafe(tag);
    }

    /* wake the tickler, unless it skips this tag: a wake is a full scan of every tag. */
    if(!atomic_get_bool(&tag->skip_tickler)) { plc_tag_tickler_wake(); }

    /* release the reference outside the mutex. */
    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag_id, "rc_dec: Releasing reference to tag %" PRId32 " and tag mutex not locked.",
           tag_id);
    rc_dec(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag_id, "Done.");
}


LIB_EXPORT int plc_tag_destroy(int32_t tag_id) {
    plc_tag_p tag = NULL;
    lib_instance_p inst = NULL;

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag_id, "Starting.");

    /* every positive int32_t is a valid ID, up to TAG_ID_MASK itself (#681). */
    if(tag_id <= 0) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Called with zero or invalid tag!");
        return PLCTAG_ERR_NULL_PTR;
    }

    /* No tag in hand yet to borrow tag->instance from, so this is a per-call
     * acquire/release, same as lookup_tag(). */
    inst = lib_instance_acquire();
    if(!inst) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Library not running, cannot destroy tag.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&inst->tag_lookup_mutex) { tag = remove_tag_unsafe(inst, tag_id); }
    rc_dec(inst);

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Called with non-existent tag!");
        return PLCTAG_ERR_NOT_FOUND;
    }

    destroy_tag_common(tag);

    return PLCTAG_STATUS_OK;
}


/*
 * A read or write refused before it starts: one STARTED event carrying the error, and no COMPLETED.
 * Pushed, not raised, so the next COMPLETED is not taken as this one's.  Drops the caller's reference.
 */
static int32_t refuse_operation(plc_tag_p tag, int event, int32_t rc) {
    critical_block(&tag->api_mutex) { tag_event_push(tag, event, rc); }

    plc_tag_generic_handle_event_callbacks(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return rc;
}


/*
 * plc_tag_read()
 *
 * This function calls through the vtable in the passed tag to call
 * the protocol-specific implementation.  That starts the read operation.
 * A negative timeout is an error.  Zero returns once the read is started.
 * Above zero waits for the read to end, or aborts it when the timeout passes.
 *
 * The status of the operation is returned.
 */

LIB_EXPORT int plc_tag_read(int32_t id, int timeout) {
    uint32_t reads_done_before = 0;
    bool cache_hit = false;
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(id);
    int is_done = 0;

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, id, "Starting.");

    /* a read that waits is not allowed in a callback; one with no timeout is.  Refused for any id. */
    if(timeout > 0 && in_user_callback()) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Read with a timeout called from a callback. Refused.");
        if(!tag) { return PLCTAG_ERR_NOT_ALLOWED; }
        return refuse_operation(tag, PLCTAG_EVENT_READ_STARTED, PLCTAG_ERR_NOT_ALLOWED);
    }

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    if(timeout < 0) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Timeout must not be negative!");
        return refuse_operation(tag, PLCTAG_EVENT_READ_STARTED, PLCTAG_ERR_BAD_PARAM);
    }

    /*
     * Every read that starts raises one READ_STARTED with OK and one READ_COMPLETED with its result.
     * A read refused before it starts raises only READ_STARTED, with the error (#699).
     */
    critical_block(&tag->api_mutex) {
        uint8_t abort_count = 0;

        tag->last_activity_ms = time_ms();

        /*
         * The cache answers a read that starts and ends here.  Not while another read is in flight:
         * this READ_COMPLETED would be taken as that read's.
         */
        if(!tag->read_in_flight && tag->read_cache_expire > time_ms()) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, id, "Returning cached data.");

            tag_raise_event(tag, PLCTAG_EVENT_READ_STARTED, PLCTAG_STATUS_OK);
            tag_raise_event(tag, PLCTAG_EVENT_READ_COMPLETED, PLCTAG_STATUS_OK);

            rc = PLCTAG_STATUS_OK;
            cache_hit = true;
            is_done = 1;
            break;
        }

        if(tag->create_done && tag->create_result != PLCTAG_STATUS_OK) {
            rc = tag->create_result;
        } else if(!tag->create_done) {
            /* refused, not aborted: an abort would fail the create for good. */
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "The tag's create has not finished!");
            rc = PLCTAG_ERR_BUSY;
        } else if(tag->read_in_flight || tag->write_in_flight || tag->auto_op_in_flight) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "An operation is already in flight!");
            rc = PLCTAG_ERR_BUSY;
        } else if(tag->tag_is_dirty) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has locally updated data that will be overwritten!");
            rc = PLCTAG_ERR_BUSY;
        } else if(!tag->vtable || !tag->vtable->read) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Attempt to call read on a tag that does not support reads.");
            rc = PLCTAG_ERR_NOT_IMPLEMENTED;
        }

        /* refused: tag_event_push(), not tag_raise_event(), so no READ_COMPLETED is expected after it. */
        if(rc != PLCTAG_STATUS_OK) {
            tag_event_push(tag, PLCTAG_EVENT_READ_STARTED, rc);
            is_done = 1;
            break;
        }

        /*
         * In flight before READ_STARTED: a read the callback starts is refused as busy, and an
         * abort from the callback ends this read with READ_COMPLETED and PLCTAG_ERR_ABORT.
         */
        tag->read_in_flight = 1;
        tag->status = PLCTAG_STATUS_PENDING;
        reads_done_before = tag->reads_done;
        abort_count = tag->abort_count;

        /* cleared before the callback runs, so an abort from it still wakes a waiting read. */
        cond_clear(tag->tag_cond_wait);

        tag_raise_event(tag, PLCTAG_EVENT_READ_STARTED, PLCTAG_STATUS_OK);
        plc_tag_generic_handle_event_callbacks_unsafe(tag);

        /* the callback aborted or destroyed the tag; the abort raised READ_COMPLETED. */
        if(tag->abort_count != abort_count) {
            rc = PLCTAG_ERR_ABORT;
            is_done = 1;
            break;
        }

        /* the protocol implementation does not do the timeout. */
        rc = tag->vtable->read(tag);

        /* ended at once, with data or an error. */
        if(rc != PLCTAG_STATUS_PENDING) {
            if(rc != PLCTAG_STATUS_OK) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Response from read command returned error %s!",
                       plc_tag_decode_error(rc));

                /* not in flight, so the abort raises no READ_COMPLETED of its own.  The mutex is held here. */
                tag->read_in_flight = 0;
                atomic_set_bool(&tag->abort_requested, true);
                plc_tag_abort_impl_unsafe(tag);
            }

            tag_finish_read_unsafe(tag, rc);
            is_done = 1;
            break;
        }
    }

    /*
     * if there is a timeout, then wait until we get
     * an error or we timeout.
     */
    if(!is_done && timeout > 0) {
        int64_t start_time = time_ms();
        int64_t end_time = start_time + timeout;
        bool own_read_done = false;

        /* wake up the tickler in case it is needed to read the tag. */
        plc_tag_tickler_wake();

        while(true) {
            int64_t timeout_left = 0;

            /* this call's read has ended, even if a callback has already started the next one. */
            critical_block(&tag->api_mutex) {
                own_read_done = (tag->reads_done != reads_done_before);
                if(own_read_done) { rc = tag->last_read_rc; }
            }
            if(own_read_done) { break; }

            /* cond_wait() refuses a timeout of zero or less, so the deadline is checked here. */
            timeout_left = end_time - time_ms();
            if(timeout_left <= 0) {
                rc = PLCTAG_ERR_TIMEOUT;
                break;
            }

            if(timeout_left > INT_MAX) { timeout_left = 100; /* MAGIC, only wait 100ms in this weird case. */ }

            rc = cond_wait(tag->tag_cond_wait, (int)timeout_left);
            if(rc == PLCTAG_ERR_TIMEOUT) { continue; }
            if(rc != PLCTAG_STATUS_OK) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Error %s while waiting for tag read to complete!",
                       plc_tag_decode_error(rc));
                break;
            }

            /* ends the read here if the protocol has finished it, without waiting for the tickler. */
            rc = plc_tag_status_impl(tag);
            if(rc != PLCTAG_STATUS_OK && rc != PLCTAG_STATUS_PENDING) {
                critical_block(&tag->api_mutex) {
                    own_read_done = (tag->reads_done != reads_done_before);
                    if(own_read_done) { rc = tag->last_read_rc; }
                }
                if(own_read_done) { break; }

                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Error %s while trying to read tag!", plc_tag_decode_error(rc));
                break;
            }
        }

        /* the wait ended it, on a timeout or an error: abort it, and its READ_COMPLETED carries that result. */
        if(!own_read_done) {
            critical_block(&tag->api_mutex) {
                /* it ended after the last check. */
                if(tag->reads_done != reads_done_before) {
                    rc = tag->last_read_rc;
                    break;
                }

                if(rc == PLCTAG_ERR_TIMEOUT) {
                    pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Timeout expired waiting for tag read to complete!");
                }

                /* not in flight, so the abort raises no READ_COMPLETED of its own. */
                tag->read_in_flight = 0;
                atomic_set_bool(&tag->abort_requested, true);
                plc_tag_abort_impl_unsafe(tag);

                tag_finish_read_unsafe(tag, rc);
            }
        }

        pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, id, "elapsed time %" PRId64 "ms", (time_ms() - start_time));
    }

    /*
     * The window starts when data arrives from the PLC, never on a cache hit, or a tag read
     * more often than read_cache_ms would never be read again (#683).  Async completions set
     * it where they finish the read.  Zero read_cache_ms leaves it already expired.
     */
    if(rc == PLCTAG_STATUS_OK && !cache_hit) {
        critical_block(&tag->api_mutex) { tag->read_cache_expire = time_ms() + tag->read_cache_ms; }
    }

    /* fire any events that are pending. */
    plc_tag_generic_handle_event_callbacks(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, id, "Done");

    return rc;
}


/*
 * plc_tag_status
 *
 * Return the current status of the tag.  This will be PLCTAG_STATUS_PENDING if there is
 * an uncompleted IO operation.  It will be PLCTAG_STATUS_OK if everything is fine.  Other
 * errors will be returned as appropriate.
 *
 * This is a function provided by the underlying protocol implementation.
 */

LIB_EXPORT int plc_tag_status(int32_t id) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    /* check the ID.  It might be an error status from creating the tag. */
    if(!tag) {
        if(id < 0) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Called with an error status %s!", plc_tag_decode_error(id));
            return id;
        } else {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
            return PLCTAG_ERR_NOT_FOUND;
        }
    }

    rc = plc_tag_status_impl(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Done with rc=%s.", plc_tag_decode_error(rc));

    return rc;
}


/*
 * plc_tag_write()
 *
 * This function calls through the vtable in the passed tag to call
 * the protocol-specific implementation.  That starts the write operation.
 * A negative timeout is an error.  Zero returns once the write is started.
 * Above zero waits for the write to end, or aborts it when the timeout passes.
 *
 * The status of the operation is returned.
 */

LIB_EXPORT int plc_tag_write(int32_t id, int timeout) {
    uint32_t writes_done_before = 0;
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(id);
    int is_done = 0;

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, id, "Starting.");

    /* a write that waits is not allowed in a callback; one with no timeout is.  Refused for any id. */
    if(timeout > 0 && in_user_callback()) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Write with a timeout called from a callback. Refused.");
        if(!tag) { return PLCTAG_ERR_NOT_ALLOWED; }
        return refuse_operation(tag, PLCTAG_EVENT_WRITE_STARTED, PLCTAG_ERR_NOT_ALLOWED);
    }

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    if(timeout < 0) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Timeout must not be negative!");
        return refuse_operation(tag, PLCTAG_EVENT_WRITE_STARTED, PLCTAG_ERR_BAD_PARAM);
    }

    /*
     * Every write that starts raises one WRITE_STARTED with OK and one WRITE_COMPLETED with its result.
     * A write refused before it starts raises only WRITE_STARTED, with the error.
     */
    critical_block(&tag->api_mutex) {
        uint8_t abort_count = 0;

        tag->last_activity_ms = time_ms();

        if(tag->create_done && tag->create_result != PLCTAG_STATUS_OK) {
            rc = tag->create_result;
        } else if(!tag->create_done) {
            /* refused, not aborted: an abort would fail the create for good. */
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "The tag's create has not finished!");
            rc = PLCTAG_ERR_BUSY;
        } else if(tag->read_in_flight || tag->write_in_flight || tag->auto_op_in_flight) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag already has an operation in flight!");
            rc = PLCTAG_ERR_BUSY;
        } else if(!tag->vtable || !tag->vtable->write) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Attempt to call write on a tag that does not support writes.");
            rc = PLCTAG_ERR_NOT_IMPLEMENTED;
        }

        /* refused: tag_event_push(), not tag_raise_event(), so no WRITE_COMPLETED is expected after it. */
        if(rc != PLCTAG_STATUS_OK) {
            tag_event_push(tag, PLCTAG_EVENT_WRITE_STARTED, rc);
            is_done = 1;
            break;
        }

        /*
         * In flight before WRITE_STARTED: a write the callback starts is refused as busy, and an
         * abort from the callback ends this write with WRITE_COMPLETED and PLCTAG_ERR_ABORT.
         */
        tag->write_in_flight = 1;
        tag->write_is_automatic = 0;
        tag->status = PLCTAG_STATUS_OK;
        writes_done_before = tag->writes_done;
        abort_count = tag->abort_count;

        /* cleared before the callback runs, so an abort from it still wakes a waiting write. */
        cond_clear(tag->tag_cond_wait);

        tag_raise_event(tag, PLCTAG_EVENT_WRITE_STARTED, PLCTAG_STATUS_OK);
        plc_tag_generic_handle_event_callbacks_unsafe(tag);

        /* the callback aborted or destroyed the tag; the abort raised WRITE_COMPLETED. */
        if(tag->abort_count != abort_count) {
            rc = PLCTAG_ERR_ABORT;
            is_done = 1;
            break;
        }

        /* the protocol implementation does not do the timeout. */
        rc = tag->vtable->write(tag);

        /* it sends the data that waited for an automatic write. */
        if(rc == PLCTAG_STATUS_OK || rc == PLCTAG_STATUS_PENDING) {
            tag->tag_is_dirty = 0;
            tag->auto_sync_next_write = 0;
        }

        /* ended at once, or failed to start. */
        if(rc != PLCTAG_STATUS_PENDING) {
            if(rc != PLCTAG_STATUS_OK) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Response from write command returned error %s!",
                       plc_tag_decode_error(rc));

                if(tag->vtable->abort) { tag->vtable->abort(tag); }
            }

            tag_finish_write_unsafe(tag, rc);
            is_done = 1;
            break;
        }
    } /* end of api mutex block */

    /*
     * if there is a timeout, then wait until we get
     * an error or we timeout.
     */
    if(!is_done && timeout > 0) {
        int64_t start_time = time_ms();
        int64_t end_time = start_time + timeout;
        bool own_write_done = false;

        /* wake up the tickler in case it is needed to write the tag. */
        plc_tag_tickler_wake();

        while(true) {
            int64_t timeout_left = 0;

            /* this call's write has ended, even if a callback has already started the next one. */
            critical_block(&tag->api_mutex) {
                own_write_done = (tag->writes_done != writes_done_before);
                if(own_write_done) { rc = tag->last_write_rc; }
            }
            if(own_write_done) { break; }

            /* cond_wait() refuses a timeout of zero or less, so the deadline is checked here. */
            timeout_left = end_time - time_ms();
            if(timeout_left <= 0) {
                rc = PLCTAG_ERR_TIMEOUT;
                break;
            }

            if(timeout_left > INT_MAX) { timeout_left = 100; /* MAGIC, only wait 100ms in this weird case. */ }

            rc = cond_wait(tag->tag_cond_wait, (int)timeout_left);
            if(rc == PLCTAG_ERR_TIMEOUT) { continue; }
            if(rc != PLCTAG_STATUS_OK) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Error %s while waiting for tag write to complete!",
                       plc_tag_decode_error(rc));
                break;
            }

            /* ends the write here if the protocol has finished it, without waiting for the tickler. */
            rc = plc_tag_status_impl(tag);
            if(rc != PLCTAG_STATUS_OK && rc != PLCTAG_STATUS_PENDING) {
                critical_block(&tag->api_mutex) {
                    own_write_done = (tag->writes_done != writes_done_before);
                    if(own_write_done) { rc = tag->last_write_rc; }
                }
                if(own_write_done) { break; }

                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Error %s while trying to write tag!", plc_tag_decode_error(rc));
                break;
            }
        }

        /* the wait ended it, on a timeout or an error: abort it, and its WRITE_COMPLETED carries that result. */
        if(!own_write_done) {
            critical_block(&tag->api_mutex) {
                /* it ended after the last check. */
                if(tag->writes_done != writes_done_before) {
                    rc = tag->last_write_rc;
                    break;
                }

                if(rc == PLCTAG_ERR_TIMEOUT) {
                    pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Timeout expired waiting for tag write to complete!");
                }

                /* not in flight, so the abort raises no WRITE_COMPLETED of its own. */
                tag->write_in_flight = 0;
                atomic_set_bool(&tag->abort_requested, true);
                plc_tag_abort_impl_unsafe(tag);

                tag_finish_write_unsafe(tag, rc);
            }
        }

        pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, id, "Write finshed with elapsed time %" PRId64 "ms", (time_ms() - start_time));
    }

    /* fire any events that are pending. */
    plc_tag_generic_handle_event_callbacks(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, id, "Done: status = %s.", plc_tag_decode_error(rc));

    return rc;
}


/*
 * Tag data accessors.
 */


LIB_EXPORT int plc_tag_get_int_attribute(int32_t id, const char *attrib_name, int default_value) {
    int res = default_value;
    plc_tag_p tag = NULL;

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    /* FIXME - this should set the tag status if there is a tag. */
    if(check_attrib_name(id, attrib_name) != PLCTAG_STATUS_OK) { return default_value; }

    /* get library attributes */
    if(id == 0) {
        const attr_def_t *def = attr_find_lib(attrib_name);

        if(def && def->type == ATTR_TYPE_INT && def->get_int) {
            int32_t value = 0;

            res = (def->get_int(NULL, &value) == PLCTAG_STATUS_OK ? (int)value : default_value);
        } else {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Attribute \"%s\" is not supported at the library level!", attrib_name);
            res = default_value;
        }
    } else {
        tag = lookup_tag(id);

        if(!tag) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
            return default_value;
        }

        critical_block(&tag->api_mutex) {
            const attr_def_t *def = attr_find(tag, attrib_name);

            if(def) {
                if(def->type != ATTR_TYPE_INT) {
                    pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Attribute \"%s\" does not hold an integer value!", attrib_name);
                    tag->status = PLCTAG_ERR_UNSUPPORTED;
                    res = default_value;
                } else if(def->get_int) {
                    int32_t value = 0;
                    int32_t rc = def->get_int(tag, &value);

                    tag->status = (int8_t)rc;
                    res = (rc == PLCTAG_STATUS_OK ? (int)value : default_value);
                } else {
                    /* the name exists but is write only, or the protocol suppressed it. */
                    tag->status = PLCTAG_ERR_UNSUPPORTED;
                    res = default_value;
                }
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Unsupported attribute \"%s\"!", attrib_name);
                res = default_value;
                tag->status = PLCTAG_ERR_UNSUPPORTED;
            }
        }

        pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
        rc_dec(tag);
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Done.");

    return res;
}


LIB_EXPORT int64_t plc_tag_get_int64_attribute(int32_t id, const char *attrib_name, int64_t default_value) {
    int64_t res = default_value;
    plc_tag_p tag = NULL;

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(check_attrib_name(id, attrib_name) != PLCTAG_STATUS_OK) { return default_value; }

    /* get library attributes */
    if(id == 0) {
        const attr_def_t *def = attr_find_lib(attrib_name);

        if(def && def->type == ATTR_TYPE_INT64 && def->get_int64) {
            int64_t value = 0;

            res = (def->get_int64(NULL, &value) == PLCTAG_STATUS_OK ? value : default_value);
        } else {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Attribute \"%s\" is not a 64-bit attribute at the library level!",
                   attrib_name);
            res = default_value;
        }

        return res;
    }

    tag = lookup_tag(id);

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return default_value;
    }

    critical_block(&tag->api_mutex) {
        const attr_def_t *def = attr_find(tag, attrib_name);

        if(!def) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Unsupported attribute \"%s\"!", attrib_name);
            tag->status = PLCTAG_ERR_UNSUPPORTED;
        } else if(def->type != ATTR_TYPE_INT64) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Attribute \"%s\" does not hold a 64-bit integer value!", attrib_name);
            tag->status = PLCTAG_ERR_UNSUPPORTED;
        } else if(def->get_int64) {
            int64_t value = 0;
            int32_t rc = def->get_int64(tag, &value);

            tag->status = (int8_t)rc;
            res = (rc == PLCTAG_STATUS_OK ? value : default_value);
        } else {
            /* the name exists but is write only, or the protocol suppressed it. */
            tag->status = PLCTAG_ERR_UNSUPPORTED;
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Done.");

    return res;
}


LIB_EXPORT int plc_tag_set_int_attribute(int32_t id, const char *attrib_name, int new_value) {
    int res = PLCTAG_STATUS_OK;
    plc_tag_p tag = NULL;

    res = check_attrib_name(id, attrib_name);
    if(res != PLCTAG_STATUS_OK) { return res; }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "Starting for int attribute %s.", attrib_name);

    /* set library attributes */
    if(id == 0) {
        const attr_def_t *def = attr_find_lib(attrib_name);

        if(!def || def->type != ATTR_TYPE_INT || !def->set_int) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Attribute \"%s\" is not supported at the library level!", attrib_name);
            return PLCTAG_ERR_UNSUPPORTED;
        }

        /* there is no tag at library scope, so this must not fall through to the rc_dec() below. */
        return (int)def->set_int(NULL, (int32_t)new_value);
    } else {
        tag = lookup_tag(id);

        if(!tag) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
            return PLCTAG_ERR_NOT_FOUND;
        }

        critical_block(&tag->api_mutex) {
            const attr_def_t *def = attr_find(tag, attrib_name);

            if(def) {
                if(def->type != ATTR_TYPE_INT) {
                    pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Attribute \"%s\" does not hold an integer value!", attrib_name);
                    res = PLCTAG_ERR_UNSUPPORTED;
                } else if(def->set_int) {
                    res = (int)def->set_int(tag, (int32_t)new_value);
                } else {
                    /* the name exists but is read only, or the protocol suppressed it. */
                    res = PLCTAG_ERR_UNSUPPORTED;
                }

                tag->status = (int8_t)res;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Unsupported attribute \"%s\"!", attrib_name);
                res = PLCTAG_ERR_UNSUPPORTED;
                tag->status = (int8_t)res;
            }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Done.");

    return res;
}


LIB_EXPORT int plc_tag_get_byte_array_attribute(int32_t id, const char *attrib_name, uint8_t *buffer, int buffer_length) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = NULL;

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "Starting.");

    rc = check_attrib_name(id, attrib_name);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    if(!buffer) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Host data buffer pointer must not be null!");
        return PLCTAG_ERR_BAD_PARAM;
    }

    if(buffer_length <= 0) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Buffer length must not be negative or zero!");
        return PLCTAG_ERR_BAD_PARAM;
    }

    if(id == 0) {
        const attr_def_t *def = attr_find_lib(attrib_name);

        if(def && (def->type == ATTR_TYPE_BYTES || def->type == ATTR_TYPE_STRING) && def->get_bytes) {
            return (int)def->get_bytes(NULL, buffer, (int32_t)buffer_length);
        }

        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Attribute \"%s\" is not supported at the library level!", attrib_name);

        return PLCTAG_ERR_UNSUPPORTED;
    }

    tag = lookup_tag(id);

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        const attr_def_t *def = attr_find(tag, attrib_name);

        if(def) {
            if(def->type != ATTR_TYPE_BYTES && def->type != ATTR_TYPE_STRING) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Attribute \"%s\" does not hold a byte array value!", attrib_name);
                rc = PLCTAG_ERR_UNSUPPORTED;
            } else if(def->get_bytes) {
                rc = (int)def->get_bytes(tag, buffer, (int32_t)buffer_length);
            } else {
                /* the name exists but is write only, or the protocol suppressed it. */
                rc = PLCTAG_ERR_UNSUPPORTED;
            }
        } else {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Unsupported attribute \"%s\"!", attrib_name);
            rc = PLCTAG_ERR_UNSUPPORTED;
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Done.");

    return rc;
}


LIB_EXPORT int plc_tag_get_attribute_size(int32_t id, const char *attrib_name) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = NULL;

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "Starting.");

    rc = check_attrib_name(id, attrib_name);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    if(id == 0) {
        const attr_def_t *def = attr_find_lib(attrib_name);

        if(!def) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Attribute \"%s\" is not supported at the library level!", attrib_name);
            return PLCTAG_ERR_UNSUPPORTED;
        }

        if(def->type == ATTR_TYPE_INT) { return (int)sizeof(int32_t); }
        if(def->type == ATTR_TYPE_INT64) { return (int)sizeof(int64_t); }

        return (def->get_bytes_size ? (int)def->get_bytes_size(NULL) : PLCTAG_ERR_UNSUPPORTED);
    }

    tag = lookup_tag(id);

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        const attr_def_t *def = attr_find(tag, attrib_name);

        if(!def) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Attribute \"%s\" is not known to the library!", attrib_name);
            rc = PLCTAG_ERR_UNSUPPORTED;
        } else if(def->type == ATTR_TYPE_INT64) {
            rc = (int)sizeof(int64_t);
        } else if(def->type != ATTR_TYPE_INT) {
            if(def->get_bytes_size) {
                rc = (int)def->get_bytes_size(tag);
            } else {
                rc = PLCTAG_ERR_UNSUPPORTED;
            }
        } else {
            rc = (int)sizeof(int32_t);
        }

        tag->status = (int8_t)(rc < 0 ? rc : PLCTAG_STATUS_OK);
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Done.");

    return rc;
}


/* every attribute call comes through here before it reads the name. */
plctag_error_code_t check_attrib_name(int32_t id, const char *attrib_name) {
    if(!attrib_name || attrib_name[0] == 0) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Attribute name must not be null or zero-length!");
        return PLCTAG_ERR_BAD_PARAM;
    }

    if(strnlen(attrib_name, MAX_ATTRIB_NAME_SIZE) == MAX_ATTRIB_NAME_SIZE) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Attribute name is longer than %d characters!", MAX_ATTRIB_NAME_SIZE - 1);
        return PLCTAG_ERR_TOO_LARGE;
    }

    return PLCTAG_STATUS_OK;
}


LIB_EXPORT int plc_tag_get_size(int32_t id) {
    int result = 0;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        result = tag->size;
        tag->status = PLCTAG_STATUS_OK;
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Done.");

    return result;
}


LIB_EXPORT int plc_tag_set_size(int32_t id, int new_size) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "Starting with new size %d.", new_size);

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) { rc = tag_set_size_unsafe(tag, (int32_t)new_size); }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    if(rc >= 0) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "Done with old size %d.", rc);
    } else {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag buffer resize failed with error %s!", plc_tag_decode_error(rc));
    }

    return rc;
}


/*
 * tag_range_is_valid
 *
 * Is a field of count bytes starting at offset entirely inside the tag buffer?
 *
 * The offset and the count both come from the calling application, so they are
 * assumed hostile.  Note what this deliberately does NOT do: it never computes
 * offset + count.  That sum can exceed INT_MAX, and signed overflow is undefined
 * behavior -- a bounds check that overflows to a negative value happily reports
 * that a wildly out-of-range access is fine.  Instead every operand is forced
 * non-negative first, which makes tag->size - offset provably in range, and the
 * comparison is done against the space remaining.
 */
static inline bool tag_range_is_valid(plc_tag_p tag, int offset, int count) {
    if(offset < 0 || count < 0 || tag->size < 0) { return false; }

    /* both operands are now in [0, INT32_MAX], so this subtraction cannot overflow. */
    return count <= tag->size - offset;
}


static int plc_tag_get_bit_impl(plc_tag_p tag, int offset_bit) {
    int res = 0;
    int real_offset = 0;

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, tag->tag_id, "Starting.");

    do {
        if((res = check_can_get_unsafe(tag)) != PLCTAG_STATUS_OK) { break; }

        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            res = PLCTAG_ERR_NO_DATA;
            break;
        }

        /* if this is a single bit, then make sure the offset is the tag bit. */
        if(tag->is_bit) {
            real_offset = tag->bit;
        } else {
            real_offset = offset_bit;
        }

        /* note: do not log tag->data[real_offset / 8] until the offset has been checked below. */
        pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, tag->tag_id, "selecting bit %d with offset %d in byte %d.", real_offset,
               (real_offset % 8), (real_offset / 8));

        if((real_offset >= 0) && ((real_offset / 8) < tag->size)) {
            res = !!(((1 << (real_offset % 8)) & 0xFF) & (tag->data[real_offset / 8]));
            tag->status = PLCTAG_STATUS_OK;
            break;
        } else {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Data offset out of bounds!");
            res = PLCTAG_ERR_OUT_OF_BOUNDS;
            tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
            break;
        }
    } while(0);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, tag->tag_id, "Done.");

    return res;
}


LIB_EXPORT int plc_tag_get_bit(int32_t id, int offset_bit) {
    int res = PLCTAG_ERR_OUT_OF_BOUNDS;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) { res = plc_tag_get_bit_impl(tag, offset_bit); }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return res;
}

/*
 * tag_set_dirty - mark a tag as having locally-modified data and notify
 * the protocol layer so it can schedule a write without waiting for the
 * generic tickler (which is not called for some protocols, e.g. Modbus).
 * Must be called while tag->api_mutex is held.
 */
static void tag_set_dirty(plc_tag_p tag) {
    tag->tag_is_dirty = 1;
    if(tag->vtable && tag->vtable->tag_data_written) { tag->vtable->tag_data_written(tag); }
}


static int plc_tag_set_bit_impl(plc_tag_p tag, int offset_bit, int val) {
    int res = PLCTAG_STATUS_OK;
    int real_offset = offset_bit;

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, tag->tag_id, "Starting.");

    do {
        if((res = check_can_set_unsafe(tag)) != PLCTAG_STATUS_OK) { break; }

        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            res = PLCTAG_ERR_NO_DATA;
            break;
        }

        /* if this is a single bit, then make sure the offset is the tag bit. */
        if(tag->is_bit) {
            real_offset = tag->bit;
        } else {
            real_offset = offset_bit;
        }

        /* note: do not log tag->data[real_offset / 8] until the offset has been checked below. */
        pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, tag->tag_id, "Setting bit %d with offset %d in byte %d.", real_offset,
               (real_offset % 8), (real_offset / 8));

        if((real_offset >= 0) && ((real_offset / 8) < tag->size)) {
            if(tag->auto_sync_write_ms > 0) { tag_set_dirty(tag); }

            if(val) {
                tag->data[real_offset / 8] |= (uint8_t)(1 << (real_offset % 8));
            } else {
                tag->data[real_offset / 8] &= (uint8_t)(~(1 << (real_offset % 8)));
            }

            tag->status = PLCTAG_STATUS_OK;
        } else {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Data offset out of bounds!");
            tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
            res = PLCTAG_ERR_OUT_OF_BOUNDS;
            break;
        }
    } while(0);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, tag->tag_id, "Done.");

    return res;
}


LIB_EXPORT int plc_tag_set_bit(int32_t id, int offset_bit, int val) {
    int res = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) { res = plc_tag_set_bit_impl(tag, offset_bit, val); }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return res;
}


LIB_EXPORT uint64_t plc_tag_get_uint64(int32_t id, int offset) {
    uint64_t res = UINT64_MAX;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return res;
    }

    critical_block(&tag->api_mutex) {
        if(check_can_get_unsafe(tag) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            res = UINT64_MAX;
            break;
        }

        if(!tag->is_bit) {
            if(tag_range_is_valid(tag, offset, (int)sizeof(uint64_t))) {
                res = ((uint64_t)(tag->data[offset + tag->byte_order->int64_order[0]]) << 0)
                      + ((uint64_t)(tag->data[offset + tag->byte_order->int64_order[1]]) << 8)
                      + ((uint64_t)(tag->data[offset + tag->byte_order->int64_order[2]]) << 16)
                      + ((uint64_t)(tag->data[offset + tag->byte_order->int64_order[3]]) << 24)
                      + ((uint64_t)(tag->data[offset + tag->byte_order->int64_order[4]]) << 32)
                      + ((uint64_t)(tag->data[offset + tag->byte_order->int64_order[5]]) << 40)
                      + ((uint64_t)(tag->data[offset + tag->byte_order->int64_order[6]]) << 48)
                      + ((uint64_t)(tag->data[offset + tag->byte_order->int64_order[7]]) << 56);

                tag->status = PLCTAG_STATUS_OK;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
                tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
                break;
            }
        } else {
            int rc = plc_tag_get_bit_impl(tag, tag->bit);

            /* make sure the response is good. */
            if(rc >= 0) { res = (unsigned int)rc; }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return res;
}


LIB_EXPORT int plc_tag_set_uint64(int32_t id, int offset, uint64_t val) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if((rc = check_can_set_unsafe(tag)) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            rc = PLCTAG_ERR_NO_DATA;
            break;
        }

        if(!tag->is_bit) {
            if(tag_range_is_valid(tag, offset, (int)sizeof(uint64_t))) {
                if(tag->auto_sync_write_ms > 0) { tag_set_dirty(tag); }

                tag->data[offset + tag->byte_order->int64_order[0]] = (uint8_t)((val >> 0) & 0xFF);
                tag->data[offset + tag->byte_order->int64_order[1]] = (uint8_t)((val >> 8) & 0xFF);
                tag->data[offset + tag->byte_order->int64_order[2]] = (uint8_t)((val >> 16) & 0xFF);
                tag->data[offset + tag->byte_order->int64_order[3]] = (uint8_t)((val >> 24) & 0xFF);
                tag->data[offset + tag->byte_order->int64_order[4]] = (uint8_t)((val >> 32) & 0xFF);
                tag->data[offset + tag->byte_order->int64_order[5]] = (uint8_t)((val >> 40) & 0xFF);
                tag->data[offset + tag->byte_order->int64_order[6]] = (uint8_t)((val >> 48) & 0xFF);
                tag->data[offset + tag->byte_order->int64_order[7]] = (uint8_t)((val >> 56) & 0xFF);

                tag->status = PLCTAG_STATUS_OK;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
                tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
                rc = PLCTAG_ERR_OUT_OF_BOUNDS;
                break;
            }
        } else {
            if(!val) {
                rc = plc_tag_set_bit_impl(tag, 0, 0);
            } else {
                rc = plc_tag_set_bit_impl(tag, 0, 1);
            }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return rc;
}


LIB_EXPORT int64_t plc_tag_get_int64(int32_t id, int offset) {
    int64_t res = INT64_MIN;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return res;
    }

    critical_block(&tag->api_mutex) {
        if(check_can_get_unsafe(tag) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            res = PLCTAG_ERR_NO_DATA;
            break;
        }

        if(!tag->is_bit) {
            if(tag_range_is_valid(tag, offset, (int)sizeof(int64_t))) {
                res = (int64_t)(((uint64_t)(tag->data[offset + tag->byte_order->int64_order[0]]) << 0)
                                + ((uint64_t)(tag->data[offset + tag->byte_order->int64_order[1]]) << 8)
                                + ((uint64_t)(tag->data[offset + tag->byte_order->int64_order[2]]) << 16)
                                + ((uint64_t)(tag->data[offset + tag->byte_order->int64_order[3]]) << 24)
                                + ((uint64_t)(tag->data[offset + tag->byte_order->int64_order[4]]) << 32)
                                + ((uint64_t)(tag->data[offset + tag->byte_order->int64_order[5]]) << 40)
                                + ((uint64_t)(tag->data[offset + tag->byte_order->int64_order[6]]) << 48)
                                + ((uint64_t)(tag->data[offset + tag->byte_order->int64_order[7]]) << 56));

                tag->status = PLCTAG_STATUS_OK;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
                tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
            }
        } else {
            int rc = plc_tag_get_bit_impl(tag, tag->bit);

            /* make sure the response is good. */
            if(rc >= 0) { res = rc; }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return res;
}


LIB_EXPORT int plc_tag_set_int64(int32_t id, int offset, int64_t ival) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(id);
    uint64_t val = (uint64_t)(ival);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if((rc = check_can_set_unsafe(tag)) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            rc = PLCTAG_ERR_NO_DATA;
        }

        if(!tag->is_bit) {
            if(tag_range_is_valid(tag, offset, (int)sizeof(int64_t))) {
                if(tag->auto_sync_write_ms > 0) { tag_set_dirty(tag); }

                tag->data[offset + tag->byte_order->int64_order[0]] = (uint8_t)((val >> 0) & 0xFF);
                tag->data[offset + tag->byte_order->int64_order[1]] = (uint8_t)((val >> 8) & 0xFF);
                tag->data[offset + tag->byte_order->int64_order[2]] = (uint8_t)((val >> 16) & 0xFF);
                tag->data[offset + tag->byte_order->int64_order[3]] = (uint8_t)((val >> 24) & 0xFF);
                tag->data[offset + tag->byte_order->int64_order[4]] = (uint8_t)((val >> 32) & 0xFF);
                tag->data[offset + tag->byte_order->int64_order[5]] = (uint8_t)((val >> 40) & 0xFF);
                tag->data[offset + tag->byte_order->int64_order[6]] = (uint8_t)((val >> 48) & 0xFF);
                tag->data[offset + tag->byte_order->int64_order[7]] = (uint8_t)((val >> 56) & 0xFF);

                tag->status = PLCTAG_STATUS_OK;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
                tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
                rc = PLCTAG_ERR_OUT_OF_BOUNDS;
            }
        } else {
            if(!val) {
                rc = plc_tag_set_bit_impl(tag, 0, 0);
            } else {
                rc = plc_tag_set_bit_impl(tag, 0, 1);
            }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return rc;
}


LIB_EXPORT uint32_t plc_tag_get_uint32(int32_t id, int offset) {
    uint32_t res = UINT32_MAX;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return res;
    }

    critical_block(&tag->api_mutex) {
        if(check_can_get_unsafe(tag) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            res = UINT32_MAX;
            break;
        }

        if(!tag->is_bit) {
            if(tag_range_is_valid(tag, offset, (int)sizeof(uint32_t))) {
                res = ((uint32_t)(tag->data[offset + tag->byte_order->int32_order[0]]) << 0)
                      + ((uint32_t)(tag->data[offset + tag->byte_order->int32_order[1]]) << 8)
                      + ((uint32_t)(tag->data[offset + tag->byte_order->int32_order[2]]) << 16)
                      + ((uint32_t)(tag->data[offset + tag->byte_order->int32_order[3]]) << 24);

                tag->status = PLCTAG_STATUS_OK;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
                tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
            }
        } else {
            int rc = plc_tag_get_bit_impl(tag, tag->bit);

            /* make sure the response is good. */
            if(rc >= 0) { res = (unsigned int)rc; }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return res;
}

LIB_EXPORT int plc_tag_set_uint32(int32_t id, int offset, uint32_t val) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if((rc = check_can_set_unsafe(tag)) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            rc = PLCTAG_ERR_NO_DATA;
            break;
        }

        if(!tag->is_bit) {
            if(tag_range_is_valid(tag, offset, (int)sizeof(uint32_t))) {
                if(tag->auto_sync_write_ms > 0) { tag_set_dirty(tag); }

                tag->data[offset + tag->byte_order->int32_order[0]] = (uint8_t)((val >> 0) & 0xFF);
                tag->data[offset + tag->byte_order->int32_order[1]] = (uint8_t)((val >> 8) & 0xFF);
                tag->data[offset + tag->byte_order->int32_order[2]] = (uint8_t)((val >> 16) & 0xFF);
                tag->data[offset + tag->byte_order->int32_order[3]] = (uint8_t)((val >> 24) & 0xFF);

                tag->status = PLCTAG_STATUS_OK;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
                tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
                rc = PLCTAG_ERR_OUT_OF_BOUNDS;
                break;
            }
        } else {
            if(!val) {
                rc = plc_tag_set_bit_impl(tag, 0, 0);
            } else {
                rc = plc_tag_set_bit_impl(tag, 0, 1);
            }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return rc;
}

LIB_EXPORT int32_t plc_tag_get_int32(int32_t id, int offset) {
    int32_t res = INT32_MIN;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return res;
    }

    critical_block(&tag->api_mutex) {
        if(check_can_get_unsafe(tag) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            res = PLCTAG_ERR_NO_DATA;
            break;
        }

        if(!tag->is_bit) {
            if(tag_range_is_valid(tag, offset, (int)sizeof(int32_t))) {
                res = (int32_t)(((uint32_t)(tag->data[offset + tag->byte_order->int32_order[0]]) << 0)
                                + ((uint32_t)(tag->data[offset + tag->byte_order->int32_order[1]]) << 8)
                                + ((uint32_t)(tag->data[offset + tag->byte_order->int32_order[2]]) << 16)
                                + ((uint32_t)(tag->data[offset + tag->byte_order->int32_order[3]]) << 24));

                tag->status = PLCTAG_STATUS_OK;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
                tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
            }
        } else {
            int rc = plc_tag_get_bit_impl(tag, tag->bit);

            /* make sure the response is good. */
            if(rc >= 0) { res = (int32_t)rc; }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return res;
}

LIB_EXPORT int plc_tag_set_int32(int32_t id, int offset, int32_t ival) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(id);
    uint32_t val = (uint32_t)ival;

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if((rc = check_can_set_unsafe(tag)) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            rc = PLCTAG_ERR_NO_DATA;
            break;
        }

        if(!tag->is_bit) {
            if(tag_range_is_valid(tag, offset, (int)sizeof(int32_t))) {
                if(tag->auto_sync_write_ms > 0) { tag_set_dirty(tag); }

                tag->data[offset + tag->byte_order->int32_order[0]] = (uint8_t)((val >> 0) & 0xFF);
                tag->data[offset + tag->byte_order->int32_order[1]] = (uint8_t)((val >> 8) & 0xFF);
                tag->data[offset + tag->byte_order->int32_order[2]] = (uint8_t)((val >> 16) & 0xFF);
                tag->data[offset + tag->byte_order->int32_order[3]] = (uint8_t)((val >> 24) & 0xFF);

                tag->status = PLCTAG_STATUS_OK;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
                tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
                rc = PLCTAG_ERR_OUT_OF_BOUNDS;
                break;
            }
        } else {
            if(!val) {
                rc = plc_tag_set_bit_impl(tag, 0, 0);
            } else {
                rc = plc_tag_set_bit_impl(tag, 0, 1);
            }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return rc;
}

LIB_EXPORT uint16_t plc_tag_get_uint16(int32_t id, int offset) {
    uint16_t res = UINT16_MAX;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return res;
    }

    critical_block(&tag->api_mutex) {
        if(check_can_get_unsafe(tag) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            res = UINT16_MAX;
            break;
        }

        if(!tag->is_bit) {
            if(tag_range_is_valid(tag, offset, (int)sizeof(uint16_t))) {
                res = (uint16_t)(((uint16_t)(tag->data[offset + tag->byte_order->int16_order[0]]) << 0)
                                 + ((uint16_t)(tag->data[offset + tag->byte_order->int16_order[1]]) << 8));

                tag->status = PLCTAG_STATUS_OK;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
                tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
                break;
            }
        } else {
            int rc = plc_tag_get_bit_impl(tag, tag->bit);

            /* make sure the response is good. */
            if(rc >= 0) { res = (uint16_t)(unsigned int)rc; }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return res;
}


LIB_EXPORT int plc_tag_set_uint16(int32_t id, int offset, uint16_t val) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if((rc = check_can_set_unsafe(tag)) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            rc = PLCTAG_ERR_NO_DATA;
            break;
        }

        if(!tag->is_bit) {
            if(tag_range_is_valid(tag, offset, (int)sizeof(uint16_t))) {
                if(tag->auto_sync_write_ms > 0) { tag_set_dirty(tag); }

                tag->data[offset + tag->byte_order->int16_order[0]] = (uint8_t)((val >> 0) & 0xFF);
                tag->data[offset + tag->byte_order->int16_order[1]] = (uint8_t)((val >> 8) & 0xFF);

                tag->status = PLCTAG_STATUS_OK;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
                tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
                rc = PLCTAG_ERR_OUT_OF_BOUNDS;
                break;
            }
        } else {
            if(!val) {
                rc = plc_tag_set_bit_impl(tag, 0, 0);
            } else {
                rc = plc_tag_set_bit_impl(tag, 0, 1);
            }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return rc;
}


LIB_EXPORT int16_t plc_tag_get_int16(int32_t id, int offset) {
    int16_t res = INT16_MIN;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return res;
    }

    critical_block(&tag->api_mutex) {
        if(check_can_get_unsafe(tag) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            res = PLCTAG_ERR_NO_DATA;
            break;
        }

        if(!tag->is_bit) {
            if(tag_range_is_valid(tag, offset, (int)sizeof(int16_t))) {
                res = (int16_t)(((uint16_t)(tag->data[offset + tag->byte_order->int16_order[0]]) << 0)
                                + ((uint16_t)(tag->data[offset + tag->byte_order->int16_order[1]]) << 8));
                tag->status = PLCTAG_STATUS_OK;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
                tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
                break;
            }
        } else {
            int rc = plc_tag_get_bit_impl(tag, tag->bit);

            /* make sure the response is good. */
            if(rc >= 0) { res = (int16_t)(unsigned int)rc; }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return res;
}


LIB_EXPORT int plc_tag_set_int16(int32_t id, int offset, int16_t ival) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(id);
    uint16_t val = (uint16_t)ival;

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if((rc = check_can_set_unsafe(tag)) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            rc = PLCTAG_ERR_NO_DATA;
            break;
        }

        if(!tag->is_bit) {
            if(tag_range_is_valid(tag, offset, (int)sizeof(int16_t))) {
                if(tag->auto_sync_write_ms > 0) { tag_set_dirty(tag); }

                tag->data[offset + tag->byte_order->int16_order[0]] = (uint8_t)((val >> 0) & 0xFF);
                tag->data[offset + tag->byte_order->int16_order[1]] = (uint8_t)((val >> 8) & 0xFF);

                tag->status = PLCTAG_STATUS_OK;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
                tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
                rc = PLCTAG_ERR_OUT_OF_BOUNDS;
                break;
            }
        } else {
            if(!val) {
                rc = plc_tag_set_bit_impl(tag, 0, 0);
            } else {
                rc = plc_tag_set_bit_impl(tag, 0, 1);
            }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return rc;
}


LIB_EXPORT uint8_t plc_tag_get_uint8(int32_t id, int offset) {
    uint8_t res = UINT8_MAX;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return res;
    }

    critical_block(&tag->api_mutex) {
        if(check_can_get_unsafe(tag) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            res = UINT8_MAX;
            break;
        }

        if(!tag->is_bit) {
            if(tag_range_is_valid(tag, offset, (int)sizeof(uint8_t))) {
                res = tag->data[offset];
                tag->status = PLCTAG_STATUS_OK;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
                tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
                break;
            }
        } else {
            int rc = plc_tag_get_bit_impl(tag, tag->bit);

            /* make sure the response is good. */
            if(rc >= 0) { res = (uint8_t)(unsigned int)rc; }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return res;
}


LIB_EXPORT int plc_tag_set_uint8(int32_t id, int offset, uint8_t val) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if((rc = check_can_set_unsafe(tag)) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            rc = PLCTAG_ERR_NO_DATA;
            break;
        }

        if(!tag->is_bit) {
            if(tag_range_is_valid(tag, offset, (int)sizeof(uint8_t))) {
                if(tag->auto_sync_write_ms > 0) { tag_set_dirty(tag); }

                tag->data[offset] = val;

                tag->status = PLCTAG_STATUS_OK;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
                tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
                rc = PLCTAG_ERR_OUT_OF_BOUNDS;
                break;
            }
        } else {
            if(!val) {
                rc = plc_tag_set_bit_impl(tag, 0, 0);
            } else {
                rc = plc_tag_set_bit_impl(tag, 0, 1);
            }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return rc;
}


LIB_EXPORT int8_t plc_tag_get_int8(int32_t id, int offset) {
    int8_t res = INT8_MIN;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return res;
    }

    critical_block(&tag->api_mutex) {
        if(check_can_get_unsafe(tag) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            res = PLCTAG_ERR_NO_DATA;
            break;
        }

        if(!tag->is_bit) {
            if(tag_range_is_valid(tag, offset, (int)sizeof(uint8_t))) {
                res = (int8_t)tag->data[offset];
                tag->status = PLCTAG_STATUS_OK;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
                tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
                break;
            }
        } else {
            int rc = plc_tag_get_bit_impl(tag, tag->bit);

            /* make sure the response is good. */
            if(rc >= 0) { res = (int8_t)(unsigned int)rc; }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return res;
}


LIB_EXPORT int plc_tag_set_int8(int32_t id, int offset, int8_t ival) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(id);
    uint8_t val = (uint8_t)ival;

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if((rc = check_can_set_unsafe(tag)) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            rc = PLCTAG_ERR_NO_DATA;
            break;
        }

        if(!tag->is_bit) {
            if(tag_range_is_valid(tag, offset, (int)sizeof(int8_t))) {
                if(tag->auto_sync_write_ms > 0) { tag_set_dirty(tag); }

                tag->data[offset] = val;

                tag->status = PLCTAG_STATUS_OK;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
                tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
                rc = PLCTAG_ERR_OUT_OF_BOUNDS;
                break;
            }
        } else {
            if(!val) {
                rc = plc_tag_set_bit_impl(tag, 0, 0);
            } else {
                rc = plc_tag_set_bit_impl(tag, 0, 1);
            }
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return rc;
}

LIB_EXPORT double plc_tag_get_float64(int32_t id, int offset) {
    double res = DBL_MIN;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return res;
    }

    critical_block(&tag->api_mutex) {
        if(check_can_get_unsafe(tag) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            res = DBL_MIN;
            break;
        }

        if(tag->is_bit) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Getting float64 value is unsupported on a bit tag!");
            tag->status = PLCTAG_ERR_UNSUPPORTED;
            res = DBL_MIN;
            break;
        }

        if(tag_range_is_valid(tag, offset, (int)sizeof(double))) {
            uint64_t ures = ((uint64_t)(tag->data[offset + tag->byte_order->float64_order[0]]) << 0)
                            + ((uint64_t)(tag->data[offset + tag->byte_order->float64_order[1]]) << 8)
                            + ((uint64_t)(tag->data[offset + tag->byte_order->float64_order[2]]) << 16)
                            + ((uint64_t)(tag->data[offset + tag->byte_order->float64_order[3]]) << 24)
                            + ((uint64_t)(tag->data[offset + tag->byte_order->float64_order[4]]) << 32)
                            + ((uint64_t)(tag->data[offset + tag->byte_order->float64_order[5]]) << 40)
                            + ((uint64_t)(tag->data[offset + tag->byte_order->float64_order[6]]) << 48)
                            + ((uint64_t)(tag->data[offset + tag->byte_order->float64_order[7]]) << 56);

            /* copy the data */
            mem_copy(&res, &ures, sizeof(res));

            tag->status = PLCTAG_STATUS_OK;
        } else {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
            tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
            res = DBL_MIN;
            break;
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return res;
}


LIB_EXPORT int plc_tag_set_float64(int32_t id, int offset, double fval) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if((rc = check_can_set_unsafe(tag)) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            rc = PLCTAG_ERR_NO_DATA;
            break;
        }

        if(tag->is_bit) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Setting float64 value is unsupported on a bit tag!");
            tag->status = PLCTAG_ERR_UNSUPPORTED;
            rc = PLCTAG_ERR_UNSUPPORTED;
            break;
        }

        if(tag_range_is_valid(tag, offset, (int)sizeof(double))) {
            if(tag->auto_sync_write_ms > 0) { tag_set_dirty(tag); }

            uint64_t val;
            /* copy the data into the uint64 value */
            mem_copy(&val, &fval, sizeof(val));

            tag->data[offset + tag->byte_order->float64_order[0]] = (uint8_t)((val >> 0) & 0xFF);
            tag->data[offset + tag->byte_order->float64_order[1]] = (uint8_t)((val >> 8) & 0xFF);
            tag->data[offset + tag->byte_order->float64_order[2]] = (uint8_t)((val >> 16) & 0xFF);
            tag->data[offset + tag->byte_order->float64_order[3]] = (uint8_t)((val >> 24) & 0xFF);
            tag->data[offset + tag->byte_order->float64_order[4]] = (uint8_t)((val >> 32) & 0xFF);
            tag->data[offset + tag->byte_order->float64_order[5]] = (uint8_t)((val >> 40) & 0xFF);
            tag->data[offset + tag->byte_order->float64_order[6]] = (uint8_t)((val >> 48) & 0xFF);
            tag->data[offset + tag->byte_order->float64_order[7]] = (uint8_t)((val >> 56) & 0xFF);

            tag->status = PLCTAG_STATUS_OK;
        } else {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
            tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
            rc = PLCTAG_ERR_OUT_OF_BOUNDS;
            break;
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return rc;
}


LIB_EXPORT float plc_tag_get_float32(int32_t id, int offset) {
    float res = FLT_MIN;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return res;
    }

    critical_block(&tag->api_mutex) {
        if(check_can_get_unsafe(tag) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            res = FLT_MIN;
            break;
        }

        if(tag->is_bit) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Getting float32 value is unsupported on a bit tag!");
            tag->status = PLCTAG_ERR_UNSUPPORTED;
            res = FLT_MIN;
            break;
        }

        if(tag_range_is_valid(tag, offset, (int)sizeof(float))) {
            uint32_t ures = (uint32_t)(((uint32_t)(tag->data[offset + tag->byte_order->float32_order[0]]) << 0)
                                       + ((uint32_t)(tag->data[offset + tag->byte_order->float32_order[1]]) << 8)
                                       + ((uint32_t)(tag->data[offset + tag->byte_order->float32_order[2]]) << 16)
                                       + ((uint32_t)(tag->data[offset + tag->byte_order->float32_order[3]]) << 24));

            /* copy the data */
            mem_copy(&res, &ures, sizeof(res));

            tag->status = PLCTAG_STATUS_OK;
        } else {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
            tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
            res = FLT_MIN;
            break;
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return res;
}


LIB_EXPORT int plc_tag_set_float32(int32_t id, int offset, float fval) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if((rc = check_can_set_unsafe(tag)) != PLCTAG_STATUS_OK) { break; }

        /* is there data? */
        if(!tag->data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag has no data!");
            tag->status = PLCTAG_ERR_NO_DATA;
            rc = PLCTAG_ERR_NO_DATA;
            break;
        }

        if(tag->is_bit) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Setting float32 value is unsupported on a bit tag!");
            tag->status = PLCTAG_ERR_UNSUPPORTED;
            rc = PLCTAG_ERR_UNSUPPORTED;
            break;
        }

        if(tag_range_is_valid(tag, offset, (int)sizeof(float))) {
            if(tag->auto_sync_write_ms > 0) { tag_set_dirty(tag); }

            uint32_t val;
            /* copy the data into the uint32 value */
            mem_copy(&val, &fval, sizeof(val));

            tag->data[offset + tag->byte_order->float32_order[0]] = (uint8_t)((val >> 0) & 0xFF);
            tag->data[offset + tag->byte_order->float32_order[1]] = (uint8_t)((val >> 8) & 0xFF);
            tag->data[offset + tag->byte_order->float32_order[2]] = (uint8_t)((val >> 16) & 0xFF);
            tag->data[offset + tag->byte_order->float32_order[3]] = (uint8_t)((val >> 24) & 0xFF);

            tag->status = PLCTAG_STATUS_OK;
        } else {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Data offset out of bounds!");
            tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
            rc = PLCTAG_ERR_OUT_OF_BOUNDS;
            break;
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return rc;
}


/* Do the getters other than plc_tag_get_raw_bytes() work on this tag?  Caller holds api_mutex.  Sets tag->status on failure. */
static plctag_error_code_t check_can_get_unsafe(plc_tag_p tag) {
    if(!tag->raw_bytes_only) { return PLCTAG_STATUS_OK; }

    pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Only plc_tag_get_raw_bytes() can get data from this tag!");
    tag->status = (int8_t)PLCTAG_ERR_UNSUPPORTED;

    return PLCTAG_ERR_UNSUPPORTED;
}


/*
 * Can the application change the tag's data or its size?  Not on a tag without writes: only the PLC and the
 * library fill its data, and the library trusts the lengths it keeps in there between the packets of a read.
 * Caller holds api_mutex.  Sets tag->status on failure.
 */
static plctag_error_code_t check_can_set_unsafe(plc_tag_p tag) {
    if(tag->vtable && tag->vtable->write) { return PLCTAG_STATUS_OK; }

    pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "The data of a tag without writes cannot be changed!");
    tag->status = (int8_t)PLCTAG_ERR_UNSUPPORTED;

    return PLCTAG_ERR_UNSUPPORTED;
}


/*
 * Can the tag's buffer hold strings right now, and is the offset inside it?  Caller holds
 * api_mutex.  Sets tag->status on failure.
 */
int32_t check_string_access_unsafe(plc_tag_p tag, int string_start_offset) {
    int32_t rc = PLCTAG_STATUS_OK;

    if((rc = check_can_get_unsafe(tag)) != PLCTAG_STATUS_OK) { return rc; }

    if(!tag->byte_order || !tag->byte_order->str_is_defined) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Tag has no definitions for strings!");
        rc = PLCTAG_ERR_UNSUPPORTED;
    } else if(!tag->data) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Tag has no data!");
        rc = PLCTAG_ERR_NO_DATA;
    } else if(tag->is_bit) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Strings are not supported on a bit tag!");
        rc = PLCTAG_ERR_UNSUPPORTED;
    } else if(!tag_range_is_valid(tag, string_start_offset, 0)) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "String start offset %d is outside the tag data of %d bytes!",
               string_start_offset, tag->size);
        rc = PLCTAG_ERR_OUT_OF_BOUNDS;
    }

    if(rc != PLCTAG_STATUS_OK) { tag->status = (int8_t)rc; }

    return rc;
}


/*
 * Can count raw bytes at offset be read or written right now?  Caller holds api_mutex.  Sets
 * tag->status on failure.
 */
int32_t check_raw_bytes_access_unsafe(plc_tag_p tag, int offset, int count) {
    int32_t rc = PLCTAG_STATUS_OK;

    if(!tag->data) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Tag has no data!");
        rc = PLCTAG_ERR_NO_DATA;
    } else if(tag->is_bit) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Raw bytes are not supported on a bit tag!");
        rc = PLCTAG_ERR_UNSUPPORTED;
    } else if(!tag_range_is_valid(tag, offset, count)) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Data offset out of bounds!");
        rc = PLCTAG_ERR_OUT_OF_BOUNDS;
    }

    if(rc != PLCTAG_STATUS_OK) { tag->status = (int8_t)rc; }

    return rc;
}


LIB_EXPORT int plc_tag_get_string(int32_t tag_id, int string_start_offset, char *buffer, int buffer_length) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(tag_id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, tag_id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if((rc = check_string_access_unsafe(tag, string_start_offset)) != PLCTAG_STATUS_OK) { break; }

        if(!buffer || buffer_length < 0) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Buffer is null or has a negative length!");
            rc = PLCTAG_ERR_BAD_PARAM;
            tag->status = (int8_t)rc;
            break;
        }

        int string_length = get_string_length_unsafe(tag, string_start_offset);

        /* a bad start offset shows up as a negative length here.  Do not treat it as a count. */
        if(string_length < 0) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Unable to get the string length, error %s!",
                   plc_tag_decode_error(string_length));
            tag->status = (int8_t)string_length;
            rc = string_length;
            break;
        }

        /* the string and its nul must both fit.  Nothing is wrong with the tag, so its status stays as it is. */
        if(buffer_length <= string_length) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "A buffer of %d bytes cannot hold a string of %d bytes and its nul!",
                   buffer_length, string_length);
            rc = PLCTAG_ERR_TOO_SMALL;
            break;
        }

        /* the bytes of a swapped string come in pairs, so an odd length uses one more byte. */
        if(!tag_range_is_valid(tag, string_start_offset + (int)tag->byte_order->str_count_word_bytes,
                               string_length + (tag->byte_order->str_is_byte_swapped ? (string_length & 0x01) : 0))) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Data offset out of bounds!");
            tag->status = PLCTAG_ERR_OUT_OF_BOUNDS;
            rc = PLCTAG_ERR_OUT_OF_BOUNDS;
            break;
        }

        mem_set(buffer, 0, buffer_length);

        for(int i = 0; i < string_length; i++) {
            size_t char_index =
                (((size_t)(unsigned int)i) ^ (tag->byte_order->str_is_byte_swapped)) /* byte swap if necessary */
                + (size_t)(unsigned int)string_start_offset + (size_t)(unsigned int)(tag->byte_order->str_count_word_bytes);

            buffer[i] = (char)tag->data[char_index];
        }

        tag->status = PLCTAG_STATUS_OK;
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag_id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, tag_id, "Done.");

    return rc;
}


LIB_EXPORT int plc_tag_set_string(int32_t tag_id, int string_start_offset, const char *string_val) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = lookup_tag(tag_id);
    unsigned int string_length = 0;
    unsigned int max_string_length = 0;
    unsigned int string_data_start_offset = (unsigned int)string_start_offset;

    /* the string is not checked yet, so do not log it: it may have no nul. */
    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag_id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    /* we may be changing things, so take the mutex */
    critical_block(&tag->api_mutex) {
        int old_string_size_in_buffer = 0;
        int new_string_size_in_buffer = 0;

        if((rc = check_can_set_unsafe(tag)) != PLCTAG_STATUS_OK) { break; }

        if((rc = check_string_access_unsafe(tag, string_start_offset)) != PLCTAG_STATUS_OK) { break; }

        /* note that passing a zero-length string is valid. */
        if(!string_val) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "New string value pointer is null!");
            rc = PLCTAG_ERR_NULL_PTR;
            tag->status = (int8_t)rc;
            break;
        }

        /* the application's string may have no nul, so never look further than the longest string that fits. */
        max_string_length = tag->byte_order->str_max_capacity ? tag->byte_order->str_max_capacity : MAX_TAG_DATA_SIZE;
        string_length = (unsigned int)strnlen(string_val, (size_t)max_string_length + 1);

        if(string_length > max_string_length) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "String is longer than the maximum of %u bytes, or has no nul!",
                   max_string_length);
            rc = PLCTAG_ERR_TOO_LARGE;
            tag->status = (int8_t)rc;
            break;
        }

        old_string_size_in_buffer = get_string_total_length_unsafe(tag, string_start_offset);
        if(old_string_size_in_buffer < 0) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Error getting existing string size in the tag buffer!");
            rc = old_string_size_in_buffer;
            break;
        }

        new_string_size_in_buffer = get_new_string_total_length_unsafe(tag, string_length);
        if(new_string_size_in_buffer < 0) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Error getting new string size!");
            rc = new_string_size_in_buffer;
            break;
        }

        pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag_id,
               "allow_field_resize=%d, old_string_size_in_buffer=%" PRId32 ", new_string_size_in_buffer=%" PRId32 ".",
               tag->allow_field_resize, old_string_size_in_buffer, new_string_size_in_buffer);

        if(!tag->allow_field_resize && (new_string_size_in_buffer != old_string_size_in_buffer)) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag_id, "This tag does not allow resizing of fields.");
            rc = PLCTAG_ERR_NOT_ALLOWED;
            break;
        }

        /* the I/O thread uses the buffer while an op is in flight. */
        if(new_string_size_in_buffer != old_string_size_in_buffer && (tag->read_in_flight || tag->write_in_flight)) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Cannot resize the string while an operation is in flight!");
            rc = PLCTAG_ERR_BUSY;
            break;
        }

        if(new_string_size_in_buffer != old_string_size_in_buffer && tag->data_is_fixed) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "This tag's data buffer cannot be resized!");
            rc = PLCTAG_ERR_UNSUPPORTED;
            tag->status = (int8_t)rc;
            break;
        }

        /* refuse what does not fit before anything changes.  A byte-swapped string uses whole pairs. */
        if((tag->byte_order->str_count_word_bytes == 1 && string_length > UINT8_MAX)
           || (tag->byte_order->str_count_word_bytes == 2 && string_length > UINT16_MAX)
           || tag->byte_order->str_count_word_bytes + string_length
                      + (tag->byte_order->str_is_byte_swapped ? (string_length & 0x01) : 0)
                      + (tag->byte_order->str_is_zero_terminated ? 1 : 0)
                  > (unsigned int)new_string_size_in_buffer) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "A string of %u bytes does not fit!", string_length);
            rc = PLCTAG_ERR_TOO_LARGE;
            tag->status = (int8_t)rc;
            break;
        }

        /* the old string is inside the tag, so after this check the sums below cannot overflow. */
        if(new_string_size_in_buffer > old_string_size_in_buffer
           && new_string_size_in_buffer - old_string_size_in_buffer > MAX_TAG_DATA_SIZE - tag->size) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "The new string makes the tag larger than %d bytes!", MAX_TAG_DATA_SIZE);
            rc = PLCTAG_ERR_TOO_LARGE;
            tag->status = (int8_t)rc;
            break;
        }

        rc = resize_tag_buffer_at_offset_unsafe(tag, string_start_offset + old_string_size_in_buffer,
                                                string_start_offset + new_string_size_in_buffer);
        if(rc != PLCTAG_STATUS_OK) { break; }

        /* zero out the string data in the buffer. */
        pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag_id, "Zeroing out the string data in the buffer.");
        for(unsigned int i = (unsigned int)string_start_offset;
            i < (unsigned int)(string_start_offset + new_string_size_in_buffer) && i < (unsigned int)tag->size; i++) {
            tag->data[i] = 0;
        }

        /* if the string is counted, set the length */
        pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag_id, "Set count word if the string is counted.");
        if(tag->byte_order->str_is_counted) {
            int last_count_word_index = string_start_offset + (int)(unsigned int)tag->byte_order->str_count_word_bytes;

            if(last_count_word_index > (int)(tag->size)) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id,
                       "Unable to write valid count word as count word would go past the end of the tag buffer!");
                rc = PLCTAG_ERR_OUT_OF_BOUNDS;
                tag->status = (int8_t)rc;
                break;
            }

            /* move the index of the string data start past the count word. */
            string_data_start_offset += tag->byte_order->str_count_word_bytes;

            switch(tag->byte_order->str_count_word_bytes) {
                case 1:
                    if(string_length > UINT8_MAX) {
                        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id,
                               "String length, %u, is greater than can be expressed in a one-byte count word!", string_length);
                        rc = PLCTAG_ERR_TOO_LARGE;
                        break;
                    }

                    tag->data[string_start_offset] = (uint8_t)(unsigned int)string_length;
                    break;

                case 2:
                    if(string_length > UINT16_MAX) {
                        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id,
                               "String length, %u, is greater than can be expressed in a two-byte count word!", string_length);
                        rc = PLCTAG_ERR_TOO_LARGE;
                        break;
                    }

                    tag->data[string_start_offset + tag->byte_order->int16_order[0]] =
                        (uint8_t)((((unsigned int)string_length) >> 0) & 0xFF);
                    tag->data[string_start_offset + tag->byte_order->int16_order[1]] =
                        (uint8_t)((((unsigned int)string_length) >> 8) & 0xFF);
                    break;

                case 4:
                    if(string_length > UINT32_MAX) {
                        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id,
                               "String length, %u, is greater than can be expressed in a four-byte count word!", string_length);
                        rc = PLCTAG_ERR_TOO_LARGE;
                        break;
                    }

                    tag->data[string_start_offset + tag->byte_order->int32_order[0]] =
                        (uint8_t)((((unsigned int)string_length) >> 0) & 0xFF);
                    tag->data[string_start_offset + tag->byte_order->int32_order[1]] =
                        (uint8_t)((((unsigned int)string_length) >> 8) & 0xFF);
                    tag->data[string_start_offset + tag->byte_order->int32_order[2]] =
                        (uint8_t)((((unsigned int)string_length) >> 16) & 0xFF);
                    tag->data[string_start_offset + tag->byte_order->int32_order[3]] =
                        (uint8_t)((((unsigned int)string_length) >> 24) & 0xFF);
                    break;

                default:
                    pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Unsupported string count size, %d!",
                           tag->byte_order->str_count_word_bytes);
                    rc = PLCTAG_ERR_UNSUPPORTED;
                    tag->status = (int8_t)rc;
                    break;
            }
        }

        /* if status is bad, punt out of the critical block */
        if(rc != PLCTAG_STATUS_OK) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Error %s (%d) trying to set the count word!", plc_tag_decode_error(rc),
                   rc);
            tag->status = (int8_t)rc;
            break;
        }

        /* copy the string data into the tag. */
        pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag_id, "Copying %u bytes of the string into the tag data buffer.", string_length);
        for(unsigned int i = 0; i < string_length; i++) {
            size_t char_index = 0;

            if(tag->byte_order->str_is_byte_swapped) {
                char_index = string_data_start_offset + ((i & 0x01) ? i - 1 : i + 1);
            } else {
                char_index = string_data_start_offset + i;
            }

            if(char_index < (size_t)(uint32_t)tag->size) {
                tag->data[char_index] = (uint8_t)string_val[i];
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id,
                       "Out of bounds index, %zu, generated during string copy!  Tag size is %" PRId32 ".", char_index,
                       tag->size);
                rc = PLCTAG_ERR_OUT_OF_BOUNDS;

                /* note: only breaks out of the for loop, we need another break. */
                break;
            }
        }

        /* break out of the critical block if bad status. */
        if(rc != PLCTAG_STATUS_OK) {
            tag->status = (int8_t)rc;
            break;
        }

        pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag_id, "If string is nul terminated we need to set the termination byte.");
        if(tag->byte_order->str_is_zero_terminated) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag_id, "Setting the nul termination byte.");

            if(string_data_start_offset + string_length < (unsigned int)tag->size) {
                tag->data[string_data_start_offset + string_length] = (uint8_t)0;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id,
                       "Index of nul termination byte, %u, is outside of the tag data of %u bytes!",
                       string_data_start_offset + string_length, tag->size);
                rc = PLCTAG_ERR_OUT_OF_BOUNDS;
                break;
            }
        }

        pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag_id, "String data in buffer:");
        pdebug_dump_bytes(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag_id, tag->data + string_start_offset, new_string_size_in_buffer);

        /* if this is an auto-write tag, mark dirty and notify the protocol layer */
        if(rc == PLCTAG_STATUS_OK && tag->auto_sync_write_ms > 0) { tag_set_dirty(tag); }

        /* set the return and tag status. */
        rc = PLCTAG_STATUS_OK;
        tag->status = (int8_t)rc;
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag_id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag_id, "Done with status %s (%d).", plc_tag_decode_error(rc), rc);

    return rc;
}


LIB_EXPORT int plc_tag_get_string_capacity(int32_t id, int string_start_offset) {
    int string_capacity = 0;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if((string_capacity = check_string_access_unsafe(tag, string_start_offset)) != PLCTAG_STATUS_OK) { break; }

        /* the capacity can be a constant, so make sure that there is a whole string at the offset. */
        if((string_capacity = get_string_total_length_unsafe(tag, string_start_offset)) < 0) { break; }

        /* FIXME - there is no capacity that is valid if it str_max_capacity is not set.  Should return 0 or an error. */
        string_capacity = (tag->byte_order->str_max_capacity ? (int)(tag->byte_order->str_max_capacity) :
                                                               get_string_length_unsafe(tag, string_start_offset));
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Done.");

    return string_capacity;
}


LIB_EXPORT int plc_tag_get_string_length(int32_t id, int string_start_offset) {
    int string_length = 0;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if((string_length = check_string_access_unsafe(tag, string_start_offset)) != PLCTAG_STATUS_OK) { break; }

        string_length = get_string_length_unsafe(tag, string_start_offset);
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Done.");

    return string_length;
}


LIB_EXPORT int plc_tag_get_string_total_length(int32_t id, int string_start_offset) {
    int total_length = 0;
    plc_tag_p tag = lookup_tag(id);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if((total_length = check_string_access_unsafe(tag, string_start_offset)) != PLCTAG_STATUS_OK) { break; }

        /* FIXME - what about byte swapping?  If the string length is not even, what happens? */
        total_length = get_string_total_length_unsafe(tag, string_start_offset);
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Done.");

    return total_length;
}


LIB_EXPORT int plc_tag_set_raw_bytes(int32_t id, int offset, uint8_t *buffer, int buffer_size) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = NULL;

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!buffer) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Buffer is null!");
        return PLCTAG_ERR_NULL_PTR;
    }

    if(buffer_size <= 0) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "The buffer must have some capacity for data.");
        return PLCTAG_ERR_BAD_PARAM;
    }

    tag = lookup_tag(id);
    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if((rc = check_can_set_unsafe(tag)) != PLCTAG_STATUS_OK) { break; }

        if((rc = check_raw_bytes_access_unsafe(tag, offset, buffer_size)) == PLCTAG_STATUS_OK) {
            if(tag->auto_sync_write_ms > 0) { tag_set_dirty(tag); }

            for(int i = 0; i < buffer_size; i++) { tag->data[offset + i] = buffer[i]; }

            tag->status = PLCTAG_STATUS_OK;
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return rc;
}


LIB_EXPORT int plc_tag_get_raw_bytes(int32_t id, int offset, uint8_t *buffer, int buffer_size) {
    int rc = PLCTAG_STATUS_OK;
    plc_tag_p tag = NULL;

    pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, id, "Starting.");

    if(!buffer) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Buffer is null!");
        return PLCTAG_ERR_NULL_PTR;
    }

    if(buffer_size <= 0) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "The buffer must have some capacity for data.");
        return PLCTAG_ERR_BAD_PARAM;
    }

    tag = lookup_tag(id);
    if(!tag) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, id, "Tag not found.");
        return PLCTAG_ERR_NOT_FOUND;
    }

    critical_block(&tag->api_mutex) {
        if((rc = check_raw_bytes_access_unsafe(tag, offset, buffer_size)) == PLCTAG_STATUS_OK) {
            for(int i = 0; i < buffer_size; i++) { buffer[i] = tag->data[offset + i]; }

            tag->status = PLCTAG_STATUS_OK;
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, id, "rc_dec: Releasing reference to tag %" PRId32 ".", tag->tag_id);
    rc_dec(tag);

    return rc;
}


/*****************************************************************************************************
 *****************************  Support routines for extra indirection *******************************
 ****************************************************************************************************/

/*
 * plc_tag_create_from_tag(): the new tag takes the source's data encoding (byte orders, string layout, write padding).
 * Only a source with overrides of its own has anything to pass on; otherwise the new tag keeps the default its
 * constructor chose for the same PLC.  The source's encoding is fixed at its create, so reading it here is safe.
 */
static int inherit_byte_order(plc_tag_p tag, plc_tag_p src_tag) {
    if(!tag->byte_order || !src_tag->byte_order || !src_tag->byte_order->is_allocated) { return PLCTAG_STATUS_OK; }

    if(!tag->byte_order->is_allocated) {
        tag_byte_order_t *new_byte_order = mem_alloc((int)(unsigned int)sizeof(*(tag->byte_order)));

        if(!new_byte_order) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Unable to allocate byte order struct for tag!");
            return PLCTAG_ERR_NO_MEM;
        }

        tag->byte_order = new_byte_order;
    }

    *(tag->byte_order) = *(src_tag->byte_order);
    tag->byte_order->is_allocated = 1;

    return PLCTAG_STATUS_OK;
}


extern void tag_drop_unsupported_auto_sync_unsafe(plc_tag_p tag) {
    const attr_def_t *read_def = attr_find(tag, "auto_sync_read_ms");
    const attr_def_t *write_def = attr_find(tag, "auto_sync_write_ms");

    if(tag->auto_sync_read_ms > 0 && (!tag->vtable || !tag->vtable->read || !read_def || !read_def->set_int)) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Ignoring auto_sync_read_ms: not supported on this kind of tag.");
        tag->auto_sync_read_ms = 0;
    }

    if(tag->auto_sync_write_ms > 0 && (!tag->vtable || !tag->vtable->write || !write_def || !write_def->set_int)) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Ignoring auto_sync_write_ms: not supported on this kind of tag.");
        tag->auto_sync_write_ms = 0;
    }
}


int set_tag_byte_order(plc_tag_p tag, attr attribs)

{
    int use_default = 1;

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag->tag_id, "Starting.");

    /* the default values are already set in the tag. */

    /* check for overrides. */
    if(attr_get_str(attribs, "int16_byte_order", NULL) != NULL) { use_default = 0; }

    if(attr_get_str(attribs, "int32_byte_order", NULL) != NULL) { use_default = 0; }

    if(attr_get_str(attribs, "int64_byte_order", NULL) != NULL) { use_default = 0; }

    if(attr_get_str(attribs, "float32_byte_order", NULL) != NULL) { use_default = 0; }

    if(attr_get_str(attribs, "float64_byte_order", NULL) != NULL) { use_default = 0; }

    if(attr_get_str(attribs, "str_is_counted", NULL) != NULL) { use_default = 0; }

    if(attr_get_str(attribs, "str_is_fixed_length", NULL) != NULL) { use_default = 0; }

    if(attr_get_str(attribs, "str_is_zero_terminated", NULL) != NULL) { use_default = 0; }

    if(attr_get_str(attribs, "str_is_byte_swapped", NULL) != NULL) { use_default = 0; }

    if(attr_get_str(attribs, "str_count_word_bytes", NULL) != NULL) { use_default = 0; }

    if(attr_get_str(attribs, "str_max_capacity", NULL) != NULL) { use_default = 0; }

    if(attr_get_str(attribs, "str_total_length", NULL) != NULL) { use_default = 0; }

    if(attr_get_str(attribs, "str_pad_bytes", NULL) != NULL) { use_default = 0; }

    if(attr_get_str(attribs, "write_pad_alignment_bytes", NULL) != NULL) { use_default = 0; }

    /* an @connection tag has no data, so no encoding to override. */
    if(!use_default && !tag->byte_order) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Ignoring byte order and string attributes: the tag has no data.");
        use_default = 1;
    }

    /* if we need to override something, build a new byte order structure. */
    if(!use_default) {
        const char *byte_order_str = NULL;
        int str_param = 0;
        int rc = PLCTAG_STATUS_OK;

        /* a byte order the tag already owns is overridden in place; replacing it would leak it. */
        if(!tag->byte_order->is_allocated) {
            tag_byte_order_t *new_byte_order = mem_alloc((int)(unsigned int)sizeof(*(tag->byte_order)));

            if(!new_byte_order) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Unable to allocate byte order struct for tag!");
                return PLCTAG_ERR_NO_MEM;
            }

            /* copy the defaults. */
            *new_byte_order = *(tag->byte_order);

            /* mark it as allocated so that we free it later. */
            new_byte_order->is_allocated = 1;

            tag->byte_order = new_byte_order;
        }

        /* 16-bit ints. */
        byte_order_str = attr_get_str(attribs, "int16_byte_order", NULL);
        if(byte_order_str) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Override byte order int16_byte_order=%s", byte_order_str);

            rc = check_byte_order_str(byte_order_str, 2, tag->tag_id);
            if(rc != PLCTAG_STATUS_OK) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                       "Byte order string int16_byte_order, \"%s\", is illegal or malformed.", byte_order_str);
                return rc;
            }

            /* strange gyrations to make the compiler happy.   MSVC will probably complain. */
            tag->byte_order->int16_order[0] = (int)(unsigned int)(((unsigned int)byte_order_str[0] - (unsigned int)('0')) & 0x01);
            tag->byte_order->int16_order[1] = (int)(unsigned int)(((unsigned int)byte_order_str[1] - (unsigned int)('0')) & 0x01);
        }

        /* 32-bit ints. */
        byte_order_str = attr_get_str(attribs, "int32_byte_order", NULL);
        if(byte_order_str) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Override byte order int32_byte_order=%s", byte_order_str);

            rc = check_byte_order_str(byte_order_str, 4, tag->tag_id);
            if(rc != PLCTAG_STATUS_OK) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                       "Byte order string int32_byte_order, \"%s\", is illegal or malformed.", byte_order_str);
                return rc;
            }

            tag->byte_order->int32_order[0] = (int)(unsigned int)(((unsigned int)byte_order_str[0] - (unsigned int)('0')) & 0x03);
            tag->byte_order->int32_order[1] = (int)(unsigned int)(((unsigned int)byte_order_str[1] - (unsigned int)('0')) & 0x03);
            tag->byte_order->int32_order[2] = (int)(unsigned int)(((unsigned int)byte_order_str[2] - (unsigned int)('0')) & 0x03);
            tag->byte_order->int32_order[3] = (int)(unsigned int)(((unsigned int)byte_order_str[3] - (unsigned int)('0')) & 0x03);
        }

        /* 64-bit ints. */
        byte_order_str = attr_get_str(attribs, "int64_byte_order", NULL);
        if(byte_order_str) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Override byte order int64_byte_order=%s", byte_order_str);

            rc = check_byte_order_str(byte_order_str, 8, tag->tag_id);
            if(rc != PLCTAG_STATUS_OK) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                       "Byte order string int64_byte_order, \"%s\", is illegal or malformed.", byte_order_str);
                return rc;
            }

            tag->byte_order->int64_order[0] = (int)(unsigned int)(((unsigned int)byte_order_str[0] - (unsigned int)('0')) & 0x07);
            tag->byte_order->int64_order[1] = (int)(unsigned int)(((unsigned int)byte_order_str[1] - (unsigned int)('0')) & 0x07);
            tag->byte_order->int64_order[2] = (int)(unsigned int)(((unsigned int)byte_order_str[2] - (unsigned int)('0')) & 0x07);
            tag->byte_order->int64_order[3] = (int)(unsigned int)(((unsigned int)byte_order_str[3] - (unsigned int)('0')) & 0x07);
            tag->byte_order->int64_order[4] = (int)(unsigned int)(((unsigned int)byte_order_str[4] - (unsigned int)('0')) & 0x07);
            tag->byte_order->int64_order[5] = (int)(unsigned int)(((unsigned int)byte_order_str[5] - (unsigned int)('0')) & 0x07);
            tag->byte_order->int64_order[6] = (int)(unsigned int)(((unsigned int)byte_order_str[6] - (unsigned int)('0')) & 0x07);
            tag->byte_order->int64_order[7] = (int)(unsigned int)(((unsigned int)byte_order_str[7] - (unsigned int)('0')) & 0x07);
        }

        /* 32-bit floats. */
        byte_order_str = attr_get_str(attribs, "float32_byte_order", NULL);
        if(byte_order_str) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Override byte order float32_byte_order=%s", byte_order_str);

            rc = check_byte_order_str(byte_order_str, 4, tag->tag_id);
            if(rc != PLCTAG_STATUS_OK) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                       "Byte order string float32_byte_order, \"%s\", is illegal or malformed.", byte_order_str);
                return rc;
            }

            tag->byte_order->float32_order[0] =
                (int)(unsigned int)(((unsigned int)byte_order_str[0] - (unsigned int)('0')) & 0x03);
            tag->byte_order->float32_order[1] =
                (int)(unsigned int)(((unsigned int)byte_order_str[1] - (unsigned int)('0')) & 0x03);
            tag->byte_order->float32_order[2] =
                (int)(unsigned int)(((unsigned int)byte_order_str[2] - (unsigned int)('0')) & 0x03);
            tag->byte_order->float32_order[3] =
                (int)(unsigned int)(((unsigned int)byte_order_str[3] - (unsigned int)('0')) & 0x03);
        }

        /* 64-bit floats */
        byte_order_str = attr_get_str(attribs, "float64_byte_order", NULL);
        if(byte_order_str) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Override byte order float64_byte_order=%s", byte_order_str);

            rc = check_byte_order_str(byte_order_str, 8, tag->tag_id);
            if(rc != PLCTAG_STATUS_OK) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                       "Byte order string float64_byte_order, \"%s\", is illegal or malformed.", byte_order_str);
                return rc;
            }

            tag->byte_order->float64_order[0] =
                (int)(unsigned int)(((unsigned int)byte_order_str[0] - (unsigned int)('0')) & 0x07);
            tag->byte_order->float64_order[1] =
                (int)(unsigned int)(((unsigned int)byte_order_str[1] - (unsigned int)('0')) & 0x07);
            tag->byte_order->float64_order[2] =
                (int)(unsigned int)(((unsigned int)byte_order_str[2] - (unsigned int)('0')) & 0x07);
            tag->byte_order->float64_order[3] =
                (int)(unsigned int)(((unsigned int)byte_order_str[3] - (unsigned int)('0')) & 0x07);
            tag->byte_order->float64_order[4] =
                (int)(unsigned int)(((unsigned int)byte_order_str[4] - (unsigned int)('0')) & 0x07);
            tag->byte_order->float64_order[5] =
                (int)(unsigned int)(((unsigned int)byte_order_str[5] - (unsigned int)('0')) & 0x07);
            tag->byte_order->float64_order[6] =
                (int)(unsigned int)(((unsigned int)byte_order_str[6] - (unsigned int)('0')) & 0x07);
            tag->byte_order->float64_order[7] =
                (int)(unsigned int)(((unsigned int)byte_order_str[7] - (unsigned int)('0')) & 0x07);
        }

        /* string information. */

        /* is the string counted? */
        if(attr_get_str(attribs, "str_is_counted", NULL)) {
            str_param = attr_get_int(attribs, "str_is_counted", 0);
            if(str_param == 1 || str_param == 0) {
                tag->byte_order->str_is_counted = (str_param ? 1 : 0);
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                       "Tag string attribute str_is_counted must be missing, zero (0) or one (1)!");
                return PLCTAG_ERR_BAD_PARAM;
            }
        }

        /* is the string a fixed length? */
        if(attr_get_str(attribs, "str_is_fixed_length", NULL)) {
            str_param = attr_get_int(attribs, "str_is_fixed_length", 0);
            if(str_param == 1 || str_param == 0) {
                tag->byte_order->str_is_fixed_length = (str_param ? 1 : 0);
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                       "Tag string attribute str_is_fixed_length must be missing, zero (0) or one (1)!");
                return PLCTAG_ERR_BAD_PARAM;
            }
        }

        /* is the string zero terminated? */
        if(attr_get_str(attribs, "str_is_zero_terminated", NULL)) {
            str_param = attr_get_int(attribs, "str_is_zero_terminated", 0);
            if(str_param == 1 || str_param == 0) {
                tag->byte_order->str_is_zero_terminated = (str_param ? 1 : 0);
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                       "Tag string attribute str_is_zero_terminated must be missing, zero (0) or one (1)!");
                return PLCTAG_ERR_BAD_PARAM;
            }
        }

        /* is the string byteswapped like PLC/5? */
        if(attr_get_str(attribs, "str_is_byte_swapped", NULL)) {
            str_param = attr_get_int(attribs, "str_is_byte_swapped", 0);
            if(str_param == 1 || str_param == 0) {
                tag->byte_order->str_is_byte_swapped = (str_param ? 1 : 0);
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                       "Tag string attribute str_is_byte_swapped must be missing, zero (0) or one (1)!");
                return PLCTAG_ERR_BAD_PARAM;
            }
        }

        /* main string parameters. */

        /* how many bytes is the string count word? */
        if(attr_get_str(attribs, "str_count_word_bytes", NULL)) {
            str_param = attr_get_int(attribs, "str_count_word_bytes", 0);

            /*
             * Only 1, 2 and 4 are accepted.  Eight used to be allowed here, but no string
             * format in the wild uses a count word that wide and nothing downstream can read
             * or write one: both switches on this value handle 1/2/4 and fall through to an
             * error for anything else.  Accepting it here only produced tags whose sizes were
             * computed with a width that every accessor then refused to use.
             */
            if(str_param == 0 || str_param == 1 || str_param == 2 || str_param == 4) {
                tag->byte_order->str_count_word_bytes = (unsigned int)str_param;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                       "Tag string attribute str_count_word_bytes must be missing, 0, 1, 2, or 4!");
                return PLCTAG_ERR_BAD_PARAM;
            }
        }

        /* What is the string maximum capacity */
        if(attr_get_str(attribs, "str_max_capacity", NULL)) {
            str_param = attr_get_int(attribs, "str_max_capacity", 0);
            if(str_param >= 0 && str_param <= MAX_STR_SIZE_PARAM) {
                tag->byte_order->str_max_capacity = (unsigned int)str_param;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                       "Tag string attribute str_max_capacity must be missing, or between 0 and %d!", MAX_STR_SIZE_PARAM);
                return PLCTAG_ERR_BAD_PARAM;
            }
        }

        /* What is the string total length */
        if(attr_get_str(attribs, "str_total_length", NULL)) {
            str_param = attr_get_int(attribs, "str_total_length", 0);
            if(str_param >= 0 && str_param <= MAX_STR_SIZE_PARAM) {
                tag->byte_order->str_total_length = (unsigned int)str_param;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                       "Tag string attribute str_total_length must be missing, or between 0 and %d!", MAX_STR_SIZE_PARAM);
                return PLCTAG_ERR_BAD_PARAM;
            }
        }

        /* What is the string padding length */
        if(attr_get_str(attribs, "str_pad_bytes", NULL)) {
            str_param = attr_get_int(attribs, "str_pad_bytes", 0);
            if(str_param >= 0 && str_param <= MAX_STR_SIZE_PARAM) {
                tag->byte_order->str_pad_bytes = (unsigned int)str_param;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                       "Tag string attribute str_pad_bytes must be missing, or between 0 and %d!", MAX_STR_SIZE_PARAM);
                return PLCTAG_ERR_BAD_PARAM;
            }
        }

        /* Should we pad the string to a multiple of 1 (no padding), 2, or 4 bytes. Adding padding causes issues when writing
           OmronNJ strings, 2 byte padding is required for certain AB PLCs*/
        const char *pad_attr = "write_pad_alignment_bytes";
        if(attr_get_str(attribs, pad_attr, NULL)) {
            str_param = attr_get_int(attribs, pad_attr, 0);
            if(str_param == 0 || str_param == 1 || str_param == 2 || str_param == 4) {
                if(str_param == 0) {
                    str_param = 1;
                } /* Padding to 0 bytes doesnt make much sense, so we overwride to 1 byte which means no padding */
                tag->byte_order->str_pad_to_multiple_bytes = (unsigned int)str_param;
            } else {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Tag string attribute %s must be missing, 1, 2 or 4!",
                       pad_attr);
                return PLCTAG_ERR_BAD_PARAM;
            }
        }

        /* now make sure that the combination of settings works. */

        /* if we have a counted string, we need the count! */
        if(tag->byte_order->str_is_counted) {
            if(tag->byte_order->str_count_word_bytes == 0) {
                pdebug(
                    DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                    "If a string definition is counted, you must use both \"str_is_counted\" and \"str_count_word_bytes\" parameters!");
                return PLCTAG_ERR_BAD_PARAM;
            }
        }

        /* if we have a fixed length string, we need to know what the length is! */
        if(tag->byte_order->str_is_fixed_length) {
            if(tag->byte_order->str_total_length == 0) {
                pdebug(
                    DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                    "If a string definition is fixed length, you must use both \"str_is_fixed_length\" and \"str_total_length\" parameters!");
                return PLCTAG_ERR_BAD_PARAM;
            }
        }

        /* check the total length. */
        if(tag->byte_order->str_total_length > 0
           && (tag->byte_order->str_is_zero_terminated + tag->byte_order->str_max_capacity + tag->byte_order->str_count_word_bytes
               + tag->byte_order->str_pad_bytes)
                  > tag->byte_order->str_total_length) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                   "Tag string total length, %d bytes, must be at least the sum, %d, of the other string components!",
                   tag->byte_order->str_total_length,
                   tag->byte_order->str_is_zero_terminated + tag->byte_order->str_max_capacity
                       + tag->byte_order->str_count_word_bytes + tag->byte_order->str_pad_bytes);
            pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id,
                   "str_is_zero_terminated=%d, str_max_capacity=%d, str_count_word_bytes=%d, str_pad_bytes=%d",
                   tag->byte_order->str_is_zero_terminated, tag->byte_order->str_max_capacity,
                   tag->byte_order->str_count_word_bytes, tag->byte_order->str_pad_bytes);
            return PLCTAG_ERR_BAD_PARAM;
        }

        /* Do we have enough of a definition for a string? */
        /* FIXME - This is probably not enough checking! */
        if(tag->byte_order->str_is_counted || tag->byte_order->str_is_zero_terminated) {
            tag->byte_order->str_is_defined = 1;
        } else {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Insufficient definitions found to support strings!");
        }
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag->tag_id, "Done.");

    return PLCTAG_STATUS_OK;
}

int check_byte_order_str(const char *byte_order, int length, int32_t tag_id) {
    int taken[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    int byte_order_len = str_length(byte_order);

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag_id, "Starting.");

    /* check the size. */
    if(byte_order_len != length) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Byte order string, \"%s\", must be %d characters long!", byte_order,
               length);
        return (byte_order_len < length ? PLCTAG_ERR_TOO_SMALL : PLCTAG_ERR_TOO_LARGE);
    }

    /* check each character. */
    for(int i = 0; i < byte_order_len; i++) {
        int val = 0;

        if(!isdigit(byte_order[i]) || byte_order[i] < '0' || byte_order[i] > '7') {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Byte order string, \"%s\", must be only characters from '0' to '7'!",
                   byte_order);
            return PLCTAG_ERR_BAD_DATA;
        }

        /* get the numeric value. */
        val = byte_order[i] - '0';

        if(val < 0 || val > (length - 1)) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Byte order string, \"%s\", must only values from 0 to %d!", byte_order,
                   (length - 1));
            return PLCTAG_ERR_BAD_DATA;
        }

        if(taken[val]) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Byte order string, \"%s\", must use each digit exactly once!",
                   byte_order);
            return PLCTAG_ERR_BAD_DATA;
        }

        taken[val] = 1;
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag_id, "Done.");

    return PLCTAG_STATUS_OK;
}


plc_tag_p lookup_tag(int32_t tag_id) {
    plc_tag_p tag = NULL;
    lib_instance_p inst = lib_instance_acquire();

    if(!inst) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag_id, "Library not running, returning NULL for tag lookup.");
        return NULL;
    }

    critical_block(&inst->tag_lookup_mutex) {
        tag = hashtable_get(inst->tags, (int64_t)tag_id);

        if(tag && tag->tag_id == tag_id) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, tag_id, "Found tag %p with id %d.", (void *)tag, tag->tag_id);
            pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag_id, "rc_inc: Acquiring reference to tag %" PRId32 ".", tag->tag_id);
            tag = rc_inc(tag);
        } else {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag_id, "Tag with ID %d not found.", tag_id);

            tag = NULL;
        }
    }

    rc_dec(inst);

    return tag;
}


int tag_id_inc(int id) {
    if(id <= 0) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_ERROR, 0, "Incoming ID is not valid! Got %d", id);
        /* try to correct. */
        id = (TAG_ID_MASK / 2);
    }

    /* wrap to 1 before id + 1 overflows, and skip zero: an ID of zero looks like a NULL pointer. */
    id = (id >= TAG_ID_MASK) ? 1 : id + 1;

    return id;
}


/*
 * Publish the tag.  With reuse_str, also enter it in the reuse table.  If another create already
 * entered the same string, publish nothing: *existing gets a reference to that tag and its id is
 * returned.
 */
int add_tag_lookup(plc_tag_p tag, const char *reuse_str, plc_tag_p *existing) {
    int rc = PLCTAG_ERR_NOT_FOUND;
    int new_id = 0;

    *existing = NULL;

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, 0, "Starting.");

    critical_block(&tag->instance->tag_lookup_mutex) {
        int attempts = 0;
        int32_t max_attempts = 0;

        if(tag->instance->closing) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "The library is shutting down, the tag cannot be published.");
            rc = PLCTAG_ERR_NOT_ALLOWED;
            break;
        }

        if(reuse_str) {
            *existing = find_reusable_unsafe(tag->instance, reuse_str);

            if(*existing) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, (*existing)->tag_id, "Lost the create race, using the existing tag.");
                rc = PLCTAG_STATUS_OK;
                new_id = (*existing)->tag_id;
                break;
            }

            /* ponytail: two strings with one 64-bit hash; the second is not shared.  Never seen yet. */
            if(hashtable_get(tag->instance->reuse, reuse_hash(reuse_str))) { reuse_str = NULL; }
        }

        /* only get this when we hold the mutex. */
        new_id = next_tag_id;

        /*
         * After the counter wraps it lands on IDs long-lived tags still hold.  Live tags never
         * outnumber the table, so this many IDs in a row always include a free one (#681).
         */
        max_attempts = hashtable_capacity(tag->instance->tags) + 1;

        do {
            new_id = tag_id_inc(new_id);

            if(new_id <= 0) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, 0, "ID %d is illegal!", new_id);
                attempts = max_attempts;
                break;
            }

            pdebug(DEBUG_MODULE_LIB, DEBUG_SPEW, 0, "Trying new ID %d.", new_id);

            if(!hashtable_get(tag->instance->tags, (int64_t)new_id)) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, 0, "Found unused ID %d", new_id);
                break;
            }

            attempts++;
        } while(attempts < max_attempts);

        if(attempts < max_attempts) {
            /* Set tag->tag_id before the tag is published into the hashtable (in
             * the same tag_lookup_mutex critical section as the hashtable_put()
             * below), not after: any thread that can observe this tag at all had
             * to acquire this same mutex to do so (tag_tickler_func()'s scan), so
             * by the time it later reads tag->tag_id -- even outside this lock,
             * even in a branch that never takes tag->api_mutex -- that read is
             * ordered after this write by the mutex's release/acquire pair. This
             * closes the race where the write used to happen later, under
             * api_mutex alone, after the tag was already hashtable-visible under
             * this lock. */
            tag->tag_id = new_id;
            rc = hashtable_put(tag->instance->tags, (int64_t)new_id, tag);

            /* a tag that cannot be entered is still a working tag, only not shared. */
            if(rc == PLCTAG_STATUS_OK && reuse_str && (tag->reuse_key = str_dup(reuse_str))) {
                if(hashtable_put(tag->instance->reuse, reuse_hash(reuse_str), tag) != PLCTAG_STATUS_OK) {
                    mem_free(tag->reuse_key);
                    tag->reuse_key = NULL;
                }
            }
        } else {
            rc = PLCTAG_ERR_NO_RESOURCES;
        }

        next_tag_id = new_id;
    }

    if(rc != PLCTAG_STATUS_OK) { new_id = rc; }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, 0, "Done.");

    return new_id;
}


/**
 * @brief Get the total length of the string currently in the tag.
 *
 * @param tag
 * @param string_start_offset
 * @return int
 */
int get_string_total_length_unsafe(plc_tag_p tag, int string_start_offset) {
    int total_length = 0;

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Starting.");

    if(tag->byte_order->str_is_fixed_length) {
        total_length = (int)(tag->byte_order->str_max_capacity);
    } else {
        total_length = get_string_length_unsafe(tag, string_start_offset);

        /* a bad start offset shows up as a negative length.  Pass the error up, do not sum it. */
        if(total_length < 0) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Unable to get the string length, error %s!",
                   plc_tag_decode_error(total_length));
            return total_length;
        }
    }

    total_length += (int)(tag->byte_order->str_count_word_bytes) + (tag->byte_order->str_is_zero_terminated ? (int)1 : (int)0)
                    + (int)(tag->byte_order->str_pad_bytes);

    /* a fixed length says nothing about the offset. */
    if(!tag_range_is_valid(tag, string_start_offset, total_length)) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
               "A string of %d bytes at offset %d is out of bounds for a tag of %d bytes!", total_length, string_start_offset,
               tag->size);
        return PLCTAG_ERR_OUT_OF_BOUNDS;
    }

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Done with length %d.", total_length);

    return total_length;
}


/*
 * get the string length depending on the PLC string type.
 *
 * This is called in other functions so is separated out.
 *
 * This must be called with the tag API mutex held!
 */

int get_string_length_unsafe(plc_tag_p tag, int offset) {
    int string_length = 0;

    /*
     * The offset comes from the application and reaches tag->data[] directly below,
     * so bounds check it here.  The count word is read first, so the buffer must hold
     * at least that many bytes at the offset.
     */
    if(!tag_range_is_valid(tag, offset, (int)tag->byte_order->str_count_word_bytes)) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "String start offset %d is out of bounds for a tag of %d bytes!",
               offset, tag->size);
        return PLCTAG_ERR_OUT_OF_BOUNDS;
    }

    if(tag->byte_order->str_is_counted) {
        switch(tag->byte_order->str_count_word_bytes) {
            case 1: string_length = (int)(unsigned int)(tag->data[offset]); break;

            case 2:
                string_length = (int16_t)(uint16_t)(((uint16_t)(tag->data[offset + tag->byte_order->int16_order[0]]) << 0)
                                                    + ((uint16_t)(tag->data[offset + tag->byte_order->int16_order[1]]) << 8));
                break;

            case 4:
                string_length = (int32_t)(((uint32_t)(tag->data[offset + tag->byte_order->int32_order[0]]) << 0)
                                          + ((uint32_t)(tag->data[offset + tag->byte_order->int32_order[1]]) << 8)
                                          + ((uint32_t)(tag->data[offset + tag->byte_order->int32_order[2]]) << 16)
                                          + ((uint32_t)(tag->data[offset + tag->byte_order->int32_order[3]]) << 24));
                break;

            default:
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Unsupported string count word size, %d bytes!",
                       tag->byte_order->str_count_word_bytes);
                return 0; /* FIXME - this should be an error code. */
                break;
        }

        /*
         * The count word comes from the PLC.  On the wire it is a signed value: a DINT for
         * Logix strings and an INT for standard CIP strings, so a hostile or broken PLC can
         * return a negative count or one that claims more characters than the string can
         * hold.  Callers use this value to index and to size allocations, so reject bad
         * counts here rather than letting them out of this function.
         */
        if(string_length < 0) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "String count word at offset %d is negative, %d!", offset,
                   string_length);
            return PLCTAG_ERR_OUT_OF_BOUNDS;
        }

        /*
         * Both STRING and LOGIX_STRING are fixed-length: the character array is str_max_capacity
         * bytes no matter what the count word says.  When the string is fixed length that
         * capacity is the real limit, otherwise the only limit is the tag buffer itself.
         */
        if(tag->byte_order->str_is_fixed_length && (unsigned int)string_length > tag->byte_order->str_max_capacity) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                   "String count word %d at offset %d exceeds the string capacity of %u characters!", string_length, offset,
                   tag->byte_order->str_max_capacity);
            return PLCTAG_ERR_OUT_OF_BOUNDS;
        }

        /* the tag buffer is the outer bound in every case, fixed length or not. */
        if(!tag_range_is_valid(tag, offset + (int)(tag->byte_order->str_count_word_bytes), string_length)) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                   "String count word %d at offset %d is out of bounds for a tag of %d bytes!", string_length, offset, tag->size);
            return PLCTAG_ERR_OUT_OF_BOUNDS;
        }
    } else {
        if(tag->byte_order->str_is_zero_terminated) {
            /* slow, but hopefully correct. */

            /*
             * note that this will count the correct length of a string that runs up against
             * the end of the tag buffer.
             *
             * The string may sit in the middle of a larger UDT, so the end of the tag buffer
             * is only the outer bound.  If the string is fixed length then its own character
             * array ends well before that and the scan must stop there instead, otherwise a
             * PLC that omits the terminator makes us count the bytes of the next field.
             */
            int str_start = offset + (int)(tag->byte_order->str_count_word_bytes);
            int scan_end = tag->size;

            /* str_start is bounded by tag->size above, so the subtraction cannot overflow. */
            if(tag->byte_order->str_is_fixed_length
               && tag->byte_order->str_max_capacity <= (unsigned int)(tag->size - str_start)) {
                scan_end = str_start + (int)(tag->byte_order->str_max_capacity);
            }

            for(int i = str_start; i < scan_end; i++) {
                size_t char_index =
                    (((size_t)(unsigned int)string_length) ^ (tag->byte_order->str_is_byte_swapped)) /* byte swap if necessary */
                    + (size_t)(unsigned int)offset + (size_t)(unsigned int)(tag->byte_order->str_count_word_bytes);

                /*
                 * the byte swap can push the index one past the loop bound, so check the
                 * index we actually use, not the one we counted with.
                 */
                if(char_index >= (size_t)(unsigned int)scan_end) { break; }

                if(tag->data[char_index] == (uint8_t)0) {
                    /* found the end. */
                    break;
                }

                string_length++;
            }
        } else {
            /* it is not counted or zero terminated, so it is not supported. */
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                   "Unsupported string length type.   Must be counted or zero-terminated!");
            return 0; /* FIXME this should be an error code. */
        }
    }

    return string_length;
}


int get_new_string_total_length_unsafe(plc_tag_p tag, unsigned int string_length) {
    int rc = PLCTAG_STATUS_OK;
    unsigned int string_size_in_buffer = 0;

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Starting.");

    do {
        /* if this is a fixed-size string, use that data. */
        if(tag->byte_order->str_is_fixed_length) {
            if(tag->byte_order->str_total_length) {
                string_size_in_buffer = tag->byte_order->str_total_length;
                pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id,
                       "String is fixed size, so use the total length %d as the size in the buffer.",
                       tag->byte_order->str_total_length);
                break;
            } else {
                pdebug(
                    DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
                    "Unsupported configuration.  You must set the total string length if you set the flag for string is fixed size!");
                rc = PLCTAG_ERR_BAD_CONFIG;
                break;
            }
        }

        /* add the incoming string size. */
        string_size_in_buffer = string_length;
        pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id,
               "String size in buffer is at least %u after the incoming string length %u.", string_size_in_buffer, string_length);

        /* OK the string will fit, now lets add the count word if any. */
        if(tag->byte_order->str_count_word_bytes) {
            string_size_in_buffer += tag->byte_order->str_count_word_bytes;
            pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "String size in buffer is %u after adding count word size, %u.",
                   string_size_in_buffer, tag->byte_order->str_count_word_bytes);
        }

        /* any terminator byte? */
        if(tag->byte_order->str_is_zero_terminated) {
            string_size_in_buffer += 1;
            pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id,
                   "String is zero terminated so the string size in the tag buffer is at least %u.", string_size_in_buffer);
        }

        /* any pad bytes? */
        if(tag->byte_order->str_pad_bytes) {
            string_size_in_buffer += tag->byte_order->str_pad_bytes;
            pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id,
                   "String has %u padding bytes so the string size in the tag buffer is at least %u.",
                   tag->byte_order->str_pad_bytes, string_size_in_buffer);
        }

        /* bytes reordered?  If so, we need an even string size in the buffer. */
        if(tag->byte_order->str_is_byte_swapped) {
            if(string_length & 0x01) {
                string_size_in_buffer += 1;
                pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "String is byte swapped so length is now %u.",
                       string_size_in_buffer);
            }
        }

        pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Final string size in the tag buffer is %u bytes.",
               string_size_in_buffer);

    } while(0);

    if(rc == PLCTAG_STATUS_OK) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Done with size %d.", string_size_in_buffer);
        return (int)string_size_in_buffer;
    } else {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id,
               "Error %s found while calculating the new string size in the tag buffer.", plc_tag_decode_error(rc));
        return rc;
    }
}


extern int32_t tag_set_size_unsafe(plc_tag_p tag, int32_t new_size) {
    if(new_size < 0) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Illegal new size %" PRId32 " bytes.  Tag size must be positive.",
               new_size);
        return PLCTAG_ERR_BAD_PARAM;
    }

    if(new_size > MAX_TAG_DATA_SIZE) {
        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "New size %" PRId32 " is over the maximum tag size of %d bytes!",
               new_size, MAX_TAG_DATA_SIZE);
        return PLCTAG_ERR_TOO_LARGE;
    }

    /* the I/O thread uses the buffer while an op is in flight. */
    if(tag->read_in_flight || tag->write_in_flight) { return PLCTAG_ERR_BUSY; }

    return (int32_t)resize_tag_buffer_unsafe(tag, (int)new_size);
}


int resize_tag_buffer_unsafe(plc_tag_p tag, int new_size) {
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Starting.");

    do {
        uint8_t *new_data = NULL;

        if((rc = check_can_set_unsafe(tag)) != PLCTAG_STATUS_OK) { break; }

        if(tag->data_is_fixed) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "This tag's data buffer cannot be resized!");
            rc = PLCTAG_ERR_UNSUPPORTED;
            break;
        }

        pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag->tag_id, "Changing the tag buffer size from %d to %d.", tag->size, new_size);

        new_data = mem_realloc(tag->data, tag->size, (int32_t)new_size);
        if(!new_data) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Unable to allocate new tag data buffer!");
            rc = PLCTAG_ERR_NO_MEM;
            tag->status = (int8_t)rc;
            break;
        }

        tag->data = new_data;
        tag->size = new_size;
    } while(0);

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Done with status %s.", plc_tag_decode_error(rc));

    return rc;
}


int resize_tag_buffer_at_offset_unsafe(plc_tag_p tag, int old_split_index, int new_split_index) {
    int rc = PLCTAG_STATUS_OK;

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Starting.");

    do {
        pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Move old index %d to new index %d.", old_split_index,
               new_split_index);

        /* double check the data. */
        if(old_split_index < 0 || old_split_index > tag->size) {
            /* not good. */
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Old split index %d is outside tag data, %d bytes!",
                   old_split_index, tag->size);
            rc = PLCTAG_ERR_OUT_OF_BOUNDS;
            break;
        }

        if(new_split_index < 0) {
            /* not good. */
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "New split index %d is outside tag data!", old_split_index);
            rc = PLCTAG_ERR_OUT_OF_BOUNDS;
            break;
        }

        if(new_split_index == old_split_index) {
            /* nothing to do! */
            pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, tag->tag_id, "Tag new size is the same as the tag old size so nothing to do.");
            break;
        }

        /* are we shrinking or growing? */
        if(new_split_index < old_split_index) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Shrinking tag buffer by %d bytes",
                   old_split_index - new_split_index);

            /* shrinking.  We must move the existing data down to the new end point of the string. */
            void *old_split_ptr = tag->data + old_split_index;
            void *new_split_ptr = tag->data + new_split_index;
            int amount_to_move = tag->size - old_split_index;
            int new_tag_size = tag->size - (old_split_index - new_split_index);

            /* amount_to_move will be positive or zero because of the above if check. */
            mem_move(new_split_ptr, old_split_ptr, amount_to_move);

            rc = resize_tag_buffer_unsafe(tag, new_tag_size);
            break;
        }

        /* are we shrinking or growing? */
        if(new_split_index > old_split_index) {
            void *old_split_ptr = NULL;
            void *new_split_ptr = NULL;

            pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Growing tag buffer by %d bytes",
                   new_split_index - old_split_index);

            /* growing.  We must move the existing data up to the new end point of the string. */
            int amount_to_move = tag->size - old_split_index;
            int new_tag_size = tag->size + (new_split_index - old_split_index);

            /* resize the buffer now. */
            rc = resize_tag_buffer_unsafe(tag, new_tag_size);
            if(rc != PLCTAG_STATUS_OK) {
                pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Unable to resize the tag buffer!");
                break;
            }

            /* the tag data pointer may have changed, now calculate the two pointers. */
            old_split_ptr = tag->data + old_split_index;
            new_split_ptr = tag->data + new_split_index;

            /* amount_to_move will be positive or zero because of the above if check. */
            mem_move(new_split_ptr, old_split_ptr, amount_to_move);
        }
    } while(0);

    pdebug(DEBUG_MODULE_LIB, DEBUG_DETAIL, tag->tag_id, "Done with status %s.", plc_tag_decode_error(rc));

    return rc;
}


/* The hashtable treats key 0 as an empty slot. */
int64_t reuse_hash(const char *reuse_str) {
    int64_t key = (int64_t)hash64((const uint8_t *)reuse_str, (size_t)(unsigned int)str_length(reuse_str));

    return (key ? key : 1);
}


/* A new reference to the reusable tag created with exactly this string, or NULL.  Holds tag_lookup_mutex. */
plc_tag_p find_reusable_unsafe(lib_instance_p inst, const char *reuse_str) {
    plc_tag_p tag = hashtable_get(inst->reuse, reuse_hash(reuse_str));

    return ((tag && str_cmp(tag->reuse_key, reuse_str) == 0) ? rc_inc(tag) : NULL);
}


/* Stop handing the tag out to creates.  Its holders keep it.  Holds tag_lookup_mutex. */
void forget_reusable_unsafe(lib_instance_p inst, plc_tag_p tag) {
    if(!tag->reuse_key) { return; }

    hashtable_remove(inst->reuse, reuse_hash(tag->reuse_key));
    mem_free(tag->reuse_key);
    tag->reuse_key = NULL;
}


/* Unpublish a tag, from the reuse table too.  Holds tag_lookup_mutex. */
plc_tag_p remove_tag_unsafe(lib_instance_p inst, int64_t tag_id) {
    plc_tag_p tag = hashtable_remove(inst->tags, tag_id);

    if(tag) { forget_reusable_unsafe(inst, tag); }

    return tag;
}


/* A synchronous create failed: stop the tag, unpublish it and drop the create's reference. */
int32_t create_failed(plc_tag_p tag, int32_t rc) {
    plc_tag_p removed = NULL;

    critical_block(&tag->api_mutex) {
        /* a create waiting in reuse_existing() reads this. */
        tag->create_done = true;
        tag->create_result = (int8_t)rc;

        /* or the abort leaves the tag waiting for its next automatic read or write. */
        tag->auto_sync_read_ms = 0;
        tag->auto_sync_write_ms = 0;

        /* the vtable abort() expects the caller to hold api_mutex, and takes plc->mutex itself. */
        if(tag->vtable && tag->vtable->abort) { tag->vtable->abort(tag); }

    }

    critical_block(&tag->instance->tag_lookup_mutex) { removed = remove_tag_unsafe(tag->instance, (int64_t)tag->tag_id); }

    /*
     * Shutdown already took the tag out, dropped the table's reference and raises DESTROYED for
     * this id, so hand the id back: every event the caller sees is for an id it holds.
     */
    if(!removed) {
        int32_t id = tag->tag_id;

        rc_dec(tag);
        return id;
    }

    critical_block(&tag->api_mutex) {
        /*
         * The app frees userdata once create returns an error.  A thread that still holds the tag
         * can tickle it and dispatch its events later; dispatch runs callbacks under this mutex
         * and skips them once the callback is gone, so none can run after this (#684).
         */
        tag->callback = NULL;
        tag->userdata = NULL;

        /* the application has only the error: the events held for it are dropped. */
        tag->event_count = 0;
    }

    /* the table's reference, then the creator's. */
    rc_dec(tag);
    rc_dec(tag);
    return rc;
}


/*
 * Return the handle of a reusable tag to a create that found it, and drop the find's reference.
 * A create still running is waited for, as a new one would be.  A failed create stays failed, so
 * it leaves the reuse table and the next create makes a new tag.  A callback is registered as
 * plc_tag_register_callback_ex() does: PLCTAG_ERR_DUPLICATE if the tag already has one.
 *
 * ponytail: the first status that is not PENDING stands in for the end of the create.  A read
 * that fails after an async create nobody checked is taken as a failed create; record the result
 * in each protocol if that matters.
 */
int32_t reuse_existing(plc_tag_p tag, int timeout,
                       void (*tag_callback_func)(int32_t tag_id, int event, int status, void *userdata), void *userdata) {
    int32_t rc = PLCTAG_STATUS_PENDING;
    int64_t end_time = time_ms() + timeout;

    do {
        critical_block(&tag->api_mutex) {
            if(!tag->create_done && tag->vtable && tag->vtable->status) {
                int32_t status = tag->vtable->status(tag);

                if(status != PLCTAG_STATUS_PENDING) {
                    tag->create_done = true;
                    tag->create_result = (int8_t)status;
                }
            }

            rc = (tag->create_done ? tag->create_result : PLCTAG_STATUS_PENDING);
        }

        if(rc != PLCTAG_STATUS_PENDING || timeout == 0) { break; }

        if(time_ms() >= end_time) {
            rc = PLCTAG_ERR_TIMEOUT;
            break;
        }

        plc_tag_tickler_wake();
        sleep_ms(REUSE_WAIT_POLL_MS);
    } while(true);

    /* an async create returns its handle while it is still pending. */
    if(rc == PLCTAG_STATUS_PENDING || rc == PLCTAG_STATUS_OK) {
        rc = tag->tag_id;

        if(tag_callback_func) {
            critical_block(&tag->api_mutex) {
                if(tag->callback) {
                    rc = PLCTAG_ERR_DUPLICATE;
                } else {
                    tag->callback = tag_callback_func;
                    tag->userdata = userdata;
                }
            }
        }

        if(rc == PLCTAG_ERR_DUPLICATE) {
            pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Reused tag already has a callback!");
        } else {
            pdebug(DEBUG_MODULE_LIB, DEBUG_INFO, rc, "Reusing tag %" PRId32 ".", rc);
        }
    } else {
        if(rc != PLCTAG_ERR_TIMEOUT) {
            critical_block(&tag->instance->tag_lookup_mutex) { forget_reusable_unsafe(tag->instance, tag); }
        }

        pdebug(DEBUG_MODULE_LIB, DEBUG_WARN, tag->tag_id, "Reused tag failed with %s.", plc_tag_decode_error(rc));
    }

    rc_dec(tag);
    return rc;
}
