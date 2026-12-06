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
 * Fairness Test for Tag Scheduling
 *
 * Creates N identical tags with auto-sync read and measures:
 * 1. Total reads per tag over test duration
 * 2. Standard deviation of read counts (lower = more fair)
 * 3. Min/Max read ratio (closer to 1.0 = more fair)
 * 4. Time between consecutive reads per tag
 *
 * Expected: All tags should get similar read counts.
 *
 * --groups=C spreads the tags round-robin over C connections by appending
 * connection_group_id=1..C to the tag string.  Fairness is then also assessed
 * among the tags of each connection.
 */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "compat_utils.h"
#include "stats.h"
#include <libplctag/lib/libplctag.h>

#define DEFAULT_NUM_TAGS 200          /* Number of tags to test */
#define DEFAULT_TEST_DURATION_SECS 10 /* Test duration in seconds */
#define TAG_CREATE_TIMEOUT_MS 10000   /* Timeout for tags to become ready */

typedef struct {
    compat_atomic_int32_t tag_id;
    compat_atomic_int32_t read_started_count;
    compat_atomic_int32_t read_completed_count;
    compat_atomic_int32_t read_failed_count;
    compat_atomic_int64_t ready_time;
    compat_atomic_int64_t last_read_time;
    compat_atomic_int64_t total_wait_time;
    compat_atomic_int64_t max_wait_time;
    compat_atomic_int64_t min_wait_time;
} tag_stats_t;

static compat_mutex_t stats_mutex;
static int shutting_down = 0;

void usage(const char *prog_name) {
    printf(
        "Usage:\n"
        " %s --tag=<tag_string> [--num-tags=N] [--test-duration-secs=N]\n"
        "  --tag=<tag_string> - The complete tag string (required)\n"
        "  --num-tags=N - Number of identical tags to create (default: %d)\n"
        "  --test-duration-secs=N - Test duration in seconds (default: %d)\n"
        "  --groups=C - Spread the tags round-robin over C connections (default: the tag string's)\n"
        "\n"
        "Arguments can be in any order.\n"
        "\n"
        "Example:\n"
        "  test_fairness --tag='protocol=ab-eip&gateway=127.0.0.1&path=1,0&plc=ControlLogix&name=TestBigArray[0]&auto_sync_read_ms=200' --num-tags=200 --test-duration-secs=10\n",
        prog_name, DEFAULT_NUM_TAGS, DEFAULT_TEST_DURATION_SECS);

    exit(1);
}

/* Event callback to track reads */
void tag_callback(int32_t tag_id, int event, int status, void *userdata) {
    (void)tag_id; /* tag_id is not used but kept for callback signature compatibility */
    tag_stats_t *stats = (tag_stats_t *)userdata;

    if(compat_mutex_lock(&stats_mutex) != 0) { return; }

    if(shutting_down) {
        compat_mutex_unlock(&stats_mutex);
        return;
    }

    int64_t now = compat_time_ms();

    switch(event) {
        case PLCTAG_EVENT_CREATED: compat_atomic_store_int64(&stats->ready_time, now); break;
        case PLCTAG_EVENT_READ_STARTED: compat_atomic_inc_int32(&stats->read_started_count); break;

        case PLCTAG_EVENT_READ_COMPLETED:
            if(status == PLCTAG_STATUS_OK) {
                compat_atomic_inc_int32(&stats->read_completed_count);

                /* Calculate wait time since last read */
                int64_t last_time = compat_atomic_load_int64(&stats->last_read_time);
                if(last_time > 0) {
                    int64_t wait = now - last_time;
                    compat_atomic_add_int64(&stats->total_wait_time, wait);

                    /* Update max wait time if needed (simple store, race is benign) */
                    int64_t current_max = compat_atomic_load_int64(&stats->max_wait_time);
                    if(wait > current_max) { compat_atomic_store_int64(&stats->max_wait_time, wait); }

                    /* Update min wait time if needed (simple store, race is benign) */
                    int64_t current_min = compat_atomic_load_int64(&stats->min_wait_time);
                    if(current_min == 0 || wait < current_min) { compat_atomic_store_int64(&stats->min_wait_time, wait); }
                }

                compat_atomic_store_int64(&stats->last_read_time, now);
            } else {
                compat_atomic_inc_int32(&stats->read_failed_count);
            }
            break;

        default: break;
    }

    compat_mutex_unlock(&stats_mutex);
}

