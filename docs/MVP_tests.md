# libplctag MVP Tests

Requirements: [MVP_requirements.md](MVP_requirements.md). Design: [MVP_architecture.md](MVP_architecture.md).

Every requirement (R, LS, M, function rows) and every design facet (A) has at least one test; the coverage table at the end maps them. A test passes or fails on its own, with no human judgment.

## Kinds

| Prefix | Kind | How it runs |
| --- | --- | --- |
| U | Unit | One program `mvp_unit.c` that `#include`s `lib.c`, `io.c` and `cip.c` and calls their static functions directly. No threads, no network. Exits non-zero on the first failure. |
| S | System | One program, `mvp_system <test> <port> [<port>]`, with one function per test, using only the public API, against `ab_server` on 127.0.0.1. Exits 0 on pass. A runner script starts each `ab_server` the test names, with its flags, and stops it after. A test that starts or stops a server mid-test prints `@start <n>` or `@stop <n>` and waits for the runner's `ok` on stdin; `@stop` kills the server. |
| W | White-box system | As S, but `#include`s the library sources to read `lib` (connection list, counters, state). |
| X | Stress | One program, `mvp_stress <test> <port> [<port>...]`, built from the library sources, run by the same runner as the S tests. Debug build (A27 checks on), once with ASan and UBSan, once with TSan. A watchdog thread aborts the test if it has not finished in time, which is how a deadlock or livelock shows. A27: no call may return `PLCTAG_ERR_MUTEX_LOCK`. After each test, shutdown, then `tag_allocs` (`mem_live_count`) must be 0. |

Default server: `ab_server --plc=ControlLogix --path=1,0 --port=<p> --tag=TestSINT:SINT[1] --tag=TestINT:INT[1] --tag=TestDINT:DINT[1] --tag=TestLINT:LINT[1] --tag=TestREAL:REAL[1] --tag=TestLREAL:LREAL[1] --tag=TestArr:DINT[10] --tag=Big:DINT[2000]`. Extra flags are listed per test. Tag strings use `protocol=ab_eip&plc=ControlLogix&gateway=127.0.0.1:<p>&path=1,0&name=<tag>`.

A recording callback appends `(id, event, status)` to a list under its own mutex; tests check the list.

S, W and X tests run on Linux, macOS and Windows.

## Unit tests

