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
 * What becomes of a write when its connection fails.
 *
 * A proxy in this program sits between the library and a running ab_server or modbus_server.  It passes requests on,
 * counts the writes that reach the server, and breaks connections on purpose:
 *
 *   - the reply to a write is lost: the server did the write, so plc_tag_write() ends with PLCTAG_ERR_BAD_CONNECTION
 *     and the write is not sent again.
 *   - an automatic write is sent again until it is answered.
 *   - a write that never got across is sent again, arrives once and ends with PLCTAG_STATUS_OK.
 *   - a read packed with a write whose reply is lost is sent again, and the write is not.
 *   - a packet that the PLC refuses ends its requests with the error, and automatic reads go on.
 *   - an orderly close still sends the Forward Close and the Unregister Session.
 *
 * Usage: test_write_once <port> <logix|plc5|slc|lgxpccc|modbus>, against an already running server.
 */

#ifdef _WIN32
#    include <winsock2.h>
#    include <ws2tcpip.h>
#else
#    include <arpa/inet.h>
#    include <netinet/in.h>
#    include <signal.h>
#    include <sys/ioctl.h>
#    include <sys/select.h>
#    include <sys/socket.h>
#    include <unistd.h>
#endif

#include "compat_utils.h"
#include <libplctag/lib/libplctag.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
typedef SOCKET sock_t;
typedef int io_len_t;
typedef u_long io_count_t;
#    define sock_close closesocket
#    define sock_ioctl ioctlsocket
#else
typedef int sock_t;
typedef size_t io_len_t;
typedef int io_count_t;
#    define INVALID_SOCKET (-1)
#    define sock_close close
#    define sock_ioctl ioctl
#endif

#define TIMEOUT_MS (10000)
#define MAX_TAG_SIZE (16384)
#define FRAME_MAX (8192)
#define PATTERN_MAX (16)
/* together more than the 3072 bytes that Windows takes in with the proxy's small receive buffer. */
#define MANY_TAGS (16)
#define HOLD_MS (400)
/* longer than the library waits for a CIP reply. */
#define STALL_MS (3000)
/* a system can hold an acknowledgement back for up to 200 ms.  A reset before it goes out looks like a lost request. */
#define ACK_MS (300)

#define GOODBYE_FORWARD_CLOSE (1)
#define GOODBYE_UNREGISTER (2)

#define CHECK(cond, ...)                                     \
    do {                                                     \
        if(!(cond)) {                                        \
            fprintf(stderr, "FAIL line %d: ", __LINE__);     \
            fprintf(stderr, __VA_ARGS__);                    \
            fprintf(stderr, "\n");                           \
            failures++;                                      \
        }                                                    \
    } while(0)

typedef enum {
    FAULT_NONE = 0,
    FAULT_DROP_CLOSE,  /* pass the write on, then close instead of returning the reply. */
    FAULT_DROP_RESET,  /* the same, with a reset. */
    FAULT_DROP_SILENT, /* the same, and keep the connection. */
    FAULT_STALL_RESET, /* stop reading, then reset the connection. */
    FAULT_STALL_RESUME /* stop reading until the library has given up, then read on. */
} fault_t;

typedef struct {
    compat_thread_t thread;
    sock_t listener;
    uint16_t port;
    bool modbus;
    size_t pattern_size;
    uint8_t pattern[PATTERN_MAX]; /* a request that holds these bytes is the write. */
    compat_atomic_int32_t stop;
    compat_atomic_int32_t fault;
    compat_atomic_int32_t faults_left;
    compat_atomic_int32_t hold;      /* answer the next request late */
    compat_atomic_int32_t refuse;    /* refuse packets with several requests */
    compat_atomic_int32_t writes;    /* writes passed to the server */
    compat_atomic_int32_t packed;    /* those in one packet with a request for tag RdTag */
    compat_atomic_int32_t goodbyes;  /* GOODBYE_* seen */
    compat_atomic_int32_t got_whole; /* a stall did not hold the request back: this system buffers all of it. */
} proxy_t;

typedef struct {
    const char *name;
    const char *attribs;  /* without the gateway and the tag name */
    const char *tag;      /* more than one request if the protocol splits writes */
    const char *one_request_tag;
    int32_t goodbyes;
    bool packs;
} family_t;

