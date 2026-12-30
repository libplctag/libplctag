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
 * A PLC must not be able to keep the library busy at the Forward Open.  A fake PLC registers the session and then
 * refuses every Forward Open with a reason to ask again, or sends connected frames instead of an answer.  The library
 * must give up after ten, close the connection, and wait before it connects again.  Only a connection that opens starts
 * the count over: dropping the TCP connection does not.
 *
 * Uses POSIX sockets, so CMakeLists.txt leaves it out on Windows.
 */

#include "mini_mock.h"

#include <arpa/inet.h>
#include <libplctag/lib/libplctag.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define EIP_HEADER_SIZE (24)
#define EIP_REGISTER_SESSION (0x65)
#define EIP_CONNECTED_SEND (0x70)
#define FORWARD_OPEN_EX (0x5B)

/* where the CIP request starts in a SendRRData packet, and the T->O connection size in each Forward Open. */
#define CIP_OFFSET (40)
#define PLAIN_SIZE_OFFSET (CIP_OFFSET + 6 + 32)
#define LARGE_SIZE_OFFSET (CIP_OFFSET + 6 + 34)

#define MAX_TRIES (10)
#define MAX_FRAMES (10)
#define CREATE_TIMEOUT_MS (500)
#define REFUSALS_BEFORE_DROP (4)
#define DROP_CONNECTIONS (3)

typedef enum { CHANGE_OFFER, BOUNCE_OFFER, DUPLICATE_ID, DUPLICATE_THEN_OFFER, DROP } behavior_t;

typedef struct {
    int listen_fd;
    behavior_t behavior;
    int32_t forward_opens; /* on the last connection served */
    int32_t frames;        /* connected frames to send ahead of each refusal */
} fake_plc_t;

static uint16_t get_u16(const uint8_t *buf);
static void put_u16(uint8_t *buf, uint16_t value);
static bool read_packet(int fd, uint8_t *buf, size_t capacity);
static bool send_refusal(int fd, uint8_t *request, bool duplicate, bool bounce);
static void serve(fake_plc_t *plc, bool last);
static void *fake_plc(void *arg);
static int32_t run(behavior_t behavior, int32_t frames);
static void test_changing_offer(void **state);
static void test_bouncing_offer(void **state);
static void test_duplicate_id(void **state);
static void test_duplicate_then_offer(void **state);
static void test_drop(void **state);
static void test_flood(void **state);



uint16_t get_u16(const uint8_t *buf) { return (uint16_t)(buf[0] | (buf[1] << 8)); }


void put_u16(uint8_t *buf, uint16_t value) {
    buf[0] = (uint8_t)(value & 0xFF);
    buf[1] = (uint8_t)(value >> 8);
}


bool read_packet(int fd, uint8_t *buf, size_t capacity) {
    size_t want = EIP_HEADER_SIZE;

    for(size_t have = 0; have < want;) {
        ssize_t rc = read(fd, buf + have, want - have);

        if(rc <= 0) { return false; }

        have += (size_t)rc;
        if(have == EIP_HEADER_SIZE) { want = EIP_HEADER_SIZE + (size_t)get_u16(buf + 2); }
        if(want > capacity) { return false; }
    }

    return true;
}


/* status 0x01, and a duplicate connection ID (0x0100) or a bad size (0x0109) with an offer: one byte less than asked
 * for or, to bounce, 500 bytes and then 504 when asked for 500. */
bool send_refusal(int fd, uint8_t *request, bool duplicate, bool bounce) {
    uint8_t reply[CIP_OFFSET + 8] = {0};
    bool large = (request[CIP_OFFSET] == FORWARD_OPEN_EX);
    uint16_t size = (uint16_t)(get_u16(request + (large ? LARGE_SIZE_OFFSET : PLAIN_SIZE_OFFSET)) & (large ? 0x0FFF : 0x01FF));
    uint16_t reply_size = duplicate ? 6 : 8;

    /* the header, the CPF items and the sender context come from the request. */
    memcpy(reply, request, CIP_OFFSET);
    put_u16(reply + 2, (uint16_t)(CIP_OFFSET - EIP_HEADER_SIZE + reply_size));
    put_u16(reply + CIP_OFFSET - 2, reply_size);
    reply[CIP_OFFSET] = (uint8_t)(request[CIP_OFFSET] | 0x80);
    reply[CIP_OFFSET + 2] = 0x01;
    reply[CIP_OFFSET + 3] = duplicate ? 1 : 2;
    put_u16(reply + CIP_OFFSET + 4, duplicate ? 0x0100 : 0x0109);
    put_u16(reply + CIP_OFFSET + 6, bounce ? ((size == 500) ? 504 : 500) : (uint16_t)(size - 1));

    return write(fd, reply, (size_t)(CIP_OFFSET + reply_size)) == (ssize_t)(CIP_OFFSET + reply_size);
}


