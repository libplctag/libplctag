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
 * What becomes of reads and writes when the connection fails, or when the PLC does not answer.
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
 * With "no-reply", the connection stays up and the proxy does not answer, or answers late:
 *
 *   - a reply within connection_max_reply_wait_ms is waited for, and the request is sent once.
 *   - a later one drops the connection, and ends the read or write with PLCTAG_ERR_BAD_CONNECTION, whatever else is sent.
 *   - a tag that never gets an answer does not stop the other tags on its connection.
 *   - the limit does not count while nothing is in flight.
 *   - the limit holds for the connect and for the steps that open a connection, and does not slow the shutdown.
 *   - automatic writes that could not be sent: the PLC gets the newest value only.
 *
 * Usage: test_write_once <port> <logix|plc5|slc|lgxpccc|modbus> [no-reply], against an already running server.
 */

#ifdef _WIN32
#    include <winsock2.h>
#    include <ws2tcpip.h>
#else
#    include <arpa/inet.h>
#    include <fcntl.h>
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
/* the tags of the cases that need it wait this long for a reply. */
#define REPLY_WAIT "&connection_max_reply_wait_ms=2000"
/* longer than that. */
#define STALL_MS (3000)
/* longer than the 2 s that the library once waited for every CIP reply, and shorter than the default. */
#define SLOW_MS (2500)
/* the limit in the cases that run into it, and how late the library may notice. */
#define LIMIT_MS (300)
#define LIMIT "&connection_max_reply_wait_ms=300"
#define LIMIT_SLACK_MS (1500)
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
    compat_atomic_int32_t refuse;    /* refuse packets with several requests: this CIP status */
    compat_atomic_int32_t writes;    /* writes passed to the server */
    compat_atomic_int32_t packed;    /* those in one packet with a request for tag RdTag */
    compat_atomic_int32_t goodbyes;  /* GOODBYE_* seen */
    compat_atomic_int32_t got_whole; /* a stall did not hold the request back: this system buffers all of it. */
    compat_atomic_int32_t slow_ms;   /* return every reply this late */
    compat_atomic_int32_t silent;    /* take requests in, and do nothing with them */
    compat_atomic_int32_t no_register; /* the same, for Register Session only */
    compat_atomic_int32_t away;      /* close every connection at once */
    compat_atomic_int32_t ignore;    /* take in requests that hold ignore_pattern, and do nothing with them */
    compat_atomic_int32_t ignored;
    compat_atomic_int32_t connects;  /* connections accepted */
    compat_atomic_int32_t requests;  /* requests received */
    compat_atomic_int32_t first_value; /* the fill value of the first write since the test set this to 0 */
    compat_atomic_int32_t last_value;
    size_t ignore_size;
    uint8_t ignore_pattern[PATTERN_MAX];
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
        struct timeval wait = {0, 10000};
        fd_set fds;

        if(sock != proxy->listener && compat_atomic_load_int32(&proxy->away)) { return false; }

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


static const uint8_t *find(const uint8_t *data, size_t size, const uint8_t *pattern, size_t pattern_size) {
    for(size_t i = 0; i + pattern_size <= size; i++) {
        if(memcmp(data + i, pattern, pattern_size) == 0) { return data + i; }
    }

    return NULL;
}


