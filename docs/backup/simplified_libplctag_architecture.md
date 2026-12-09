# Simplified libplctag Architecture

Requirements: [simplified_libplctag_requirements.md](simplified_libplctag_requirements.md)

## Simplest design

Try B with DNS at create, with the plainest choice at each fork. Details are in the sections under "Ideas"; this section is the overview.

### Threads and why

- API calls run on the caller's thread, the callback thread included.
- IO thread: owns all tag operation state and all connection state. IO, events, timers. Never blocks.
- Callback thread: runs callbacks only.

Why not Try A (Appendix A): it meets the requirements as written, since R8 puts slow callbacks on the app. But every no-timeout call made from a callback would need its own path on the owner thread, and one callback blocked on Python's GIL, a .NET garbage collection or LabVIEW stalls IO on every connection. Try B costs one thread and one queue.

Why not Try C (Appendix B): its payoff is unproven until a measurement shows one IO thread CPU-bound.

Wait order: the IO thread waits on no one; the callback thread waits only on the IO thread; API threads wait on either. No cycle, so no deadlock (R3).

### Components

```
 app threads (any; the callback thread is one too, with the R9 flag set)
   │ plc_tag_*()
   ▼
 ┌──────────────── API layer: runs on the caller's thread ─────────────────┐
 │ library state word    tag lookup table + mutex    connection table      │
 │ parse attributes · DNS (new connection only) · getters/setters          │
 └──┬───────────────────────┬──────────────────────────┬───────────────────┘
    │ insert(ev) + doorbell │ wait_for_change()         │ tag data lock
    ▼                       │ (completion, ctl_done)    ▼
 ┌─ IO queue ─────────────┐ │                     tag app_buf
 │ sorted by due time     │ │
 │ grows when full, mutex │ │
 └──┬─────────────────────┘ │
    ▼                       │ wake_all()
 ┌─ IO thread ──────────────┴──┐
 │ poll(connection sockets +   │◄────► sockets (P3: 1000)
 │      wake socket)           │
 │ events, timers, tag and     │
 │ connection state, pack,     │
 │ send, receive               │
 └──┬──────────────────────────┘
    │ push(callback event)
    ▼
 ┌─ callback queue: one FIFO, bounded ─┐
 └──┬──────────────────────────────────┘
    ▼
 callback thread: pop → fn(id, event, status, userdata)
```

| State | Written by | Guard |
|---|---|---|
| Library state | API threads | compare-and-swap (LS3) |
| Tag lookup table, connection table, `find_or_create_tag` map | API threads; the IO thread frees connections | one mutex each |
| `app_buf` | API threads (setters, commit), IO thread (refresh) | tag data lock |
| `io_buf`, operation state, connection state, sockets | IO thread | none: one owner |
| Request word | API threads | compare-and-swap |
| Completion word | IO thread | atomic store, then `wake_all()` |
| `ctl_done` | Callback thread | atomic store, then `wake_all()` |
| Callback `fn`, `userdata` | set at create, cleared by the callback thread | tag lock |

Building blocks, each in its own section: Tag Lookup (IDs, references), Event queues (sorted by due time; array or list decided by tests; grows when full until tests show how to bound it), Callback delivery (FIFO, events lost, embedded destroy and unregister nodes), Tag data (`app_buf` and `io_buf`), Status and waiting (`wait_for_change()`, buckets).

### Rules this design adds

- The IO thread is the only thread that pushes a tag's events onto the callback queue, `DESTROYED` included. Destroy reaches the callback queue through the IO thread, so no event for the tag can follow `DESTROYED` (R6). This replaces posting the destroy node from the API thread in "Callback delivery", where the IO thread could push an event it had already started after the node.
- No-timeout calls that change IO state (abort, `set_int_attribute()`, destroy) post an event to the IO queue and wait. Setting an attribute can have other effects, such as starting or moving an auto-sync timer, so the IO thread applies it. From the callback thread these waits are allowed: the IO thread never waits on the callback thread. Destroy from the callback thread does not wait (R10 exception).
- A tag has at most one operation in flight. A read or write while one is in flight returns `PLCTAG_ERR_BUSY`; nothing is queued behind it, so issue order holds (R12).
- Auto-sync: an app read while an auto write is scheduled or in flight returns `PLCTAG_ERR_BUSY`. A setter call stops an auto read in flight; an app read in flight finishes. A stopped or skipped auto read waits for the next period. An app read that finishes on a dirty tag refreshes it, clears the dirty mark and drops the scheduled write.
- `@connection` starts its connection when no matching one exists; its create completes at once. No late join: no event for the state at create.
- Callback events are pushed only while the tag has a callback, so events raised before registration never reach a callback registered later.