| ID | Checks | Steps | Pass when |
| --- | --- | --- | --- |
| U1 | IDs | Set `next_id`, allocate several; set it to `INT32_MAX`, allocate; link a tag with the next value, allocate; restart the library state machine. | IDs are positive and in sequence; `INT32_MAX` is followed by 1; the live value is skipped; the first start sets a non-zero value; a restart does not reset it. |
| U2 | Tag state and `op_start()`, `op_end()` | For each of create, read and write: `op_start()`, then `op_end()` with OK and with an error. A create that fails. | `op_start()` sets `op`, a new larger `op_id`, pushes the started event (none for create); `op_end()` sets `last_rc`, pushes exactly one completion event with the status, clears `op`. Derived state (A7): in progress, create failed (`data` NULL), ready, as each step expects; status is PENDING only while `op` is set. |
| U3 | `wait_op_locked()` by ID | Start a read; run the wait with a test hook in place of `cond_wait` that does one thing per wake: end the op OK; destroy the tag; end the op and start a new one; nothing, until the deadline. Under ASan. | Returns OK; `PLCTAG_ERR_ABORT` with the tag already freed and no ASan report; the first op's result while the new op stays in progress; `PLCTAG_ERR_TIMEOUT` with `READ_COMPLETED(PLCTAG_ERR_TIMEOUT)` pushed and `op` NULL. |
| U4 | Tag list | Link 3 tags; unlink head, middle, tail in turn; `find()` each. | `find()` returns each linked tag and NULL for each unlinked one. |
| U5 | Ring basics | Push events for 2 tags, pop all. Push for a tag with `fn` NULL. | Popped in push order; nothing stored for the `fn` NULL tag; no entry has `fn` NULL. |
| U6 | Ring full | Fill the normal space; push one more; pop one; push again. | The extra push is dropped and sets `events_lost`; the next stores `EVENTS_LOST` then the event; with 1 free normal slot and `events_lost` set, the push is dropped. |
| U7 | Ring reserve | Fill the normal space; for `MVP_MAX_TAGS` tags with `events_lost` set, `push_destroyed()`. | Every push succeeds; `count <= MVP_RING_SIZE`; all earlier entries intact. |
| U8 | `ring_has()` | Push entries for IDs 5 and 6; pop one at a time. | `ring_has(5)` true until 5's last entry is popped, then false; 6 unaffected. |
| U9 | Attribute parse | Table of strings: each M1 to M3 case, missing `plc`, other `plc`, missing `path`, `gateway` as a hostname or bad port, `path=1,256`, `use_connected_msg=0`, `use_connected_msg=1`, `protocol=modbus_tcp`, `plc=plc5`, `allow_packing=1`, a name given twice, `Elem_Count`, `ELEMCOUNT`, `elem_size=4`; bad values (M10): `elem_count=abc`, `elem_count=0`, `elem_count=-1`, `elem_count=99999999999`, `elem_count=` (empty), `elem_count` (no `=`), `=5` (no name), `&&`, a name of 1000 bytes, a valid string padded to 4096 bytes and to 4097 bytes. | Each returns the code in M1 to M3, M7 and M10; the last duplicate wins; the name variants parse as `elem_count`; both `use_connected_msg` values, `modbus_tcp`, `plc5` and `allow_packing` give `PLCTAG_ERR_UNSUPPORTED`; `elem_size` is accepted, logs one WARN line, and is ignored; no bad value is replaced by a default; the 4096-byte string is accepted and the 4097-byte one gives `PLCTAG_ERR_TOO_LARGE`. |
| U10 | Connection key | `conn_matches()` between a connection whose one tag has `gateway` `10.0.0.1` and path `1,0`, and strings with `10.0.0.1:44818`, `10.0.0.1:44819`, path `1,1`, and the attributes in different orders and spellings (`Gateway`, `GATE_WAY`); then the same connection with no tag. | `10.0.0.1:44818` matches whatever the order and spelling; the other port and path do not; the connection with no tag matches nothing. |
| U11 | Name encoding | `Tag`, `Odd`, `a.b.c`, `arr[1]`, `arr[1,2,3]`, `arr[300]`, `arr[70000]`, `Program:Main.Tag`. | Bytes equal the expected symbolic segments, padding, and 8, 16 and 32-bit element segments. |
| U12 | Frames | Encode RegisterSession, Large Forward Open, Read and Write; parse captured replies; split `rx` holding half a header, half a body, and two frames. | Encoded bytes equal golden vectors captured from the `release` branch library, built in a separate directory under `~/tmp`; parsed fields are right; a reply with the wrong session, connection ID or sender context is `PLCTAG_ERR_BAD_REPLY`; the splitter returns 0, 0 and 2 frames. |
| U13 | `complete()` functions | `create_op`, `read_op`, `write_op` `complete()` with OK, partial (0x06) and a CIP error; read with the right and a wrong length. | Create OK sets `type`, `data`, `write_buf`; partial gives `PLCTAG_ERR_TOO_LARGE`; the error maps; wrong length gives `PLCTAG_ERR_BAD_REPLY` with `data` unchanged. Every status in the CIP status table maps to its error; a status not in it gives a generic error. |
| U14 | Reply matching | Connection with `out_op_id` set: a reply with the right connection ID and `seq` and a tag whose `op_id` matches; the same after the tag's op was aborted; after abort and a new read on the same tag; a wrong `seq`. | The first ends the tag's op; the second and third change no tag and clear `out_op_id`; the new read stays in progress; the last calls `conn_fail()`. |
| U15 | Send order | Tags on a connection with operations whose `op_id` are 7, 3, 9; one on another connection with 1; one with no operation; then an encode error on the picked tag. | The tag with 3 is picked; the encode error ends its op with that error and nothing is sent. |
| U16 | `conn_fail()` and setup steps | Run `conn_steps` with good replies; fail at each step; fail with `out_op_id` set. | Up exactly when `step == CONN_STEP_COUNT`; each failure closes the socket, leaves `tx` and `rx` with `len` 0 and every byte zero, `step` 0, `deadline_ms` 0, `out_op_id` 0, `retry_at_ms = now + MVP_RETRY_MS`; the tag's op stays in progress and is sent again after the reconnect. |
| U17 | `abort_locked()` | Abort an idle tag and a tag in each op. | Idle: nothing. In progress: the op's own completion event with `PLCTAG_ERR_ABORT`, never `ABORTED`; `op` NULL; connection untouched. An aborted create is final. |
| U18 | `destroy_locked()` | Destroy: idle with `fn`, without `fn`, with an op in progress; the only tag on a connection. | Unlinked and freed at once (`tag_allocs` - 1); an op in progress ends first with its completion event and `PLCTAG_ERR_ABORT`; then `DESTROYED` (only with `fn`) carrying the tag's `fn` and `userdata`; the connection is untouched, and `conn_any_tag()` returns NULL for it. |
| U19 | Getters, setters, raw bytes | On a 16-byte tag, every width at offsets 0 and `16 - width`, and one past; raw bytes past the end, with NULL and with length 0. | Values round-trip little-endian; out of bounds gives the error value or `PLCTAG_ERR_OUT_OF_BOUNDS`; NULL gives `PLCTAG_ERR_NULL_PTR`; length 0 gives `PLCTAG_ERR_BAD_PARAM`; a failed getter, a negative bit included, sets the status to `PLCTAG_ERR_OUT_OF_BOUNDS` and a good one sets `PLCTAG_STATUS_OK`. |
| U20 | `plc_tag_decode_error()`, `plc_tag_check_lib_version()` | Every defined code, `INT32_MIN`, `INT32_MAX`, 12345; a table of version triples. | Never NULL; version results follow the rule in the function row. |
| U21 | Write too large | A WRITE whose request exceeds `tx`. | Completes with `PLCTAG_ERR_TOO_LARGE`; nothing sent. |
| U22 | `attr_get_int()`, `attr_get_str()` and derivation | Strings with a name in several spellings (`elem_count`, `ElemCount`, `ELEM_COUNT`), a name given twice, a missing name, a value longer than the buffer; then encode a Read request from a tag string, twice, and from a copy of it. | Every spelling finds the value; the last of two wins; missing and too long return their errors; the three encodings are byte for byte equal; the tag's `attrs` still equals the string given to create. |
| U23 | Malformed network input | Feed the frame splitter and every reply parser: each golden reply truncated at every byte; each length, count and item length field set to 0, 1 less, 1 more and 0xFFFF; a wrong connection ID and sequence number; 100000 random frames (fixed seed). Run under ASan and UBSan. | Every malformed input is rejected with an error; no sanitizer report; no read outside the buffer. |
| U24 | `byte_buf_t` | `byte_buf_alloc()` of 0, 1, 1 MiB, `INT32_MAX + 1` and `SIZE_MAX`; `byte_buf_from_str()`; `byte_buf_check()` with offset -1, n -1, offset `len` and n 0, offset 0 and n `len + 1`, offset and n near `INT32_MAX`, and a NULL `byte_buf_t`. | Sizes as asked, with no limit of its own; NULL only past `INT32_MAX`; a NUL after the data; `byte_buf_check()` true only for in-range accesses, with no overflow (UBSan). |
| U25 | Attribute table | Walk `attr_defs`; `attr_find()` every name in its canonical, uppercase and `_` forms (letters only are uppercased; names may hold digits and `.`); `attr_parse()` each INT at `min - 1`, `min`, `max`, `max + 1`; then 1000 random tag strings (fixed seed) built from the table's names and good and bad values. | `attr_defs` has `ATTR_COUNT` rows, each with a name; every name canonical and unique; flags consistent (`ATTR_REQUIRED` implies `ATTR_IN_STRING`, `ATTR_RUNTIME` implies `ATTR_READABLE`); INT `min <= def <= max`; CHOICE has choices; an `ATTR_IGNORED` row is `ATTR_IN_STRING` and not `ATTR_REQUIRED`; each form finds its ID; ranges hold at the edges; for every random string `attr_check()` passes, every `attr_get_*()` of an attribute that is not `ATTR_IGNORED` or BYTES succeeds (a STR getter may find it absent); some strings pass and some fail. |
| U26 | Logging | Log at each level with the level set to each of 0 to 5, from the app thread and the IO thread; a message of 10000 bytes; a message containing `%s%n`; `debug_set_level(6)` and `(-1)`. | Only levels at or below the setting print; each line has time, thread name, tag ID, level, file basename, function and line; the long line is cut and ends with `...`; `%s%n` prints literally; bad levels give `PLCTAG_ERR_OUT_OF_BOUNDS`. |
| U27 | `critical_block()` and the lock | Release and debug builds: a block that runs `break`, one that runs `continue` inside a loop; take the lock inside a block on the same thread; nest under an `if` with braces and an `else`; a `cond_wait` inside a block. | The lock is free after each block; the nested take returns `PLCTAG_ERR_MUTEX_LOCK`, runs the `else`, and leaves the outer lock held; the outer `else` binds to the outer `if`; the wait releases and retakes the lock. |
| U28 | Brace lint | Run the `lint` target on the library, and on a fixture with an unbraced `if`, `else`, `for`, `while` and `do`, and a braced `critical_block() {} else {}`. | The library passes; each unbraced statement in the fixture is an error; `critical_block()` is not flagged. |
| U29 | Stream buffer (`byte_buf_t` with a data slice) | `byte_buf_extend()` of 0 and of the whole free space; a skip one past the space; a remainder or data from another buffer; a remainder before the end of the data or past the end of the buffer; `byte_slice_skip()` of 0, part, too much and all; a frame and a half added, the first frame cut off and the rest compressed; `byte_buf_clear()`. | Adds that fit succeed and one past fails with `len` unchanged; after a consume the rest starts at `data[0]` with the right `len`; the half frame is intact. |
| U30 | Data encoding (`encoding.c`, `cip_encode_write`) | Byte orders; `enc_check()` on good and bad values; a Logix STRING set and get, a bad count; a zero-terminated string; a byte swapped string; a 3-byte write with `write_pad_alignment_bytes=4`. | Values round-trip in order; bad orders and widths `PLCTAG_ERR_BAD_PARAM`; count, characters, capacity 82, total 88; a bad count `PLCTAG_ERR_BAD_DATA` and a set still works; a length change `PLCTAG_ERR_NOT_ALLOWED`; `ab`; one zero pad byte. |
| U31 | `plc_tag_get/set_uint_ex()`, `plc_tag_get/set_int_ex()` | Each size in each byte order; TAG with `int32_byte_order=1032`; the limits of each size; a bad size, order, NULL and offset; the tag status set beforehand; an operation in flight. | Values round-trip and sign-extend; the bytes land in the order asked for; a value that does not fit `PLCTAG_ERR_TOO_LARGE`; `PLCTAG_ERR_BAD_PARAM`, `PLCTAG_ERR_NULL_PTR`, `PLCTAG_ERR_OUT_OF_BOUNDS` with `*value` unchanged; the status is unchanged; `PLCTAG_ERR_BUSY`. |

