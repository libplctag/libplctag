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
 * Connections and the IO pass (docs/MVP_architecture.md A10 to A14, A16): the connection list, the setup steps,
 * sending operations and matching replies.  All of it runs under the library lock.  Only the IO pass frees a
 * connection, and it keeps connection pointers across poll(); nothing else does (A11).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef _WIN32
#    include <winsock2.h>
#    include <ws2tcpip.h>
#else
#    include <errno.h>
#    include <fcntl.h>
#    include <netinet/in.h>
#    include <poll.h>
#    include <sys/socket.h>
#    include <unistd.h>
#endif

#include <libplctag/protocols/cip/io.h>
#include <libplctag/lib/attr.h>
#include <libplctag/lib/libplctag.h>
#include <libplctag/lib/mvp_limits.h>
#include <libplctag/lib/tag.h>
#include <libplctag/protocols/cip/cip.h>
#include <libplctag/protocols/cip/cip_limits.h>
#include <utils/byte_buf.h>
#include <utils/byte_slice.h>
#include <utils/debug.h>
#include <utils/native.h>


/* the socket names that differ (A26) */
#ifdef _WIN32
typedef SOCKET sock_t;
#    define SOCK_INVALID INVALID_SOCKET
#    define sock_close closesocket
#    define sock_errno() WSAGetLastError()
#    define SOCK_IN_PROGRESS WSAEWOULDBLOCK
#    define SOCK_WOULD_BLOCK WSAEWOULDBLOCK
#    define SOCK_SEND_FLAGS (0)
#    define SOCK_LEN(n) ((int)(n)) /* send() and recv() take an int length */
#else
typedef int sock_t;
#    define SOCK_INVALID (-1)
#    define sock_close close
#    define sock_errno() errno
#    define SOCK_IN_PROGRESS EINPROGRESS
#    define SOCK_WOULD_BLOCK EAGAIN
#    define SOCK_LEN(n) ((size_t)(n))
#    ifdef MSG_NOSIGNAL
#        define SOCK_SEND_FLAGS MSG_NOSIGNAL
#    else
#        define SOCK_SEND_FLAGS (0) /* macOS and BSD: SO_NOSIGPIPE on the socket instead */
#    endif
#endif


typedef struct conn_t {
    struct conn_t *next;  /* conns */
    int64_t retry_at_ms;  /* no socket: when to connect again */
    int64_t deadline_ms;  /* 0: nothing outstanding */
    uint64_t out_op_id;   /* the operation whose request is out; 0: none */
    size_t step;          /* setup steps done; CONN_STEP_COUNT: up (A12) */
    sock_t sock;          /* SOCK_INVALID: no connection */
    uint32_t session;
    uint32_t conn_id_ot;  /* the PLC's; requests carry it */
    uint32_t conn_id_to;  /* ours; replies carry it */
    uint16_t seq;         /* of the last request; its reply must carry it */
    byte_buf_t *tx;       /* MVP_FRAME_MAX bytes, allocated once by conn_new() */
    byte_buf_t *rx;
    byte_slice_t tx_data; /* the bytes in tx not yet sent */
    byte_slice_t rx_data; /* the bytes in rx not yet handled */
} conn_t;

/* a setup step (A12): start() sends, given the attribute string of any tag on the connection */
typedef struct {
    const char *name;
    plctag_error_code_t (*start)(conn_t *c, const char *attrs);
    plctag_error_code_t (*finish)(conn_t *c, byte_slice_t frame);
} conn_step_t;

/* what identifies a connection: the gateway's address and port, and the encoded route path (A10) */
typedef struct {
    uint32_t ipv4;
    uint16_t port;
    int32_t path_len;
    uint8_t path[CIP_CONN_SIZE];
} conn_key_t;