static void cleanup_tags(tag_stats_t *stats, int num_created) {

    compat_mutex_lock(&stats_mutex);
    shutting_down = 1;
    compat_mutex_unlock(&stats_mutex);

    for(int i = 0; i < num_created; i++) {
        int32_t tag_id = compat_atomic_load_int32(&stats[i].tag_id);
        plc_tag_destroy(tag_id);
    }

    free(stats);
}

int main(int argc, char **argv) {
    tag_stats_t *stats = NULL;
    int rc = PLCTAG_STATUS_OK;
    int64_t start_time, end_time;
    int num_tags = DEFAULT_NUM_TAGS;
    int num_created = 0;
    int test_duration_secs = DEFAULT_TEST_DURATION_SECS;
    const char *tag_string = NULL;
    int32_t num_groups = 0;

    /*
     * WARN keeps the "Skipping N periods" lines that explain a failure.  DETAIL logged about
     * 1,900 lines per tickler pass, which slowed the tickler until tags missed whole periods.
     */
    plc_tag_set_debug_level(PLCTAG_DEBUG_WARN);

    /* Parse command line arguments in any order */
    if(argc < 2) { usage(argv[0]); }

    for(int i = 1; i < argc; i++) {
        if(strncmp(argv[i], "--tag=", 6) == 0) {
            tag_string = argv[i] + 6;
        } else if(strncmp(argv[i], "--num-tags=", 11) == 0) {
            num_tags = atoi(argv[i] + 11);
            if(num_tags <= 0) {
                fprintf(stderr, "Number of tags must be greater than zero!\n");
                usage(argv[0]);
            }
        } else if(strncmp(argv[i], "--groups=", 9) == 0) {
            num_groups = (int32_t)atoi(argv[i] + 9);
            if(num_groups <= 0 || num_groups > 32767) {
                fprintf(stderr, "Number of groups must be from 1 to 32767!\n");
                usage(argv[0]);
            }
        } else if(strncmp(argv[i], "--test-duration-secs=", 21) == 0) {
            test_duration_secs = atoi(argv[i] + 21);
            if(test_duration_secs <= 0) {
                fprintf(stderr, "Test duration must be greater than zero!\n");
                usage(argv[0]);
            }
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            usage(argv[0]);
        }
    }

    /* Verify required arguments */
    if(!tag_string) {
        fprintf(stderr, "Error: --tag argument is required!\n");
        usage(argv[0]);
    }

    /* Emulated targets (qemu-user) cannot keep many tags on a short period.  Stretch the
       auto_sync_read_ms period and the duration together (same knob as test_auto_read), so
       each tag's read count, and with it the +/-1 fairness band, stays what it is natively. */
    char scaled_tag[1024];
    const char *period_scale_env = getenv("LIBPLCTAG_TEST_PERIOD_SCALE");
    int period_scale = period_scale_env ? atoi(period_scale_env) : 1;
    const char *period_attr = strstr(tag_string, "auto_sync_read_ms=");
    if(period_scale > 1 && period_attr) {
        char *rest = NULL;
        long period = strtol(period_attr + 18, &rest, 10);
        int len = snprintf(scaled_tag, sizeof(scaled_tag), "%.*sauto_sync_read_ms=%ld%s", (int)(period_attr - tag_string),
                           tag_string, period * period_scale, rest);
        if(len < 0 || (size_t)len >= sizeof(scaled_tag)) {
            fprintf(stderr, "Error: tag string too long to scale its period!\n");
            return 1;
        }
        tag_string = scaled_tag;
        test_duration_secs *= period_scale;
    }

    int test_duration_ms = test_duration_secs * 1000;

    /* Allocate dynamic arrays */
    stats = calloc((size_t)num_tags, sizeof(*stats));
    if(!stats) {
        fprintf(stderr, "Error allocating stats array!\n");
        return 1;
    }

    if(compat_mutex_init(&stats_mutex) != 0) {
        fprintf(stderr, "Error initializing stats mutex!\n");
        free(stats);
        return 1;
    }

    fprintf(stderr, "Fairness Test\n");
    fprintf(stderr, "=============\n");
    fprintf(stderr, "Tags: %d\n", num_tags);
    fprintf(stderr, "Tag string: %s\n", tag_string);
    fprintf(stderr, "Test duration: %d seconds\n\n", test_duration_secs);

    /* Create all tags with the same tag string */
    fprintf(stderr, "Creating tags...\n");
    for(int i = 0; i < num_tags; i++) {
        char grouped[1024];
        const char *this_tag = tag_string;

        if(num_groups > 0) {
            int len = snprintf(grouped, sizeof(grouped), "%s&connection_group_id=%" PRId32, tag_string,
                               (int32_t)(i % num_groups) + 1);
            if(len < 0 || (size_t)len >= sizeof(grouped)) {
                fprintf(stderr, "Error: tag string too long to add connection_group_id!\n");
                cleanup_tags(stats, num_created);
                return 1;
            }
            this_tag = grouped;
        }

        /* create the tags async */
        int32_t tag_id = plc_tag_create_ex(this_tag, tag_callback, &stats[i], 0);
        if(tag_id < 0) {
            fprintf(stderr, "Failed to create tag %d: %s\n", i, plc_tag_decode_error(tag_id));
            cleanup_tags(stats, num_created);
            return 1;
        }

        /* initialize stats with tag ID - must be set AFTER tag creation */
        compat_atomic_store_int32(&stats[i].tag_id, tag_id);
        num_created++;

        if((i + 1) % 10 == 0) { fprintf(stderr, "  Created %d tags...\n", i + 1); }
    }

    /* Wait for all tags to be ready */
    fprintf(stderr, "\nWaiting for all tags to become ready...\n");
    int64_t tag_create_timeout = compat_time_ms() + TAG_CREATE_TIMEOUT_MS;
    int all_ready = 0;
    while(compat_time_ms() < tag_create_timeout) {
        all_ready = 1;
        for(int i = 0; i < num_tags; i++) {
            if(compat_atomic_load_int64(&stats[i].ready_time) == 0) {
                all_ready = 0;
                break;
            }
        }

        if(all_ready) { break; }

        compat_sleep_ms(100, NULL);
    }

    if(!all_ready) {
        fprintf(stderr, "Warning: Not all tags became ready before timeout!\n");
        for(int i = 0; i < num_tags; i++) {
            int32_t tag_id = compat_atomic_load_int32(&stats[i].tag_id);
            int status = plc_tag_status(tag_id);
            if(status != PLCTAG_STATUS_OK) { fprintf(stderr, "  Tag %d: %s\n", i, plc_tag_decode_error(status)); }
        }
    } else {
        fprintf(stderr, "All tags ready.\n");
    }

    fprintf(stderr, "\nRunning test for %d seconds...\n", test_duration_secs);
    /* Count from here: tags are created one after another, and a tag created earlier would otherwise have more reads. */
    compat_mutex_lock(&stats_mutex);
    for(int i = 0; i < num_tags; i++) {
        compat_atomic_store_int32(&stats[i].read_started_count, 0);
        compat_atomic_store_int32(&stats[i].read_completed_count, 0);
        compat_atomic_store_int32(&stats[i].read_failed_count, 0);
    }
    start_time = compat_time_ms();
    compat_mutex_unlock(&stats_mutex);

    /* Wait for test duration */
    compat_sleep_ms((uint32_t)test_duration_ms, NULL);

    end_time = compat_time_ms();
    int64_t actual_duration = end_time - start_time;

    /* stop debug output so that the statistics etc. are the last thing in the log. */
    plc_tag_set_debug_level(PLCTAG_DEBUG_NONE);

    fprintf(stderr, "Test complete. Actual duration: %" PRId64 "ms\n\n", (int64_t)actual_duration);

    /* make sure we flush the output*/
    fflush(stderr);

    /* Collect final statistics */
    fprintf(stderr, "Per-Tag Results:\n");
    fprintf(stderr, "----------------\n");

    int total_started = 0;
    int *read_counts = malloc((size_t)num_tags * sizeof(int));
    if(!read_counts) {
        fprintf(stderr, "Error allocating read_counts array!\n");
        cleanup_tags(stats, num_created);
        return 1;
    }

    for(int i = 0; i < num_tags; i++) {
        int32_t tag_id = compat_atomic_load_int32(&stats[i].tag_id);
        int32_t started = compat_atomic_load_int32(&stats[i].read_started_count);
        int32_t completed = compat_atomic_load_int32(&stats[i].read_completed_count);
        int32_t failed = compat_atomic_load_int32(&stats[i].read_failed_count);
        int64_t total_wait = compat_atomic_load_int64(&stats[i].total_wait_time);
        int64_t min_wait = compat_atomic_load_int64(&stats[i].min_wait_time);
        int64_t max_wait = compat_atomic_load_int64(&stats[i].max_wait_time);

        fprintf(stderr,
                "Tag %2d (ID=%d): started=%d, completed=%d, failed=%d, avg_wait=%" PRId64 "ms, min_wait=%" PRId64
                "ms, max_wait=%" PRId64 "ms\n",
                i, tag_id, started, completed, failed, completed > 1 ? (total_wait / (completed - 1)) : 0, min_wait, max_wait);

        read_counts[i] = completed;
        total_started += started;
    }

    /* Calculate and print fairness statistics */
    stats_summary_t summary;
    if(stats_calculate(read_counts, num_tags, &summary) != 0) {
        fprintf(stderr, "Error calculating statistics!\n");
        free(read_counts);
        cleanup_tags(stats, num_created);
        return 1;
    }

    fprintf(stderr, "\nTotal started: %d\n", total_started);
    stats_print_summary(stderr, &summary);
    stats_print_histogram(stderr, read_counts, num_tags, 0, 40);

    /* Assess fairness and set return code.  The gate is within one connection, so with
       several connections only the per-connection check below fails the test. */
    if(stats_assess_fairness(&summary, stderr, num_groups <= 1) != 0) { rc = PLCTAG_ERR_BAD_STATUS; }

    /* Each connection's tags must be fair among themselves too. */
    for(int32_t g = 0; g < num_groups && num_groups > 1; g++) {
        int *group_counts = malloc((size_t)num_tags * sizeof(int));
        int group_size = 0;
        stats_summary_t group_summary;

        if(!group_counts) {
            rc = PLCTAG_ERR_NO_MEM;
            break;
        }

        for(int i = g; i < num_tags; i += num_groups) { group_counts[group_size++] = read_counts[i]; }

        fprintf(stderr, "\nConnection %" PRId32 " (%d tags):\n", g + 1, group_size);
        if(group_size > 1 && stats_calculate(group_counts, group_size, &group_summary) == 0) {
            if(stats_assess_fairness(&group_summary, stderr, 1) != 0) { rc = PLCTAG_ERR_BAD_STATUS; }
        }

        free(group_counts);
    }

    free(read_counts);

    /* Cleanup */
    fprintf(stderr, "\nCleaning up...\n");
    cleanup_tags(stats, num_created);

    fprintf(stderr, "Done.\n");

    fflush(stderr);

    return (rc == PLCTAG_STATUS_OK) ? 0 : 1;
}
