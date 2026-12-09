# libplctag MVP Architecture

Requirements: [MVP_requirements.md](MVP_requirements.md). Tests: [MVP_tests.md](MVP_tests.md). Code follows [coding_guidelines.md](../src/external_docs/coding_guidelines.md).

Target: about 1000 tags on about 10 connections. Performance is not a goal. Each choice is the one with the least code that is easiest to write correctly and test: one lock, linked lists with pointers, linear scans, one request in flight per connection, a fixed poll tick. Between CPU time and memory, spend CPU time: keep the attribute string as given and derive values from it each time they are needed (A28). Errors are prevented by construction where possible: a state is derived from fields that already exist rather than stored beside them, each kind of change has one funnel function, and what varies by kind sits behind a function pointer instead of a `switch`. Facets are numbered `A1` and up; [MVP_tests.md](MVP_tests.md) maps each one to its tests.

## Threads

- API calls run on the caller's thread.
- IO thread: connections, sockets, requests and replies, timeouts.
- Callback thread: runs callbacks, with the lock released.

A1. Each thread has a thread-local name, `"app"` by default; the IO and callback threads set `"io"` and `"cb"` at start. Calls that can block return `PLCTAG_ERR_NOT_ALLOWED` on a library thread (R9). Log lines show the name (A30).

## The lock

A2. One mutex `lib.mu` and one condition variable `lib.cv` guard all library state: the library state, the tag and connection lists, every tag and connection field, the callback ring, every counter. No other locks. The only atomic is the log level (A30).

A3. The lock is held only while touching memory. It is never held across `poll()`, a callback, a thread start or join, or a sleep, and never taken twice. `cond_wait` releases it. Sockets are non-blocking, so `connect()`, `send()` and `recv()` run under it. Log lines go to stderr under it. One lock, never nested and never held while waiting on another thread, cannot deadlock (R3).

A4. Every change that someone may wait for is followed by `cond_broadcast(lib.cv)`: an operation ends (`op_end()`, A32), a tag is destroyed or freed, the callback thread pops an entry or returns from a callback, the library state changes. Waiters check their condition again after each wake.

A31. Code that runs under the lock is written inside `critical_block()`, so what is locked is visible in the source. The block runs only if the lock was taken; an optional `else` runs if taking it failed.

```c
/*
 * critical_block(&m) { ... } else { ... }
 *
 * The first block runs with m locked and unlocks on exit, including by break or continue.  The else block runs
 * if mutex_lock() failed.  Never return or goto out of the first block: that skips the unlock.  Inside an
 * unbraced if, put braces around the whole construct, or an else of the outer if binds to this one.
 */
#define critical_block(m)                                                                               \
    if(mutex_lock(m) == PLCTAG_STATUS_OK)                                                               \
        for(bool LINE_ID(cb_held_) = true; LINE_ID(cb_held_); LINE_ID(cb_held_) = false, mutex_unlock(m)) \
            for(bool LINE_ID(cb_body_) = true; LINE_ID(cb_body_); LINE_ID(cb_body_) = false)
```

The outer `for` unlocks when its body ends; `break` and `continue` leave only the inner `for`, so they still reach the unlock. `mutex_lock()` fails when this thread already holds the lock (A27), in every build. Every API function has the same shape:

```c
extern int32_t plc_tag_abort(int32_t tag_id)
{
    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;

    critical_block(&lib.mu) {
        rc = abort_locked(tag_id);
    } else {
        pdebug(DEBUG_ERROR, tag_id, "Unable to take the library lock.");
    }

    return rc;
}
```

A33. Functions named `*_locked` run with the lock held and never take or release it, except through `cond_wait` in the wait helpers (A19). Early returns inside them cannot leak the lock. API functions never call API functions: code that two of them share is a `_locked` function, so no path takes the lock twice. The lock is not recursive: a recursive lock would hide a double take, and `cond_wait` releases only one level of it, so a wait nested in a second hold would keep the lock and hang. `api_find_locked(id)` is the one way an API call gets a tag: `NULL` unless the library is `RUNNING` and the ID is a live tag.

## Tags