static bool contains(const uint8_t *data, size_t size, const uint8_t *pattern, size_t pattern_size) {
    return find(data, size, pattern, pattern_size) != NULL;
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


/* turn the reply to a Multiple Service Packet into an error with this CIP status.  Returns the new size. */
static size_t refuse_packed(uint8_t *reply, size_t size, int32_t cip_status) {
    const size_t cip = 46; /* connected: EIP header, CPF with the connection ID, sequence number */

    if(reply[0] != 0x70 || size < cip + 4 || reply[cip] != 0x8A) { return size; }

    reply[cip + 2] = (uint8_t)cip_status;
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
        compat_atomic_add_int32(&proxy->requests, 1);

        if(is_write) {
            int32_t value = find(buf, size, proxy->pattern, proxy->pattern_size)[-1]; /* of the data before the pattern */

            if(contains(buf, size, (const uint8_t *)"RdTag", 5)) { compat_atomic_add_int32(&proxy->packed, 1); }
            if(compat_atomic_load_int32(&proxy->first_value) == 0) { compat_atomic_store_int32(&proxy->first_value, value); }
            compat_atomic_store_int32(&proxy->last_value, value);
            compat_atomic_add_int32(&proxy->writes, 1);
        }

        if(compat_atomic_load_int32(&proxy->silent)) { continue; }
        if(compat_atomic_load_int32(&proxy->no_register) && !proxy->modbus && buf[0] == 0x65) { continue; }
        if(compat_atomic_load_int32(&proxy->ignore) && contains(buf, size, proxy->ignore_pattern, proxy->ignore_size)) {
            compat_atomic_add_int32(&proxy->ignored, 1);
            continue;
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

        compat_sleep_ms((uint32_t)compat_atomic_load_int32(&proxy->slow_ms), NULL);

        if(is_write && fault >= FAULT_DROP_CLOSE && fault <= FAULT_DROP_SILENT && take_fault(proxy)) {
            if(fault == FAULT_DROP_SILENT) { continue; }
            if(fault == FAULT_DROP_RESET) {
                compat_sleep_ms(ACK_MS, NULL);
                reset_on_close(client);
            }
            break;
        }

        if(compat_atomic_load_int32(&proxy->refuse)) {
            size = refuse_packed(buf, size, compat_atomic_load_int32(&proxy->refuse));
        }

        if(!send_all(client, buf, size)) { break; }
    }

    if(server != INVALID_SOCKET) { sock_close(server); }
    sock_close(client);
}


static void *proxy_main(void *arg) {
    proxy_t *proxy = (proxy_t *)arg;

    while(wait_readable(proxy, proxy->listener)) {
        sock_t client = accept(proxy->listener, NULL, NULL);

        if(client != INVALID_SOCKET) {
            compat_atomic_add_int32(&proxy->connects, 1);
            serve(proxy, client);
        }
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


static void proxy_stop(proxy_t *proxy) {
    compat_atomic_store_int32(&proxy->stop, 1);
    compat_thread_join(proxy->thread, NULL);
    sock_close(proxy->listener);
}


/* the library closes its connections in order, and then the proxy stops. */
static void finish(proxy_t *proxy, const family_t *family) {
    plc_tag_shutdown();
    compat_sleep_ms(100, NULL);

    CHECK(compat_atomic_load_int32(&proxy->goodbyes) == family->goodbyes, "the orderly close sent %d, expected %d",
          (int)compat_atomic_load_int32(&proxy->goodbyes), (int)family->goodbyes);

    proxy_stop(proxy);
}


static int32_t try_create(proxy_t *proxy, const family_t *family, const char *tag, const char *more, int32_t timeout_ms) {
    char attribs[512];

    compat_snprintf(attribs, sizeof(attribs), "%s&gateway=127.0.0.1:%u&connection_retry_max_delay_ms=200&%s%s",
                    family->attribs, (unsigned int)proxy->port, tag, more);

    return plc_tag_create(attribs, timeout_ms);
}


static int32_t create_with_timeout(proxy_t *proxy, const family_t *family, const char *tag, const char *more,
                                   int32_t timeout_ms) {
    int32_t id = try_create(proxy, family, tag, more, timeout_ms);

    if(id < 0) {
        fprintf(stderr, "FAIL: %s creating \"%s%s\"\n", plc_tag_decode_error(id), tag, more);
        exit(1);
    }

    return id;
}


static int32_t create(proxy_t *proxy, const family_t *family, const char *tag, const char *more) {
    return create_with_timeout(proxy, family, tag, more, TIMEOUT_MS);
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
    tag = create(&proxy, family, family->tag, REPLY_WAIT);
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
        tags[i] = create(&proxy, family, modbus ? name : family->one_request_tag, REPLY_WAIT);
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

    compat_atomic_store_int32(&proxy.refuse, 0x08); /* service not supported */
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


/* the last READ_COMPLETED of a tag with on_read_event(), and how many there were. */
static compat_atomic_int32_t read_events;
static compat_atomic_int32_t read_status;

static void on_read_event(int32_t tag, int event, int status) {
    (void)tag;

    if(event == PLCTAG_EVENT_READ_COMPLETED) {
        compat_atomic_add_int32(&read_events, 1);
        compat_atomic_store_int32(&read_status, status);
    }
}


/* the PLC needs a long time for every reply. */
static void case_slow(const family_t *family) {
    proxy_t proxy;
    int32_t tag = 0;
    int32_t rc = 0;
    int32_t requests = 0;

    printf("%s: a slow PLC is waited for\n", family->name);

    proxy_start(&proxy, family, MAGIC, sizeof(MAGIC));
    tag = create(&proxy, family, family->one_request_tag, "");

    compat_atomic_store_int32(&proxy.slow_ms, SLOW_MS);
    requests = compat_atomic_load_int32(&proxy.requests);
    rc = plc_tag_read(tag, TIMEOUT_MS);
    CHECK(rc == PLCTAG_STATUS_OK, "read from a slow PLC: %s", plc_tag_decode_error(rc));
    CHECK(compat_atomic_load_int32(&proxy.requests) - requests == 1, "the slow PLC got the read %d times",
          (int)(compat_atomic_load_int32(&proxy.requests) - requests));
    CHECK(compat_atomic_load_int32(&proxy.connects) == 1, "%d connections to the slow PLC",
          (int)compat_atomic_load_int32(&proxy.connects));
    compat_atomic_store_int32(&proxy.slow_ms, 0);

    plc_tag_destroy(tag);
    finish(&proxy, family);
}


/* start a read or a write that gets no answer while other requests keep coming.  It ends at the limit. */
static void check_silent(proxy_t *proxy, int32_t tag, int32_t other, bool write) {
    const char *what = write ? "write" : "read";
    int64_t start = compat_time_ms();
    int64_t elapsed = 0;
    int32_t writes = compat_atomic_load_int32(&proxy->writes);
    int32_t rc = 0;

    compat_atomic_store_int32(&proxy->silent, 1);
    if(write) { fill(tag, 0x71, true); }
    rc = write ? plc_tag_write(tag, 0) : plc_tag_read(tag, 0);
    CHECK(rc == PLCTAG_STATUS_PENDING, "%s without an answer did not start: %s", what, plc_tag_decode_error(rc));

    while((rc = plc_tag_status(tag)) == PLCTAG_STATUS_PENDING && compat_time_ms() - start < TIMEOUT_MS / 2) {
        compat_sleep_ms(20, NULL);
        plc_tag_abort(other);
        plc_tag_read(other, 0);
    }

    elapsed = compat_time_ms() - start;
    CHECK(rc == PLCTAG_ERR_BAD_CONNECTION, "%s without an answer: %s", what, plc_tag_decode_error(rc));
    CHECK(elapsed >= LIMIT_MS && elapsed < LIMIT_MS + LIMIT_SLACK_MS, "the %s without an answer ended after %d ms", what,
          (int)elapsed);

    compat_atomic_store_int32(&proxy->silent, 0);
    plc_tag_abort(other);

    rc = plc_tag_read(tag, TIMEOUT_MS);
    CHECK(rc == PLCTAG_STATUS_OK, "read when the PLC answers again: %s", plc_tag_decode_error(rc));
    if(write) {
        CHECK(compat_atomic_load_int32(&proxy->writes) - writes == 1, "the write without an answer was sent %d times",
              (int)(compat_atomic_load_int32(&proxy->writes) - writes));
    }
}


static void case_silent(const family_t *family) {
    proxy_t proxy;
    int32_t tag = 0;
    int32_t other = 0;
    int32_t rc = 0;
    int32_t conn = 0;
    int64_t start = 0;
    int64_t timeouts = 0;

    printf("%s: the PLC stops answering and the connection stays up\n", family->name);

    proxy_start(&proxy, family, MAGIC, sizeof(MAGIC));
    tag = create(&proxy, family, family->one_request_tag, LIMIT);
    other = create(&proxy, family, family->one_request_tag, "");

    check_silent(&proxy, tag, other, false);
    check_silent(&proxy, tag, other, true);

    /* the timeout of the call comes first. */
    compat_atomic_store_int32(&proxy.silent, 1);
    start = compat_time_ms();
    rc = plc_tag_read(tag, LIMIT_MS / 3);
    CHECK(rc == PLCTAG_ERR_TIMEOUT, "read with a short timeout: %s", plc_tag_decode_error(rc));
    CHECK(compat_time_ms() - start < LIMIT_MS, "the read with a short timeout took %d ms", (int)(compat_time_ms() - start));
    compat_atomic_store_int32(&proxy.silent, 0);
    rc = plc_tag_read(tag, TIMEOUT_MS);
    CHECK(rc == PLCTAG_STATUS_OK, "read after the short timeout: %s", plc_tag_decode_error(rc));

    /* a new value is for the next request: the one that waits keeps its limit. */
    compat_atomic_store_int32(&proxy.silent, 1);
    start = compat_time_ms();
    plc_tag_read(tag, 0);
    compat_sleep_ms(LIMIT_MS / 3, NULL);
    plc_tag_set_int_attribute(tag, "connection_max_reply_wait_ms", 300000);
    rc = wait_done(tag);
    CHECK(rc == PLCTAG_ERR_BAD_CONNECTION && compat_time_ms() - start < LIMIT_MS + LIMIT_SLACK_MS,
          "read with the limit raised while it waited: %s after %d ms", plc_tag_decode_error(rc), (int)(compat_time_ms() - start));
    compat_atomic_store_int32(&proxy.silent, 0);
    rc = plc_tag_read(tag, TIMEOUT_MS);
    CHECK(rc == PLCTAG_STATUS_OK, "read after the limit was raised: %s", plc_tag_decode_error(rc));

    conn = plc_tag_create_from_tag(tag, "name=@connection", NULL, NULL, TIMEOUT_MS);
    timeouts = plc_tag_get_int64_attribute(conn, "request_timeouts", -1);
    CHECK(timeouts >= 4, "request_timeouts is %d after 4 requests without an answer", (int)timeouts);
    plc_tag_destroy(conn);

    plc_tag_destroy(tag);
    plc_tag_destroy(other);
    finish(&proxy, family);
}


/* one tag never gets an answer, and another tag on the connection still works. */
static void case_ignored_tag(const family_t *family, bool write, const char *more) {
    const uint8_t modbus_read[] = {0x03, 0x01, 0xF4};  /* read holding registers from 500 */
    const uint8_t modbus_write[] = {0x10, 0x01, 0xF4}; /* write them */
    const int32_t period_ms = 1000;
    const int32_t run_ms = 3500;
    char attribs[256];
    proxy_t proxy;
    int32_t ignored_tag = 0;
    int32_t tag = 0;
    int32_t good = 0;
    int32_t bad = 0;
    int32_t rc = 0;
    int32_t tries = 0;
    int64_t start = 0;

    printf("%s: an automatic %s never gets an answer%s\n", family->name, write ? "write" : "read", more);

    proxy_start(&proxy, family, MAGIC, sizeof(MAGIC));
    proxy.ignore_size = proxy.modbus ? sizeof(modbus_read) : 5;
    memcpy(proxy.ignore_pattern, write ? modbus_write : modbus_read, sizeof(modbus_read));
    if(!proxy.modbus) { memcpy(proxy.ignore_pattern, "Other", proxy.ignore_size); }

    compat_snprintf(attribs, sizeof(attribs), "%s%s&allow_packing=0", LIMIT, more);
    tag = create(&proxy, family, family->one_request_tag, attribs);
    ignored_tag = create(&proxy, family, proxy.modbus ? "name=hr500&elem_count=10" : "name=Other&elem_count=10",
                         "&allow_packing=0");
    compat_atomic_store_int32(&read_events, 0);
    plc_tag_register_callback(ignored_tag, on_read_event);

    compat_atomic_store_int32(&proxy.ignore, 1);
    if(write) {
        plc_tag_set_int_attribute(ignored_tag, "auto_sync_write_ms", 20);
        fill(ignored_tag, 0x72, true);
    } else {
        plc_tag_set_int_attribute(ignored_tag, "auto_sync_read_ms", period_ms);
    }

    start = compat_time_ms();
    while(compat_time_ms() - start < run_ms) {
        /* a read that is in flight when the connection drops is sent again. */
        rc = plc_tag_read(tag, 2000);
        if(rc == PLCTAG_STATUS_OK) {
            good++;
        } else {
            bad++;
        }
        compat_sleep_ms(10, NULL);
    }

    tries = compat_atomic_load_int32(&proxy.ignored);
    /* a write that is tried without a pause leaves room for one read each time. */
    CHECK(bad == 0 && good >= (write ? tries : 20), "the other tag was read %d times, and %d reads failed", (int)good, (int)bad);
    CHECK(tries >= 2, "the %s without an answer was tried %d times", write ? "write" : "read", (int)tries);

    if(write) {
        int64_t deadline = compat_time_ms() + TIMEOUT_MS / 2;

        /* it is sent until it is answered. */
        compat_atomic_store_int32(&proxy.ignore, 0);
        while(plc_tag_status(ignored_tag) != PLCTAG_STATUS_OK && compat_time_ms() < deadline) { compat_sleep_ms(10, NULL); }
        rc = plc_tag_read(ignored_tag, TIMEOUT_MS);
        CHECK(rc == PLCTAG_STATUS_OK, "read after the write was answered: %s", plc_tag_decode_error(rc));
        CHECK(is_filled(ignored_tag, 0x72, true), "the PLC did not get the automatic write");
    } else {
        /* the first is at once, and then one at each start of a period. */
        CHECK(tries <= run_ms / period_ms + 2, "the read without an answer was tried %d times in %d periods", (int)tries,
              (int)(run_ms / period_ms));
        CHECK(compat_atomic_load_int32(&read_events) >= 2 && compat_atomic_load_int32(&read_status) == PLCTAG_ERR_BAD_CONNECTION,
              "%d READ_COMPLETED events, the last with %s", (int)compat_atomic_load_int32(&read_events),
              plc_tag_decode_error(compat_atomic_load_int32(&read_status)));
        compat_atomic_store_int32(&proxy.ignore, 0);
    }

    plc_tag_destroy(ignored_tag);

    /* an orderly close needs a connection that is up. */
    rc = plc_tag_read(tag, TIMEOUT_MS);
    CHECK(rc == PLCTAG_STATUS_OK, "last read: %s", plc_tag_decode_error(rc));
    plc_tag_destroy(tag);
    finish(&proxy, family);
}


/* the last reply is older than every limit, and nothing is wrong. */
static void case_rare_use(const family_t *family) {
    proxy_t proxy;
    int32_t tag = 0;
    int32_t conn = 0;
    int32_t rc = 0;
    int64_t start = 0;

    printf("%s: a connection that is used rarely stays up\n", family->name);

    proxy_start(&proxy, family, MAGIC, sizeof(MAGIC));
    tag = create(&proxy, family, family->one_request_tag, LIMIT);
    conn = create(&proxy, family, "name=@connection", "");

    for(int32_t i = 0; i < 2; i++) {
        rc = plc_tag_read(tag, TIMEOUT_MS);
        CHECK(rc == PLCTAG_STATUS_OK, "read %d: %s", (int)i, plc_tag_decode_error(rc));

        start = compat_time_ms();
        while(compat_time_ms() - start < 4 * LIMIT_MS) {
            int32_t status = plc_tag_get_int_attribute(conn, "connection_status", -1);

            if(status != PLCTAG_CONN_STATUS_UP) {
                CHECK(false, "the connection went to status %d after %d ms", (int)status, (int)(compat_time_ms() - start));
                break;
            }
            compat_sleep_ms(20, NULL);
        }
    }

    /* the same with automatic reads that are further apart than the limit. */
    compat_atomic_store_int32(&read_events, 0);
    compat_atomic_store_int32(&read_status, PLCTAG_STATUS_OK);
    plc_tag_register_callback(tag, on_read_event);
    plc_tag_set_int_attribute(tag, "auto_sync_read_ms", 3 * LIMIT_MS);
    compat_sleep_ms(8 * LIMIT_MS, NULL);
    CHECK(compat_atomic_load_int32(&read_events) >= 2 && compat_atomic_load_int32(&read_status) == PLCTAG_STATUS_OK,
          "%d automatic reads, the last with %s", (int)compat_atomic_load_int32(&read_events),
          plc_tag_decode_error(compat_atomic_load_int32(&read_status)));

    CHECK(compat_atomic_load_int32(&proxy.connects) == 1, "%d connections, expected 1",
          (int)compat_atomic_load_int32(&proxy.connects));

    plc_tag_destroy(conn);
    plc_tag_destroy(tag);
    finish(&proxy, family);
}


/* the PLC accepts the connection and does not answer Register Session. */
static void case_opening(const family_t *family) {
    proxy_t proxy;
    int32_t tag = 0;
    int32_t rc = 0;
    int64_t start = 0;

    printf("%s: the PLC does not answer Register Session\n", family->name);

    proxy_start(&proxy, family, MAGIC, sizeof(MAGIC));
    compat_atomic_store_int32(&proxy.no_register, 1);
    tag = create_with_timeout(&proxy, family, family->one_request_tag, LIMIT, 0);
    compat_sleep_ms(6 * (LIMIT_MS + 200), NULL);
    CHECK(compat_atomic_load_int32(&proxy.connects) >= 4, "the library connected %d times",
          (int)compat_atomic_load_int32(&proxy.connects));
    compat_atomic_store_int32(&proxy.no_register, 0);
    rc = wait_done(tag);
    CHECK(rc == PLCTAG_STATUS_OK, "create when the PLC answers: %s", plc_tag_decode_error(rc));
    plc_tag_destroy(tag);
    finish(&proxy, family);

    /* a shutdown does not wait for the limit, here the default of 10 s. */
    proxy_start(&proxy, family, MAGIC, sizeof(MAGIC));
    compat_atomic_store_int32(&proxy.no_register, 1);
    create_with_timeout(&proxy, family, family->one_request_tag, "", 0);
    compat_sleep_ms(300, NULL);
    start = compat_time_ms();
    plc_tag_shutdown();
    CHECK(compat_time_ms() - start < 3000, "the shutdown took %d ms", (int)(compat_time_ms() - start));
    proxy_stop(&proxy);
}


/* automatic writes while the PLC is away: it gets the newest value, and no older one before it. */
static void case_newest_value(const family_t *family) {
    proxy_t proxy;
    int32_t tag = 0;
    int64_t deadline = 0;

    printf("%s: automatic writes while the PLC is away\n", family->name);

    proxy_start(&proxy, family, MAGIC, sizeof(MAGIC));
    tag = create(&proxy, family, family->one_request_tag, "&auto_sync_write_ms=20");

    compat_atomic_store_int32(&proxy.away, 1);
    for(uint8_t value = 0x61; value <= 0x63; value++) {
        fill(tag, value, true);
        compat_sleep_ms(250, NULL);
    }
    compat_atomic_store_int32(&proxy.first_value, 0);
    compat_atomic_store_int32(&proxy.away, 0);

    deadline = compat_time_ms() + TIMEOUT_MS;
    while((compat_atomic_load_int32(&proxy.last_value) != 0x63 || plc_tag_status(tag) != PLCTAG_STATUS_OK)
          && compat_time_ms() < deadline) {
        compat_sleep_ms(10, NULL);
    }
    CHECK(compat_atomic_load_int32(&proxy.last_value) == 0x63, "the last value that the PLC got is 0x%02x",
          (unsigned int)compat_atomic_load_int32(&proxy.last_value));
    CHECK(compat_atomic_load_int32(&proxy.first_value) == 0x63, "the PLC got the older value 0x%02x first",
          (unsigned int)compat_atomic_load_int32(&proxy.first_value));

    plc_tag_destroy(tag);
    finish(&proxy, family);
}


#ifdef __linux__

/* a connect that gets no answer: Linux drops it while the queue of the listener is full.  Other systems refuse it. */
static void case_connect(const family_t *family) {
    char attribs[256];
    struct sockaddr_in addr;
    socklen_t addr_size = sizeof(addr);
    sock_t listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sock_t fill_socks[8];
    int32_t tag = 0;
    int32_t conn = 0;
    int32_t status = 0;
    int64_t start = 0;

    printf("%s: the connect gets no answer\n", family->name);

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if(bind(listener, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(listener, 1) != 0
       || getsockname(listener, (struct sockaddr *)&addr, &addr_size) != 0) {
        fprintf(stderr, "Unable to open the full listener!\n");
        exit(1);
    }

    for(size_t i = 0; i < sizeof(fill_socks) / sizeof(fill_socks[0]); i++) {
        fill_socks[i] = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        fcntl(fill_socks[i], F_SETFL, O_NONBLOCK);
        (void)!connect(fill_socks[i], (struct sockaddr *)&addr, sizeof(addr));
    }
    compat_sleep_ms(100, NULL);

    compat_snprintf(attribs, sizeof(attribs), "%s&gateway=127.0.0.1:%u&%s%s", family->attribs, (unsigned int)ntohs(addr.sin_port),
                    family->one_request_tag, LIMIT);
    tag = plc_tag_create(attribs, 0);
    compat_snprintf(attribs, sizeof(attribs), "%s&gateway=127.0.0.1:%u&name=@connection", family->attribs,
                    (unsigned int)ntohs(addr.sin_port));
    conn = plc_tag_create(attribs, 1000);

    start = compat_time_ms();
    do {
        compat_sleep_ms(5, NULL);
        status = plc_tag_get_int_attribute(conn, "connection_status", -1);
    } while(status != PLCTAG_CONN_STATUS_ERR_WAIT && compat_time_ms() - start < TIMEOUT_MS / 2);

    CHECK(status == PLCTAG_CONN_STATUS_ERR_WAIT, "the connect without an answer is at status %d after %d ms", (int)status,
          (int)(compat_time_ms() - start));
    CHECK(compat_time_ms() - start < LIMIT_MS + LIMIT_SLACK_MS, "the connect ended after %d ms", (int)(compat_time_ms() - start));

    plc_tag_destroy(tag);
    plc_tag_destroy(conn);
    plc_tag_shutdown();
    for(size_t i = 0; i < sizeof(fill_socks) / sizeof(fill_socks[0]); i++) { sock_close(fill_socks[i]); }
    sock_close(listener);
}

#endif


/* a create waits until the PLC answers, or until its own timeout: a tag whose create failed is of no more use. */
static void case_create(const family_t *family) {
    proxy_t proxy;
    int32_t first = 0;
    int32_t waiting = 0;
    int32_t rc = 0;

    printf("%s: a create without an answer\n", family->name);

    proxy_start(&proxy, family, MAGIC, sizeof(MAGIC));
    first = create(&proxy, family, family->one_request_tag, LIMIT);

    compat_atomic_store_int32(&proxy.silent, 1);
    waiting = try_create(&proxy, family, family->one_request_tag, "", 0);
    rc = try_create(&proxy, family, family->one_request_tag, "", 4 * LIMIT_MS);
    CHECK(rc == PLCTAG_ERR_TIMEOUT, "create with a timeout: %s", plc_tag_decode_error(rc));
    rc = plc_tag_status(waiting);
    CHECK(rc == PLCTAG_STATUS_PENDING, "create without a timeout: %s", plc_tag_decode_error(rc));

    compat_atomic_store_int32(&proxy.silent, 0);
    rc = wait_done(waiting);
    CHECK(rc == PLCTAG_STATUS_OK, "the create after the PLC answers again: %s", plc_tag_decode_error(rc));
    rc = plc_tag_read(waiting, TIMEOUT_MS);
    CHECK(rc == PLCTAG_STATUS_OK, "read after that create: %s", plc_tag_decode_error(rc));

    plc_tag_destroy(first);
    plc_tag_destroy(waiting);
    finish(&proxy, family);
}


/* an automatic write is sent until the PLC answers: also when the answer is the error "connection lost". */
static void case_answered(const family_t *family) {
    proxy_t proxy;
    int32_t tag = 0;
    int32_t rc = 0;

    printf("%s: the PLC answers an automatic write with an error\n", family->name);

    proxy_start(&proxy, family, MAGIC, sizeof(MAGIC));
    tag = create(&proxy, family, "name=WrTag", "&auto_sync_write_ms=10");

    compat_atomic_store_int32(&proxy.refuse, 0x07);
    fill(tag, 0x73, true);
    compat_sleep_ms(500, NULL);
    rc = plc_tag_status(tag);
    CHECK(rc == PLCTAG_ERR_BAD_CONNECTION, "automatic write answered with an error: %s", plc_tag_decode_error(rc));
    CHECK(compat_atomic_load_int32(&proxy.writes) == 1, "the PLC got the answered write %d times",
          (int)compat_atomic_load_int32(&proxy.writes));
    compat_atomic_store_int32(&proxy.refuse, 0);

    plc_tag_destroy(tag);
    finish(&proxy, family);
}


/* a shutdown does not wait for the reply. */
static void case_shutdown(const family_t *family) {
    proxy_t proxy;
    int32_t tag = 0;
    int64_t start = 0;

    printf("%s: shutdown while a request waits for its reply\n", family->name);

    proxy_start(&proxy, family, MAGIC, sizeof(MAGIC));
    tag = create(&proxy, family, family->one_request_tag, "&connection_max_reply_wait_ms=300000");

    compat_atomic_store_int32(&proxy.silent, 1);
    plc_tag_read(tag, 0);
    compat_sleep_ms(100, NULL);
    start = compat_time_ms();
    plc_tag_shutdown();
    CHECK(compat_time_ms() - start < TIMEOUT_MS / 2, "the shutdown took %d ms", (int)(compat_time_ms() - start));
    proxy_stop(&proxy);
}


static void run_no_reply(const family_t *family) {
    bool modbus = (strcmp(family->name, "modbus") == 0);

    case_slow(family);
    case_silent(family);
    case_rare_use(family);
    case_newest_value(family);

    case_create(family);
    case_shutdown(family);

    if(!modbus) { case_opening(family); }
    if(family->packs) { case_answered(family); }

    /* the PCCC test servers have one data file. */
    if(family->packs || modbus) {
        case_ignored_tag(family, false, "");
        case_ignored_tag(family, true, "");
    }

    if(modbus) { case_ignored_tag(family, false, "&max_requests_in_flight=4"); }

#ifdef __linux__
    case_connect(family);
#endif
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

    if(argc == 3 || (argc == 4 && strcmp(argv[3], "no-reply") == 0)) {
        server_port = (uint16_t)atoi(argv[1]);

        for(size_t i = 0; i < sizeof(families) / sizeof(families[0]); i++) {
            if(strcmp(families[i].name, argv[2]) == 0) { family = &families[i]; }
        }
    }

    if(!family || server_port == 0) {
        fprintf(stderr, "Usage: %s <port> <logix|plc5|slc|lgxpccc|modbus> [no-reply]\n", argv[0]);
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

    if(argc == 4) {
        run_no_reply(family);
        printf("%s\n", failures ? "FAIL" : "PASS");
        return failures ? 1 : 0;
    }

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