### Create

```
library state:
  STOPPED       ─CAS→ STARTING → start IO and callback threads → RUNNING
  STARTING      → wait on the library state word
  SHUTTING_DOWN → PLCTAG_ERR_NOT_ALLOWED
parse attributes ── bad ──► return the error (no ID, no callback)
find_or_create_tag=1 ── match ──► reference it, wait on its completion (own timeout) ─► its ID or its error
connection = find(key) ── none ──► resolve the gateway (may block) ── fails ──► PLCTAG_ERR_BAD_GATEWAY
                                   lock, find again, insert; the loser of a race drops its lookup
allocate tag, set fn and userdata, insert into the lookup table (new ID)
insert CREATE, due now
timeout 0 ──► return the ID (status PLCTAG_STATUS_PENDING)
wait_for_change(completion, timeout)
  OK             ──► return the ID
  error, timeout ──► destroy without DESTROYED ──► return the error
```

### Read and write

```
CAS request word: idle → (op, generation + 1)    fails ──► PLCTAG_ERR_BUSY
write: tag data lock { app_buf → io_buf }        (the commit, R14)
insert OP, due now
timeout 0 ──► PLCTAG_STATUS_PENDING
wait_for_change(completion, timeout) ── timeout ──► abort ──► PLCTAG_ERR_TIMEOUT
```

### IO thread

```
for(;;) {
    t0 = now
    lock queue
    while(earliest.due <= t0) { ev = take earliest; unlock; handle(ev); lock queue }
    sleep_until = earliest.due        /* doorbell: an insert writes the wake socket only if earlier */
    unlock queue
    poll(sockets + wake socket, sleep_until - now)
    for each ready socket: handle_io(connection)
}
```

Only events due at `t0` run before the next poll, so a stream of due-now events cannot starve the sockets.

```
handle(ev):
  stale generation, or tag destroyed ──► drop
  CREATE, OP ──► queue the tag on its connection; connection DOWN ──► start connecting
  timer      ──► act, then re-arm with the period as it is now
  SET_ATTR   ──► apply, move timers, completion
  ABORT      ──► generation + 1, completion = ABORT, push ABORTED
  DESTROY    ──► generation + 1, unlink from the connection, push DESTROYED
  SHUTDOWN   ──► abort everything, push DESTROYED for every tag, push STOP, close sockets, exit

handle_io(connection):
  writable ──► pack queued tags into requests, send
  reply    ──► find the tag; stale generation ──► drop
               fragment ──► io_buf
               done ──► tag data lock { io_buf → app_buf }; completion = generation | status;
                        wake_all(); push READ_COMPLETED or WRITE_COMPLETED
```

### Callback thread

```
for(;;) {
    wait until the callback queue is not empty
    e = pop
    STOP ──► exit
    tag lock { fn, userdata }
    fn and events_lost ──► fn(EVENTS_LOST), clear events_lost
    fn ──► fn(e)                        /* no lock held */
    e is DESTROYED or UNREGISTERED ──► clear fn and userdata; ctl_done + 1; wake_all()
    release the tag reference
}
```

### Destroy

```
     API thread                         IO thread                  callback thread
 look up, take a reference                  │                            │
 remove from the lookup table               │                            │
 (later calls: PLCTAG_ERR_NOT_FOUND)        │                            │
 insert DESTROY ───────────────────────────►│ generation + 1,            │
                                            │ drop the operation         │
 on the callback thread? ─ yes ─► return OK │ push DESTROYED ───────────►│ fn(DESTROYED)
 wait_for_change(ctl_done, -1) ◄────────────┼────────────────────────────│ ctl_done + 1, wake_all()
 release the reference, return OK           │                            │
```