```c
typedef struct tag_t {
    struct tag_t *next;          /* lib.tags */
    struct conn_t *conn;         /* NULL once destroyed: only create attaches, only destroy detaches */
    const tag_op_t *op;          /* the operation in progress (A32); NULL when none */
    bytes_t *attrs;              /* the attribute string, as given (A28, A29) */
    bytes_t *data;               /* the app's view; NULL until the create succeeds */
    bytes_t *write_buf;          /* the commit: data as it was at plc_tag_write() */
    tag_callback_t fn;           /* NULL: no events (A15) */
    void *userdata;
    uint64_t op_id;              /* the current or last operation, unique (A32) */
    int32_t id;
    int32_t refs;
    int32_t last_rc;             /* result of the last operation */
    uint8_t type_bytes[4];       /* from the create read; sent back in writes */
    uint8_t type_len;
    bool events_lost;
} tag_t;
```

A7. A tag's state is derived from fields it needs anyway; there is no state field to keep in step with them.

| State | Derived from |
|---|---|
| Operation in progress (create, read or write) | `t->op != NULL` |
| Create failed, final | `t->op == NULL` and `t->data == NULL` |
| Ready | `t->op == NULL` and `t->data != NULL` |
| Destroyed | `t->conn == NULL` |

`plc_tag_status()` is `t->op ? PLCTAG_STATUS_PENDING : t->last_rc`. A destroyed tag cannot come back: only create sets `conn`.

A5. Tag list: one singly linked list `lib.tags`. `find(id)` walks it. Unlink walks it with a `tag_t **` so the head needs no special case. Destroyed tags are never on the list, so `find()` never returns one.

A6. References: every tag pointer kept across an unlock holds a reference. Holders: the tag list (1) and each API call waiting on the tag (1). `tag_hold()` and `tag_release()` are the only code that changes `refs`; `tag_release()` frees the tag at 0. The wait helpers (A19) take and drop their own reference, so a caller cannot forget it.

A8. IDs: `lib.next_id` starts at a random positive value the first time the library starts in this load, and is never reset. A new ID is the next value, wrapping from `INT32_MAX` to 1, skipping any value `find()` returns (R13).

A9. The tag count is derived, not kept: tags on the list plus `DESTROYED` entries in the ring. A create when it reaches `MVP_MAX_TAGS` returns `PLCTAG_ERR_NO_RESOURCES` (M5).

## Operations

A32. What varies by operation sits in a small table of function pointers, one per kind:

```c
typedef struct {
    int32_t started_event;       /* 0: none (create) */
    int32_t completed_event;     /* CREATED, READ_COMPLETED, WRITE_COMPLETED */
    plctag_error_code_t (*encode)(tag_t *t, byte_slice_t out, byte_slice_t *rest);
    plctag_error_code_t (*complete)(tag_t *t, cip_reply_t *reply);
} tag_op_t;

static const tag_op_t create_op;   /* encode: Read Tag;  complete: store type, allocate data and write_buf, copy */
static const tag_op_t read_op;     /* encode: Read Tag;  complete: length must equal data->len, copy */
static const tag_op_t write_op;    /* encode: Write Tag from write_buf;  complete: nothing to store */
```

Two functions are the only writers of `t->op` and `t->op_id`:

```
op_start(t, op):  t->op = op; t->op_id = ++lib.next_op_id; push started_event (if any)
op_end(t, rc):    t->last_rc = rc; push completed_event with rc; t->op = NULL; broadcast
```

Every started operation therefore ends exactly once, with its completion event. A success, a PLC error, an abort (`PLCTAG_ERR_ABORT`), a timeout (`PLCTAG_ERR_TIMEOUT`) and a destroy all end through `op_end()`; there is no separate abort event. `op_id` comes from a 64-bit counter that is never reset, so it never repeats: it orders sending (A13) and matches replies (A14).

## Connections

```c
typedef struct conn_t {
    struct conn_t *next;         /* lib.conns */
    bytes_t *attrs;              /* copy of the attribute string of the create that made it (A28) */
    int64_t retry_at_ms;         /* no socket: when to connect again */
    int64_t deadline_ms;         /* 0: nothing outstanding */
    uint64_t out_op_id;          /* the operation whose request is out; 0: none */
    size_t step;                 /* setup steps done; CONN_STEP_COUNT: up (A12) */
    size_t tx_len;
    size_t tx_off;
    size_t rx_len;
    sock_t sock;                 /* SOCK_INVALID: no connection */
    int32_t refs;                /* tags using it */
    uint32_t session;
    uint32_t conn_id_ot;
    uint32_t conn_id_to;
    uint16_t seq;
    uint8_t tx[MVP_FRAME_MAX];
    uint8_t rx[MVP_FRAME_MAX];
} conn_t;
```