static plctag_error_code_t tcp_connect_start(conn_t *c, const char *attrs);
static plctag_error_code_t tcp_connect_finish(conn_t *c, byte_slice_t frame);
static plctag_error_code_t register_start(conn_t *c, const char *attrs);
static plctag_error_code_t register_finish(conn_t *c, byte_slice_t frame);
static plctag_error_code_t forward_open_start(conn_t *c, const char *attrs);
static plctag_error_code_t forward_open_finish(conn_t *c, byte_slice_t frame);
static tag_t *conn_any_tag(conn_t *c);
static bool conn_key(const char *attrs, conn_key_t *k);
static bool conn_matches(conn_t *c, const char *attrs);
static bool conn_shared(const char *attrs);
static void conn_fail(conn_t *c, int64_t now, plctag_error_code_t why);
static void conn_tick(conn_t *c, const char *attrs, int64_t now);
static void conn_events(conn_t *c, int16_t revents, int64_t now);
static plctag_error_code_t step_finish(conn_t *c, byte_slice_t frame);
static void send_next_op(conn_t *c, int64_t now);
static plctag_error_code_t handle_reply(conn_t *c, byte_slice_t frame);
static byte_slice_t tx_space(conn_t *c);
static plctag_error_code_t tx_add(conn_t *c, byte_slice_t rest);
static plctag_error_code_t tx_send(conn_t *c);
static plctag_error_code_t rx_recv(conn_t *c);
static plctag_error_code_t sock_setup(sock_t sock);
static int32_t io_poll(struct pollfd *fds, size_t n, int32_t timeout_ms);


static const conn_step_t conn_steps[] = {
    {"connect", tcp_connect_start, tcp_connect_finish}, /* finish: on the first POLLOUT; frame empty */
    {"register", register_start, register_finish},
    {"forward open", forward_open_start, forward_open_finish},
};

#define CONN_STEP_COUNT (sizeof(conn_steps) / sizeof(conn_steps[0]))

/* the connection list; under the lock, like every other list (A2) */
static conn_t *conns = NULL;

/* our connection ID for the next Forward Open: never repeats while the library is loaded */
static uint32_t io_next_conn_id = 0;


extern conn_t *conn_new(void)
{
    conn_t *c = (conn_t *)mem_alloc(sizeof(conn_t));

    if(!c) { return NULL; }

    c->sock = SOCK_INVALID;
    c->tx = byte_buf_alloc(MVP_FRAME_MAX);
    c->rx = byte_buf_alloc(MVP_FRAME_MAX);

    if(!c->tx || !c->rx) {
        conn_free(c);
        return NULL;
    }

    c->tx_data = byte_buf_clear(c->tx);
    c->rx_data = byte_buf_clear(c->rx);

    return c;
}


extern void conn_free(conn_t *c)
{
    if(!c) { return; }

    if(c->sock != SOCK_INVALID) { sock_close(c->sock); }

    byte_buf_free(c->tx);
    byte_buf_free(c->rx);
    mem_free(c);
}


extern conn_t *conn_get_locked(const char *attrs, conn_t **c_new)
{
    conn_t *c = NULL;

    for(c = conns; c; c = c->next) {
        if(conn_matches(c, attrs)) { return c; }
    }

    c = *c_new;
    *c_new = NULL;
    c->next = conns;
    conns = c;

    return c;
}


/* A16: service each connection, poll with the lock released, then handle what poll() reported */
extern void io_pass_locked(mutex_t *mu)
{
    struct pollfd fds[MVP_MAX_TAGS];
    conn_t *polled[MVP_MAX_TAGS];
    size_t n = 0;
    int32_t ready = 0;
    int64_t now = time_ms();

    /* every connection has a tag, so there are at most MVP_MAX_TAGS */
    for(conn_t **p = &conns; *p;) {
        conn_t *c = *p;
        tag_t *t = conn_any_tag(c);

        if(!t) {
            pdebug(DEBUG_DETAIL, 0, "Closing a connection with no tags.");
            *p = c->next;
            conn_free(c);
            continue;
        }

        p = &c->next;

        conn_tick(c, (const char *)t->attrs->data, now);

        if(c->sock != SOCK_INVALID && n < MVP_MAX_TAGS) {
            fds[n].fd = c->sock;
            fds[n].events = POLLIN;
            if(c->step == 0 || byte_slice_len(c->tx_data) > 0) { fds[n].events |= POLLOUT; }
            fds[n].revents = 0;
            polled[n] = c;
            n++;
        }
    }

    mutex_unlock(mu);
    ready = io_poll(fds, n, MVP_TICK_MS);
    if(mutex_lock(mu) != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_ERROR, 0, "Unable to take the library lock again after poll().");
        return;
    }

    if(ready < 0) {
        pdebug(DEBUG_WARN, 0, "poll() failed with error %d.", (int)sock_errno());
        return;
    }

    now = time_ms();

    for(size_t i = 0; i < n; i++) {
        if(fds[i].revents) { conn_events(polled[i], fds[i].revents, now); }
    }
}


