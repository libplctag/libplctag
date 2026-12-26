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
 * Issue #697: a PLC that refuses a request with a well-formed CIP error must have that error
 * reach the tag, once.
 *
 * The server refuses the first request it gets with Unconnected_Send status 0x08 (service not
 * supported), as OpENer does.  Two cases:
 *
 *   - a raw tag's request goes out bare by default, as before 2.7.3, and the refusal is its reply.
 *   - two raw tags with allow_packing=1, packed in one Multiple Service Packet: the refusal of
 *     the whole packet is each tag's error.
 *
 * In both the library must neither send the request again nor drop the connection: the server
 * sees nothing more after its reply.
 *
 * POSIX sockets, so the unit test CMakeLists.txt leaves this test out on Windows.
 */

#include "mini_mock.h"

#include <arpa/inet.h>
#include <errno.h>
#include <libplctag/lib/libplctag.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdbool.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define EIP_HEADER_SIZE (24)
#define EIP_REGISTER_SESSION (0x0065)
#define EIP_SEND_RR_DATA (0x006F)

/* the embedded request of an Unconnected_Send starts here: CPF items, then 52 02 20 06 24 01 tt tt ss ss. */
#define UCS_EMBEDDED_OFFSET (50)
#define CIP_MULTI_SERVICE (0x0A)

/* hold the registration reply so that every write is queued before the first batch is taken. */
#define REGISTER_DELAY_NS (500L * 1000L * 1000L)

#define WRITE_TIMEOUT_MS (3000)

/* the request the raw tags send: Get_Attribute_Single, Identity instance 1, attribute 0x63. */
static const uint8_t RAW_REQUEST[] = {0x0e, 0x03, 0x20, 0x01, 0x24, 0x01, 0x30, 0x63};

/* the CIP reply the server sends: Unconnected_Send, status 0x08. */
static const uint8_t REFUSAL[] = {0xd2, 0x00, 0x08, 0x00};

/* what the client did after the refusal. */
typedef enum {
    AFTER_NONE = 0, /* the exchange never got that far. */
    AFTER_QUIET,    /* sent nothing and kept the connection: what we want. */
    AFTER_SENT,     /* sent the request again, or unregistered to retry it. */
    AFTER_CLOSED,   /* dropped the connection. */
} after_t;

typedef struct {
    int listen_fd;
    int port;
    uint8_t embedded_service; /* first byte of the request inside the Unconnected_Send. */
    int packed_count;         /* request count of a Multiple Service Packet, else 0. */
    after_t after;
} server_state_t;


static void put_u16(uint8_t *buf, uint16_t val) {
    buf[0] = (uint8_t)(val & 0xFF);
    buf[1] = (uint8_t)((val >> 8) & 0xFF);
}


static uint16_t get_u16(const uint8_t *buf) { return (uint16_t)((uint16_t)buf[0] | (uint16_t)((uint16_t)buf[1] << 8)); }


static int read_exactly(int fd, uint8_t *buf, int count) {
    int total = 0;

    while(total < count) {
        ssize_t rc = read(fd, buf + total, (size_t)(count - total));

        if(rc <= 0) { return total; }

        total += (int)rc;
    }

    return total;
}


/* read one whole encapsulated packet into buf.  Returns the total size, or zero at EOF. */
static int read_packet(int fd, uint8_t *buf, int capacity) {
    int payload_size = 0;

    if(read_exactly(fd, buf, EIP_HEADER_SIZE) != EIP_HEADER_SIZE) { return 0; }

    payload_size = (int)get_u16(buf + 2);

    if(payload_size > capacity - EIP_HEADER_SIZE) { return 0; }

    if(read_exactly(fd, buf + EIP_HEADER_SIZE, payload_size) != payload_size) { return 0; }

    return EIP_HEADER_SIZE + payload_size;
}


static void set_read_timeout(int fd, int seconds) {
    struct timeval timeout;

    timeout.tv_sec = seconds;
    timeout.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
}