static uint16_t server_port = 0;
static int32_t failures = 0;

/* the last four bytes of a tag, so that it is the last request of a split write that has them. */
static const uint8_t MAGIC[4] = {0x5A, 0xC3, 0xF0, 0x1D};


static sock_t connect_to(uint16_t port) {
    struct sockaddr_in addr;
    sock_t sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

    if(sock == INVALID_SOCKET) { return INVALID_SOCKET; }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if(connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        sock_close(sock);
        return INVALID_SOCKET;
    }

    return sock;
}


static bool send_all(sock_t sock, const uint8_t *data, size_t len) {
    while(len > 0) {
        int32_t rc = (int32_t)send(sock, (const char *)data, (io_len_t)len, 0);

        if(rc <= 0) { return false; }

        data += rc;
        len -= (size_t)rc;
    }

    return true;
}


/* false when the connection ends or the proxy is to stop. */
static bool wait_readable(proxy_t *proxy, sock_t sock) {
    while(!compat_atomic_load_int32(&proxy->stop)) {
        struct timeval wait = {0, 50000};
        fd_set fds;

        FD_ZERO(&fds);
        FD_SET(sock, &fds);

        if(select((int)sock + 1, &fds, NULL, NULL, &wait) > 0) { return true; }
    }

    return false;
}


static bool read_exact(proxy_t *proxy, sock_t sock, uint8_t *buf, size_t len) {
    while(len > 0) {
        int32_t rc = 0;

        if(!wait_readable(proxy, sock)) { return false; }

        rc = (int32_t)recv(sock, (char *)buf, (io_len_t)len, 0);
        if(rc <= 0) { return false; }

        buf += rc;
        len -= (size_t)rc;
    }

    return true;
}


static size_t header_size(proxy_t *proxy) { return proxy->modbus ? 6 : 24; }

static size_t frame_size(proxy_t *proxy, const uint8_t *header) {
    return proxy->modbus ? (size_t)(6 + header[4] * 256 + header[5]) : (size_t)(24 + header[2] + header[3] * 256);
}


/* one EtherNet/IP or Modbus packet; 0 when the connection ended. */
static size_t read_frame(proxy_t *proxy, sock_t sock, uint8_t *buf) {
    size_t size = 0;

    if(!read_exact(proxy, sock, buf, header_size(proxy))) { return 0; }

    size = frame_size(proxy, buf);

    if(size > FRAME_MAX || !read_exact(proxy, sock, buf + header_size(proxy), size - header_size(proxy))) { return 0; }

    return size;
}


static bool contains(const uint8_t *data, size_t size, const uint8_t *pattern, size_t pattern_size) {
    for(size_t i = 0; i + pattern_size <= size; i++) {
        if(memcmp(data + i, pattern, pattern_size) == 0) { return true; }
    }

    return false;
}


static void reset_on_close(sock_t sock) {
    struct linger linger;

    linger.l_onoff = 1;
    linger.l_linger = 0;
    setsockopt(sock, SOL_SOCKET, SO_LINGER, (const char *)&linger, sizeof(linger));
}


/* one fault is used up; false if there is none left. */
static bool take_fault(proxy_t *proxy) {
    if(compat_atomic_load_int32(&proxy->faults_left) <= 0) { return false; }

    compat_atomic_add_int32(&proxy->faults_left, -1);

    return true;
}


/* something has arrived and is left unread.  Is all of it here?  Returns false to end the connection. */
static bool stall(proxy_t *proxy, sock_t client, fault_t fault) {
    uint8_t header[24] = {0};
    io_count_t waiting = 0;

    compat_sleep_ms(200, NULL);

    /* Windows peeks at the first packet only, so that cannot give the count. */
    recv(client, (char *)header, (io_len_t)header_size(proxy), MSG_PEEK);
    sock_ioctl(client, FIONREAD, &waiting);

    /* Modbus sends several requests: the last one must not have got across. */
    if((size_t)waiting >= (proxy->modbus ? MANY_TAGS : 1) * frame_size(proxy, header)) {
        compat_atomic_store_int32(&proxy->got_whole, 1);
    }

    if(fault == FAULT_STALL_RESET) {
        reset_on_close(client);
        return false;
    }

    compat_sleep_ms(STALL_MS, NULL);

    return true;
}


