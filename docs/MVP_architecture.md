# libplctag MVP Architecture

Requirements: [MVP_requirements.md](MVP_requirements.md). Tests: [MVP_tests.md](MVP_tests.md). Code follows [MVP_coding_guidelines.md](MVP_coding_guidelines.md).

Target: about 1000 tags on about 10 connections. Performance is not a goal. Each choice is the one with the least code that is easiest to write correctly and test: one lock, linked lists with pointers, linear scans, one request in flight per connection, a fixed poll tick. Between CPU time and memory, spend CPU time: keep the attribute string as given and derive values from it each time they are needed (A28). Errors are prevented by construction where possible: a state or a count is derived from fields that already exist rather than stored beside them, no tag pointer is kept across an unlock (so tags need no reference counts), each kind of change has one funnel function, and what varies by kind sits behind a function pointer instead of a `switch`. Facets are numbered `A1` and up; [MVP_tests.md](MVP_tests.md) maps each one to its tests.

## Threads

- API calls run on the caller's thread.
- IO thread: connections, sockets, requests and replies, timeouts.
- Callback thread: runs callbacks, with the lock released.

A1. Each thread has a thread-local name, `"app"` by default; the IO and callback threads set `"io"` and `"cb"` at start, and the thread-local `on_lib_thread` in `lib.c`. Calls that can block return `PLCTAG_ERR_NOT_ALLOWED` on a library thread (R9). Log lines show the name (A30). `check_timeout(timeout)` is the one timeout check, used by create, read and write: a negative timeout is `PLCTAG_ERR_BAD_PARAM`; a positive one on a library thread is `PLCTAG_ERR_NOT_ALLOWED`.

## The lock

A2. One mutex `lib.mu` and one condition variable `lib.cv` guard all library state: the library state, the tag and connection lists, every tag and connection field, the callback ring, every counter. No other locks. The atomics are the logging state (A30: the level, the module levels, the logger state and its active count) and the debug allocation count `mem_live_count` (A27), which `mem_alloc()` and `mem_free()` change on any thread, with or without the lock.

A3. The lock is held only while touching memory. It is never held across `poll()`, a callback, a thread join, or a sleep. Starting a thread does not wait for the new thread, so A24 starts both threads under the lock, and never taken twice. `cond_wait` releases it. Sockets are non-blocking, so `connect()`, `send()` and `recv()` run under it. Log lines go to stderr under it, so a stderr reader that stops reading stops the library (Ceilings). One lock, never nested and never held while waiting on another thread, cannot deadlock (R3).

A4. Every change that someone may wait for is followed by `cond_broadcast(lib.cv)`: an operation ends (`op_end()`, A32), a tag is destroyed, the callback thread pops an entry or returns from a callback, the library state changes. Waiters check their condition again after each wake.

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

A33. Functions named `*_locked` run with the lock held and never take or release it, except through `cond_wait` in the wait helpers (A19). Early returns inside them cannot leak the lock. API functions never call API functions: code that two of them share is a `_locked` function, so no path takes the lock twice. The lock is not recursive: a recursive lock would hide a double take, and `cond_wait` releases only one level of it, so a wait nested in a second hold would keep the lock and hang. `find(id)` is the one way to get a tag. It needs no check of the library state: tags are linked only while `RUNNING`, and shutdown empties the list in the same lock hold in which it leaves `RUNNING`.

## Tags

```c
typedef struct tag_t {
    struct tag_t *next;          /* lib.tags */
    struct conn_t *conn;         /* set once by create; never changes */
    const tag_vtable_t *ops;        /* the protocol's operations (A32); set once by create */
    const op_kind_t *op;          /* the operation in progress (A32); NULL when none */
    byte_buf_t *attrs;              /* the attribute string, as given (A28, A29) */
    byte_buf_t *data;               /* the app's view; NULL until the create succeeds */
    byte_buf_t *write_buf;          /* the commit: data as it was at plc_tag_write() */
    byte_buf_t *type;               /* from the create read; sent back in writes */
    tag_callback_t fn;           /* NULL: no events (A15) */
    void *userdata;
    uint64_t op_id;              /* the current or last operation, unique (A32) */
    int32_t id;
    int32_t last_rc;             /* result of the last operation */
    bool events_lost;
} tag_t;
```

A7. A tag's state is derived from fields it needs anyway; there is no state field to keep in step with them.

| State | Derived from |
| --- | --- |
| Operation in progress (create, read or write) | `t->op != NULL` |
| Create failed, final | `t->op == NULL` and `t->data == NULL` |
| Ready | `t->op == NULL` and `t->data != NULL` |

`plc_tag_status()` is `t->op ? PLCTAG_STATUS_PENDING : t->last_rc`. A destroyed tag is unlinked and freed at once (A21), so there is no state for it. `data`, `write_buf` and `type` are allocated together by `create_op`'s `complete()`, so `data` stands for all three.

A5. Tag list: one singly linked list `lib.tags`. `find(id)` walks it. Unlink walks it with a `tag_t **` so the head needs no special case. A destroyed tag is freed, so `find()` cannot return one.

A6. No tag pointer outlives an unlock. Code holding the lock may keep a `tag_t *` in a local variable. The three places that release it keep only numbers: the wait helper (A19) keeps the tag's ID and `op_id` and calls `find()` again after each wake; the IO thread's `poll()` (A16) and the callback call (A23) hold no tag at all. None of the three takes a `tag_t *` parameter. So a destroy can free a tag at once, and tags need no reference counts. The cost is one scan of the tag list per wake.