## System tests

| ID | Checks | Server flags | Steps | Pass when |
| --- | --- | --- | --- | --- |
| S1 | Sync create, read | | Create `TestDINT`, timeout 5000; status; size; read, timeout 5000. | ID > 0; status OK; size 4; read OK. |
| S2 | All types round trip | | For each `Test<type>`: set a value, write (sync); create a second tag on it, read, get. | Each value read back equals the one written. |
| S3 | Async create | `--delay-ms=200` | Create, timeout 0; at once: status, size, read, write; wait for `CREATED`. | Status PENDING, size 0, read and write BUSY; `CREATED(OK)` arrives; then status OK and size 4. |
| S4 | Library errors | | Create with the U9 bad strings and with timeout -1, all with the recording callback; wait 200 ms. | Each returns its error code, with no ID; the callback list is empty. |
| S5 | PLC error | | Sync create of `NoSuchTag`, timeout 2000, recording callback; wait 500 ms. Then async create of it; wait for `CREATED`; status, read, write; destroy. | Sync: an error, no ID, nothing recorded after return, no `DESTROYED`. Async: `CREATED(error)`; status, read and write return that error; destroy OK and `DESTROYED` last. |
| S6 | Too large | | Sync create of `Big`. | `PLCTAG_ERR_TOO_LARGE`. |
| S7 | Tag limit | | Create `MVP_MAX_TAGS` async tags without callbacks; one more; destroy one; one more. Then with callbacks: block the callback thread in a callback, destroy one tag, create. | The extra create returns `PLCTAG_ERR_NO_RESOURCES`; after a destroy it succeeds; while that tag's `DESTROYED` is undelivered, `PLCTAG_ERR_NO_RESOURCES`. |
| S8 | Create timeout | `--delay-ms=1000` | Sync create, timeout 200, recording callback; wait 2000 ms. | `PLCTAG_ERR_TIMEOUT`, no ID; nothing recorded after return; no `DESTROYED`. |
| S9 | BUSY | `--delay-ms=200` | Async read; read; write; wait for completion; write (sync). | The second read and the write return BUSY; the last write returns OK. |
| S10 | Read timeout | `--delay-ms=1000` | Read, timeout 200; status; read, timeout 3000. | `PLCTAG_ERR_TIMEOUT`; `READ_COMPLETED(PLCTAG_ERR_TIMEOUT)` recorded; status not PENDING; the last read OK. |
| S11 | Abort | `--delay-ms=500` | Set a sentinel with a setter; async read; abort; status; wait 1500 ms; get. Abort an idle tag. Async create; abort; read. | Abort returns OK; status not PENDING on return; `READ_COMPLETED(PLCTAG_ERR_ABORT)` after `READ_STARTED`, no `ABORTED`; the sentinel is unchanged (late reply ignored); idle abort OK; the aborted create gets `CREATED(PLCTAG_ERR_ABORT)`, and the read returns `PLCTAG_ERR_ABORT`. |
| S12 | Event order | | Async create with the recording callback; sync read; sync write; destroy. | Exactly `CREATED`, `READ_STARTED`, `READ_COMPLETED`, `WRITE_STARTED`, `WRITE_COMPLETED`, `DESTROYED`, all OK. |
| S13 | Commit | | Set 1, write; the `WRITE_STARTED` callback sets 2. After completion, read with a second tag. Write again; read with the second tag. | The first read gives 1, the second 2. |
| S14 | No tearing | | 30 s: thread A sets all 10 elements of `TestArr` to `i` and writes, `i` + 1 each time; thread B on a second tag reads and checks all 10 equal; thread C loops `plc_tag_get_raw_bytes()` of 40 bytes on A's tag and checks all equal. | No mismatch. |
| S15 | Callbacks call the API | | In `READ_COMPLETED`: status; get; read timeout 0; read timeout 100; create timeout 100; shutdown; destroy own tag. | OK; the value; PENDING; `PLCTAG_ERR_NOT_ALLOWED` three times; destroy OK at once; `DESTROYED` recorded after the callback returns, and nothing after it. |
| S16 | Destroy | `--delay-ms=2000` | The `DESTROYED` callback sets a flag; destroy; check the flag; status; destroy again. Thread B sync read, timeout 10000, on another tag; destroy that tag after 200 ms. | Flag set on return; status and second destroy `PLCTAG_ERR_NOT_FOUND`; B returns `PLCTAG_ERR_ABORT` within 500 ms of the destroy. |
| S17 | Destroy, write in flight | `--delay-ms=500` | Async write; destroy; wait 1000 ms. | `DESTROYED` is the last event; no `WRITE_COMPLETED` after it. |
| S18 | Events lost | | The callback blocks on its first event until released. 700 times: async read, poll status until done. Release; wait; destroy. | One `EVENTS_LOST`, directly before the first event after the gap; every event after it present; `DESTROYED` last. |
| S19 | Shutdown | `--delay-ms=2000` | 3 tags with callbacks; thread B sync read, timeout 10000, on one. Shutdown; calls with the old IDs; shutdown again; create. | Shutdown OK; each tag's last event `DESTROYED`; B gets `PLCTAG_ERR_ABORT`; old IDs `PLCTAG_ERR_NOT_FOUND`; second shutdown OK; the new create works with an ID above the old ones. |
| S20 | Shutdown during creates | `--delay-ms=2000` | Async create with callback; thread B sync create, timeout 10000, with callback; shutdown after 200 ms. | The async tag gets `CREATED(PLCTAG_ERR_ABORT)`, `DESTROYED`; B returns `PLCTAG_ERR_ABORT`, and its callback is never called. |
| S21 | Before start | none | Before any create: status, read, write, destroy, get, set with ID 1; destroy with ID 0; status, `get_int32`, attribute get and set with ID -1; decode, version check, debug level get and set, `plc_tag_get_int_attribute(0, "version_major")`; shutdown. | Tag calls `PLCTAG_ERR_NOT_FOUND` or the getter error value; the others work; shutdown OK. |
| S22 | Random start | | Run a program that creates one tag and prints its ID, twice. | The IDs differ. |
| S23 | Attributes | | Library: `version_*`, `debug` set and get through both API pairs and as `Debug`, `DEBUG`; set 6. Tag `TestArr` with `elem_count=10`: `elem_count`, `Elem_Count`, `size`, `elem_size`, an unknown name; set `elem_count`; set on a destroyed ID; the int64 getter for each; `attribute_size`; `raw_tag_type_bytes` and its `.length`; the string defaults; `debug_level`; `library_state`. | Versions equal the header macros; `debug` round-trips; 6 gives `PLCTAG_ERR_OUT_OF_BOUNDS`; 10, 10, 40, 4, the default; `PLCTAG_ERR_UNSUPPORTED`; `PLCTAG_ERR_NOT_FOUND`; the int64 getter returns the default (every attribute is 32 bits); size 4; type `C4 00`, a short buffer `PLCTAG_ERR_TOO_SMALL`; count word 4, capacity 82, padding 1; `debug_level` is `debug`; `RUNNING`. |
| S24 | Phase 10 calls | | `create_from_tag`; register, duplicate, unregister a callback (old and `_ex`); register, duplicate, unregister a logger at debug 4; module levels; `plc_tag_lock()` held while another thread locks; `get_bit`/`set_bit` on a DINT; `set_size` and the `size` attribute; lock a destroyed ID. | `PLCTAG_ERR_NOT_IMPLEMENTED`; no callback after unregister; `PLCTAG_ERR_DUPLICATE`; the logger gets lines while registered, none after; module levels round-trip, bad ones `PLCTAG_ERR_BAD_PARAM`; the other thread waits until unlock; bit 9 is `0x200`, bit 32 `PLCTAG_ERR_OUT_OF_BOUNDS`; old size returned; `PLCTAG_ERR_NOT_FOUND`. |
| S25 | Connect retry | none at first; later `--startup-close-ms=1000` | Async create; start `ab_server` after 3 s. | `CREATED(OK)` within 3 s + `MVP_RETRY_MS` + 2 s. |
| S26 | Lost reply | `--no_reply=1` | Sync create, timeout `MVP_REQUEST_TIMEOUT_MS` + `MVP_RETRY_MS` + 5000 (its read is the first connected request, so it loses the reply); read, timeout `MVP_REQUEST_TIMEOUT_MS` + 5000. | Both OK. |
| S27 | Dropped connections | `--close-every=3` | 50 sync reads, timeout 15000. | All OK. |
| S28 | Forward Open rejections | `--link_offline=2`, then `--out_of_connections=2` | Sync create, timeout 15000, against each. | OK. |
| S29 | Send order | | 100 tags on `TestDINT`; start an async read on each in order; record `READ_COMPLETED`. | Completion order equals start order. |
| S30 | Server restart | | Thread loops sync reads, timeout 10000; kill `ab_server`, restart after 2 s. | Every read OK. |
| S31 | Two connections | Two servers, two ports | Tags on both; kill one; start an async read on its tag; 20 reads on the other, timeout 1000. | All 20 OK. |
| S32 | Logging | | Debug 0: create, read, capture stderr. Debug 4: the same. | Empty at 0; non-empty at 4. |
| S33 | System tags | no server | `version` sync, `Debug` async; read, write, set_size; a bad name; no name. | The version string; the debug level read and set by write, 9 `PLCTAG_ERR_OUT_OF_BOUNDS`; a version write `PLCTAG_ERR_NOT_IMPLEMENTED`; set_size `PLCTAG_ERR_UNSUPPORTED`; `PLCTAG_ERR_BAD_PARAM` twice; `DESTROYED` last. |
| S34 | Strings and byte orders | `--tag=TestSTRING:STRING[2]` | Write two strings, clear one locally, read; a string past capacity; an offset past the data; a DINT with `int32_byte_order=3210`; bad orders and widths at create; `cpu`, `elem_type` and `share_session=0`. | Both read back; `PLCTAG_ERR_TOO_LARGE`; `PLCTAG_ERR_OUT_OF_BOUNDS`; big-endian bytes; `PLCTAG_ERR_BAD_PARAM`; the old spellings create and read. |