If the library's own destroy (`destroy_tag_after_idle_sec`, shutdown) removed the tag first, the caller waits on `ctl_done` the same way and returns `PLCTAG_ERR_NOT_FOUND`.

### Shutdown

```
CAS RUNNING → SHUTTING_DOWN
  (STOPPED: PLCTAG_STATUS_OK; STARTING, SHUTTING_DOWN: PLCTAG_ERR_BUSY; library thread: PLCTAG_ERR_NOT_ALLOWED)
remove every tag from the lookup table; insert SHUTDOWN
join the IO thread; join the callback thread (it drains the queue and delivers DESTROYED)
wait for API calls in progress to finish, creates still in DNS included
free everything, close the wake socket → STOPPED
```

### Connection

The states and their order are API (`@connection` in the requirements). The IO thread cycles through the gateway's addresses.

```
DOWN ─(a tag needs it)─► CONNECTING(address i) ─► UP (session and Forward Open)
  ▲                         │ refused, timed out, closed
  │                         ├─ i + 1 < count ─► CONNECTING(address i + 1)
  │                         └─ else ─► DOWN ─► ERR_WAIT (backoff) ─► CONNECTING(address 0)
  └─ IDLE_WAIT ◄─ DOWN ◄─ DISCONNECTING ◄─ UP (idle timeout)
```

### Proposed defaults for open items (not decided)

| Open item | Proposed |
|---|---|
| Abort mechanism | Bump the generation; the IO thread pushes `ABORTED`, so it follows the tag's earlier events (R5) |
| `plc_tag_create_from_tag()` on a source still being created | Allowed: the connection already exists |
| Getter and setter errors set the status | No |
| Logger | Rethink: a slow logger called on the IO thread delays all IO |

### Left out until a test needs it

- epoll, kqueue or IOCP: `poll()` over 1000 sockets shows in a profile.
- Spinlocks or per-slot locks: a table mutex shows contention.
- OS wait-on-word calls: the buckets show in a profile.
- A thread pool (Try C): one IO thread is measured CPU-bound.

### Costs the requirements impose

- R13 across a library unload cannot hold: LabVIEW's unload resets the ID counter. Shutdown and restart within one load keep the sequence.
- `find_or_create_tag` needs a map keyed by the normalized string; a scan at create is O(n²) over 200k creates.
- A hostname in a create holds up shutdown until its lookup ends (decided).

## Ideas

### Design rules

Each rule names the requirements it serves.

- Tag data pointer and size are read under the data lock on every hold, never kept across holds. (R15, R1)
- App-side resizes return `PLCTAG_ERR_BUSY` while an operation is in flight. (R15)
- Tag data moves between `app_buf` and `io_buf` only in one hold of the data lock. (R14)
- No allocation while holding the data lock: allocate first, swap the pointer in under the lock, free the old buffer after. (R3)
- No thread writes to its own pipe. The IO thread puts its own events straight into the event list. (R3)
- Destroy cancels the tag's pending events; handlers skip destroyed tags. (`plc_tag_destroy()`, R16)
- Events hold a counted reference to their tag. (R1)
- The IO thread never blocks: no DNS, no user code (Try B). (P1)
- A tag's events with equal due times keep issue order. A tag's requests keep their order on the wire when packed or pipelined. (R12)
- Library threads set a thread-local flag; blocking calls check it. (R9)

### Tag Lookup

A table of small entries, kept apart from the tag structs so a lookup touches little memory:

```c
struct {
    tag_t *tag;
    int32_t tag_id;
}
```

- One mutex guards the table. A spinlock or per-slot locks only if a test shows contention.
- IDs come from a counter. The slot is `tag_id % table size`; a new ID whose slot is taken is skipped. The counter wraps from `INT32_MAX` to 1, so IDs stay > 0 and are not reused while live (R13).
- A lookup matches only if the stored ID equals the requested one, and takes a reference on the tag under the mutex.
- The reference count lives in the tag, not the table. Destroy clears the slot under the mutex: later lookups fail, and the slot can take a new ID at once. Events and waiters keep the tag alive through their references; the last release frees it. So the table holds only live tags, and no slot is ever dead but still referenced.
- Tag structs are large. Where they live (pool or `malloc()`) and how they are laid out is decided by the tag layout test.