A8. IDs: `lib.next_id` starts at a random positive value (`random_u64()`) the first time the library starts in this load, and is never reset. A new ID is the next value, wrapping from `INT32_MAX` to 1, skipping any value `find()` returns (R13).

Every public call that takes a tag ID checks it first, before the lock or any other work: an ID of 0 or below returns at once with the call's error value (`PLCTAG_ERR_NOT_FOUND`, or the getter's error value). The attribute calls use ID 0 for the library, so they return at once only for an ID below 0.

A9. The tag count is derived, not kept: tags on the list plus `DESTROYED` entries in the ring. A create when it reaches `MVP_MAX_TAGS` returns `PLCTAG_ERR_NO_RESOURCES` (M5).

## Operations

A32. What varies by operation sits in a small table of function pointers, one per kind. `tag_t`, `op_kind_t` and `tag_vtable_t` are in `lib/tag.h`, shared by `lib.c` and the protocol code. The tables themselves are the protocol's, in `protocols/cip/cip_ops.c`, so `lib.c` knows no protocol: create sets `t->ops = &cip_tag_ops`, and from then on `lib.c` reaches the operations only through `t->ops`.

```c
typedef struct {
    int32_t started_event;       /* 0: none (create) */
    int32_t completed_event;     /* CREATED, READ_COMPLETED, WRITE_COMPLETED */
    byte_slice_t (*encode)(const tag_t *t, byte_slice_t out, uint32_t session, uint32_t conn_id_ot, uint16_t seq);
    plctag_error_code_t (*complete)(tag_t *t, const struct cip_reply_t *reply);
} op_kind_t;

typedef struct {
    const op_kind_t *create;      /* encode: Read Tag;  complete: store type, allocate data and write_buf, copy */
    const op_kind_t *read;        /* encode: Read Tag;  complete: length must equal data->len, copy */
    const op_kind_t *write;       /* encode: Write Tag from write_buf;  complete: nothing to store */
} tag_vtable_t;

extern const tag_vtable_t cip_tag_ops;   /* protocols/cip/cip_ops.c */
```

`encode()` works like the `cip.c` encoders: it returns what is left of `out`, or an error slice. It gets the connection's three values, not the connection, so `conn_t` stays private to `io.c` and an operation cannot change a connection. `complete()` checks the reply's service against its operation (`PLCTAG_ERR_BAD_REPLY` otherwise).

`tag.h` also declares the two `lib.c` functions that the protocol code calls: `tag_list_locked()`, the head of `lib.tags`, and `op_end_locked()`.

Two functions are the only writers of `t->op` and `t->op_id`:

```text
op_start(t, op):  t->op = op; t->op_id = ++lib.next_op_id; push started_event (if any)
op_end(t, rc):    t->last_rc = rc; push completed_event with rc; t->op = NULL; broadcast
```

Every started operation therefore ends exactly once, with its completion event. A success, a PLC error, an abort (`PLCTAG_ERR_ABORT`), a timeout (`PLCTAG_ERR_TIMEOUT`) and a destroy all end through `op_end()`; there is no separate abort event. `op_id` comes from a 64-bit counter that is never reset, so it never repeats: it orders sending (A13) and matches replies (A14).

## Connections

```c
typedef struct conn_t {
    struct conn_t *next;         /* conns, in io.c */
    int64_t retry_at_ms;         /* no socket: when to connect again */
    int64_t deadline_ms;         /* 0: nothing outstanding */
    uint64_t out_op_id;          /* the operation whose request is out; 0: none */
    size_t step;                 /* setup steps done; CONN_STEP_COUNT: up (A12) */
    sock_t sock;                 /* SOCK_INVALID: no connection */
    uint32_t session;
    uint32_t conn_id_ot;
    uint32_t conn_id_to;
    uint16_t seq;
    byte_buf_t *tx;              /* A29; MVP_FRAME_MAX bytes, allocated by conn_new() */
    byte_buf_t *rx;
    byte_slice_t tx_data;        /* the bytes in tx not yet sent */
    byte_slice_t rx_data;        /* the bytes in rx not yet handled */
} conn_t;
```

A10. Connection list: one singly linked list, `conns` in `io.c`, guarded by `lib.mu` like everything else. A connection keeps no attribute string: its key, the address and port from `gateway` plus the encoded `path`, is the key of every tag on it. `conn_any_tag(c)` scans `lib.tags` for a tag whose `conn` is `c`. `conn_matches(c, attrs)` derives both keys, from that tag's `attrs` and from the new create's string, into stack buffers and compares them, so `10.0.0.1` and `10.0.0.1:44818` match. A connection with no tag matches nothing. Create finds or adds under the lock with `conn_get_locked(attrs, &c_new)`. The IO thread derives the address at each connect and the path at each Forward Open from `conn_any_tag(c)`.

A11. Lifetime: a connection is in use while a tag on `lib.tags` points to it; nothing counts that. `t->conn` is set once, by create, and never changes. Only the IO thread frees a connection: at each pass, one with no tag is closed (no Forward Close), unlinked and freed. A connection is always linked in the same lock hold that links its first tag, so the IO thread never sees a new one before it has a tag. The IO thread keeps connection pointers across `poll()`; nothing else does.

A12. Setup is a fixed sequence of steps, not a state enum:

```c
typedef struct {
    const char *name;                                           /* for log lines */
    plctag_error_code_t (*start)(conn_t *c, const char *attrs); /* send; attrs of any tag on c */
    plctag_error_code_t (*finish)(conn_t *c, byte_slice_t frame);
} conn_step_t;

static const conn_step_t conn_steps[] = {
    { "connect",      tcp_connect_start,   tcp_connect_finish },   /* finish: on the first POLLOUT; frame empty */
    { "register",     register_start,      register_finish },      /* stores session */
    { "forward open", forward_open_start,  forward_open_finish },  /* stores the connection IDs */
};
```

`c->step` counts the steps done; the connection is up exactly when `c->step == CONN_STEP_COUNT`. The pass sets `deadline_ms` after a `start()` succeeds. A frame during setup with nothing outstanding fails the connection. A step's `finish()` returning OK adds 1 to `step` and clears `deadline_ms`; any error goes to `conn_fail()`. `conn_fail()` is the one failure path: close the socket, clear `tx` and `rx` (zero their bytes, `len = 0`) so nothing from the old socket is sent or parsed on the next one, `step = 0`, `deadline_ms = 0`, `out_op_id = 0`, `retry_at_ms = now + MVP_RETRY_MS`. Its causes: a connect or socket error, a close, a deadline passed (`MVP_REQUEST_TIMEOUT_MS`), a Forward Open rejection, any frame that is malformed or not the one expected (M10). A tag whose request was out still has its operation in progress, so it is sent again after the reconnect with no special code.

A13. One request in flight per connection. When the connection is up and nothing is outstanding, `send_next_op()` picks, among tags with this connection and an operation in progress, the one with the smallest `op_id`, so tags are sent in the order their operations started (M6). It calls `t->op->encode()` into `tx`, then sets `out_op_id = t->op_id`, the sequence number and `deadline_ms`. An encode error (a write too large, M4) ends that operation with `op_end(t, rc)` and nothing is sent.

A14. Reply matching: `inflight` does not exist. The tag says what it wants (an operation in progress); the connection says what is on the wire (`out_op_id`). A reply must carry `conn_id_to` and the expected sequence number, or `conn_fail()`. Then `out_op_id` and `deadline_ms` are cleared, and the tag with an operation in progress and `op_id` equal to the old `out_op_id` is found by a scan. No match (the operation was aborted, timed out, or its tag destroyed) drops the reply: abort and destroy never touch the connection, and an ended operation's ID never returns. A match ends the operation:

```text
rc = the CIP status mapped to an error by one table in cip.c, taken from backup/.../ab/error_codes.c; partial transfer (0x06) ──► PLCTAG_ERR_TOO_LARGE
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

```text
critical_block(&lib.mu) {
    while(lib.state == RUNNING) {
        now = time_ms()
        for each connection (walk with conn_t **):
            conn_any_tag(c) == NULL                ──► close, unlink, free; continue
            deadline_ms and now > deadline_ms      ──► conn_fail()
            no socket and now < retry_at_ms        ──► continue
            deadline_ms                            ──► continue        /* something outstanding */
            step < CONN_STEP_COUNT                 ──► conn_steps[step].start(c)
            else                                   ──► send_next_op(c)
        fill pollfd from the connections with a socket: POLLIN, plus POLLOUT while connecting or `tx.len > 0`
        cond-free unlock; sock_poll(fds, n, MVP_TICK_MS); relock      /* n == 0: sleep MVP_TICK_MS */
        for each fd with events: step 0 finishes on POLLOUT; send the rest of tx; recv into rx;
            for each whole frame in rx: step < CONN_STEP_COUNT ? conn_steps[step].finish(c, frame) : reply (A14)
    }
    close and free every connection
}
```

The loop is `io_run_locked(mu, running)` in `io.c`; `lib.c`'s IO thread calls it with `lib.mu` and a function that is true while the state is `RUNNING`, so `io.c` never sees `lib`. There is no wake socket and no timer structure. A new operation waits at most `MVP_TICK_MS` (10 ms) to be noticed. Under load the next request goes out in the same pass that handles the previous reply. The unlock around `sock_poll()` is the one place the IO thread releases the lock; A27 checks it.

## Attributes

A28. Attribute strings are kept as given and never parsed into storage.

- A tag keeps its attribute string exactly as given, as a `byte_buf_t` (A29). A connection keeps none; it uses the string of any of its tags (A10).
- Nothing derived from them is stored. The tag name, `elem_count`, gateway address and port, and route path are derived again each time they are needed (each request, connect, Forward Open, connection match, attribute get). Only what the PLC reports (`type`, the data size) is stored.
- One list, `attr_list.h`, defines every attribute the MVP knows, one `ATTR()` row each. It is expanded twice: into the `attr_id_t` enum in `attr.h` and into the `attr_defs[]` table in `attr.c`, so the IDs and the table cannot drift apart. This X-macro is the one exception to the guidelines' "no metaprogramming": it is the smallest generator that keeps one source for the list. `attr_list.h` has no `#pragma once`, because it is included once per expansion.
- Code names attributes by `attr_id_t`, so a misspelled attribute is a compile error, not a silent default.
- Every per-attribute limit (range, length, accepted choices, default) is in its `attr_list.h` row, and nowhere else. The limit on the whole string, `ATTR_STRING_MAX`, is in `attr.h`.