extern void io_close_all_locked(void)
{
    while(conns) {
        conn_t *c = conns;

        conns = c->next;
        conn_free(c);
    }
}


/* Windows needs WSAStartup() before any socket call; the IO thread makes every socket (A26) */
extern void io_run_locked(mutex_t *mu, bool (*running)(void))
{
#ifdef _WIN32
    WSADATA wsa;

    if(WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { pdebug(DEBUG_ERROR, 0, "WSAStartup() failed."); }
#endif

    pdebug(DEBUG_INFO, 0, "IO thread running.");

    while(running()) { io_pass_locked(mu); }

    io_close_all_locked();

#ifdef _WIN32
    WSACleanup();
#endif

    pdebug(DEBUG_INFO, 0, "IO thread done.");
}


/*
 * Setup steps (A12).
 */

static plctag_error_code_t tcp_connect_start(conn_t *c, const char *attrs)
{
    struct sockaddr_in addr;
    byte_slice_t gateway;
    uint32_t ipv4 = 0;
    uint16_t port = 0;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    rc = attr_get_str(attrs, ATTR_GATEWAY, &gateway);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    rc = cip_gateway_parse(gateway, &ipv4, &port);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    c->sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if(c->sock == SOCK_INVALID) { return PLCTAG_ERR_OPEN; }

    rc = sock_setup(c->sock);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(ipv4);

    if(connect(c->sock, (struct sockaddr *)&addr, sizeof(addr)) != 0 && sock_errno() != SOCK_IN_PROGRESS) {
        pdebug(DEBUG_WARN, 0, "connect() failed with error %d.", (int)sock_errno());
        return PLCTAG_ERR_OPEN;
    }

    return PLCTAG_STATUS_OK;
}


/* the connect ended: SO_ERROR says how */
static plctag_error_code_t tcp_connect_finish(conn_t *c, byte_slice_t frame)
{
    int32_t err = 0;
    socklen_t len = (socklen_t)sizeof(err);

    (void)frame;

    if(getsockopt(c->sock, SOL_SOCKET, SO_ERROR, (char *)&err, &len) != 0 || err != 0) {
        pdebug(DEBUG_WARN, 0, "Connect failed with error %d.", err);
        return PLCTAG_ERR_OPEN;
    }

    return PLCTAG_STATUS_OK;
}


static plctag_error_code_t register_start(conn_t *c, const char *attrs)
{
    (void)attrs;

    return tx_add(c, cip_encode_register(tx_space(c)));
}


static plctag_error_code_t register_finish(conn_t *c, byte_slice_t frame)
{
    return cip_parse_register_reply(frame, &c->session);
}


/* a new connection ID for each Forward Open, so a reconnect never reuses the last one */
static plctag_error_code_t forward_open_start(conn_t *c, const char *attrs)
{
    if(io_next_conn_id == 0) { io_next_conn_id = (uint32_t)random_u64(UINT32_MAX) + 1; }

    c->conn_id_to = io_next_conn_id;
    io_next_conn_id = (io_next_conn_id == UINT32_MAX) ? 1 : io_next_conn_id + 1;

    return tx_add(c, cip_encode_forward_open(tx_space(c), c->session, c->conn_id_to, c->conn_id_to,
                                             (uint16_t)c->conn_id_to, attrs));
}


static plctag_error_code_t forward_open_finish(conn_t *c, byte_slice_t frame)
{
    return cip_parse_forward_open_reply(frame, c->session, c->conn_id_to, c->conn_id_to, &c->conn_id_ot);
}


/*
 * Connections (A10, A11, A12).
 */

/* any tag on c; NULL when none, and then c is freed by the next pass */
static tag_t *conn_any_tag(conn_t *c)
{
    for(tag_t *t = tag_list_locked(); t; t = t->next) {
        if(t->conn == c) { return t; }
    }

    return NULL;
}


/* derived from the string each time (A28): the gateway with its default port, and the encoded path */
static bool conn_key(const char *attrs, conn_key_t *k)
{
    byte_slice_t value;
    byte_slice_t path;

    memset(k, 0, sizeof(*k));

    if(attr_get_str(attrs, ATTR_GATEWAY, &value) != PLCTAG_STATUS_OK) { return false; }
    if(cip_gateway_parse(value, &k->ipv4, &k->port) != PLCTAG_STATUS_OK) { return false; }
    if(attr_get_str(attrs, ATTR_PATH, &value) != PLCTAG_STATUS_OK) { return false; }

    path = byte_slice_make(k->path, (int32_t)sizeof(k->path));
    path = byte_slice_used(path, cip_encode_route_path(path, value));
    if(byte_slice_has_error(path)) { return false; }

    k->path_len = byte_slice_len(path);

    return true;
}


/* a connection with no tag matches nothing */
static bool conn_matches(conn_t *c, const char *attrs)
{
    tag_t *t = conn_any_tag(c);
    conn_key_t mine;
    conn_key_t theirs;

    if(!t || !conn_key((const char *)t->attrs->data, &mine) || !conn_key(attrs, &theirs)) { return false; }

    if(!conn_shared((const char *)t->attrs->data) || !conn_shared(attrs)) { return false; }

    return mine.ipv4 == theirs.ipv4 && mine.port == theirs.port && mine.path_len == theirs.path_len
           && memcmp(mine.path, theirs.path, (size_t)mine.path_len) == 0;
}


/* share_session=0 (deprecated) is a group of its own: such a tag never shares its connection */
static bool conn_shared(const char *attrs)
{
    int64_t share = 1;

    return attr_get_int(attrs, ATTR_SHARE_SESSION, &share) == PLCTAG_STATUS_OK && share != 0;
}


/* the one failure path (A12); an operation whose request was out stays in progress and is sent again */
static void conn_fail(conn_t *c, int64_t now, plctag_error_code_t why)
{
    pdebug(DEBUG_WARN, 0, "Connection failed at step %s, error %s.",
           c->step < CONN_STEP_COUNT ? conn_steps[c->step].name : "up", plc_tag_decode_error(why));

    if(c->sock != SOCK_INVALID) { sock_close(c->sock); }

    c->sock = SOCK_INVALID;
    c->tx_data = byte_buf_clear(c->tx);
    c->rx_data = byte_buf_clear(c->rx);
    c->step = 0;
    c->deadline_ms = 0;
    c->out_op_id = 0;
    c->retry_at_ms = now + MVP_RETRY_MS;
}


/* before poll(): a deadline, a reconnect, the next setup step or the next request */
static void conn_tick(conn_t *c, const char *attrs, int64_t now)
{
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    if(c->deadline_ms && now > c->deadline_ms) { conn_fail(c, now, PLCTAG_ERR_TIMEOUT); }

    if(c->sock == SOCK_INVALID && now < c->retry_at_ms) { return; }

    if(c->deadline_ms) { return; }

    if(c->step < CONN_STEP_COUNT) {
        rc = conn_steps[c->step].start(c, attrs);
        if(rc != PLCTAG_STATUS_OK) {
            conn_fail(c, now, rc);
            return;
        }

        c->deadline_ms = now + MVP_REQUEST_TIMEOUT_MS;
        return;
    }

    send_next_op(c, now);
}


/* after poll(): finish a connect, send the rest of tx, receive and handle whole frames */
static void conn_events(conn_t *c, int16_t revents, int64_t now)
{
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    if(c->step == 0) {
        rc = step_finish(c, byte_slice_make(NULL, 0));
    } else {
        if((revents & POLLOUT) && byte_slice_len(c->tx_data) > 0) { rc = tx_send(c); }

        if(rc == PLCTAG_STATUS_OK && (revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) { rc = rx_recv(c); }
    }

    if(rc != PLCTAG_STATUS_OK) { conn_fail(c, now, rc); }
}


/* a frame during setup must answer the step's request */
static plctag_error_code_t step_finish(conn_t *c, byte_slice_t frame)
{
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    if(!c->deadline_ms) {
        pdebug(DEBUG_WARN, 0, "Frame during setup with no request out.");
        return PLCTAG_ERR_BAD_REPLY;
    }

    rc = conn_steps[c->step].finish(c, frame);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    pdebug(DEBUG_DETAIL, 0, "Setup step %s done.", conn_steps[c->step].name);

    c->step++;
    c->deadline_ms = 0;

    return PLCTAG_STATUS_OK;
}


/* A13: the oldest operation on c goes out; an encode error ends it and nothing is sent */
static void send_next_op(conn_t *c, int64_t now)
{
    tag_t *next = NULL;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    for(tag_t *t = tag_list_locked(); t; t = t->next) {
        if(t->conn == c && t->op && (!next || t->op_id < next->op_id)) { next = t; }
    }

    if(!next) { return; }

    c->seq++;

    rc = tx_add(c, next->op->encode(next, tx_space(c), c->session, c->conn_id_ot, c->seq));
    if(rc != PLCTAG_STATUS_OK) {
        pdebug(DEBUG_WARN, next->id, "Unable to encode the request, error %s.", plc_tag_decode_error(rc));
        op_end_locked(next, rc);
        return;
    }

    pdebug(DEBUG_DETAIL, next->id, "Sending request, sequence %u.", (unsigned)c->seq);

    c->out_op_id = next->op_id;
    c->deadline_ms = now + MVP_REQUEST_TIMEOUT_MS;
}


/* A14: a reply clears what was out, then ends the operation that is still waiting for it, if any */
static plctag_error_code_t handle_reply(conn_t *c, byte_slice_t frame)
{
    cip_reply_t reply;
    uint64_t op_id = c->out_op_id;
    tag_t *t = NULL;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    if(!op_id) {
        pdebug(DEBUG_WARN, 0, "Reply with no request out.");
        return PLCTAG_ERR_BAD_REPLY;
    }

    rc = cip_parse_reply(frame, c->session, c->conn_id_to, c->seq, &reply);
    if(rc != PLCTAG_STATUS_OK) { return rc; }

    c->out_op_id = 0;
    c->deadline_ms = 0;

    for(t = tag_list_locked(); t; t = t->next) {
        if(t->op && t->op_id == op_id) { break; }
    }

    if(!t) {
        pdebug(DEBUG_DETAIL, 0, "Reply for an operation that already ended; dropped.");
        return PLCTAG_STATUS_OK;
    }

    rc = cip_status_to_error(&reply);
    if(rc == PLCTAG_STATUS_OK) { rc = t->op->complete(t, &reply); }

    op_end_locked(t, rc);

    return PLCTAG_STATUS_OK;
}


/*
 * Bytes in and out.
 */

/* tx's free space for an encoder, after moving the unsent bytes to the front */
static byte_slice_t tx_space(conn_t *c)
{
    c->tx_data = byte_slice_compress(c->tx_data);

    return byte_buf_space(c->tx, c->tx_data);
}


/* adds what an encoder wrote into tx_space(); the encoder's error otherwise */
static plctag_error_code_t tx_add(conn_t *c, byte_slice_t rest)
{
    byte_slice_t data = byte_buf_extend(c->tx, c->tx_data, rest);

    if(byte_slice_has_error(data)) { return byte_slice_get_error(data); }

    c->tx_data = data;

    return PLCTAG_STATUS_OK;
}


static plctag_error_code_t tx_send(conn_t *c)
{
    int64_t n = (int64_t)send(c->sock, (const char *)byte_slice_get_data(c->tx_data), SOCK_LEN(byte_slice_len(c->tx_data)),
                              SOCK_SEND_FLAGS);

    if(n < 0) {
        if(sock_errno() == SOCK_WOULD_BLOCK) { return PLCTAG_STATUS_OK; }

        pdebug(DEBUG_WARN, 0, "send() failed with error %d.", (int)sock_errno());
        return PLCTAG_ERR_WRITE;
    }

    c->tx_data = byte_slice_skip(c->tx_data, (int32_t)n);

    return byte_slice_get_error(c->tx_data);
}


/* receives what has arrived, then handles each whole frame in order */
static plctag_error_code_t rx_recv(conn_t *c)
{
    byte_slice_t space;
    byte_slice_t frame;
    int64_t n = 0;
    plctag_error_code_t rc = PLCTAG_STATUS_OK;

    c->rx_data = byte_slice_compress(c->rx_data);
    space = byte_buf_space(c->rx, c->rx_data);
    n = (int64_t)recv(c->sock, (char *)byte_slice_get_data(space), SOCK_LEN(byte_slice_len(space)), 0);

    if(n == 0) {
        pdebug(DEBUG_WARN, 0, "The PLC closed the connection.");
        return PLCTAG_ERR_CLOSE;
    }

    if(n < 0) {
        if(sock_errno() == SOCK_WOULD_BLOCK) { return PLCTAG_STATUS_OK; }

        pdebug(DEBUG_WARN, 0, "recv() failed with error %d.", (int)sock_errno());
        return PLCTAG_ERR_READ;
    }

    c->rx_data = byte_buf_extend(c->rx, c->rx_data, byte_slice_skip(space, (int32_t)n));
    rc = byte_slice_get_error(c->rx_data);

    while(rc == PLCTAG_STATUS_OK) {
        rc = cip_frame_split(c->rx_data, &frame);
        if(rc == PLCTAG_STATUS_PENDING) { return PLCTAG_STATUS_OK; }
        if(rc != PLCTAG_STATUS_OK) { break; }

        rc = (c->step < CONN_STEP_COUNT) ? step_finish(c, frame) : handle_reply(c, frame);
        if(rc != PLCTAG_STATUS_OK) { break; }

        c->rx_data = byte_slice_skip(c->rx_data, byte_slice_len(frame));
        rc = byte_slice_get_error(c->rx_data);
    }

    return rc;
}


/* non-blocking; no SIGPIPE where send() has no flag for it */
static plctag_error_code_t sock_setup(sock_t sock)
{
#ifdef _WIN32
    u_long on = 1;

    if(ioctlsocket(sock, (long)FIONBIO, &on) != 0) { return PLCTAG_ERR_OPEN; }
#else
    int32_t flags = fcntl(sock, F_GETFL, 0);
    int32_t on = 1;

    if(flags < 0 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) != 0) { return PLCTAG_ERR_OPEN; }

#    ifdef SO_NOSIGPIPE
    if(setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on)) != 0) { return PLCTAG_ERR_OPEN; }
#    else
    (void)on;
#    endif
#endif

    return PLCTAG_STATUS_OK;
}


/* WSAPoll() rejects an empty set, so with no sockets this sleeps (A26) */
static int32_t io_poll(struct pollfd *fds, size_t n, int32_t timeout_ms)
{
#ifdef _WIN32
    if(n == 0) {
        Sleep((DWORD)timeout_ms);
        return 0;
    }

    return (int32_t)WSAPoll(fds, (ULONG)n, (INT)timeout_ms);
#else
    return (int32_t)poll(fds, (nfds_t)n, (int)timeout_ms);
#endif
}