/* turn the reply to a Multiple Service Packet into the error "service not supported".  Returns the new size. */
static size_t refuse_packed(uint8_t *reply, size_t size) {
    const size_t cip = 46; /* connected: EIP header, CPF with the connection ID, sequence number */

    if(reply[0] != 0x70 || size < cip + 4 || reply[cip] != 0x8A) { return size; }

    reply[cip + 2] = 0x08;
    reply[cip + 3] = 0;
    reply[2] = (uint8_t)(cip + 4 - 24);
    reply[3] = 0;
    reply[42] = 2 + 4; /* the CPF item: sequence number and the error */
    reply[43] = 0;

    return cip + 4;
}


/* serve one connection.  The library has one request in flight, or waits for the replies in order. */
static void serve(proxy_t *proxy, sock_t client) {
    static const uint8_t forward_close[] = {0x4E, 0x02, 0x20, 0x06, 0x24, 0x01};
    uint8_t buf[FRAME_MAX];
    size_t size = 0;
    sock_t server = connect_to(server_port);

    while(server != INVALID_SOCKET && wait_readable(proxy, client)) {
        fault_t fault = (fault_t)compat_atomic_load_int32(&proxy->fault);
        bool hold = false;
        bool is_write = false;

        if((fault == FAULT_STALL_RESET || fault == FAULT_STALL_RESUME) && take_fault(proxy)) {
            if(!stall(proxy, client, fault)) { break; }
        }

        if((size = read_frame(proxy, client, buf)) == 0) { break; }

        hold = (compat_atomic_load_int32(&proxy->hold) != 0);
        is_write = contains(buf, size, proxy->pattern, proxy->pattern_size);

        if(is_write) {
            if(contains(buf, size, (const uint8_t *)"RdTag", 5)) { compat_atomic_add_int32(&proxy->packed, 1); }
            compat_atomic_add_int32(&proxy->writes, 1);
        }

        if(!proxy->modbus && contains(buf, size, forward_close, sizeof(forward_close))) {
            compat_atomic_store_int32(&proxy->goodbyes,
                                      compat_atomic_load_int32(&proxy->goodbyes) | GOODBYE_FORWARD_CLOSE);
        }

        if(!send_all(server, buf, size)) { break; }

        /* Unregister Session has no reply. */
        if(!proxy->modbus && buf[0] == 0x66) {
            compat_atomic_store_int32(&proxy->goodbyes, compat_atomic_load_int32(&proxy->goodbyes) | GOODBYE_UNREGISTER);
            break;
        }

        if((size = read_frame(proxy, server, buf)) == 0) { break; }

        if(hold) {
            compat_atomic_store_int32(&proxy->hold, 0);
            compat_sleep_ms(HOLD_MS, NULL);
        }

        if(is_write && fault >= FAULT_DROP_CLOSE && fault <= FAULT_DROP_SILENT && take_fault(proxy)) {
            if(fault == FAULT_DROP_SILENT) { continue; }
            if(fault == FAULT_DROP_RESET) {
                compat_sleep_ms(ACK_MS, NULL);
                reset_on_close(client);
            }
            break;
        }

        if(compat_atomic_load_int32(&proxy->refuse)) { size = refuse_packed(buf, size); }

        if(!send_all(client, buf, size)) { break; }
    }

    if(server != INVALID_SOCKET) { sock_close(server); }
    sock_close(client);
}


static void *proxy_main(void *arg) {
    proxy_t *proxy = (proxy_t *)arg;

    while(wait_readable(proxy, proxy->listener)) {
        sock_t client = accept(proxy->listener, NULL, NULL);

        if(client != INVALID_SOCKET) { serve(proxy, client); }
    }

    return NULL;
}