```c
/* attr_list.h: the only list of attributes.  No #pragma once: included once per expansion. */
/*   id           name         type    choices           min  max    def  flags */
ATTR(PROTOCOL,    "protocol",  CHOICE, protocol_choices, 0,   0,     0,   ATTR_IN_STRING | ATTR_REQUIRED)
ATTR(PLC,         "plc",       CHOICE, plc_choices,      0,   0,     0,   ATTR_IN_STRING | ATTR_REQUIRED)
ATTR(GATEWAY,     "gateway",   STR,    NULL,             1,   255,   0,   ATTR_IN_STRING | ATTR_REQUIRED)
ATTR(ELEM_COUNT,  "elemcount", INT,    NULL,             1,   65535, 1,   ATTR_IN_STRING | ATTR_READABLE)
ATTR(ELEM_SIZE,   "elemsize",  INT,    NULL,             0,   0,     0,   ATTR_IN_STRING | ATTR_IGNORED | ATTR_READABLE)
ATTR(DEBUG,       "debug",     INT,    NULL,             0,   5,     0,   ATTR_IN_STRING | ATTR_READABLE | ATTR_RUNTIME | ATTR_LIBRARY)
/* ... one row per attribute in MVP_requirements.md */

/* attr.h */
typedef enum {
    ATTR_NONE = -1,
#define ATTR(id, name, type, choices, min, max, def, flags) ATTR_##id,
#include "attr_list.h"
#undef ATTR
    ATTR_COUNT
} attr_id_t;

/* attr.c */
typedef enum { ATTR_TYPE_INT, ATTR_TYPE_STR, ATTR_TYPE_CHOICE } attr_type_t;

#define ATTR_IN_STRING (1u << 0)     /* may appear in a tag string */
#define ATTR_REQUIRED  (1u << 1)     /* must appear in a tag string */
#define ATTR_READABLE  (1u << 2)     /* plc_tag_get_int_attribute() */
#define ATTR_RUNTIME   (1u << 3)     /* plc_tag_set_int_attribute() */
#define ATTR_LIBRARY   (1u << 4)     /* ID 0, not a tag */
#define ATTR_IGNORED   (1u << 5)     /* accepted in a tag string for compatibility; logged at WARN, value not used */

typedef struct {
    const char *name;                /* canonical: ASCII lowercase, no '_' */
    const char *const *choices;      /* CHOICE: NULL-terminated accepted values */
    int64_t min, max;                /* INT: value range; STR: length range */
    int64_t def;                     /* INT: value when absent */
    attr_type_t type;
    uint32_t flags;
} attr_def_t;

static const char *const protocol_choices[] = { "ab_eip", "ab-eip", NULL };
static const char *const plc_choices[] = { "controllogix", "compactlogix", "clgx", "lgx", "contrologix", "logix", NULL };

static const attr_def_t attr_defs[ATTR_COUNT] = {
#define ATTR(id, name, type, choices, min, max, def, flags) [ATTR_##id] = { name, choices, min, max, def, ATTR_TYPE_##type, flags },
#include "attr_list.h"
#undef ATTR
};
```

Functions, all in `attr.c`, pure: no lock, no allocation, no state.

- `attr_find(name)` returns the `attr_id_t` for a name, or `ATTR_NONE`. It canonicalizes into a stack buffer (lowercase ASCII, `_` dropped, R17); a name too long for the buffer matches nothing.
- `attr_parse(def, value, &int_out, &str_out)` is the one value parser:
  - INT: optional `-`, then decimal digits only, overflow checked before each multiply, then the range;
  - STR: the length range;
  - CHOICE: one of `choices`, ignoring case; the result is its index. Any other value is `PLCTAG_ERR_UNSUPPORTED`: the attribute is valid, the thing it names is not in the MVP (M1).
  - Anything else is `PLCTAG_ERR_BAD_PARAM` (M10).
- `attr_check(attrs)` runs at the start of create and walks the string once:
  - a string longer than `ATTR_STRING_MAX` (4096 bytes) is `PLCTAG_ERR_TOO_LARGE`, checked with `strnlen()` before anything else and before create copies the string;
  - every pair has a non-empty name, `=` and a non-empty value;
  - the name is known and `ATTR_IN_STRING` (else `PLCTAG_ERR_UNSUPPORTED`, M7);
  - an `ATTR_IGNORED` name is logged at WARN and skipped; its value is never used, so it is not parsed;
  - `attr_parse()` accepts the value;
  - every `ATTR_REQUIRED` name is present.
  - It does not check values with their own syntax. `cip_attr_check(attrs)` in `protocols/cip/cip.c` does, right after it in create: it runs the CIP parsers on the gateway (M2), path (M3) and tag name, into stack buffers. So `attr.c` holds nothing CIP-specific, and the parsers that check a value are the ones that later use it. The `attr_list.h` lengths of these three only bound what the parsers read; a gateway of the wrong form, at any length, is `PLCTAG_ERR_BAD_GATEWAY`.