A10. Connection list: one singly linked list `lib.conns`. The key is the address and port from `gateway` plus the encoded `path`. `conn_matches(c, attrs)` derives both from `c->attrs` and from the new create's string into stack buffers and compares them, so `10.0.0.1` and `10.0.0.1:44818` match. Create finds or adds under the lock. The connection's own copy of the string outlives the tag that made it; the IO thread derives the address at each connect and the path at each Forward Open.

A11. Lifetime: `tag_attach_conn()` and `tag_detach_conn()` are the only code that sets `t->conn` and changes `c->refs`. Only the IO thread frees a connection: when `refs` is 0 it closes the socket (no Forward Close), unlinks and frees it. The IO thread keeps connection pointers across `poll()`; nothing else does.

A12. Setup is a fixed sequence of steps, not a state enum:

```c
typedef struct {
    const char *name;                                           /* for log lines */
    plctag_error_code_t (*start)(conn_t *c);                    /* send, set deadline_ms */
    plctag_error_code_t (*finish)(conn_t *c, byte_slice_t frame);
} conn_step_t;

static const conn_step_t conn_steps[] = {
    { "connect",      tcp_connect_start,   tcp_connect_finish },   /* finish: on the first POLLOUT; frame empty */
    { "register",     register_start,      register_finish },      /* stores session */
    { "forward open", forward_open_start,  forward_open_finish },  /* stores the connection IDs */
};
```

`c->step` counts the steps done; the connection is up exactly when `c->step == CONN_STEP_COUNT`. A step's `finish()` returning OK adds 1 to `step` and clears `deadline_ms`; any error goes to `conn_fail()`. `conn_fail()` is the one failure path: close the socket, `step = 0`, `deadline_ms = 0`, `out_op_id = 0`, `retry_at_ms = now + MVP_RETRY_MS`. Its causes: a connect or socket error, a close, a deadline passed (`MVP_REQUEST_TIMEOUT_MS`), a Forward Open rejection, any frame that is malformed or not the one expected (M10). A tag whose request was out still has its operation in progress, so it is sent again after the reconnect with no special code.

A13. One request in flight per connection. When the connection is up and nothing is outstanding, `send_next_op()` picks, among tags with this connection and an operation in progress, the one with the smallest `op_id`, so tags are sent in the order their operations started (M6). It calls `t->op->encode()` into `tx`, then sets `out_op_id = t->op_id`, the sequence number and `deadline_ms`. An encode error (a write too large, M4) ends that operation with `op_end(t, rc)` and nothing is sent.

A14. Reply matching: `inflight` does not exist. The tag says what it wants (an operation in progress); the connection says what is on the wire (`out_op_id`). A reply must carry `conn_id_to` and the expected sequence number, or `conn_fail()`. Then `out_op_id` and `deadline_ms` are cleared, and the tag with an operation in progress and `op_id` equal to the old `out_op_id` is found by a scan. No match (the operation was aborted, timed out, or its tag destroyed) drops the reply: abort and destroy never touch the connection, and an ended operation's ID never returns. A match ends the operation:

```
rc = the CIP status mapped to an error; partial transfer (0x06) ──► PLCTAG_ERR_TOO_LARGE
rc == OK ──► rc = t->op->complete(t, &reply)
op_end(t, rc)
```

## Callback ring

```c
typedef struct {
    tag_callback_t fn;           /* never NULL */
    void *userdata;
    int32_t id;
    int32_t event;
    int32_t status;
} cb_entry_t;
```

A15. `lib.ring` is a fixed array of `MVP_RING_SIZE = 2 * MVP_MAX_TAGS + 1024` entries, with `head` and `count`. Entries copy `fn` and `userdata`, so `DESTROYED` can be delivered after the tag is freed.

- `push(t, event, status)`: nothing when `t->fn` is NULL. `need` is 1, or 2 when `t->events_lost` is set (an `EVENTS_LOST` entry goes first). A normal event is stored only if `count + need <= MVP_RING_SIZE - 2 * MVP_MAX_TAGS`; otherwise it sets `t->events_lost` and is dropped (R4).
- `push_destroyed(t)` ignores the limit, pushes `EVENTS_LOST` first when `t->events_lost` is set, then `DESTROYED`. The last `2 * MVP_MAX_TAGS` entries are its reserve: each of at most `MVP_MAX_TAGS` tags (A9) uses at most 2.
- `ring_has(id)` walks the queued entries. Nothing is ever removed except by the callback thread, so there is no cancel.