static void proxy_start(proxy_t *proxy, const family_t *family, const uint8_t *pattern, size_t pattern_size) {
    struct sockaddr_in addr;
    socklen_t addr_size = sizeof(addr);
    int receive_size = 1024; /* small, so that a request can get stuck.  macOS takes all of it in anyway. */

    memset(proxy, 0, sizeof(*proxy));
    proxy->modbus = (strcmp(family->name, "modbus") == 0);
    proxy->pattern_size = pattern_size;
    memcpy(proxy->pattern, pattern, pattern_size);

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    proxy->listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    setsockopt(proxy->listener, SOL_SOCKET, SO_RCVBUF, (const char *)&receive_size, sizeof(receive_size));

    if(proxy->listener == INVALID_SOCKET || bind(proxy->listener, (struct sockaddr *)&addr, sizeof(addr)) != 0
       || listen(proxy->listener, 8) != 0 || getsockname(proxy->listener, (struct sockaddr *)&addr, &addr_size) != 0
       || compat_thread_create(&proxy->thread, proxy_main, proxy) != 0) {
        fprintf(stderr, "Unable to start the proxy!\n");
        exit(1);
    }

    proxy->port = ntohs(addr.sin_port);
}


static void arm(proxy_t *proxy, fault_t fault, int32_t count) {
    compat_atomic_store_int32(&proxy->fault, (int32_t)fault);
    compat_atomic_store_int32(&proxy->faults_left, count);
}


/* the library closes its connections in order, and then the proxy stops. */
static void finish(proxy_t *proxy, const family_t *family) {
    plc_tag_shutdown();
    compat_sleep_ms(100, NULL);

    CHECK(compat_atomic_load_int32(&proxy->goodbyes) == family->goodbyes, "the orderly close sent %d, expected %d",
          (int)compat_atomic_load_int32(&proxy->goodbyes), (int)family->goodbyes);

    compat_atomic_store_int32(&proxy->stop, 1);
    compat_thread_join(proxy->thread, NULL);
    sock_close(proxy->listener);
}


static int32_t create(proxy_t *proxy, const family_t *family, const char *tag, const char *more) {
    char attribs[512];
    int32_t id = 0;

    compat_snprintf(attribs, sizeof(attribs), "%s&gateway=127.0.0.1:%u&connection_retry_max_delay_ms=200&%s%s",
                    family->attribs, (unsigned int)proxy->port, tag, more);

    id = plc_tag_create(attribs, TIMEOUT_MS);
    if(id < 0) {
        fprintf(stderr, "FAIL: %s creating \"%s\"\n", plc_tag_decode_error(id), attribs);
        exit(1);
    }

    return id;
}


static void fill(int32_t tag, uint8_t value, bool magic) {
    uint8_t data[MAX_TAG_SIZE];
    int32_t size = plc_tag_get_size(tag);

    memset(data, value, sizeof(data));
    if(magic) { memcpy(data + size - sizeof(MAGIC), MAGIC, sizeof(MAGIC)); }

    CHECK(plc_tag_set_raw_bytes(tag, 0, data, size) == PLCTAG_STATUS_OK, "unable to set %d bytes", (int)size);
}


static bool is_filled(int32_t tag, uint8_t value, bool magic) {
    uint8_t data[MAX_TAG_SIZE];
    uint8_t expected[MAX_TAG_SIZE];
    int32_t size = plc_tag_get_size(tag);

    memset(expected, value, sizeof(expected));
    if(magic) { memcpy(expected + size - sizeof(MAGIC), MAGIC, sizeof(MAGIC)); }

    return plc_tag_get_raw_bytes(tag, 0, data, size) == PLCTAG_STATUS_OK && memcmp(data, expected, (size_t)size) == 0;
}


static int32_t wait_done(int32_t tag) {
    int64_t deadline = compat_time_ms() + TIMEOUT_MS;
    int32_t rc = PLCTAG_STATUS_PENDING;

    while((rc = plc_tag_status(tag)) == PLCTAG_STATUS_PENDING && compat_time_ms() < deadline) { compat_sleep_ms(5, NULL); }

    return rc;
}


static compat_atomic_int32_t completed_events;
static compat_atomic_int32_t completed_status;

static void on_event(int32_t tag, int event, int status) {
    (void)tag;

    if(event == PLCTAG_EVENT_WRITE_COMPLETED) {
        compat_atomic_add_int32(&completed_events, 1);
        compat_atomic_store_int32(&completed_status, status);
    }
}