### Connections

Also a fixed size table.  TBD on whether the connection buffer is malloced or not.

Try A and Try C are in the appendices.

### Try B

Two threads:

1. IO thread: IO, events and state machines. Never blocks. Woken by its pipe.
2. Blocking thread: long/blocking operations (DNS) and callbacks. Woken with `wait_on_word`.

Long operations: at most one in flight per connection; the queue holds max connections entries, so the IO thread never finds it full.

Superseded by "Try B, DNS at create" below: no long operations remain, so the second thread runs callbacks only.

### Try B, DNS at create

Resolve the gateway inside `plc_tag_create*()`, on the caller's thread, before anything goes to the back end. Nothing in the back end blocks, so two threads remain:

1. IO thread: IO and every event except callbacks. Never blocks.
2. Callback thread: callbacks only. Woken with `wait_on_word`.

- API calls insert their events straight into the IO thread's event queue, under the queue lock. No op records on a pipe.
- Doorbell: before it polls, the IO thread stores, under the queue lock, the due time it will sleep until. An insert writes the wake socket only if its event is due before that time. Most inserts need no syscall.
- The queue lock is shared by API threads and the IO thread. Mutex or spinlock: the event queue test decides, since an array insert's move happens under it.
- Look up the connection by `gateway` string first; resolve only when the create makes a new connection.
- IP literals (most PLCs) take `inet_pton()` and never reach DNS.
- The lookup keeps up to 8 IPv4 addresses (`MAX_IPS`, as today) on the connection. The IO thread tries them in order: a failed connect (refused, timed out, dropped before the session opens) moves to the next address, and the list wraps with the reconnect backoff. All non-blocking.
- Once the addresses are known, nothing blocks: `connect()` on a non-blocking socket returns at once (`EINPROGRESS` / `WSAEWOULDBLOCK`). The IO thread polls for writable, reads the result with `getsockopt(SO_ERROR)`, and times out the attempt from its own event queue. A refused connect takes about 2 s to fail on Windows.
- Today (`platform/posix/platform.c:770`, same in Windows): the next address is tried only when `connect()` fails at once. A non-blocking connect returns `EINPROGRESS`, which ends the loop, so a later refusal or timeout never reaches the second address; the retry resolves again and starts from the first.
- `plc_tag_create_from_tag()` never resolves: it uses the source's connection.

Pros:

- No long-operation queue and no pool.
- The DNS delay falls on the caller that named the host, not on other tags' callbacks.

Cons and open items:

- Decided: a create with a hostname may block for the lookup, even with timeout 0, and may overrun a timeout > 0. `getaddrinfo()` has no timeout; an unreachable resolver can take 10 s or more. Documented as "don't do this": use an IP address for async creates and for creates from callbacks (R8).
- Decided: a failed lookup fails the create with `PLCTAG_ERR_BAD_GATEWAY`; the back end has no lookup path. Behavior change: today a failed lookup is a connection problem, retried with a new lookup each time (`platform/posix/platform.c:733`), so tags created by hostname at boot, before DNS is up, now fail.
- No resolving again on reconnect: a host whose address changes keeps its old address until the connection is freed (idle close or last tag destroyed). Accepted: PLCs almost never change address; they use fixed IPs and reference each other by bare IP. Today every reconnect resolves again.
- Shutdown waits for creates still in DNS: they hold references.

### Try B/C (between B and C)

Try B with a pool in place of the one blocking thread.

1. IO thread: IO, and every event that cannot block. Owns all tag and connection state, as in Try B. Never blocks.
2. Worker pool, size capped: events that may block (DNS) and callbacks. Workers post results back to the IO thread as events; they never change tag or connection state.

