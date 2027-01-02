# Changelog

## 2.7.5 (changes since 2.7.4)

### Added

- Each tag and UDT field in the `@tags` and `@udt/N` JSON has a `data_type` that is the same for every PLC type, such as `INT32`, `FLOAT32`, `BOOL_ARRAY`, `STRING` or `UDT`.  The new `plctag_type_t` enum in `libplctag.h` lists them.  `udt_id`, `is_system` and, for a Rockwell BOOL tag, `bit` go with it.
- `conn_max_buffer_size` in the tag string limits the size, in bytes, of the connection that the library asks a CIP PLC for: 128 to 4000, default 4000.  The tag that creates the connection sets it; another value from a tag that joins is ignored with a warning.  The size that the PLC accepted is `forward_open_size` on an `@connection` tag, as before.
- `connection_max_reply_wait_ms` (`ConnectionMaxReplyWaitMs`) is the longest time the library waits for a PLC: for the connection to open, and for the reply to each request.  If it passes, the library drops the connection with an error and connects again.  The default is 10000, 10 seconds, and the range 100 to 300000.  It is the same on AB, Omron and Modbus PLCs, and can be set in the tag string or at runtime.  See "When the PLC Does Not Answer" on the wiki page API.
- `ab_server --max-conn-size=<n>` refuses connections of more than `<n>` bytes and offers that size instead, as a PLC with a smaller limit does.
- Strings in that JSON have a `string` object with the layout, under the names of the `str_*` tag attributes.  On ControlLogix and CompactLogix a UDT with the two members `LEN` and `DATA` is a string too, and its `tag_string` has the `str_*` attributes it needs.  To find those, a JSON read of `@tags` or `@udt/N` also reads the definitions of the UDTs that the tags or fields use, so it takes longer than before.

### Deprecated

- The raw data of `@tags` and `@udt/N`.  Use `data_format=json`: it is the same for every PLC type, and it has values that the raw layouts have no room for on Omron NJ/NX.  `data_format=raw` still works and is still the default.  `@raw` tags are not affected.
- The `type` object in the `@tags` and `@udt/N` JSON, which has the PLC's own type codes.  Use `data_type`.  Its fields are unchanged.

### Changed

- **A number with a leading zero in a tag string is now decimal.**  Before, the library read it as octal, which was a bug and was never documented: the Modbus name `hr0100` was register 64, not 100.  Reading also stopped at the first digit that is not octal, so `hr08` was register 0.  Every release with Modbus support, 2.1.10 to 2.7.4, does this.
  - **Check your tag strings before you upgrade.**  A program that uses a leading zero now reads and writes another register, and the library gives no warning.  To keep the register it uses today, write that number without the zero: `hr64` for what was `hr0100`.
  - Affected: Modbus register names (`co`, `di`, `hr`, `ir`), the Modbus unit ID in `path`, the port in `gateway`, the number in `@udt/N`, and every attribute that takes an integer.  `elem_count=010` was 8 elements and is now 10.
  - Not affected: numbers without a leading zero, hexadecimal numbers with `0x` (`hr0x10` is still register 16), and the tag names, data file addresses and `path` of Rockwell and Omron PLCs, which were already decimal.