static void *server_thread(void *arg) {
    server_state_t *state = (server_state_t *)arg;
    uint8_t request[2048];
    uint8_t reply[128];
    int conn_fd = -1;
    int size = 0;

    conn_fd = accept(state->listen_fd, NULL, NULL);
    if(conn_fd < 0) { return NULL; }

    set_read_timeout(conn_fd, 5);

    /* register the session, honestly, but late. */
    size = read_packet(conn_fd, request, (int)sizeof(request));
    if(size == 0 || get_u16(request) != EIP_REGISTER_SESSION) {
        close(conn_fd);
        return NULL;
    }

    struct timespec delay = {0, REGISTER_DELAY_NS};
    nanosleep(&delay, NULL);

    memset(reply, 0, sizeof(reply));
    put_u16(reply + 0, EIP_REGISTER_SESSION);
    put_u16(reply + 2, 4);
    put_u16(reply + 4, 0x5678);          /* session handle. */
    memcpy(reply + 12, request + 12, 8); /* sender context. */
    put_u16(reply + 24, 1);              /* protocol version. */

    if(write(conn_fd, reply, EIP_HEADER_SIZE + 4) != (ssize_t)(EIP_HEADER_SIZE + 4)) {
        close(conn_fd);
        return NULL;
    }

    /* the request: note how it was sent, then refuse it. */
    size = read_packet(conn_fd, request, (int)sizeof(request));
    if(size <= UCS_EMBEDDED_OFFSET + 8 || get_u16(request) != EIP_SEND_RR_DATA) {
        close(conn_fd);
        return NULL;
    }

    state->embedded_service = request[UCS_EMBEDDED_OFFSET];
    if(state->embedded_service == CIP_MULTI_SERVICE) { state->packed_count = (int)get_u16(request + UCS_EMBEDDED_OFFSET + 6); }

    memset(reply, 0, sizeof(reply));
    put_u16(reply + 0, EIP_SEND_RR_DATA);
    put_u16(reply + 2, 16 + (uint16_t)sizeof(REFUSAL));
    memcpy(reply + 4, request + 4, 4);   /* session handle. */
    memcpy(reply + 12, request + 12, 8); /* sender context. */
    put_u16(reply + 30, 2);              /* CPF item count: null address, then unconnected data. */
    put_u16(reply + 36, 0x00B2);
    put_u16(reply + 38, (uint16_t)sizeof(REFUSAL));
    memcpy(reply + 40, REFUSAL, sizeof(REFUSAL));

    if(write(conn_fd, reply, 40 + sizeof(REFUSAL)) != (ssize_t)(40 + sizeof(REFUSAL))) {
        close(conn_fd);
        return NULL;
    }

    /* after the refusal the client has nothing more to send. */
    set_read_timeout(conn_fd, 1);
    {
        ssize_t rc = read(conn_fd, request, sizeof(request));

        if(rc > 0) {
            state->after = AFTER_SENT;
        } else if(rc < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            state->after = AFTER_QUIET;
        } else {
            state->after = AFTER_CLOSED;
        }
    }

    close(conn_fd);

    return NULL;
}