/* serves one connection, until the library closes it. */
void serve(fake_plc_t *plc, bool last) {
    uint8_t packet[2048] = {0};
    int fd = accept(plc->listen_fd, NULL, NULL);
    struct timeval timeout = {.tv_sec = 5};

    if(fd < 0) { return; }

    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    /* the next connect is refused, so everything counted belongs to this one. */
    if(last) { close(plc->listen_fd); }

    plc->forward_opens = 0;

    if(read_packet(fd, packet, sizeof(packet)) && get_u16(packet) == EIP_REGISTER_SESSION) {
        packet[4] = 0x42; /* the session handle */

        if(write(fd, packet, EIP_HEADER_SIZE + 4) == EIP_HEADER_SIZE + 4) {
            while(read_packet(fd, packet, sizeof(packet)) && get_u16(packet) != 0x66) {
                plc->forward_opens++;

                if(!last && plc->forward_opens > REFUSALS_BEFORE_DROP) { break; }

                for(int32_t i = 0; i < plc->frames; i++) {
                    uint8_t frame[EIP_HEADER_SIZE] = {EIP_CONNECTED_SEND, 0, 0, 0, 0x42};

                    if(write(fd, frame, sizeof(frame)) != (ssize_t)sizeof(frame)) { break; }
                }

                if(!send_refusal(fd, packet,
                                        plc->behavior == DUPLICATE_ID || plc->behavior == DROP
                                            || (plc->behavior == DUPLICATE_THEN_OFFER && plc->forward_opens < MAX_TRIES - 1),
                                        plc->behavior == BOUNCE_OFFER)) {
                    break;
                }
            }
        }
    }

    close(fd);
}


void *fake_plc(void *arg) {
    fake_plc_t *plc = (fake_plc_t *)arg;

    for(int32_t i = (plc->behavior == DROP) ? DROP_CONNECTIONS : 1; i > 0; i--) { serve(plc, i == 1); }

    return NULL;
}


/* returns the Forward Opens the library sent on the last connection. */
int32_t run(behavior_t behavior, int32_t frames) {
    fake_plc_t plc = {.behavior = behavior, .frames = frames};
    struct sockaddr_in addr = {.sin_family = AF_INET};
    socklen_t addr_len = sizeof(addr);
    pthread_t thread;
    char tag_string[256] = {0};
    int32_t tag = 0;

    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    plc.listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert_true(plc.listen_fd >= 0);
    assert_int_equal(bind(plc.listen_fd, (struct sockaddr *)&addr, sizeof(addr)), 0);
    assert_int_equal(listen(plc.listen_fd, 1), 0);
    assert_int_equal(getsockname(plc.listen_fd, (struct sockaddr *)&addr, &addr_len), 0);
    assert_int_equal(pthread_create(&thread, NULL, fake_plc, &plc), 0);

    // NOLINTNEXTLINE
    snprintf(tag_string, sizeof(tag_string), "protocol=ab-eip&gateway=127.0.0.1:%d&path=1,0&plc=ControlLogix&name=X%s",
             (int)ntohs(addr.sin_port), (behavior == BOUNCE_OFFER) ? "&conn_max_buffer_size=504" : "");
    tag = plc_tag_create(tag_string, CREATE_TIMEOUT_MS);
    assert_true(tag < 0);

    plc_tag_shutdown();
    pthread_join(thread, NULL);

    return plc.forward_opens;
}


/* 4000 bytes, the offer of 3999, and then the library's own smaller sizes: 1900, 504 and 500. */
void test_changing_offer(void **state) {
    (void)state;
    assert_int_equal(run(CHANGE_OFFER, 0), 5);
}


/* asks for 504, is offered 500, asks for 500, is offered 504: a size at or above a refused one is not tried again. */
void test_bouncing_offer(void **state) {
    (void)state;
    assert_int_equal(run(BOUNCE_OFFER, 0), 2);
}


void test_duplicate_id(void **state) {
    (void)state;
    assert_int_equal(run(DUPLICATE_ID, 0), MAX_TRIES);
}


/* one limit for all the reasons to ask again. */
void test_duplicate_then_offer(void **state) {
    (void)state;
    assert_int_equal(run(DUPLICATE_THEN_OFFER, 0), MAX_TRIES);
}


/* what is left of the tries after the refusals on the connections before. */
void test_drop(void **state) {
    (void)state;
    assert_int_equal(run(DROP, 0), MAX_TRIES - ((DROP_CONNECTIONS - 1) * REFUSALS_BEFORE_DROP));
}


/* ten connected frames ahead of the answer are read past; at the eleventh the library hangs up without reading on. */
void test_flood(void **state) {
    (void)state;
    assert_int_equal(run(DUPLICATE_ID, MAX_FRAMES), MAX_TRIES);
    assert_int_equal(run(DUPLICATE_ID, MAX_FRAMES + 1), 1);
}


int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_changing_offer),
        cmocka_unit_test(test_bouncing_offer),
        cmocka_unit_test(test_duplicate_id),
        cmocka_unit_test(test_duplicate_then_offer),
        cmocka_unit_test(test_drop),
        cmocka_unit_test(test_flood),
    };

    /* the library closes the connection while the flood is still being written. */
    (void)signal(SIGPIPE, SIG_IGN);

    return cmocka_run_group_tests(tests, NULL, NULL);
}