- Long operations: at most one in flight per connection, so the pool queue never holds more than max connections plus callback entries.
- Callbacks for different tags overlap. A tag's callbacks keep order and never overlap through a per-tag `running` flag and parking, as in Try C.
- Destroy and unregister from inside a callback have the same issue as in Try C: another worker may be running that tag's callback.

Pros: one owner for tag and connection state, as in A and B; one slow callback or DNS lookup no longer delays every other callback.

Cons: callbacks run on many threads, so the one-callback-thread rules in "Callback delivery" need the per-tag `running` flag instead.

### Comparison

DNS at create applies to all three; with it, no back-end thread ever does DNS. "B" here is Try B with DNS at create: IO thread + callback thread.

| | A | B | C |
|---|---|---|---|
| Threads | 1 | 2: IO, callbacks | Pool, `max(2, CPUs - 2)`, capped |
| Owner of tag and connection state | IO thread | IO thread | Any worker; per-tag and per-connection `running` flags |
| Socket polling | IO thread | IO thread | Leader/followers |
| Callbacks run on | IO thread | Callback thread | Any worker |
| A slow callback delays | All IO and all callbacks | All callbacks, not IO | That tag only, while a worker is free |
| Per-tag order (R5) | Free | Free | `running` flag and parking |
| Callbacks overlap | Never | Never | Across tags |
| Destroy / unregister inside a callback | Returns without waiting | Returns without waiting | Posted as an event; free `userdata` after `DESTROYED` (R10 exception) |
| App to back end | Op records on the wake pipe | Insert into the IO thread's queue; wake socket only if the new event is earliest | Queue insert, wake socket |
| Event queue | Sorted by due time: array or index-linked list (tests decide) | Same as A | Sorted array, binary search, mutex |
| Wake mechanisms | Pipe | Pipe (IO), `wait_on_word` (callbacks) | Wake socket, leader word |
| Cores used | 1 | About 1 | Many |
| Threads joined at shutdown | 1 | 2 | Pool size |
| Test determinism | Highest | High | Low: interleavings vary run to run |
| Main risk | Any slow callback stalls IO | Callback queue overflow behind a slow callback | Locking complexity; payoff unproven |

Variant B/C (IO thread + pool for callbacks) sits between B and C: one owner of state as in B, callbacks overlapping across tags as in C.

### Tag data (A or B)

Two buffers per tag, each `{ptr, size, capacity}`, guarded by the tag's data lock (mutex or spinlock, TBD):

- `app_buf`: getters and setters. `plc_tag_get_size()` and the `size` attribute return `app_buf`'s size.
- `io_buf`: owned by the IO thread while an operation is in flight. One operation per tag, so it needs no lock of its own.

Data moves by copy, under the data lock, one hold per move:

| When | Copy | Thread |
|---|---|---|
| `plc_tag_write()` (commit) | `app_buf` -> `io_buf` | caller |
| auto-sync write delay expires | `app_buf` -> `io_buf` | IO thread |
| read completes (refresh) | `io_buf` -> `app_buf`, then publish the completion word | IO thread |
| read completes with a new size | allocate outside the lock, swap the new buffer into `app_buf` under it | IO thread |

- The IO thread assembles a read reply in `io_buf`, fragment by fragment, outside the lock. Getters never see a partial reply. (R14)
- Setters after the commit change `app_buf` only; the write in flight is unaffected.
- A refresh overwrites setter changes not yet written.
- An aborted write discards `io_buf`. An aborted read never refreshes.
- The Logix write-before-read fetches type information only; it does not refresh `app_buf`.
- `WRITE_STARTED` comes after the commit, so changes made in it go to the next write.
- Internal resizes (string setters with `allow_field_resize`): allocate the new buffer, take the lock, check that the size has not changed (retry if it has), copy with the change, swap, unlock, free the old buffer.

Why copy, not swap: a write cannot swap, because `app_buf` would then hold stale data for the app's next partial update. Copying in both directions is one rule. Most tags are small. Only `@tags` and `@udt` can be large, and they are read-only and read rarely. Swap on read only if the resize-locking test shows long holds.

### Event queues (A or B)