## White-box system tests

| ID | Checks | Steps | Pass when |
| --- | --- | --- | --- |
| W1 | Sharing, close | Server on port 44818. Tags with `gateway=127.0.0.1` and `gateway=127.0.0.1:44818` on path `1,0`; one on path `1,1`. Destroy all; wait 100 ms. Create one tag, destroy it, and create a matching one before the next IO pass. | 2 connections, the first two tags share one; after the destroys the list is empty; the last create gets a working connection, and within 100 ms only one connection is left. |
| W2 | Reclaim | Run S12 to S18 in one process, destroy everything, wait for `DESTROYED`s; then shutdown. | `tag_allocs` 0 and the derived tag count 0 before shutdown; ASan reports no leak after it. |
| W3 | Start, stop | Create; read `lib.state`; shutdown; read it; create again. | `RUNNING`, then `STOPPED`, then `RUNNING`; `next_id` not reset. |
| W4 | Start failure | Debug hook makes the IO thread's start fail once; create; create again. Then the hook makes the callback thread's start fail once, and holds the join for 200 ms while thread B creates and calls shutdown; create again. | First `PLCTAG_ERR_THREAD_CREATE`, state `STOPPED`, second create OK. Then `PLCTAG_ERR_THREAD_CREATE`; during the join B's create returns `PLCTAG_ERR_NOT_ALLOWED` and its shutdown `PLCTAG_ERR_BUSY`; state `STOPPED` after; the last create OK. |