## IO thread

A16. Loop:

```
critical_block(&lib.mu) {
    while(!lib.stop) {
        now = time_ms()
        for each connection (walk with conn_t **):
            refs == 0                              ──► close, unlink, free; continue
            deadline_ms and now > deadline_ms      ──► conn_fail()
            no socket and now < retry_at_ms        ──► continue
            deadline_ms                            ──► continue        /* something outstanding */
            step < CONN_STEP_COUNT                 ──► conn_steps[step].start(c)
            else                                   ──► send_next_op(c)
        fill pollfd from the connections with a socket: POLLIN, plus POLLOUT while connecting or tx is pending
        cond-free unlock; sock_poll(fds, n, MVP_TICK_MS); relock      /* n == 0: sleep MVP_TICK_MS */
        for each fd with events: step 0 finishes on POLLOUT; send the rest of tx; recv into rx;
            for each whole frame in rx: step < CONN_STEP_COUNT ? conn_steps[step].finish(c, frame) : reply (A14)
    }
    close and free every connection
}
```

There is no wake socket and no timer structure. A new operation waits at most `MVP_TICK_MS` (10 ms) to be noticed. Under load the next request goes out in the same pass that handles the previous reply. The unlock around `sock_poll()` is the one place the IO thread releases the lock; A27 checks it.

## Attributes

A28. Attribute strings are kept as given and never parsed into storage.

- A tag keeps its attribute string exactly as given, as a `bytes_t` (A29). A connection keeps a copy of the string of the create that made it.
- Nothing derived from them is stored. The tag name, `elem_count`, gateway address and port, and route path are derived again each time they are needed (each request, connect, Forward Open, connection match, attribute get). Only what the PLC reports (`type_bytes`, the data size) is stored.
- One fixed table, in `attr.c`, defines every attribute the MVP knows. Code names attributes by `attr_id_t`, so a misspelled attribute is a compile error, not a silent default.

```c
typedef enum {
    ATTR_NONE = -1,
    ATTR_PROTOCOL, ATTR_PLC, ATTR_GATEWAY, ATTR_PATH, ATTR_NAME,
    ATTR_ELEM_COUNT, ATTR_ELEM_SIZE, ATTR_SIZE, ATTR_USE_CONNECTED_MSG, ATTR_DEBUG,
    ATTR_VERSION_MAJOR, ATTR_VERSION_MINOR, ATTR_VERSION_PATCH,
    ATTR_COUNT
} attr_id_t;

typedef enum { ATTR_TYPE_INT, ATTR_TYPE_STR, ATTR_TYPE_CHOICE } attr_type_t;

#define ATTR_IN_STRING (1u << 0)     /* may appear in a tag string */
#define ATTR_REQUIRED  (1u << 1)     /* must appear in a tag string */
#define ATTR_READABLE  (1u << 2)     /* plc_tag_get_int_attribute() */
#define ATTR_RUNTIME   (1u << 3)     /* plc_tag_set_int_attribute() */
#define ATTR_LIBRARY   (1u << 4)     /* ID 0, not a tag */

typedef struct {
    const char *name;                /* canonical: ASCII lowercase, no '_' */
    const char *const *choices;      /* CHOICE: NULL-terminated accepted values */
    int64_t min, max;                /* INT: value range; STR: length range */
    int64_t def;                     /* INT: value when absent */
    attr_type_t type;
    uint32_t flags;
} attr_def_t;

static const char *const protocol_choices[] = { "ab_eip", "ab-eip", NULL };

static const attr_def_t attr_defs[ATTR_COUNT] = {
    [ATTR_PROTOCOL]   = { "protocol",  protocol_choices, 0, 0, 0, ATTR_TYPE_CHOICE, ATTR_IN_STRING | ATTR_REQUIRED },
    [ATTR_GATEWAY]    = { "gateway",   NULL, 7, 21, 0, ATTR_TYPE_STR, ATTR_IN_STRING | ATTR_REQUIRED },
    [ATTR_ELEM_COUNT] = { "elemcount", NULL, 1, 65535, 1, ATTR_TYPE_INT, ATTR_IN_STRING | ATTR_READABLE },
    [ATTR_DEBUG]      = { "debug",     NULL, 0, 5, 0, ATTR_TYPE_INT, ATTR_IN_STRING | ATTR_READABLE | ATTR_RUNTIME | ATTR_LIBRARY },
    /* ... one row per attribute in MVP_requirements.md */
};
```