One queue per IO thread, sorted by due time. Until the tests show how to bound it, it grows when full: allocate a larger one, copy, swap. Candidates, chosen by the event queue tests at P3 capacity:

| | Index-linked list | Sorted array |
|---|---|---|
| Entry | due, tag, event, prev, next: about 24 bytes | due, tag, event: about 16 bytes |
| Find the insert point | Walk from the closer end, O(n), one cache miss per step | Binary search, O(log n) |
| Insert | O(1) once found | Move the entries on one side, O(n), sequential `memmove` |
| Take the earliest | O(1) | O(1): head index; taken cells become the front gap |

- Insert point: after every event whose due time is <= the new one's, so equal due times keep issue order (R12).
- Only if the tests show the need (not built until then):
  - Array gaps: a few empty cells at the front, at the back, and at the end of the due-now part. Most inserts land at one of those: API requests and IO follow-ups are due now, and the longest timers go at the back. An insert at a gap moves nothing; elsewhere, move the shorter side toward the nearest gap. An empty cell holds its left neighbor's due time and an empty marker, so binary search still sees sorted keys.
  - Inserts between those points (a 100 ms timer among 1 s timers) still move O(n) entries. Third candidate if they dominate: one FIFO per distinct period, since due times in a FIFO are already in order; the next due is the earliest FIFO head.
- No removal from the middle: an abort bumps the operation generation and a destroy marks the tag, so a stale event is dropped when it comes due. Stale events count toward its size until they come due.

Each operation carries a generation, so an abort cannot cancel a newer operation.

### Callback delivery (A or B)

All callbacks run on one thread, the callback thread: the IO thread in Try A, the blocking thread in Try B. Calls never overlap.

One global FIFO queue of callback events, bounded at compile time, guarded by one spinlock; holds are a few instructions. An entry is `{tag, event, status}` and holds a counted reference to its tag. (R1, R16)

- One queue keeps each tag's events in order (R5), and the order between tags too.
- The callback thread pops the head, reads `fn` and `userdata` in one hold of the tag's lock, and calls `fn` outside any lock. An entry whose tag has no `fn` is dropped.
- Connection events: the connection keeps an index-linked list of its `@connection` tags and queues each state change once per tag. Data tags never get connection events.
- Full queue: the producer drops the event and sets the tag's `events_lost` flag. The tag's next delivered event is preceded by "events lost". Producers never wait. (R4, P1)
- Each tag embeds one destroy node and one unregister node, linked into the queue in place. They never need a free slot, so posting them never fails.
- Each tag has a `ctl_done` word. The callback thread increments it and wakes waiters after it handles a destroy or unregister node. A waiter holds a tag reference, so the word stays valid.

Destroy and unregister, from any thread but the callback thread:

- unregister: post the tag's unregister node, wait on `ctl_done`. The callback thread clears `fn` and `userdata` when it reaches the node. Events queued before it are delivered; later ones are dropped.
- destroy: remove the tag from the table (new calls get `PLCTAG_ERR_NOT_FOUND`), post the destroy node, wait on `ctl_done`. Events queued before the node are delivered. At the node, the callback thread runs `DESTROYED` if there is a callback, then clears `fn` and `userdata`. (R6)
- On return, the callback is not running and is never called again, so the app may free `userdata`.

From the callback thread (inside any callback), neither waits; waiting there would deadlock on its own queue:

- unregister: clear `fn` and `userdata` under the tag's lock and return. Queued events for the tag are dropped when popped.
- destroy: remove the tag from the table, post the destroy node, return. `DESTROYED` comes after the current callback returns. Exception to R10.

Costs: one slow callback delays every tag's callbacks, and in Try A it delays IO too. In Try B, a DNS lookup delays callbacks. R8 puts slow callbacks on the app.

### Status and waiting (A or B)

Two 32-bit atomic words per tag, one writer each:

- request: op + generation. Written by the app thread (CAS claim).
- completion: op + generation + status. Written by the background thread.

`plc_tag_status` is PENDING while the two generations differ: two atomic loads (request first), never a wait. Both words live in the refcounted tag, so a timed-out wait leaves nothing dangling.

Waiting uses the OS wait-on-word, wrapped:

```c
/* returns when *word != expected, on timeout, or spuriously; caller loops */
void wait_on_word(uint32_t *word, uint32_t expected, int32_t timeout_ms);
void wake_all(uint32_t *word);
```

One implementation on every platform: the buckets below. The OS wait-on-word calls (Linux `futex`, Windows `WaitOnAddress`, macOS `os_sync_wait_on_address_with_timeout`) only if a measurement shows the buckets are too slow. Used anywhere a thread waits on state.

`wait_on_word()` takes a relative timeout and does not say why it returned: all of them can return early (spurious wakeup, `EINTR`, word already changed). The caller owns the deadline:

```c
/*
 * Waits until *word != expected.  timeout_ms < 0 waits with no timeout (no-timeout calls).
 * The deadline uses time_ms(), a monotonic clock, computed once.
 */
static plctag_error_code_t wait_for_change(uint32_t *word, uint32_t expected, int32_t timeout_ms) {
    int64_t deadline = time_ms() + timeout_ms;

    while(atomic_load_u32(word) == expected) {
        int64_t remaining = deadline - time_ms();

        if(timeout_ms < 0) {
            remaining = INT32_MAX;
        } else if(remaining <= 0) {
            return PLCTAG_ERR_TIMEOUT;
        }

        wait_on_word(word, expected, (int32_t)(remaining > INT32_MAX ? INT32_MAX : remaining));
    }

    return PLCTAG_STATUS_OK;
}
```

- The word and the clock decide the result, never the OS return code.
- A timeout that ends the wait aborts the operation (R11); `wait_for_change()` only reports it.
- Windows rounds the timeout to the timer tick, about 15.6 ms by default.
- Buckets: 64 pairs of mutex + condition variable, chosen by hashing the address. The waiter checks the word under the bucket mutex, then waits with a relative timeout. `wake_all()` takes the bucket mutex and broadcasts, so no wakeup is lost.
  - Linux, BSDs: `pthread_cond_timedwait()` on a condition variable set to `CLOCK_MONOTONIC` with `pthread_condattr_setclock()`.
  - macOS: `pthread_cond_timedwait_relative_np()`. macOS has no `pthread_condattr_setclock()`, and `pthread_cond_timedwait()` takes a wall-clock deadline.
  - Windows: `SleepConditionVariableCS()`, which takes milliseconds.

No-timeout calls:

- abort: post, wait for its generation in the completion word.
- set_size: under the data lock.
- set_int_attribute: post, wait for completion (e.g. auto-sync periods live in the event list).
- register_callback (deprecated, until the API break): set fn/userdata in one hold of the tag's lock.
- unregister_callback (deprecated, until the API break): see Callback delivery.
- destroy: post an event to cancel pending IO events, then as in Callback delivery.
- shutdown: set the global shutdown flag (lookups fail), wake all waiters with an error, wait for in-progress calls to drop their references, post shutdown, join threads, free resources.

## Tests

- Event list insert: 200k auto-sync tags, half at 100 ms and half at 1 s, staggered start times. Inserts walk from the closer end.
- Event queue: sorted array (binary search, `memmove`) vs. index-linked list, at P3 capacity. Gaps and per-period FIFOs only if neither is fast enough. Measure inserts/sec, time under the queue lock, and memory, with the auto-sync mixes above and a realistic share of due-now inserts. Decides the queue lock too: mutex or spinlock.
- Mixed auto-sync periods. Mix TBD.
- Max ops/sec for each design and tweak.
- Tag layout at P3 capacity: where tag structs live (pool or `malloc()`) and which fields share cache lines. Measure lookups and getters/sec and cache misses with 200k tags.
- Tag buffer resize vs. concurrent accessors: spinlock, mutex, RCU/epoch. Measure accessor ops/sec while large tags resize.
- Unresolvable hosts: DNS lookups stalling the blocking thread vs. callback delay and queue overflow.

## Appendix A: Try A

One background thread.

- handles IO: `poll()` / `WSAPoll()`
- handles events (runs state machines per connection)
- handles callbacks: runs the callback while processing the event