- `attr_get_int(attrs, id, &out)` and `attr_get_str(attrs, id, &slice)` find the last pair whose name is `id` and run the same `attr_parse()`. An absent INT or CHOICE gets `def`; an absent STR is `PLCTAG_ERR_NOT_FOUND`; an `ATTR_IGNORED` attribute is `PLCTAG_ERR_BAD_PARAM`, since its value is never read. They return a status and pass the value through the pointer. Because `attr_check()` and the getters share one parser, a string that passed the check cannot fail a later get.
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
    uint32_t len;                    /* set once by byte_buf_alloc(); never changed */
    uint8_t data[];
} byte_buf_t;
```

- Owned: `byte_buf_t`, in `src/utils/byte_buf.h`.
  - `byte_buf_alloc(len)` makes one zeroed allocation of `sizeof(byte_buf_t) + len + 1`, as large as asked. The extra byte is a NUL, so a string kept in a `byte_buf_t` can go to C functions. It has no size limit of its own: limits belong to the code that knows why they exist. It refuses only a `len` over `INT32_MAX`, which a `byte_slice_t` cannot view; that also keeps the size arithmetic from overflowing.
  - `byte_buf_from_str()` copies a C string; `byte_buf_free()` frees.
  - `byte_buf_check(b, offset, n)` is true only when `b` is not NULL, `offset >= 0`, `n >= 0` and `offset + n <= b->len`, computed in `int64_t`. Every getter, setter, raw byte copy and buffer copy goes through it.
  - The length lives only in the `byte_buf_t`; no other field holds a buffer's size, so a size and its buffer cannot disagree.
- Borrowed: `byte_slice_t` from `src/utils/byte_slice.h`.
  - Views into a `byte_buf_t`, `rx`, `tx` or an attribute string, with bounds-checked readers and writers that carry their error to the end of a chain.
  - Used by `cip.c` for every encode and parse, and by `attr.c` for names and values.
  - Never stored in a struct (its contract): a slice lives in one function. The one exception is a stream buffer's data slice, below.
- Stream buffers: a connection's `tx` and `rx` are `byte_buf_t` of `MVP_FRAME_MAX` bytes, allocated once by `conn_new()` and never reallocated. The bytes held are a slice of the buffer kept in the connection, `tx_data` and `rx_data`. Helpers in `src/utils/byte_buf.h`:
  - `byte_buf_space(b, data)` is the free space after `data`, for `recv()` and the encoders; `byte_buf_extend(b, data, rest)` grows `data` up to `rest`, the remainder after the bytes just written there, and fails if `rest` is not from that space.
  - `byte_slice_skip(data, n)` cuts `n` bytes off the front: after `send()` took them, or after a whole frame was handled.
  - `byte_slice_compress(data)` moves the bytes held down to offset 0, before more are received or encoded.
  - `byte_buf_clear(b)` zeroes the buffer and returns the empty data slice (A12).
  - `cip_frame_split(rx_data, &frame)` is the framing function: a slice of one whole frame, or pending.
- The ring stays a fixed array with `head` and `count` (A15).

## Protocol code

A17. `cip.c` holds pure functions with no lock and no state: encode RegisterSession, Large Forward Open, Read Tag (0x4C) and Write Tag (0x4D) inside SendUnitData; parse the gateway; encode a tag name into a symbolic path, straight into the request; encode a numeric route path; `cip_attr_check()` (A28); split a frame from `rx`. `cip_parse_reply()` returns a `cip_reply_t` holding only checked values (reply service, status, extended status, and for a successful read the type and data slices, already bounds-checked), so nothing after it touches raw bytes or checks them again. It checks every field of the frame against the request: command, length, session, status, item count, item types and lengths, `conn_id_to`, sequence number, reply service. Any mismatch is `PLCTAG_ERR_BAD_REPLY`, which fails the connection. The status table has the read and write statuses of `error_codes.c`; its Forward Open codes are left out, because a Forward Open rejection fails the connection whatever its code (A12), and the parser logs the code. Every read and write of wire data goes through `byte_slice_t` (A29). Formats as today's code in `backup/src/libplctag/protocols/ab/`.

## API calls

A18. Create:

```text
check_timeout(timeout) (A1)
attr_check(attrs), then cip_attr_check(attrs) (no lock, A28): M1 to M3, M7, M10
prepare (no lock): t = mem_alloc; t->attrs = byte_buf_from_str(attrs); c_new = mem_alloc
    any failure ──► free what was made; NO_MEM
critical_block:                                   /* each ──► sets the result and breaks out */
    STOPPED ──► start (A24); failure ──► its error
    SHUTTING_DOWN ──► NOT_ALLOWED
    tag count (A9) == MVP_MAX_TAGS ──► NO_RESOURCES
    c = the connection that conn_matches(); none ──► link c_new; c = c_new; c_new = NULL
    publish: id (A8); t->conn = c; link t; op_start(t, &create_op); my_op_id = t->op_id; t = NULL
    timeout 0 ──► find(id): fn, userdata set; id       /* async: every event */
    rc = wait_op_locked(id, my_op_id, timeout)         /* A19; sync: fn stays NULL, no events */
    tag = find(id); tag == NULL ──► ABORT              /* destroyed meanwhile */
    rc != OK ──► destroy_locked(tag); rc               /* failed or timed out: no callback ever runs */
    tag: fn, userdata set; push CREATED(OK); id
after the block: free t and c_new if still set (not published)
```

Steps that can fail (checks, allocations) run before anything is linked; linking cannot fail, so there is no rollback. A failed sync create never sets `fn`, so its callback is never called (create row).

A19. Read and write:

```text
check_timeout(timeout) (A1)
critical_block:
    t = find(id) ──► NOT_FOUND
    t->op ──► BUSY
    !t->data ──► t->last_rc                          /* the create failed; final */
    write: copy data ──► write_buf                   /* the commit, R14 */
    op_start(t, &read_op or &write_op)               /* pushes READ_STARTED or WRITE_STARTED after the commit */
    timeout 0 ──► PENDING
    rc = wait_op_locked(id, t->op_id, timeout)