/* the server does the write and its reply is lost. */
static void case_lost_reply(const family_t *family, fault_t fault, const char *what) {
    proxy_t proxy;
    int32_t tag = 0;
    int32_t rc = 0;

    printf("%s: %s\n", family->name, what);

    proxy_start(&proxy, family, MAGIC, sizeof(MAGIC));
    tag = create(&proxy, family, family->tag, "");
    compat_atomic_store_int32(&completed_events, 0);
    plc_tag_register_callback(tag, on_event);

    fill(tag, 0x11, false);
    CHECK((rc = plc_tag_write(tag, TIMEOUT_MS)) == PLCTAG_STATUS_OK, "first write: %s", plc_tag_decode_error(rc));

    arm(&proxy, fault, 3);
    fill(tag, 0x22, true);
    rc = plc_tag_write(tag, TIMEOUT_MS);
    CHECK(rc == PLCTAG_ERR_BAD_CONNECTION, "write with a lost reply: %s", plc_tag_decode_error(rc));
    CHECK(compat_atomic_load_int32(&proxy.writes) == 1, "the server got the write %d times",
          (int)compat_atomic_load_int32(&proxy.writes));
    CHECK(compat_atomic_load_int32(&completed_events) == 2 && compat_atomic_load_int32(&completed_status) == PLCTAG_ERR_BAD_CONNECTION,
          "%d WRITE_COMPLETED events, the last with %s", (int)compat_atomic_load_int32(&completed_events),
          plc_tag_decode_error(compat_atomic_load_int32(&completed_status)));
    arm(&proxy, FAULT_NONE, 0);

    /* a read shows that the server did the write, and the connection is back. */
    fill(tag, 0x00, false);
    CHECK((rc = plc_tag_read(tag, TIMEOUT_MS)) == PLCTAG_STATUS_OK, "read after the lost reply: %s", plc_tag_decode_error(rc));
    CHECK(is_filled(tag, 0x22, true), "the server does not have the data of the write");
    CHECK(compat_atomic_load_int32(&proxy.writes) == 1, "the server got the write %d times after the reconnect",
          (int)compat_atomic_load_int32(&proxy.writes));

    /* the next write sends the whole tag, not what was left of the last one. */
    fill(tag, 0x33, true);
    CHECK((rc = plc_tag_write(tag, TIMEOUT_MS)) == PLCTAG_STATUS_OK, "next write: %s", plc_tag_decode_error(rc));
    fill(tag, 0x00, false);
    CHECK((rc = plc_tag_read(tag, TIMEOUT_MS)) == PLCTAG_STATUS_OK, "last read: %s", plc_tag_decode_error(rc));
    CHECK(is_filled(tag, 0x33, true), "the next write did not send the whole tag");

    plc_tag_destroy(tag);
    finish(&proxy, family);
}


static void case_automatic_write(const family_t *family) {
    proxy_t proxy;
    int32_t tag = 0;
    int32_t rc = 0;
    int64_t deadline = 0;

    printf("%s: an automatic write is sent again\n", family->name);

    proxy_start(&proxy, family, MAGIC, sizeof(MAGIC));
    tag = create(&proxy, family, family->one_request_tag, "&auto_sync_write_ms=20");

    arm(&proxy, FAULT_DROP_CLOSE, 2);
    fill(tag, 0x44, true);

    deadline = compat_time_ms() + TIMEOUT_MS;
    while(compat_atomic_load_int32(&proxy.writes) < 3 && compat_time_ms() < deadline) { compat_sleep_ms(10, NULL); }
    compat_sleep_ms(300, NULL);

    rc = plc_tag_status(tag);
    CHECK(rc == PLCTAG_STATUS_OK, "automatic write: %s", plc_tag_decode_error(rc));
    CHECK(compat_atomic_load_int32(&proxy.writes) == 3, "the server got the automatic write %d times, expected 3",
          (int)compat_atomic_load_int32(&proxy.writes));

    plc_tag_destroy(tag);
    finish(&proxy, family);
}