API calls write fixed-size op records `{op, tag_id}` to the wake pipe.

- Blocking write when full.
- Claim the op with an atomic before writing, so `plc_tag_status` sees PENDING at once.
- Windows: loopback TCP socket pair, writer mutex, check the accepted peer.

## Appendix B: Try C

A thread pool of `max(2, CPUs - 2)` workers, capped (cap TBD, compile time or a library attribute).

- One global queue of events ordered by due time, kept as an array. Binary search finds the insert point: after every event whose due time is <= the new one's. Equal due times keep issue order (R12).
- `poll()` / `WSAPoll()` is the core of the loop, with a wake socket. One worker at a time polls (leader/followers):
  1. The leader locks the queue. If the earliest event is due, it takes it. If not, it unlocks and polls the sockets and the wake socket with a timeout of the time left.
  2. Before it processes anything (a due event or a ready socket), it hands leadership to one follower: wake one waiter on the leader word.
  3. Followers wait on the leader word (`wait_for_change()`, no timeout).
  4. Inserting at the front of the queue, or a new socket, writes the wake socket.
- Long/blocking events (DNS): a worker starts one only if another worker stays free to lead. A count of free workers replaces a reserved thread.
- Per-tag order:
  - The app cannot start a read or write while one is in flight (`PLCTAG_ERR_BUSY`), and an abort supersedes everything outstanding for the tag (operation generation, see "Event queues"). So a tag has one operation's events at a time.
  - A tag runs one event at a time: a per-tag `running` flag, claimed with an atomic. A worker that takes an event for a running tag parks it on the tag. The worker that finishes the tag's event re-inserts the parked events, in order, due now, before it clears `running`.
  - Callbacks: the event that starts an operation calls the callback itself (possibly blocking), or queues an event due now that does. With one event per tag at a time, a tag's callbacks never overlap and keep order (R5).

Pros:

- Uses more than one core: encoding, decoding and callbacks for many connections run in parallel.
- Blocking work (DNS) and slow callbacks never stall IO while a worker is free.
- One structure holds all due work: timers, IO follow-ups, blocking operations.
- One poller at a time: no thundering herd, and the `pollfd` array has one user.
- A worker stuck in a blocking event is never the poller, and no thread is reserved.
- Per-tag order and non-overlapping callbacks hold with many workers (per-tag `running`).
- The array needs no node pool; its size is fixed at compile time, like the tag table.

Cons and open items:

- Connections are shared by tags, so per-tag `running` is not enough for connection state: two workers can run events for different tags on one connection. The connection needs the same `running` flag and parking, or its own lock.
- Callbacks for different tags overlap. Destroy and unregister from inside a callback cannot skip the wait as they can with one callback thread: another worker may be running that tag's callback. Option: post the destroy or unregister as an event and return; the tag's `running` flag orders it after the running callback. The app may free `userdata` only after `DESTROYED`. Exception to R10.
- Array insert cost: binary search is O(log n), but the move is O(n). With mixed periods, a 100 ms timer lands in front of every 1 s timer, so each insert moves about half the array: 200k tags at 16 bytes each is about 1.6 MB per insert, under the queue lock. Keep the array in reverse order so taking the earliest moves nothing. Option if it is too slow: one FIFO per distinct period (due times in a FIFO are already in order), and the next due is the earliest of the FIFO heads.
- The queue lock is a mutex, not a spinlock, because of that move.
- Harder to test: event interleavings across workers vary run to run.
- Payoff unproven: libplctag work is mostly waiting on the network and the PLC. Needs a measurement showing one IO thread CPU-bound.

Rejected: every worker polls the same wake socket and sockets. Legal, but:

- Thundering herd: the wake socket is level-triggered, so one byte wakes every poller; one drains it, the rest wake for nothing.
- A readable connection socket also wakes every worker, and they race to read it. `poll()` and `WSAPoll()` cannot wake just one. `EPOLLEXCLUSIVE`/`EPOLLONESHOT`, IOCP and kqueue `EV_DISPATCH` can, at the cost of three backends.
- Every worker needs the `pollfd` array, so adding or removing a connection wakes all of them to rebuild it.