wait_op_locked(id, my_op_id, timeout):               /* numbers only, no tag pointer (A6) */
    deadline = now + timeout
    loop:
        t = find(id)
        t == NULL ──► return PLCTAG_ERR_ABORT                          /* destroyed meanwhile */
        t->op == NULL or t->op_id != my_op_id ──► return t->last_rc     /* my operation ended */
        now >= deadline ──► op_end(t, PLCTAG_ERR_TIMEOUT); return PLCTAG_ERR_TIMEOUT
        cond_wait_ms(lib.cv, deadline - now)                            /* t is found again after the wake */
```

If another thread starts and finishes a second operation on the tag before the waiter wakes, the waiter returns that later result.

A20. Abort: `abort_locked(id)` is `t = find(id)`, then `if(t->op) op_end(t, PLCTAG_ERR_ABORT)`. The operation ends with its own completion event carrying `PLCTAG_ERR_ABORT`; `ABORTED` is never sent. It completes under the lock (R10); the connection is not touched (A14).

A21. Destroy:

```text
destroy_locked(t):
    t->op ──► op_end(t, PLCTAG_ERR_ABORT)
    unlink
    push_destroyed(t)                                /* copies fn and userdata (A15) */
    free attrs, data, write_buf, type and t          /* nothing can follow DESTROYED (R6): the tag is gone */

plc_tag_destroy(id):
    critical_block:
        t = find(id); t ──► destroy_locked(t)
        not on the callback thread ──► while(ring_has(id) or cb_running == id) cond_wait
    t ? OK : NOT_FOUND
```

The wait also covers shutdown getting there first: its `DESTROYED` for the ID is still queued.

The wait is on `lib.cv`, not the mutex: `cond_wait` releases the mutex, and the callback runs with it released. `cb_running` is how destroy knows a callback for the ID is in progress. Two consequences for the app (destroy row):

- `userdata` may be freed in the `DESTROYED` callback, on any thread's destroy, or after destroy returns on a thread other than the callback thread. Destroy called from a callback returns before `DESTROYED` is delivered, so freeing `userdata` after that call would free it before its last use.
- Destroy must not be called while holding an app lock that the callback takes. The callback would block on that lock, never return, and `cb_running` would never clear.

A22. Data access. `tag_read_bytes(id, offset, buf, n)` and `tag_write_bytes(id, offset, buf, n)` are the only code that touches `t->data`: `critical_block`, `find()`, `byte_buf_check()`, copy. The typed getters and setters are short wrappers that convert byte order with `byte_slice` readers and writers, so bounds checking and R14 live in one place. On a created, idle tag every read sets `t->last_rc` to its result, the getters' only way to report it. The `_ex` integer calls pass `ex`: they return `PLCTAG_ERR_BUSY` while an operation is in flight and never touch `t->last_rc`; their BIG order copies the bytes as they are and converts with the big-endian `byte_slice` reader or writer. `plc_tag_status()`, `plc_tag_get_size()` (`t->data ? t->data->len : 0`) and the attribute calls run entirely under the lock and keep no tag pointer.

## Callback thread

A23. Loop:

```text
thread name = "cb"
critical_block(&lib.mu) {
    for(;;) {
        while(count == 0 and lib.state == RUNNING) cond_wait
        count == 0 ──► break
        e = pop
        cb_running = e.id; unlock; e.fn(e.id, e.event, e.status, e.userdata); relock; cb_running = 0
        broadcast
    }
}
```

It exits only when the ring is empty, so every `DESTROYED` pushed by shutdown is delivered.

## Start and shutdown

A24. Start, inside a create, under the lock, when the state is `STOPPED`: on the first start, initialize `lib.cv` (Linux and BSD need `CLOCK_MONOTONIC` set through a condattr) and the random `next_id`; neither is ever reset. Start the IO thread, then the callback thread; they block on the lock until the create releases it, and loop while the state is `RUNNING`. Both started: `RUNNING`, broadcast. The IO thread failed: the state stays `STOPPED`; return `PLCTAG_ERR_THREAD_CREATE`. The callback thread failed: stop the IO thread the way shutdown does (A25), with no tags to destroy: `SHUTTING_DOWN`, broadcast, unlock, join it, lock, `STOPPED`, broadcast; return `PLCTAG_ERR_THREAD_CREATE`. There is no `STARTING` state and no stop flag: the state is what the threads check, and a create or shutdown that arrives while a failed start is being undone sees `SHUTTING_DOWN` (LS5).

A25. Shutdown:

```text
on a library thread ──► NOT_ALLOWED
critical_block:
    STOPPED ──► OK; SHUTTING_DOWN ──► BUSY
    SHUTTING_DOWN
    while(lib.tags) destroy_locked(lib.tags)       /* operations end with ABORT; waiters find nothing, return ABORT */
    broadcast
join the IO thread (closes and frees every connection)
join the callback thread (drains the ring)
critical_block:
    STOPPED; broadcast
```

Tags are freed as they are destroyed and no thread keeps a tag pointer (A6), so shutdown has nothing to wait for besides the two joins.

## Logging

A30. `debug.h` and `debug.c`: the old logger in `backup/src/utils/` without rate limiting or buffering setup.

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
- A registered logger (`plc_tag_register_logger()`) gets each line before stderr does. No lock: `logger_state` is NONE, ON or BUSY. Register moves NONE to BUSY with a compare and swap, stores the function, then ON. Unregister moves ON to BUSY, waits until the count of calls in the logger (`logger_active`) is zero, not counting its own call when it runs inside the logger, then NONE. A line logged from inside the logger (a thread-local flag) goes to stderr only.
- Module levels (`plc_tag_set_debug_module_level()`) are stored and read back, one atomic each; `debug_set_level()` sets them all. They do not filter lines.
- The level is an atomic (A2): `pdebug()` reads it on every thread, with and without the lock, and taking the lock to read it would make logging under the lock recursive. `plc_tag_set_debug_level()`, the `debug` attribute and `debug=` in a tag string all go through `debug_set_level()`.
- Time: `clock_gettime(CLOCK_REALTIME)` and `localtime_r()`, or `GetSystemTimePreciseAsFileTime()` and `FileTimeToSystemTime()`, one inline `#ifdef` (A26).