/* the request does not get across, so it can be sent again.  Modbus requests are short: it takes several. */
static void case_not_received(const family_t *family, fault_t fault, const char *what) {
    proxy_t proxy;
    int32_t tags[MANY_TAGS] = {0};
    bool modbus = (strcmp(family->name, "modbus") == 0);
    size_t count = modbus ? MANY_TAGS : 1;
    int32_t expected_writes = (int32_t)count;
    bool got_whole = false;

    printf("%s: %s\n", family->name, what);

    proxy_start(&proxy, family, MAGIC, sizeof(MAGIC));

    for(size_t i = 0; i < count; i++) {
        char name[64];

        compat_snprintf(name, sizeof(name), "name=hr%u&elem_count=120&max_requests_in_flight=%u", (unsigned int)(i * 50),
                        (unsigned int)count);
        tags[i] = create(&proxy, family, modbus ? name : family->one_request_tag, "");
        fill(tags[i], (uint8_t)(0x50 + i), true);
    }

    arm(&proxy, fault, 1);
    for(size_t i = 0; i < count; i++) {
        int32_t rc = plc_tag_write(tags[i], 0);
        CHECK(rc == PLCTAG_STATUS_PENDING, "write %zu did not start: %s", i, plc_tag_decode_error(rc));
    }

    /* the system took the request in, so nobody can tell that the program behind it did not read it. */
    for(size_t i = 0; i < count; i++) {
        int32_t rc = wait_done(tags[i]);

        int32_t expected_rc = PLCTAG_STATUS_OK;

        got_whole = (compat_atomic_load_int32(&proxy.got_whole) != 0);
        expected_rc = got_whole ? PLCTAG_ERR_BAD_CONNECTION : PLCTAG_STATUS_OK;
        CHECK(rc == expected_rc, "write %zu: %s, expected %s", i, plc_tag_decode_error(rc), plc_tag_decode_error(expected_rc));
    }

    /* time for a request that the system still had to arrive. */
    if(fault == FAULT_STALL_RESUME) { compat_sleep_ms(STALL_MS, NULL); }

    if(got_whole) {
        printf("    this system buffers the whole request, so it counts as received.\n");
        expected_writes = (fault == FAULT_STALL_RESET) ? 0 : 1;
    }

    CHECK(compat_atomic_load_int32(&proxy.writes) == expected_writes, "the server got %d writes, expected %d",
          (int)compat_atomic_load_int32(&proxy.writes), (int)expected_writes);

    /* the connection comes back. */
    {
        int32_t rc = plc_tag_read(tags[0], TIMEOUT_MS);
        CHECK(rc == PLCTAG_STATUS_OK, "read after the failure: %s", plc_tag_decode_error(rc));
    }

    for(size_t i = 0; i < count; i++) { plc_tag_destroy(tags[i]); }
    finish(&proxy, family);
}


/* a write and a read share a packet whose reply is lost. */
static void case_packed(const family_t *family) {
    proxy_t proxy;
    int32_t write_tag = 0;
    int32_t read_tag = 0;
    int32_t first_tag = 0;
    int32_t rc = 0;

    printf("%s: a read packed with a write whose reply is lost\n", family->name);

    proxy_start(&proxy, family, MAGIC, sizeof(MAGIC));
    write_tag = create(&proxy, family, "name=WrTag", "");
    read_tag = create(&proxy, family, "name=RdTag", "");
    first_tag = create(&proxy, family, "name=First", "");

    /* while the first read waits for its reply, the other two requests queue up behind it. */
    compat_atomic_store_int32(&proxy.hold, 1);
    plc_tag_read(first_tag, 0);
    compat_sleep_ms(HOLD_MS / 4, NULL);

    arm(&proxy, FAULT_DROP_CLOSE, 1);
    fill(write_tag, 0, true);
    CHECK((rc = plc_tag_write(write_tag, 0)) == PLCTAG_STATUS_PENDING, "write: %s", plc_tag_decode_error(rc));
    CHECK((rc = plc_tag_read(read_tag, 0)) == PLCTAG_STATUS_PENDING, "read: %s", plc_tag_decode_error(rc));

    CHECK((rc = wait_done(first_tag)) == PLCTAG_STATUS_OK, "first read: %s", plc_tag_decode_error(rc));
    CHECK((rc = wait_done(read_tag)) == PLCTAG_STATUS_OK, "packed read: %s", plc_tag_decode_error(rc));
    CHECK((rc = wait_done(write_tag)) == PLCTAG_ERR_BAD_CONNECTION, "packed write: %s", plc_tag_decode_error(rc));
    CHECK(compat_atomic_load_int32(&proxy.packed) == 1, "the two requests went out in one packet %d times, expected 1",
          (int)compat_atomic_load_int32(&proxy.packed));
    CHECK(compat_atomic_load_int32(&proxy.writes) == 1, "the server got the write %d times",
          (int)compat_atomic_load_int32(&proxy.writes));

    plc_tag_destroy(write_tag);
    plc_tag_destroy(read_tag);
    plc_tag_destroy(first_tag);
    finish(&proxy, family);
}