- **A `plc_tag_write()` that the PLC may have done already is not sent again when the connection fails.**  It ends with `PLCTAG_ERR_BAD_CONNECTION`.  Before, the library sent it again on each new connection, so the PLC could do one write several times, and the program saw `PLCTAG_STATUS_OK`.  AB and Omron PLCs had this since 2.6.6.  (#705; thanks to @boeboe for reporting this!)
  - **Handle the error:** read the value back before you write again, because the PLC may have done the write, or a part of it if the tag needs more than one packet.
  - A write that did not reach the PLC is still sent when the connection is back.  So are automatic writes (`auto_sync_write_ms`), which the PLC can get more than once, and reads, but for those that got no reply in time (next entry).
  - This covers all protocols, writes of a single bit and `@raw` requests.  It is best effort: in rare cases, when a connection fails at the wrong moment, the PLC can still get a write twice.
- **A PLC now has 10 seconds to answer a request.**  Before, it had 2 seconds on AB and Omron PLCs, and no limit on Modbus.  Set `connection_max_reply_wait_ms` for another limit.
  - **On Modbus, raise it if a device needs more than 10 seconds for a reply.**
  - A read without a reply ends with `PLCTAG_ERR_BAD_CONNECTION`, also if the timeout of the call is longer.  Before, AB and Omron PLCs got it again every 2 seconds, until the call timed out.
  - An automatic read without a reply is tried again in its next period.  On AB and Omron PLCs, an automatic read that takes longer than its period now skips periods, as it did on Modbus, and does not start again at once.
  - To find out sooner that an AB or Omron PLC is gone, set a lower value: 2000 is the old limit.
- A Modbus tag must lie within registers 0 to 65535, and the register number must be the end of its name.  Otherwise the create fails with `PLCTAG_ERR_CREATE`.  Before, such a tag used another register without an error: `hr70000` was register 4464, `hr-5` was 65531, and `hr10.3` and `hr10[3]` were 10.  A tag whose last element was past 65535 went on at register 0 or later.
- `@tags` with `data_format=json` has a new field, `dim_starts`: the first index of each dimension.  It is always 0 on Rockwell PLCs; an Omron array can start at another index.
- On Omron NJ/NX, the `tag_string` of an array in the `@tags` JSON has `elem_count=1`.  The PLC refuses any other count for a variable read by name, and sends the whole array for a count of one.
- Strings on Omron NJ/NX are no longer taken to end in a zero byte: the default is now `str_is_zero_terminated=0`, because the PLC sends none.  `plc_tag_get_string_total_length()` is one less than before, and a string write no longer has an extra byte.  Tags that already set `str_is_zero_terminated=0` do not change.
- `ab_server --plc=Omron` answers as the NJ and NX PLCs in the logs and packet captures of issues #381, #430, #434 and #466 do.  Among other things, it refuses an element count above one for a variable read by name, takes one string at a time and sends it without a zero at the end.  Its `VSTRING` type is gone: use `STRING`.
- Creating a tag on an Omron NJ/NX takes one more request: the library first asks the PLC for the variable's type, dimensions and size.  An array element, such as `MyArray[3]`, does not need it.  If the PLC does not answer it for a tag, the library logs a warning and reads the tag as before.
- `tag_rw2 --write` takes a whole number as hexadecimal if it starts with `0x`, and as decimal if not.  This includes `--type=raw`, where every number was hexadecimal before: write `0x4c`, not `4c`.  A number with anything after it, or too large for the type, is an error; before, `0xAA` was written as 0, `12abc` as 12 and 256 as `uint8` as 0.
- `tag_rw2 --check` fails, and writes nothing, if a string is too long for the tag.  Before, it wrote the text cut short and reported success.
- `ab_server` packs a ControlLogix or Micro800 BOOL array as the PLCs do, 32 BOOLs in each 32-bit word, and `BOOL[64]` is two words.  It had one word for each BOOL, and the 2.7.3 notes, the wiki and the `bits` example said the same.  The library has not changed: element counts and indexes of a BOOL array are in words, so BOOL 37 is `MyBOOLArray[1].5`.

- `plc_tag_get_string()` returns `PLCTAG_ERR_TOO_SMALL` if the buffer has no room for the string and its zero byte.  Before, it returned `PLCTAG_STATUS_OK` with the characters that fit and no zero byte.  **A program that passes exactly the string's length must now pass one more.**
- `plc_tag_get_string_capacity()` and `plc_tag_get_string_total_length()` return `PLCTAG_ERR_OUT_OF_BOUNDS` if there is no whole string at the offset.  Before, they accepted any offset for a fixed-size string.
- `plc_tag_set_size()` and the `size` attribute return `PLCTAG_ERR_TOO_LARGE` for more than 8 MB, the most data a tag can hold.
- A program can no longer change the data or the size of a tag that cannot be written: `@connection`, `@identity`, `@tags` and `@udt/N`.  The setters, `plc_tag_set_size()` and the `size` attribute return `PLCTAG_ERR_UNSUPPORTED`.  Before, a setter called while a listing was read could crash the program or make the library hang, and setting the size of an `@connection` tag could crash the program.
- The number, bit and string getters return their error value and set the tag's status to `PLCTAG_ERR_UNSUPPORTED` on `@connection` tags and on listings in JSON: `@tags` and `@udt/N` with `data_format=json`.  Get the JSON with `plc_tag_get_raw_bytes()`.  All getters still work on the raw data of `@tags` and `@udt/N`.
- A tag string can have at most 65535 characters and an attribute name at most 255.  A longer one returns `PLCTAG_ERR_TOO_LARGE`; `plc_tag_get_int_attribute()` and `plc_tag_get_int64_attribute()` return the default value.  Before, the library read until it found a zero byte, however far that was.

### Fixed

- A Modbus device that did not answer one request, with the network connection still up, stopped all tags on that connection for good.
- An AB or Omron PLC that needed more than 2 seconds for a reply got the same read again and again, and the read never succeeded.  A `plc_tag_write()` ended with `PLCTAG_ERR_BAD_CONNECTION` after 2 seconds, whatever its timeout.
- On AB and Omron PLCs, one automatic read or write that the PLC never answered stopped all other tags on the connection.
- On AB and Omron PLCs, an automatic write that waited for the connection sent its old value first and then the newest one.  Only the newest one is sent now, as on Modbus.
- 2.7.4 failed Omron NJ/NX reads that 2.7.3 did with `PLCTAG_ERR_BAD_REPLY`: a whole array read by name with `elem_count=1`, one element of a BOOL array, and strings of more than 82 characters.
- 2.7.4 could not read some large UDTs, such as `AXIS_CIP_DRIVE`: `@udt/N` failed with `PLCTAG_ERR_BAD_REPLY`.  This was seen on a ControlLogix L81 with firmware v31.
- 2.7.4 could not read a tag of CIP type 0xCC, `LDT` on ControlLogix and CompactLogix: the read failed with `PLCTAG_ERR_BAD_REPLY`.
- Creating a tag when the program had no file descriptors left closed the program's own descriptor 0, usually standard input (Linux, macOS and BSD).  On Modbus the library could then use that number for its connection to the PLC.  The create now fails and leaves the descriptor alone.
- A Modbus tag created while the program had no descriptors or sockets left never connected, also not when some were free again.  The create now fails, with `PLCTAG_ERR_NO_RESOURCES` on Linux, macOS and BSD and `PLCTAG_ERR_WINSOCK` on Windows, and can be tried again.
- The log could name the wrong IP address for a connect when several connections started at the same time.  This happened on macOS and on Linux with musl, such as Alpine.  Only the log was wrong.
- Building with Visual Studio gave warning C4996, because `inet_ntoa()` is deprecated.  The library and `scan_eip_network` use `inet_ntop()` now.
- On AB and Omron PLCs a program did not see some errors, such as the PLC refusing a whole packet or a request too large for the connection.  A `plc_tag_read()` or `plc_tag_write()` with a timeout waited it out and returned `PLCTAG_ERR_TIMEOUT`, one without a timeout ended with `PLCTAG_ERR_ABORT`, and automatic reads and writes of that tag stopped for good.  The program now gets the error at once, and automatic reads and writes go on.
- The library did not connect to a CIP PLC that offers a connection of less than 500 bytes.  It now accepts an offer of 128 bytes or more.
- The library did not try a smaller connection if a CIP PLC refused the size with the error codes that replace 0x0109 in the current CIP specification, 0x0127 and 0x0128.
- A request too large for the connection that the PLC gave, such as a long `@raw` request sent while the connection opens, kept the connection busy until the request timed out.  It now fails with `PLCTAG_ERR_TOO_LARGE`.
- A CIP PLC that reconnected with a larger connection size just as the library built a write could make that write go past the end of its buffer.  So could a DH+ bridge that reconnected with a smaller size during a write to a PLC/5, SLC or MicroLogix.
- A read ended with `PLCTAG_STATUS_OK` if a PLC sent less data than the library asked for.  The tag then held old data or zeros, or got smaller.  The read now fails: with `PLCTAG_ERR_BAD_REPLY` on CIP PLCs, and with `PLCTAG_ERR_BAD_DATA` on Modbus and on ControlLogix with `plc=lgx-pccc`.  Strings and structures on CIP PLCs can still get smaller.  An Omron NJ/NX reply is only refused if it has no data at all.
- A write of a single bit, such as `MyDINT.31` or `B3:0/15` on a PLC/5, after `plc_tag_set_size()` had made the tag too small to hold that bit, read past the end of the tag's data and sent what it found there to the PLC.  It now fails with `PLCTAG_ERR_OUT_OF_BOUNDS`.
- A PLC could keep the library busy while a connection opened or closed, and `plc_tag_shutdown()` waiting, by sending connected messages without end.  The library now gives up after ten.
- The library gives up on opening a connection after ten refusals of any kind that ask it to try again, and waits before it starts again with a new count.  Dropping the network connection early does not start the count over.  Before, there was a limit of 20 for one kind of refusal, and it started over with each attempt.
- `@tags` on Omron NJ/NX listed some variables more than once on PLCs with more variables than fit in one reply.
- An Omron NJ/NX array too large for one packet, read by name with `elem_count=1`, came back as its first element only.
- In the `@tags` JSON of an Omron NJ/NX, element sizes above 65535 bytes and UDT numbers above 4095 were wrong, and the types ENUM, DATE, TIME, DATE_AND_TIME, TIME_OF_DAY, UNION and the BCD types had no name.
- In the `@udt/N` JSON of an Omron NJ/NX, the numbers of nested UDTs above 4095 and the sizes of array members above 65535 elements were wrong.  The raw data has no room for them: use the JSON.
- A write of a single BOOL on Omron NJ/NX sent back the forced status that the last read returned in the second byte.  That byte is now 0, as Omron requires.  Arrays of up to 16 BOOLs, which look the same in a reply, are written as they are.
- If memory ran out during an `@tags` read, the tag's size could be larger than its buffer.
- Memory added to a tag's buffer, for example by `plc_tag_set_size()`, is now always zero.
- Errors that Omron NJ/NX PLCs return, such as a variable that cannot be accessed or an element count they do not allow, now have their own error codes and log messages.  The log also shows the extended status of a failed CIP request.
- The release had Alpine `.apk` packages for only one CPU, because the x86_64 and aarch64 files had the same names.  The names now include the CPU, for example `libplctag-2.7.5-r0_x86_64_EXP.apk`.
- The string functions check the offset and the length of the string before they use them.  Before, `plc_tag_set_string()` with a negative offset could change memory outside the tag, and it read past the end of a string that had no zero byte.
- A call to `plc_tag_get_string()` or `plc_tag_set_string()` that fails no longer changes the buffer or the tag's data.
- `tag_rw2 --type=string` stops with an error if the tag's data cannot hold a string.  On a single bit, it printed errors without end.
- 32-bit builds of `ab_server` check the byte offset in a request correctly.  Before, a request could read or change memory outside a tag's data.
- The library checks each name in the `@tags` JSON before it makes a `tag_string` from it.  A name that contains `&` or a control character, which a malicious PLC could send, could change the other attributes in the string.  Such a tag is still listed, but its `tag_string` is now `null`.  A program that makes its own tag strings from listed names must make the same check.

## 2.7.4 (changes since 2.7.3)

### Security

- The library checks the replies to `@tags` and `@udt/N` reads, and to large tag reads, more strictly on ControlLogix, CompactLogix, Micro800 and Omron NJ/NX.  A malformed or malicious reply now fails the read with an error instead of being used.  All users of 2.7.3 should upgrade, especially those who read `@tags`, use `data_format=json` or run `list_tags_cip`.  (Thanks to @ConnorDev1337 and @MountainFlayer for reporting this!)

### Changed

- On PLC types that support the Multiple Service Packet (ControlLogix, CompactLogix, Omron NJ/NX), every request that allows packing is sent inside one, even when it is the only request ready.  2.7.2 sent a lone request bare; 2.7.3 already packed it, but its notes did not say so.  A tag with `allow_packing=0` is always sent bare.
- In `libplctag.h`, the `PLCTAG_EVENT_CONN_STATUS_*` event values are defined as `PLCTAG_EVENT_CONN_STATUS_OFFSET` plus the matching `PLCTAG_CONN_STATUS_*` value instead of as separate numbers, and `plc_tag_conn_status_t` is now declared before `plctag_event_t`.  The values are unchanged, so code built against 2.7.3 needs no change.
- `plc_tag_lock()` and `destroy_tag_after_idle_sec` refuse each other with `PLCTAG_ERR_NOT_ALLOWED`: `plc_tag_lock()` on a tag that auto-destroys, and setting `destroy_tag_after_idle_sec` on a locked tag.  Otherwise the library could destroy a tag the application has locked, and the lock would go with it without the application knowing.
- In a tag callback or the logger callback, calls that would wait are refused with `PLCTAG_ERR_NOT_ALLOWED`: `plc_tag_create()`, `plc_tag_create_ex()`, `plc_tag_create_from_tag()`, `plc_tag_read()` and `plc_tag_write()` with a timeout greater than zero, and `plc_tag_lock()`.  A callback holds the tag's internal mutex and can run on one of the library's own threads: a timed read or write of the same tag always timed out, and on Modbus also stalled every tag on the connection for the whole timeout.  The same calls with a timeout of zero still work.
- `@raw` tags default to `allow_packing=0`: the request is sent exactly as built, and whatever the PLC answers, a CIP error included, comes back as the tag's data, as in 2.7.2.  Add `allow_packing=1` to let a `@raw` request be packed with others.

- `PLCTAG_EVENT_ABORTED` is deprecated and no longer raised.  An aborted read or write raises its COMPLETED event with `PLCTAG_ERR_ABORT`.  `plc_tag_abort()` of a tag with nothing in flight raises no event and returns `PLCTAG_STATUS_OK`, and `plc_tag_destroy()` of such a tag raises only `PLCTAG_EVENT_DESTROYED`.  (#699)
- A read ended because the tag got new data for an automatic write completes with `PLCTAG_ERR_BUSY`, not `PLCTAG_ERR_ABORT`: it was not aborted by the application.  (#699)
- A timed `plc_tag_create_ex()` that fails, a timeout included, returns only the error and never calls the callback.  One that succeeds delivers `PLCTAG_EVENT_CREATED` before it returns.  (#699)
- `PLCTAG_EVENT_WRITE_STARTED` is a notification only.  The documentation no longer says that data set in its callback is sent: set the data before calling `plc_tag_write()`.  Events are delivered in order; delivery is best effort.
- `PLCTAG_EVENT_CREATED` is raised once, when the tag's create ends.  A callback registered after that no longer gets a `PLCTAG_EVENT_CREATED` of its own, carrying the status of the next read or write.  (#699)
- An attribute in a tag string that the tag does not support is ignored, with a warning in the log, and does not fail the create.  Setting one with `plc_tag_set_int_attribute()` returns `PLCTAG_ERR_UNSUPPORTED`.  A data tag's string can therefore be used for an `@connection` tag.  In 2.7.3, `data_format` on a tag other than `@tags` or `@udt/N`, and `destroy_tag_after_idle_sec` on a system or `@connection` tag, failed the create.
- `auto_sync_read_ms` is not supported on system, `@connection` and `@raw` tags, nor `auto_sync_write_ms` on system, `@connection`, `@tags`, `@udt/N` and `@identity` tags.  Before, both were accepted: an automatic read of a system tag never completed, and on the others every automatic read or write failed.  (#699)
- On a tag with `auto_sync_write_ms`, a `plc_tag_write()` that has started takes the place of the waiting automatic write.  If it then fails or times out, the library does not send that data again: call `plc_tag_write()` again, or set the data again.  Before, on AB and Omron tags, the automatic write still followed.  A `plc_tag_write()` that is refused leaves the automatic write waiting.

### Deprecated

- `plc_tag_lock()` and `plc_tag_unlock()`: they still work.  In new code, put a lock of your own, such as a mutex, around the calls that belong together.

### Fixed

- Creating an `@connection` tag with a byte order attribute, a `str_*` attribute or `write_pad_alignment_bytes` in its tag string read through a NULL pointer.  These attributes are now ignored on an `@connection` tag, with a warning in the log.
- Setting `auto_sync_read_ms` or `auto_sync_write_ms` to 0 at runtime stops that operation at once: an automatic read or write that has not started does not happen, and data that was waiting is sent only by `plc_tag_write()`.  Before, a Modbus tag still did one more read, or still wrote the waiting data, and could refuse `plc_tag_read()` and `plc_tag_write()` with `PLCTAG_ERR_BUSY` until then.
- Setting `auto_sync_read_ms` above 0 at runtime on an idle Modbus tag did not start automatic reads.  Setting it while a read was in flight held up every tag on the connection for seconds or longer.
- `plc_tag_write()` on a Modbus tag with automatic reads (`auto_sync_read_ms`) always failed with `PLCTAG_ERR_BUSY`, and the automatic reads then stopped for good.  The write now goes out between two automatic reads.  It is still refused with `PLCTAG_ERR_BUSY` while an automatic read is in flight, and the reads go on after it.
- The automatic reads of a Modbus tag with both `auto_sync_read_ms` and `auto_sync_write_ms` stopped for good after its first automatic write.
- On a Modbus tag with `auto_sync_write_ms`, `plc_tag_write()` or `plc_tag_abort()` while an automatic write waited lost the data: it was never sent, `plc_tag_write()` returned `PLCTAG_ERR_BUSY`, and so did every later read of the tag.  `plc_tag_write()` now sends the data at once in place of the waiting write, and after `plc_tag_abort()` the automatic write still runs, as on AB and Omron tags.  The same happened to data set while an automatic write was in flight if `plc_tag_write()` was then refused, and reads were also refused after an automatic write to a read-only register.
- `plc_tag_read()` or `plc_tag_write()` refused with `PLCTAG_ERR_BUSY` on a Modbus tag, because an automatic read or write was in flight, also cancelled that operation.  A write that takes several requests was left half done in the PLC.  The automatic operation now goes on, and the refused call raises only its STARTED event, with the error, as on AB and Omron tags.
- On AB and Omron tags with `auto_sync_write_ms`, `plc_tag_write()` while an automatic write waited sent the data twice, at once and again when the automatic write was due.  Reads were refused with `PLCTAG_ERR_BUSY` until the second write.
- A Modbus automatic read of several requests raised no `PLCTAG_EVENT_READ_COMPLETED` if `auto_sync_read_ms` was set to 0 while it ran.
- `plc_tag_abort()`, or a read or write that timed out, stopped the automatic reads of a Modbus tag for good.  They now go on, as on AB and Omron tags.
- Destroying a tag with automatic reads could, rarely, raise a `PLCTAG_EVENT_READ_STARTED` that had no `PLCTAG_EVENT_READ_COMPLETED` before `PLCTAG_EVENT_DESTROYED`.
- On AB and Omron tags, setting `auto_sync_read_ms` to 0 at runtime, or `auto_sync_write_ms` to 0 while new data waited to be written, left a library thread waking about every 10 ms for as long as the tag existed.  With `auto_sync_write_ms`, every later read of the tag also failed with `PLCTAG_ERR_BUSY`.
- `@udt/N` on Omron NJ/NX could not read a UDT with more than 255 members.
- Reads of Omron NJ/NX string tags sent together failed with `PLCTAG_ERR_TOO_LARGE` after the strings in the PLC got longer, and kept failing.  The library left room in the packed reply for the text of the last read; it now leaves room for the longest text the strings can hold.
- `plc_tag_unregister_callback()` left the events not yet delivered in the queue, so a callback registered right after it could receive them.  They are now dropped.
- A tag whose data got smaller in the PLC, such as a packed string array on Micro800 or Omron NJ/NX after a string got shorter, kept its old size when read: `plc_tag_get_size()` reported the old size, the end of the buffer held stale bytes, and a later write sent them back to the PLC.  A read now sets the tag's size to the data the PLC returned, smaller as well as larger.
- A PLC that refused a whole Multiple Service Packet (for example with status 0x08, service not supported) had the packet sent again on a new session until the tags timed out.  Each request in the packet now fails once with the PLC's error, and the connection stays up.  (#697)
- `plc_tag_shutdown()` called from a tag callback could free memory the library's tag thread was still using, or hang: a callback can run on that thread, and shutdown waits for it to exit.  From a tag callback or the logger callback, `plc_tag_shutdown()` now returns `PLCTAG_ERR_NOT_ALLOWED` and does nothing.
- `plc_tag_lock()` waiting for a lock that another thread held never returned if the tag was destroyed meanwhile: the holder could no longer unlock it, and the waiter kept the tag alive.  The waiter now returns `PLCTAG_ERR_NOT_FOUND` once the tag is gone.
- Destroying a tag that was locked with `plc_tag_lock()` destroyed a locked OS mutex, which POSIX leaves undefined.  The lock is no longer an OS mutex.  `plc_tag_lock()` and `plc_tag_unlock()` behave as before.
- A logger callback that called the library while another thread called `plc_tag_unregister_logger()` deadlocked both threads.  Log messages raised by library calls made from inside the logger callback are now dropped instead of being passed to it, and `plc_tag_register_logger()` and `plc_tag_unregister_logger()` return `PLCTAG_ERR_NOT_ALLOWED` there.
- The timeout documentation in `libplctag.h` was wrong in places.  It now states one rule for `plc_tag_create()`, `plc_tag_create_ex()`, `plc_tag_create_from_tag()`, `plc_tag_read()` and `plc_tag_write()`: a negative timeout returns `PLCTAG_ERR_BAD_PARAM`; zero starts the operation and returns, and the application tracks it with `plc_tag_status()` or a callback; above zero waits up to the timeout, then aborts the read or write, or destroys the new tag, and returns `PLCTAG_ERR_TIMEOUT`.  A write is complete when the PLC acknowledges it, not when it is written to the socket as the old text said.  The library's behavior is unchanged.
- A read answered from the read cache raised `PLCTAG_EVENT_READ_STARTED` but never `PLCTAG_EVENT_READ_COMPLETED`, so an application waiting for that event waited for ever.  In 2.7.3 a `@udt/N` tag reads at create, so the first read after the create could be answered from the cache when `read_cache_ms` was set.  Every read and write, from `plc_tag_read()` and `plc_tag_write()` or automatic (`auto_sync_read_ms`, `auto_sync_write_ms`), now follows one rule: an operation that starts raises one STARTED with `PLCTAG_STATUS_OK` and one COMPLETED with its result, and a call refused before it starts raises one STARTED with the error and no COMPLETED.  Before, a timed out read or write completed with `PLCTAG_ERR_ABORT` instead of `PLCTAG_ERR_TIMEOUT`, a read that failed at once completed with `PLCTAG_ERR_ABORT` instead of its error, a read aborted from its STARTED callback never completed, a write refused as busy raised a WRITE_COMPLETED that could be taken as the end of the write in flight, and system tags raised STARTED twice.  Automatic reads and writes raised STARTED after the request went out, with `PLCTAG_STATUS_PENDING` or an error, and one that failed at once stayed in flight for good.  An abort could end an operation with no COMPLETED: an abort handled by the library's tag thread, or by the AB code while another thread waited on the tag, left a waiting read or write to run to its timeout, and an AB read left in flight could refuse every later read as busy.  A read aborted because the tag got new data for an automatic write raised only `PLCTAG_EVENT_ABORTED`.  (#699)
- A read or write of an AB tag created without `plc=`, made before the library had identified the PLC, failed the tag's create for good with `PLCTAG_ERR_ABORT`.  A read or write before the create ends is now refused with `PLCTAG_ERR_BUSY` and the create goes on.  (#699)
- A timed `plc_tag_create()` of an AB tag whose `auto_sync_read_ms` was shorter than the PLC's reply time timed out although the tag had been created: the create waited for a moment with no read in progress, and the automatic reads ran back to back.  (#699)
- The code that encodes a `path` could write past the end of its buffer when a long path ended in an IP address hop.  In 2.7.2 and 2.7.3 only the limit on the length of the `path` string prevented this.  (Thanks to @DOREAM24 for reporting this!)
- An IP address in a `path` that was too long, such as `18,192.168.100.1001`, was accepted.  The extra digits became another hop, so requests could go to the wrong device.
- DH+ ports given as numbers in a `path`, such as `1,2,2:27:1`, were rejected.  Only the letters worked.
- AB and system tags were destroyed through a function pointer of the wrong type, which is undefined behavior and which Clang's UBSan function check reports.  Their destructors now have the type they are called through.  (#694, PR #695; thanks to @aleks-f for the report and the fix)

## 2.7.3 (changes since 2.7.2)

### New

- `find_or_create_tag=1` returns the existing tag for the same tag string instead of creating a new one.  A create with a callback that finds a tag registers the callback on it, or fails with `PLCTAG_ERR_DUPLICATE` if the tag already has one.
- `destroy_tag_after_idle_sec` destroys a tag after it goes this many seconds without a read or write.
- `connection_retry_max_delay_ms` caps the wait between reconnect attempts.
- `plc_tag_get_attribute_size()` returns the buffer size an attribute needs.
- `plc_tag_get_int64_attribute()` reads 64-bit integer attributes.
- `@connection` tags report connection statistics as attributes: connect, failure and idle disconnect counts, time connected, retry wait, tag count, requests, replies, bytes and tag operations (in total and since the latest connect), timeouts, error replies, replies to requests aborted after they were sent (CIP), requests in flight and response times.  AB and Omron also report the Forward Open's connection size and both connection IDs.  Reading them never waits on the connection's IO thread.  They are for information only and may change or be removed in any release.
- The `size` attribute can be set: `plc_tag_set_int_attribute(tag, "size", n)` resizes the tag's buffer, as `plc_tag_set_size()` does.
- Attributes set in the tag string can be read back after create: `plc`, `gateway`, `gateway_port`, `path`, `use_connected_msg`, `allow_packing`, `connection_group_id`, `find_or_create_tag`, `conn_only_use_old_forward_open`, the `str_*` attributes and the byte orders.
- Attribute names ignore case and `_`, in tag strings and in the attribute functions: `elem_count`, `ElemCount` and `ELEM_COUNT` are the same.
- `plc` is optional for CIP devices: without it the library reads the Identity object and picks the PLC type from the product name.
- `@identity` tag works on all CIP PLC types.
- `@tags` and `@udt/N` listing on Omron NJ/NX, in the Logix layout.  `@tags` lists user and system variables; system ones carry the Logix system bit (0x1000).
- `data_format=json` on `@tags` and `@udt/N` tags (ControlLogix, CompactLogix, Micro800 and Omron NJ/NX) returns the tag listing or UDT definition as JSON, in one schema for all of them.  Each `@tags` entry carries a `tag_string` that creates a handle to that tag, and a controller `@tags` also lists every program's tags as `Program:X.Tag`, leaving out with a warning any program the PLC will not list.  `raw`, the default, is the layout the tags have always had.  Every other tag refuses `data_format`.
- `list_tags_cip --tag="protocol=ab-eip&gateway=...&path=..."` prints every tag and UDT in a ControlLogix, CompactLogix, Micro800 or Omron NJ/NX PLC as one JSON document.  The PLC type is found with Identity.
- `tag_rw2 --type=text` prints a tag's data as plain text: the JSON of a tag with `data_format=json`, or a string tag's strings, one per line.
- `plc_tag_create_from_tag()` copies the source tag's data encoding (`str_*`, byte orders, `write_pad_alignment_bytes`); the new tag's string can override any of it.
- `write_pad_alignment_bytes` replaces `str_pad_to_multiple_bytes_EXPERIMENTAL`. It pads any write that fits in one request, not just strings.
- PLC/5, SLC 500 and MicroLogix tags too large for one request are read and written in chunks. A tag with a bit or sub-element in its name must still fit in one request, and so must a PCCC-mapped Logix (`lgx-pccc`) tag.

### Changed

- Connection settings take the latest value given. `connection_inactivity_timeout_ms`, `connection_retry_max_delay_ms` and Modbus `max_requests_in_flight` are applied by every tag that joins a shared connection and can be set at any time through any of its tags or an `@connection` tag. Out-of-range values are clamped with a warning at create, and refused with `PLCTAG_ERR_OUT_OF_BOUNDS` by a set.
- Lowering `max_requests_in_flight` at runtime lets requests already in flight finish.
- `allow_packing` (the tag's own flag: 0 sends its requests alone), `io_events` (on `@connection` tags) and `conn_only_use_old_forward_open` can be set at any time. `conn_only_use_old_forward_open` is a connection setting like the ones above, used from the next reconnect from scratch.
- `use_connected_msg` is part of shared connection matching when `plc` is given: connected and unconnected tags no longer share a connection.
- `plc=lgx-pccc` tags share a connection only with other `lgx-pccc` tags.  Before, a tag without `plc` at the same address could join an `lgx-pccc` connection and become a PCCC tag, or an `lgx-pccc` tag could join a connection that Identify then made a ControlLogix one; which happened depended on which tag was created first.
- `allow_packing` works on unconnected sessions.
- EIP session setup uses `connection_inactivity_timeout_ms` instead of a fixed 32 s.
- `plc_tag_set_size()` returns `PLCTAG_ERR_BUSY` while a read or write is in flight.
- PCCC L-file bit tags such as `L10:0/23` can be read; a write fails with `PLCTAG_ERR_UNSUPPORTED` because these files are only written as whole words.
- The callback and threading rules are documented. See "Callbacks" and "Controlling Multi-threaded Access to a Tag" on the API wiki page.
- Forward Open negotiates its size: it accepts a size the PLC offers and steps down on refusal or "out of connections".
- A permanent Forward Open failure fails the tags waiting on that connection instead of retrying forever.
- Reconnects use one backoff with jitter for CIP and Modbus.
- Timeout defaults and limits are the same for CIP and Modbus.
- Tag IDs use the full range up to `INT32_MAX`.
- Omron NJ/NX support is merged into the AB/CIP code; `share_conn` is gone (use `connection_group_id`).
- The examples in `src/examples` are reworked.  Each takes the tag as `--tag=<tag string>`, and `src/examples/README.txt` gives tag strings for every kind of PLC, Modbus included, that work against `ab_server` and `modbus_server`.  New: `bits` (bit tags, BOOLs and coils), `strings` (read and write, standard and custom string layouts) and `shared_tag` (`find_or_create_tag` with `destroy_tag_after_idle_sec`).  `async` uses callbacks; `multithread` takes `--threads` and `--seconds`.  The simulator and hardware tests run the examples.
- `AI-POLICY.md` is updated: AI assistance is now used on the core library as well as tests, documentation and build scripts, and contributed AI-generated code is judged like any other code.

### Deprecated

- `share_session`: logs a warning; use `connection_group_id`.
- `elem_type`: logs a warning when given in a tag string. It is to be removed.  PCCC tags take the type from the data file in the tag name, and CIP tags get it from the PLC or the byte order attributes.
- `raw_tag_type_bytes.length`: use `plc_tag_get_attribute_size(tag, "raw_tag_type_bytes")`.

### Removed

- `list_tags_logix`, `list_tags_micro8x0` and the `list_tags_omron` proof of concept: use `list_tags_cip`.
- `str_pad_to_multiple_bytes_EXPERIMENTAL`: use `write_pad_alignment_bytes`.
- MinGW x86 (32-bit) build.
- Examples that repeated another with a different tag: `plc5`, `slc500`, `simple_dual`, `busy_test`, `multithread_cached_read`, `multithread_plc5` and `multithread_plc5_dhp` (use `simple`, `async` or `multithread` with `--tag`); `toggle_bit` and `toggle_bool` (use `bits`); `string_standard`, `string_non_standard_udt` and `write_string` (use `strings`); `async_stress`, `barcode_test` and `simple_cpp`.

### Fixed

- #672: Omron fragment handling.
- Writing a whole Omron BOOL array failed with `PLCTAG_ERR_BAD_PARAM`; the packed bits it reads back are now written as they are.
- #673: session create race.
- #675: livelock when the peer closes the socket during Forward Open.
- #677: sockets were inheritable by child processes (Windows `WSA_FLAG_NO_HANDLE_INHERIT`, POSIX `SOCK_CLOEXEC`/`FD_CLOEXEC`), so a destroyed tag's connection stayed open while a child ran.
- #679: the reconnect retry counter overflowed and was not reset after a good connection, giving near-zero retry waits.
- #680: on POSIX, `select()` with a socket at or above `FD_SETSIZE` crashed or corrupted memory; now `poll()`, with `EINTR` retried.
- #681: `plc_tag_create()` failed with `PLCTAG_ERR_NO_RESOURCES` after the tag ID counter wrapped onto long-lived tags; the highest ID could not be destroyed; `@connection` status was not updated.
- #682: ab_server PCCC replies did not echo the request's requestor ID.
- #683: `read_cache_ms` was never filled by async reads, and every cache hit restarted the window so the PLC was never read again.
- #684: a `plc_tag_create_ex()` callback could run after create returned an error.
- #686: Modbus writes that took several requests dropped the tail but reported success.  A change made to the tag after the first of those requests went out was lost.
- #687: after `plc_tag_abort()` of a read in flight, the next read completed at once with `PLCTAG_STATUS_PENDING`.
- #688: PCCC named fields (`T4:0.ACC`, `C5:0.DN`, `R6:0.LEN` ...) failed with `PLCTAG_ERR_BAD_PARAM`.
- #689: `connection_inactivity_timeout_ms` range and clamping clarified; the setting was silently ignored on a tag joining a shared connection.
- #690: `@identity` failed with CIP status 0x04 when it shared a session with connected ControlLogix tags.
- #691: a session created by an `@connection` tag did not use connected messaging, so tags created after it timed out.  A comment in #681 reported this earlier.
- #692: the static library marked the `plc_tag_*` functions for export, so a DLL or shared library linking it re-exported them; on Windows it also defined `DllMain`, which could conflict with the `DllMain` of the program or DLL linking it.
- Race when `plc_tag_shutdown()` runs while a tag is being created.
- Race between a callback and tag destruction when create fails.
- Use-after-free and event handling for callbacks called from within callbacks.
- A `READ_STARTED` or `WRITE_STARTED` callback that aborted or destroyed the tag could leave the operation queued; it now ends with `PLCTAG_ERR_ABORT`.
- A read or write with a timeout could abort the next operation, started by its own completion callback, or return `PLCTAG_ERR_TIMEOUT` for an operation that had completed.
- Unconnected messages used different timeouts from connected ones.
- `plc_tag_set_size()` during a read or write could make a fragmented write build a request with a negative length.
- Modbus: dropped events, request/response payload mismatch, idle tag leak, double free of a request slot, a write reply for another request completed the write with status `PENDING`.
- Windows: closed sockets were not detected the same way as on POSIX.
- Reply data is read before a closed socket is handled.
- A PCCC tag too large for one request was created, and then every read returned `PLCTAG_ERR_BUSY`.  A create whose first read cannot start now fails with that read's error.
- musl builds link `libatomic` when needed.
- Auto-sync reads lost whole periods when the tickler thread ran slowly: each read needed two tickler passes, one to see the last read finish and one to start the next.  It now starts in the same pass.  A tag waiting on a reply no longer keeps the tickler waking every 10 ms.

### ab_server

- Tag listing (`@tags`) and UDT definitions (`@udt/N`) for Logix and Omron; `--udt` defines UDT types for tags.
- ListIdentity over TCP and UDP, and the Identity object.
- Fault injection: `--close-every`, `--startup-close-ms`, `--dup-conn-id-tries`, `--link_offline`, `--no_large_fo`, `--no_reply`, `--out_of_connections`.
- `--delay-ms` replaces `--delay` and takes fractions of a millisecond.
- `--random-fill` fills tags with random data.
- `--reject_fo` is removed.
- BOOL arrays go on the wire as the PLCs send them: type DWORD (0xD3) with a 32-bit word per BOOL on ControlLogix and Micro800, packed bits in whole 2-byte words on Omron, and one byte for one element.
- `STRING` on Micro800 is SHORT_STRINGs packed at their length, as the PLC sends them, instead of fixed 256-byte slots.  `VSHORTSTRING` is the same type.
- PLC/5, SLC 500 and MicroLogix replies carry 244 bytes of CIP, as the PLC/5 does.  Before, 244 bytes was the whole packet, so a read of more than about 188 bytes came back short.

### modbus_server

- `--max-in-flight`, `--delay-ms`, `--reorder`, `--close-after-bytes`, `--startup-close-ms` and `--random-fill`.