Functions, all in `attr.c`, pure: no lock, no allocation, no state.

- `attr_find(name)` returns the `attr_id_t` for a name, or `ATTR_NONE`. It canonicalizes into a stack buffer (lowercase ASCII, `_` dropped, R17); a name too long for the buffer matches nothing.
- `attr_parse(def, value, &int_out, &str_out)` is the one value parser:
  - INT: optional `-`, then decimal digits only, overflow checked before each multiply, then the range;
  - STR: the length range;
  - CHOICE: one of `choices`, ignoring case; the result is its index.
  - Anything else is `PLCTAG_ERR_BAD_PARAM` (M10).
- `attr_check(attrs)` runs at the start of create and walks the string once:
  - every pair has a non-empty name, `=` and a non-empty value;
  - the name is known and `ATTR_IN_STRING` (else `PLCTAG_ERR_UNSUPPORTED`, M7);
  - `attr_parse()` accepts the value;
  - every `ATTR_REQUIRED` name is present.
  - Values with their own syntax are then checked by their parser into stack buffers: gateway (M2), path (M3), tag name.
- `attr_get_int(attrs, id, &out)` and `attr_get_str(attrs, id, &slice)` find the last pair whose name is `id` and run the same `attr_parse()`. An absent INT gets `def`; an absent STR is `PLCTAG_ERR_NOT_FOUND`. They return a status and pass the value through the pointer. Because `attr_check()` and the getters share one parser, a string that passed the check cannot fail a later get.
- `plc_tag_get_int_attribute()` and `plc_tag_set_int_attribute()`:
  - `attr_find()` the name;
  - check `ATTR_READABLE` or `ATTR_RUNTIME`, and `ATTR_LIBRARY` against the ID being 0;
  - range-check a set with `def->min` and `def->max`;
  - then read or set the value for that ID.
  - The only runtime value, `debug`, is the log level (A30). Tag values come from the string (`elem_count`) or from `t->data->len` (`size`, `elem_size`).

## Owned and borrowed bytes

A29. Two types carry every byte array.

```c
typedef struct {
    uint32_t len;                    /* set once by bytes_alloc(); never changed */
    uint8_t data[];
} bytes_t;
```

- Owned: `bytes_t`, in `bytes.h`.
  - `bytes_alloc(len)` makes one zeroed allocation of `sizeof(bytes_t) + len + 1`. The extra byte is a NUL, so a string kept in a `bytes_t` can go to C functions. It returns NULL when `len > MVP_BYTES_MAX` (64 KiB), so the size arithmetic cannot overflow.
  - `bytes_from_str()` copies a C string; `bytes_free()` frees.
  - `bytes_check(b, offset, n)` is true only when `b` is not NULL, `offset >= 0`, `n >= 0` and `offset + n <= b->len`, computed in `int64_t`. Every getter, setter, raw byte copy and buffer copy goes through it.
  - The length lives only in the `bytes_t`; no other field holds a buffer's size, so a size and its buffer cannot disagree.
- Borrowed: `byte_slice_t` from `src/utils/byte_slice.h`.
  - Views into a `bytes_t`, `rx`, `tx` or an attribute string, with bounds-checked readers and writers that carry their error to the end of a chain.
  - Used by `cip.c` for every encode and parse, and by `attr.c` for names and values.
  - Never stored in a struct (its contract): a slice lives in one function.
- Fixed buffers whose size never changes stay fixed arrays (`rx`, `tx`, the ring, `type_bytes`) and are read and written through slices.

## Protocol code

A17. `cip.c` holds pure functions with no lock and no state: encode RegisterSession, Large Forward Open, Read Tag (0x4C) and Write Tag (0x4D) inside SendUnitData; encode a tag name into a symbolic path, straight into the request; encode a numeric route path; split a frame from `rx`. `cip_parse_reply()` returns a `cip_reply_t` holding only checked values (status, extended status, and a slice of the data already bounds-checked), so nothing after it touches raw bytes or checks them again. Every read and write of wire data goes through `byte_slice_t` (A29). Formats as today's code in `backup/src/libplctag/protocols/ab/`.