/* the PLC refuses a packet.  The tags get the error at once, and the library goes on. */
static void case_refused(const family_t *family) {
    proxy_t proxy;
    int32_t tag = 0;
    int32_t rc = 0;
    int64_t start = 0;
    int64_t deadline = 0;

    printf("%s: the PLC refuses a packet\n", family->name);

    proxy_start(&proxy, family, MAGIC, sizeof(MAGIC));
    tag = create(&proxy, family, "name=WrTag", "");

    compat_atomic_store_int32(&proxy.refuse, 1);
    start = compat_time_ms();
    rc = plc_tag_read(tag, TIMEOUT_MS);
    CHECK(rc == PLCTAG_ERR_UNSUPPORTED, "refused read: %s", plc_tag_decode_error(rc));
    rc = plc_tag_write(tag, TIMEOUT_MS);
    CHECK(rc == PLCTAG_ERR_UNSUPPORTED, "refused write: %s", plc_tag_decode_error(rc));
    CHECK(compat_time_ms() - start < TIMEOUT_MS / 2, "the errors took %d ms", (int)(compat_time_ms() - start));
    plc_tag_read(tag, 0);
    rc = wait_done(tag);
    CHECK(rc == PLCTAG_ERR_UNSUPPORTED, "refused read without a timeout: %s", plc_tag_decode_error(rc));

    /* an automatic read that is refused is not the last one. */
    plc_tag_set_int_attribute(tag, "auto_sync_read_ms", 20);
    compat_sleep_ms(200, NULL);
    compat_atomic_store_int32(&proxy.refuse, 0);
    deadline = compat_time_ms() + TIMEOUT_MS / 2;
    while((rc = plc_tag_status(tag)) != PLCTAG_STATUS_OK && compat_time_ms() < deadline) { compat_sleep_ms(5, NULL); }
    CHECK(rc == PLCTAG_STATUS_OK, "automatic read after the refusals: %s", plc_tag_decode_error(rc));

    plc_tag_destroy(tag);
    finish(&proxy, family);
}


/* a bit write, and a request that the application made, whose service the library does not know. */
static void case_other_writes(const family_t *family) {
    static const uint8_t bit_write[] = {0x4E, 0x04, 0x91, 0x05, 'W', 'r', 'T', 'a', 'g'};
    uint8_t raw_write[] = {0x4D, 0x04, 0x91, 0x05, 'W', 'r', 'T', 'a', 'g', 0x00, 0xC4, 0x00, 0x01, 0x00, 0x5A, 0xC3, 0xF0, 0x1D};
    proxy_t proxy;
    int32_t tag = 0;
    int32_t rc = 0;

    printf("%s: a bit write with a lost reply\n", family->name);

    proxy_start(&proxy, family, bit_write, sizeof(bit_write));
    tag = create(&proxy, family, "name=WrTag.3", "");
    arm(&proxy, FAULT_DROP_CLOSE, 3);
    plc_tag_set_bit(tag, 0, 1);
    rc = plc_tag_write(tag, TIMEOUT_MS);
    CHECK(rc == PLCTAG_ERR_BAD_CONNECTION, "bit write: %s", plc_tag_decode_error(rc));
    CHECK(compat_atomic_load_int32(&proxy.writes) == 1, "the server got the bit write %d times",
          (int)compat_atomic_load_int32(&proxy.writes));
    arm(&proxy, FAULT_NONE, 0);
    CHECK((rc = plc_tag_read(tag, TIMEOUT_MS)) == PLCTAG_STATUS_OK, "read of the bit: %s", plc_tag_decode_error(rc));
    plc_tag_destroy(tag);
    finish(&proxy, family);

    printf("%s: a raw request with a lost reply\n", family->name);

    proxy_start(&proxy, family, MAGIC, sizeof(MAGIC));
    tag = create(&proxy, family, "name=@raw", "");
    arm(&proxy, FAULT_DROP_CLOSE, 3);
    plc_tag_set_size(tag, (int)sizeof(raw_write));
    CHECK(plc_tag_set_raw_bytes(tag, 0, raw_write, (int)sizeof(raw_write)) == PLCTAG_STATUS_OK, "unable to set the request");
    rc = plc_tag_write(tag, TIMEOUT_MS);
    CHECK(rc == PLCTAG_ERR_BAD_CONNECTION, "raw request: %s", plc_tag_decode_error(rc));
    CHECK(compat_atomic_load_int32(&proxy.writes) == 1, "the server got the raw request %d times",
          (int)compat_atomic_load_int32(&proxy.writes));
    arm(&proxy, FAULT_NONE, 0);

    /* an orderly close needs a connection that is up. */
    plc_tag_set_size(tag, (int)sizeof(raw_write));
    plc_tag_set_raw_bytes(tag, 0, raw_write, (int)sizeof(raw_write));
    CHECK((rc = plc_tag_write(tag, TIMEOUT_MS)) == PLCTAG_STATUS_OK, "next raw request: %s", plc_tag_decode_error(rc));
    plc_tag_destroy(tag);
    finish(&proxy, family);
}