static int start_server(server_state_t *state, pthread_t *thread) {
    struct sockaddr_in addr;
    socklen_t addr_len = sizeof(addr);
    int enable = 1;

    memset(state, 0, sizeof(*state));

    state->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if(state->listen_fd < 0) { return -1; }

    setsockopt(state->listen_fd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    if(bind(state->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(state->listen_fd, 1) < 0
       || getsockname(state->listen_fd, (struct sockaddr *)&addr, &addr_len) < 0) {
        close(state->listen_fd);
        return -1;
    }

    state->port = (int)ntohs(addr.sin_port);

    if(pthread_create(thread, NULL, server_thread, state) != 0) {
        close(state->listen_fd);
        return -1;
    }

    return 0;
}


/* a raw tag holding RAW_REQUEST.  extra is appended to the attributes. */
static int32_t make_raw_tag(int port, const char *extra) {
    char attribs[256];
    int32_t id = 0;

    // NOLINTNEXTLINE
    snprintf(attribs, sizeof(attribs),
             "protocol=ab-eip&gateway=127.0.0.1:%d&plc=ControlLogix&path=1,0&name=@raw&use_connected_msg=0%s", port, extra);

    id = plc_tag_create(attribs, 0);
    if(id < 0) { return id; }

    if(plc_tag_set_size(id, (int)sizeof(RAW_REQUEST)) < 0
       || plc_tag_set_raw_bytes(id, 0, (uint8_t *)RAW_REQUEST, (int)sizeof(RAW_REQUEST)) != PLCTAG_STATUS_OK) {
        plc_tag_destroy(id);
        return PLCTAG_ERR_CREATE;
    }

    return id;
}


/* start a write on each tag at once and wait for all of them to finish. */
static void write_all(int32_t *ids, int count, int *results) {
    for(int i = 0; i < count; i++) {
        results[i] = plc_tag_write(ids[i], 0);
        if(results[i] != PLCTAG_STATUS_PENDING) { return; }
    }

    for(int waited_ms = 0; waited_ms < WRITE_TIMEOUT_MS; waited_ms += 10) {
        bool pending = false;

        for(int i = 0; i < count; i++) {
            if(results[i] == PLCTAG_STATUS_PENDING) { results[i] = plc_tag_status(ids[i]); }
            if(results[i] == PLCTAG_STATUS_PENDING) { pending = true; }
        }

        if(!pending) { return; }

        struct timespec poll_wait = {0, 10L * 1000L * 1000L};
        nanosleep(&poll_wait, NULL);
    }

    for(int i = 0; i < count; i++) {
        if(results[i] == PLCTAG_STATUS_PENDING) { results[i] = PLCTAG_ERR_TIMEOUT; }
    }
}


/* by default a raw tag's request goes bare, and the refusal is its reply. */
static void test_raw_request_bare(void **unused) {
    server_state_t state;
    pthread_t thread;
    int32_t id = 0;
    int result = 0;
    uint8_t data[sizeof(REFUSAL)] = {0};

    (void)unused;

    assert_int_equal(start_server(&state, &thread), 0);

    id = make_raw_tag(state.port, "");
    assert_true(id > 0);

    write_all(&id, 1, &result);

    assert_int_equal(result, PLCTAG_STATUS_OK);
    assert_int_equal(plc_tag_get_size(id), (int)sizeof(REFUSAL));
    assert_int_equal(plc_tag_get_raw_bytes(id, 0, data, (int)sizeof(data)), PLCTAG_STATUS_OK);
    assert_int_equal(memcmp(data, REFUSAL, sizeof(REFUSAL)), 0);

    pthread_join(thread, NULL);
    close(state.listen_fd);
    plc_tag_destroy(id);

    assert_int_equal(state.embedded_service, RAW_REQUEST[0]);
    assert_int_equal(state.after, AFTER_QUIET);
}


/* a refused Multiple Service Packet fails each of its requests, once. */
static void test_refused_packet_fails_each_request(void **unused) {
    server_state_t state;
    pthread_t thread;
    int32_t ids[2] = {0};
    int results[2] = {0};

    (void)unused;

    assert_int_equal(start_server(&state, &thread), 0);

    ids[0] = make_raw_tag(state.port, "&allow_packing=1");
    ids[1] = make_raw_tag(state.port, "&allow_packing=1");
    assert_true(ids[0] > 0 && ids[1] > 0);

    write_all(ids, 2, results);

    assert_int_equal(results[0], PLCTAG_ERR_UNSUPPORTED);
    assert_int_equal(results[1], PLCTAG_ERR_UNSUPPORTED);

    pthread_join(thread, NULL);
    close(state.listen_fd);
    plc_tag_destroy(ids[0]);
    plc_tag_destroy(ids[1]);

    assert_int_equal(state.embedded_service, CIP_MULTI_SERVICE);
    assert_int_equal(state.packed_count, 2);
    assert_int_equal(state.after, AFTER_QUIET);
}


int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_raw_request_bare),
        cmocka_unit_test(test_refused_packet_fails_each_request),
    };

    int rc = cmocka_run_group_tests(tests, NULL, NULL);

    plc_tag_shutdown();

    return rc;
}