## API calls

A18. Create:

```
timeout < 0 ──► BAD_PARAM; timeout > 0 on a library thread ──► NOT_ALLOWED
attr_check(attrs) (no lock, A28): M1 to M3, M7, M10
prepare (no lock): t = mem_alloc, t->attrs = bytes_from_str(attrs); any failure ──► free what was made, NO_MEM
critical_block:
    STOPPED ──► start (A24); STARTING ──► cond_wait until it ends; SHUTTING_DOWN ──► NOT_ALLOWED
    tag count (A9) == MVP_MAX_TAGS ──► NO_RESOURCES
    c = find or add the connection (a new one was prepared before the lock)
    publish: refs = 1; id (A8); tag_attach_conn(t, c); link; op_start(t, &create_op)
    timeout 0 ──► t->fn = fn, t->userdata = userdata; return id      /* async: every event */
    rc = wait_op_locked(t, timeout)                                  /* A19; sync: fn stays NULL, no events */
    rc == OK ──► t->fn = fn, t->userdata = userdata; push CREATED(OK); return id
    t->conn ──► destroy_locked(t)                                    /* failed or timed out: no callback ever runs */
    return rc
```

Steps that can fail (checks, allocations) run before anything is linked; linking cannot fail, so there is no rollback. A failed sync create never sets `fn`, so its callback is never called (create row).

A19. Read and write:

```
timeout < 0 ──► BAD_PARAM; timeout > 0 on a library thread ──► NOT_ALLOWED
critical_block:
    t = api_find_locked(id) ──► NOT_FOUND
    t->op ──► BUSY
    !t->data ──► t->last_rc                          /* the create failed; final */
    write: copy data ──► write_buf                   /* the commit, R14 */
    op_start(t, &read_op or &write_op)               /* pushes READ_STARTED or WRITE_STARTED after the commit */
    timeout 0 ──► PENDING
    rc = wait_op_locked(t, timeout)

wait_op_locked(t, timeout):
    my = t->op_id; tag_hold(t)
    while(t->op and t->op_id == my): cond_wait until the deadline ── deadline ──► op_end(t, TIMEOUT)
    rc = t->conn ? t->last_rc : PLCTAG_ERR_ABORT     /* destroyed meanwhile */
    tag_release(t); return rc
```

If another thread starts and finishes a second operation on the tag before the waiter wakes, the waiter returns that later result.

A20. Abort: `abort_locked(id)` is `t = api_find_locked(id)`, then `if(t->op) op_end(t, PLCTAG_ERR_ABORT)`. The operation ends with its own completion event carrying `PLCTAG_ERR_ABORT`. It completes under the lock (R10); the connection is not touched (A14).

A21. Destroy:

```
destroy_locked(t):
    t->op ──► op_end(t, PLCTAG_ERR_ABORT)
    unlink; tag_detach_conn(t)
    push_destroyed(t); t->fn = NULL                  /* nothing can follow DESTROYED (R6) */
    tag_release(t)                                   /* the list's reference */

plc_tag_destroy(id):
    critical_block:
        t = api_find_locked(id); t ──► destroy_locked(t)
        not on the callback thread ──► while(ring_has(id) or cb_running == id) cond_wait
    t ? OK : NOT_FOUND
```

The wait also covers shutdown getting there first: its `DESTROYED` for the ID is still queued.

A22. Data access. `tag_read_bytes(id, offset, buf, n)` and `tag_write_bytes(id, offset, buf, n)` are the only code that touches `t->data`: `critical_block`, `api_find_locked()`, `bytes_check()`, copy. The typed getters and setters are short wrappers that convert byte order with `byte_slice` readers and writers, so bounds checking and R14 live in one place. `plc_tag_status()`, `plc_tag_get_size()` (`t->data ? t->data->len : 0`) and the attribute calls run entirely under the lock and keep no reference.

## Callback thread

A23. Loop:

```
thread name = "cb"
critical_block(&lib.mu) {
    for(;;) {
        while(count == 0 and !lib.stop) cond_wait
        count == 0 ──► break
        e = pop
        cb_running = e.id; unlock; e.fn(e.id, e.event, e.status, e.userdata); relock; cb_running = 0
        broadcast
    }
}
```