## Native calls

A26. No platform layer: the old `platform.h` is not used. The code calls the OS directly. Where Linux, BSD, macOS and Windows differ, it uses an inline `#ifdef _WIN32` when the difference is in one or two places, and otherwise a small `static inline` wrapper or a `#define` in `native.h`. Each wrapper is a few lines.

| Need | Wrapper or name | POSIX (Linux, BSD, macOS) | Windows |
| --- | --- | --- | --- |
| Mutex (A27) | `mutex_t`, `MUTEX_INIT`, `mutex_lock()`, `mutex_unlock()` | `pthread_mutex_t`, `PTHREAD_MUTEX_INITIALIZER` | `SRWLOCK`, `SRWLOCK_INIT` |
| Condition variable | `cond_t`, `cond_init()`, `cond_wait_ms()`, `cond_broadcast()` | `pthread_cond_t`. Linux and BSD: `CLOCK_MONOTONIC` through a condattr, `pthread_cond_timedwait()`. macOS: `pthread_cond_timedwait_relative_np()` | `CONDITION_VARIABLE`, `SleepConditionVariableSRW()` |
| Thread | `thread_t`, `thread_start()`, `thread_join()` | `pthread_create()`, `pthread_join()` | `CreateThread()`, `WaitForSingleObject()`, `CloseHandle()` |
| Thread-local name (A1) | `#define THREAD_LOCAL` | `_Thread_local` | `__declspec(thread)` under MSVC; `_Thread_local` under MinGW, which ignores the `__declspec` |
| Memory | `mem_alloc()` (zeroed), `mem_free()` | `calloc()`, `free()` | same |
| Time | `time_ms()` | `clock_gettime(CLOCK_MONOTONIC)` | `GetTickCount64()` |
| Random | `random_u64(upper_bound)` | `arc4random_buf()` (macOS, BSD), `getrandom()` (Linux) | `BCryptGenRandom()` |
| Line IDs for macros | `LINE_ID(base)` | token paste with `__LINE__` | same |
| Sockets, in `io.c` only | `#define`s for the names that differ: `sock_t`, `SOCK_INVALID`, `sock_close`, `sock_poll`, `sock_errno` | `int`, `close()`, `poll()`, `errno` | `SOCKET`, `closesocket()`, `WSAPoll()`, `WSAGetLastError()` |

The memory and thread wrappers are also where tests hook in: `mem_live_count` counts live allocations (W2, X1); `thread_start_fail_in` makes a chosen `thread_start()` fail and `thread_join_delay_ms` holds a join (W4). `sleep_ms()` is there for the hook and the tests. Also in `io.c`, inline `#ifdef`: non-blocking mode (`fcntl()` or `ioctlsocket()`), and `WSAStartup()` and `WSACleanup()` at the start and end of the IO thread (`io_run_locked()`), which makes every socket. `sock_poll()` sleeps when it has no sockets, because `WSAPoll()` rejects an empty set.

## Files

Generic CIP code is in `src/libplctag/protocols/cip/`; code for one CIP dialect goes in `protocols/ab/` or `protocols/omron/`, and the MVP has none. Files without a directory are in `src/libplctag/lib/`.

| File | Contents |
| --- | --- |
| `lib.c` | API functions, library state, tags, IDs, `op_start()` and `op_end()` (A32), ring, callback thread, start, shutdown. No protocol code |
| `tag.h` | `tag_t`, `op_kind_t`, `tag_vtable_t` (A7, A32) |
| `src/libplctag/protocols/cip/cip_ops.h`, `cip_ops.c` | `cip_tag_ops`: the CIP create, read and write operations (A32) |
| `src/libplctag/protocols/cip/io.h`, `io.c` | IO pass (and, from Phase 6, the IO thread), connections, setup steps, reply matching |
| `src/libplctag/protocols/cip/cip.h`, `cip.c` | Encode and parse; the gateway, path and tag name checks (A17, A28) |
| `attr_list.h` | The attribute list, with every attribute limit (A28) |
| `mvp_limits.h` | `MVP_MAX_TAGS`, `MVP_RING_SIZE` (Limits) |
| `src/libplctag/protocols/cip/cip_limits.h` | The CIP limits: frame size, timeouts, retry, tick (Limits) |
| `attr.h`, `attr.c` | `attr_id_t`; the attribute table and functions (A28) |
| `src/utils/debug.c`, `src/utils/debug.h` | Logging (A30) |
| `src/utils/byte_buf.h` | `byte_buf_t` (A29) |
| `src/utils/byte_slice.h` | Existing: `byte_slice_t` (A29) |
| `src/utils/native.h`, `src/utils/native.c` | A26: the wrappers and `#define`s; `critical_block()` (A31); the lock flag and allocation count (A27) |

`libplctag.h` is unchanged except for `PLCTAG_EVENT_EVENTS_LOST`, and `plc_tag_shutdown()`, which returns `int32_t` instead of `void` (its function row in the requirements).

## Checks