int main(int argc, char **argv) {
    const family_t families[] = {
        {.name = "logix", .attribs = "protocol=ab-eip&plc=ControlLogix&path=1,0", .tag = "name=Big&elem_count=2500",
         .one_request_tag = "name=Big&elem_count=900", .goodbyes = GOODBYE_FORWARD_CLOSE | GOODBYE_UNREGISTER, .packs = true},
        {.name = "plc5", .attribs = "protocol=ab-eip&plc=plc5", .tag = "name=N7:0&elem_count=10",
         .one_request_tag = "name=N7:0&elem_count=10", .goodbyes = GOODBYE_UNREGISTER},
        {.name = "slc", .attribs = "protocol=ab-eip&plc=SLC500", .tag = "name=N7:0&elem_count=10",
         .one_request_tag = "name=N7:0&elem_count=10", .goodbyes = GOODBYE_UNREGISTER},
        {.name = "lgxpccc", .attribs = "protocol=ab-eip&plc=LogixPccc&path=1,0", .tag = "name=N7:0&elem_count=10",
         .one_request_tag = "name=N7:0&elem_count=10", .goodbyes = GOODBYE_UNREGISTER},
        {.name = "modbus", .attribs = "protocol=modbus-tcp&path=0", .tag = "name=hr0&elem_count=300",
         .one_request_tag = "name=hr0&elem_count=100"},
    };
    const family_t *family = NULL;

    if(argc == 3) {
        server_port = (uint16_t)atoi(argv[1]);

        for(size_t i = 0; i < sizeof(families) / sizeof(families[0]); i++) {
            if(strcmp(families[i].name, argv[2]) == 0) { family = &families[i]; }
        }
    }

    if(!family || server_port == 0) {
        fprintf(stderr, "Usage: %s <port> <logix|plc5|slc|lgxpccc|modbus>\n", argv[0]);
        return 1;
    }

#ifdef _WIN32
    {
        WSADATA wsa;
        if(WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { return 1; }
    }
#else
    signal(SIGPIPE, SIG_IGN);
#endif

    case_lost_reply(family, FAULT_DROP_CLOSE, "the reply to a write is lost, connection closed");
    case_lost_reply(family, FAULT_DROP_RESET, "the reply to a write is lost, connection reset");
    case_automatic_write(family);

    /* the PCCC requests are too short to get stuck. */
    if(family->packs || strcmp(family->name, "modbus") == 0) {
        case_not_received(family, FAULT_STALL_RESET, "the write does not get across, connection reset");
    }

    if(family->packs) {
        case_lost_reply(family, FAULT_DROP_SILENT, "the reply to a write is lost, connection stays");
        case_not_received(family, FAULT_STALL_RESUME, "the write does not get across before the library gives up");
        case_packed(family);
        case_refused(family);
        case_other_writes(family);
    }

    printf("%s\n", failures ? "FAIL" : "PASS");

    return failures ? 1 : 0;
}