It exits only when the ring is empty, so every `DESTROYED` pushed by shutdown is delivered.

## Start and shutdown

A24. Start, inside a create, under the lock: on the first start, initialize `lib.mu` (A27) and `lib.cv` (Linux and BSD need `CLOCK_MONOTONIC` set through a condattr) and the random `next_id`; neither is ever reset. `STARTING`; start the IO and callback threads (they block on the lock until it is released); then `RUNNING`, broadcast. If the second thread fails to start: `lib.stop = true`, broadcast, unlock, join the first, lock, `lib.stop = false`, `STOPPED`, broadcast, return `PLCTAG_ERR_THREAD_CREATE`. Only this failure path makes `STARTING` visible; creates that see it wait (A18), shutdown returns `PLCTAG_ERR_BUSY`.

A25. Shutdown:

```
on a library thread ──► NOT_ALLOWED
critical_block:
    STOPPED ──► OK; STARTING or SHUTTING_DOWN ──► BUSY
    SHUTTING_DOWN
    while(lib.tags) destroy_locked(lib.tags)       /* operations end with ABORT; waiters return ABORT */
    lib.stop = true; broadcast
join the IO thread (closes and frees every connection)
join the callback thread (drains the ring)
critical_block:
    while(tag_allocs > 0) cond_wait                /* waiters release their references */
    lib.stop = false; STOPPED; broadcast
```

## Logging

A30. `debug.h` and `debug.c`: the old logger in `backup/src/utils/` without modules, rate limiting, logger callback or buffering setup.

```c
typedef enum { DEBUG_NONE, DEBUG_ERROR, DEBUG_WARN, DEBUG_INFO, DEBUG_DETAIL, DEBUG_SPEW } debug_level_t;

#define pdebug(level, tag_id, ...)                                                     \
    do {                                                                               \
        if((level) <= PLCTAG_COMPILE_DEBUG_LEVEL && (level) <= debug_get_level()) {    \
            debug_log(__FILE__, __func__, __LINE__, (level), (tag_id), __VA_ARGS__);   \
        }                                                                              \
    } while(0)

#define pdebug_dump_bytes(level, tag_id, slice) /* same guard; hex lines of the slice */

extern debug_level_t debug_get_level(void);
extern plctag_error_code_t debug_set_level(int32_t level);   /* 0 to 5, else PLCTAG_ERR_OUT_OF_BOUNDS */
```

- One line per call, built in a stack buffer and written with one `fputs()` to stderr:
  `2026-12-09 10:11:12.123456 io tag(5) DETAIL io.c:send_next_op:212 Sent read request.`
  Wall-clock time, thread name (A1), tag ID, level, file (basename of `__FILE__`), function, line, message. The prefix is formatted first and the message after it with `vsnprintf()`, so the app's text is never part of a format string. A line too long for the buffer is cut and ends with `...`.
- `PLCTAG_COMPILE_DEBUG_LEVEL` (CMake `MAX_DEBUG_LEVEL`) removes calls above it at compile time.
- The level is the one atomic in the library (A2): `pdebug()` reads it on every thread, with and without the lock, and taking the lock to read it would make logging under the lock recursive. `plc_tag_set_debug_level()`, the `debug` attribute and `debug=` in a tag string all go through `debug_set_level()`.
- Time: `clock_gettime(CLOCK_REALTIME)` and `localtime_r()`, or `GetSystemTimePreciseAsFileTime()` and `FileTimeToSystemTime()`, one inline `#ifdef` (A26).

## Native calls

A26. No platform layer: the old `platform.h` is not used. The code calls the OS directly. Where Linux, BSD, macOS and Windows differ, it uses an inline `#ifdef _WIN32` when the difference is in one or two places, and otherwise a small `static inline` wrapper or a `#define` in `native.h`. Each wrapper is a few lines.