## Stress tests

| ID | Checks | Steps | Pass when |
| --- | --- | --- | --- |
| X1 | API storm | Server `--delay-ms=5 --close-every=50`. 8 threads, 60 s, random calls (create async, read and write with timeout 0 or 50, getters, setters, abort, status, destroy) on IDs drawn from a shared array that includes destroyed IDs and random integers. Then shutdown. Watchdog 180 s. | No sanitizer report, no A27 assertion, finishes in time, `tag_allocs` 0. |
| X2 | Storm with callbacks | X1 with callbacks that call status, getters, read timeout 0, abort, and destroy their own tag. | As X1. |
| X3 | Shutdown storm | X1 plus a thread calling shutdown every 2 s while others keep creating. Then, with the library running and each thread join held 200 ms (W4's hook), two threads call shutdown together. | As X1; each shutdown returns OK or `PLCTAG_ERR_BUSY`; of the two together, one returns OK and one `PLCTAG_ERR_BUSY`, so never both started a shutdown. |
| X4 | Capacity | 10 servers, 100 tags each, each tag in an async read loop, 10 minutes. | No read error; peak resident memory at the end within 5% of the peak at 1 minute. |
| X5 | `userdata` lifetime | ASan build. Tag A's callback, on `READ_COMPLETED`, reads its `userdata` in a loop for 500 ms; thread B destroys A 100 ms into that callback and frees the `userdata` as soon as destroy returns. Tag C's callback destroys tag D; D's `DESTROYED` callback frees D's `userdata`. | B's destroy returns after A's callback has returned (more than 350 ms: the callback has about 400 ms left when B starts); no ASan report. |

## Coverage

| Item | Tests |
| --- | --- |
| R1 | X1, X2, X3 |
| R2 | S21, X1, X3 |
| R3 | X1, X2, X3 |
| R4 | U5, U6, S18 |
| R5 | U5, S12 |
| R6 | U7, S12, S17, S19 |
| R7 | S15, X2 |
| R8 | App requirement; nothing to test in the library |
| R9 | S15 |
| R10 | S11, S16, S23 |
| R11 | S3, S8, S10 |
| R12 | S9, S17 |
| R13 | U1, S19, S22 |
| R14 | S13, S14 |
| R16 | W2, X4 |
| R17 | U9, U22, S23 |
| LS1, LS2 | W3, W4, S19 |
| LS3 | X3 |
| LS5 | S19, S21, X3 |
| M1, M2, M3 | U9, S4 |
| M4 | U13, U21, S6 |
| M5 | S7 |
| M6 | U15, U16, W1, S25 to S31 |
| M7 | U9, S4 |
| M8 | S32 |
| M9 | S24 |
| M10 | U9, U19, U23, S4 |
| G1 | The tests of R1, R3 and M10 |
| `plc_tag_decode_error()`, `plc_tag_check_lib_version()` | U20, S21 |
| Debug level functions | S21, S23 |
| Create | S1, S3, S4, S5, S6, S8, S20, S25 |
| Destroy | U18, S16, S17, X5 |
| Shutdown | S19, S20, X3 |
| Abort | U17, S11 |
| Read | S1, S9, S10, U13 |
| Write | S2, S9, S13, U21 |
| Status | S3, S10, S11 |
| `plc_tag_get_size()` | S1, S3 |
| Getters and setters | U19, S2 |
| Raw bytes | U19, S14 |
| Attribute get and set | S23 |
| Events | S11, S12, S18 |
| A1 | S4, S15 |
| A2 | X1 (TSan) |
| A3 | X1, X2, X3 (A27 checks) |
| A4 | S16, X1 |
| A5 | U4 |
| A6 | U3, U18, X1, X2 |
| A7 | U2, S16 |
| A8 | U1 |
| A9 | U7, S7 |
| A10 | U10, W1 |
| A11 | U10, U18, W1 |
| A12 | U16, S25, S26, S27, S28, S30 |
| A13 | U15, S29 |
| A14 | U14, S11 |
| A15 | U5, U6, U7, U8, U18, S18 |
| A16 | U13, U21, S1 |
| A17 | U11, U12 |
| A18 | S1, S3, S8, S20 |
| A19 | S9, S10 |
| A20 | U17, S11 |
| A21 | U18, S16, X5 |
| A22 | S14 |
| A23 | S12, S15 |
| A24 | W3, W4 |
| A25 | S19, S20 |
| A26 | All S, W and X tests on Linux, macOS and Windows |
| A27 | U27, X1, X2, X3 |
| A28 | U9, U10, U22, U25, W1, S23 |
| A29 | U19, U23, U24, U29 |
| A30 | U26 |
| A31 | U27, X1 |
| A32 | U2, U13, U17, S11 |
| A33 | U27 |
| A34 | U28 |