A27. `lib.mu` is initialized at compile time (`MUTEX_INIT`, A26), so it is valid before any code runs and nothing races to create it; the old code needed a spinlock only because its mutexes were created at run time. Taking it twice on one thread is caught by a thread-local flag in the wrapper, the same on every platform and in every build:

```c
static THREAD_LOCAL bool lib_lock_held;    /* the library has one mutex (A2), so one flag */

mutex_lock(m):   lib_lock_held ──► PLCTAG_ERR_MUTEX_LOCK; lock; lib_lock_held = true
mutex_unlock(m): lib_lock_held = false; unlock
```

Each thread reads only its own flag, so there is no data race and nothing to initialize. `cond_wait` leaves the flag set: the thread holds the lock again when it returns. A second take returns `PLCTAG_ERR_MUTEX_LOCK` instead of deadlocking, so `critical_block()`'s `else` runs and logs it. `sock_poll()`, the callback call, thread join and sleep assert `!lib_lock_held`. The stress tests run debug builds, so an A3 break fails a test instead of hiding until it deadlocks. `lib.cv` needs runtime setup on Linux and BSD (`CLOCK_MONOTONIC` through a condattr); A24 does it under the already valid lock.

A34. Every `if`, `else`, `for`, `while` and `do` body has braces. The `lint` target runs clang-tidy's `readability-braces-around-statements` with `.clang-tidy` at the repository root, warnings as errors, over the library sources. Statements from a macro expansion are not checked, so the `for` loops inside `critical_block()` pass; its own body and `else` are written with braces at the call site. `-Wall` turns on GCC's `-Wparentheses` and clang's `-Wdangling-else`, which catch an outer `else` binding to the macro's `if`.

## Limits

| Name | Value | Where | Why |
| --- | --- | --- | --- |
| `MVP_MAX_TAGS` | 1024 | `src/libplctag/lib/mvp_limits.h` | M5 |
| `MVP_RING_SIZE` | `2 * MVP_MAX_TAGS + 1024` | `src/libplctag/lib/mvp_limits.h` | A15: 2 reserved per tag for `EVENTS_LOST` and `DESTROYED` |
| `CIP_CONN_SIZE` | 4000 | `src/libplctag/protocols/cip/cip_limits.h` | The connection size asked for in the Large Forward Open, as the release library asks. Tag data must fit in one reply (M4), so this also bounds every tag's data; it needs no limit of its own |
| `MVP_FRAME_MAX` | `CIP_FRAME_OVERHEAD + CIP_CONN_SIZE` = 4046 | `src/libplctag/protocols/cip/cip_limits.h` | The size of `tx` and `rx`: the connected data plus the 46 bytes of EtherNet/IP header, CPF items and sequence number around it |
| `MVP_REQUEST_TIMEOUT_MS` | 5000 | `src/libplctag/protocols/cip/cip_limits.h` | A12: a request or setup step with no reply by then fails the connection |
| `MVP_RETRY_MS` | 5000 | `src/libplctag/protocols/cip/cip_limits.h` | A12: delay before reconnecting |
| `MVP_TICK_MS` | 10 | `src/libplctag/protocols/cip/cip_limits.h` | A16: `poll()` timeout of the IO thread |
| `ATTR_STRING_MAX` | 4096 | `src/libplctag/lib/attr.h` | A28: the longest attribute string create accepts |

Per-attribute limits (ranges, lengths, choices, defaults) are in `attr_list.h` (A28).

## Data encoding and the system protocol

A35. `encoding.h` and `encoding.c`: pure functions for the data encoding attributes (`*_byte_order`, `str_*`, `write_pad_alignment_bytes`). Nothing is stored: each call reads the value from the tag's attribute string, then the protocol's `defaults` string in its `tag_vtable_t`, then the table default (A28, CPU over memory). A byte order string gives, for each value byte from the least significant, its position in the data; the default is the identity. `enc_check()` checks them all once at create: each order a permutation, widths 0, 1, 2 or 4, a counted string has a count word, a fixed length string fits its total length. The typed getters and setters pass the order to `tag_read_bytes()`/`tag_write_bytes()` (A22). The string calls run under the lock on the tag's data. A count from the PLC past the capacity or the data is `PLCTAG_ERR_BAD_DATA`; a fixed length string is written whole, so a bad count does not block a set.

A36. `protocols/system/`: the `system` protocol, tags `version` and `debug`. `needs_conn` is false, so create makes no connection. Its read and write are local operations: `op_kind_t.run` is called inside `op_start_locked()` and the op ends at once with the usual events. `fixed_size` refuses `plc_tag_set_size()`.

## Ceilings

Each is a deliberate simplification; the upgrade is the matching piece of [simplified_libplctag_architecture.md](backup/simplified_libplctag_architecture.md).

| Simplification | Ceiling | Upgrade |
| --- | --- | --- |
| One lock | Getter-heavy app threads compete with the IO thread | Tag data lock |
| Scans of tags and connections | O(tags) per API call, per IO pass and per reply | Lookup table, due-time queue |
| One request in flight per connection, no packing | Throughput per connection is one round trip per tag | Packing, several requests in flight |
| 10 ms tick, no wake socket | Up to 10 ms added to an operation on an idle connection | Wake socket |
| Broadcast to all waiters | Every waiter wakes on every change and scans the tag list again (A6) | Per-tag wait buckets |
| Log lines written under the lock | A stderr reader that stops reading stops every library thread | Log queue written after the unlock |
| No Forward Close | The PLC holds a closed connection until its own timeout | Forward Close at connection close |