| Need | Wrapper or name | POSIX (Linux, BSD, macOS) | Windows |
|---|---|---|---|
| Mutex, error-checking (A27) | `mutex_t`, `mutex_init()`, `mutex_lock()`, `mutex_unlock()` | `pthread_mutex_t` of type `PTHREAD_MUTEX_ERRORCHECK`, from `mutex_init()` at the first start; a second lock by the owner returns `EDEADLK` | `SRWLOCK` plus an owner thread ID: `mutex_lock()` returns an error when the caller is the owner, then acquires and records itself; `mutex_unlock()` clears the owner |
| Condition variable | `cond_t`, `cond_init()`, `cond_wait_ms()`, `cond_broadcast()` | `pthread_cond_t`. Linux and BSD: `CLOCK_MONOTONIC` through a condattr, `pthread_cond_timedwait()`. macOS: `pthread_cond_timedwait_relative_np()` | `CONDITION_VARIABLE`, `SleepConditionVariableSRW()` |
| Thread | `thread_t`, `thread_start()`, `thread_join()` | `pthread_create()`, `pthread_join()` | `CreateThread()`, `WaitForSingleObject()`, `CloseHandle()` |
| Thread-local name (A1) | `#define THREAD_LOCAL` | `_Thread_local` | `__declspec(thread)` |
| Memory | `mem_alloc()` (zeroed), `mem_free()` | `calloc()`, `free()` | same |
| Time | `time_ms()` | `clock_gettime(CLOCK_MONOTONIC)` | `GetTickCount64()` |
| Line IDs for macros | `LINE_ID(base)` | token paste with `__LINE__` | same |
| Sockets, in `io.c` only | `#define`s for the names that differ: `sock_t`, `SOCK_INVALID`, `sock_close`, `sock_poll`, `sock_errno` | `int`, `close()`, `poll()`, `errno` | `SOCKET`, `closesocket()`, `WSAPoll()`, `WSAGetLastError()` |

The memory and thread wrappers are also where tests hook in: debug builds count live allocations (W2, X1) and can make a thread start fail (W4). Also in `io.c`, inline `#ifdef`: non-blocking mode (`fcntl()` or `ioctlsocket()`), and `WSAStartup()` and `WSACleanup()` at start and shutdown. `sock_poll()` sleeps when it has no sockets, because `WSAPoll()` rejects an empty set.

## Files

| File | Contents |
|---|---|
| `lib.c` | API functions, library state, tags, IDs, operations (A32), ring, callback thread, start, shutdown |
| `io.c` | IO thread, connections, setup steps, reply matching |
| `cip.c` | Encode and parse (A17) |
| `attr.c` | The attribute table and functions (A28) |
| `debug.c`, `debug.h` | Logging (A30) |
| `bytes.h` | `bytes_t` (A29) |
| `src/utils/byte_slice.h` | Existing: `byte_slice_t` (A29) |
| `native.h` | A26: the wrappers and `#define`s; `critical_block()` (A31) |

`libplctag.h` is unchanged except for `PLCTAG_EVENT_EVENTS_LOST`.

## Checks

A27. The lock is error-checking in every build (A26). `mutex_lock()` by the thread that already holds it returns `PLCTAG_ERR_MUTEX_LOCK` instead of deadlocking, so `critical_block()`'s `else` runs and logs it. Debug builds also assert that this thread does not hold the lock in `sock_poll()`, the callback call, thread join and sleep. The stress tests run debug builds, so an A3 break fails a test instead of hiding until it deadlocks.

A34. Every `if`, `else`, `for`, `while` and `do` body has braces. The `lint` target runs clang-tidy's `readability-braces-around-statements` with `.clang-tidy` at the repository root, warnings as errors, over the library sources. Statements from a macro expansion are not checked, so the `for` loops inside `critical_block()` pass; its own body and `else` are written with braces at the call site. `-Wall` turns on GCC's `-Wparentheses` and clang's `-Wdangling-else`, which catch an outer `else` binding to the macro's `if`.

## Ceilings

Each is a deliberate simplification; the upgrade is the matching piece of [simplified_libplctag_architecture.md](simplified_libplctag_architecture.md).

| Simplification | Ceiling | Upgrade |
|---|---|---|
| One lock | Getter-heavy app threads compete with the IO thread | Tag data lock |
| Scans of tags and connections | O(tags) per API call, per IO pass and per reply | Lookup table, due-time queue |
| One request in flight per connection, no packing | Throughput per connection is one round trip per tag | Packing, several requests in flight |
| 10 ms tick, no wake socket | Up to 10 ms added to an operation on an idle connection | Wake socket |
| Broadcast to all waiters | Every waiter wakes on every change | Per-tag wait buckets |
| No Forward Close | The PLC holds a closed connection until its own timeout | Forward Close at connection close |
