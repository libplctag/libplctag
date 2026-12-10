# Golden vectors for U12

Requests and replies captured from the `release` branch library (v2.7.3) talking to `ab_server`, used by U12 in
[MVP_tests.md](../../../../docs/MVP_tests.md). One packet per file, as hex bytes, 16 per line. The number is the
request's order; each request has a matching reply.

| Files | Packet |
| --- | --- |
| `01_register_session_*` | RegisterSession |
| `02_forward_open_*` | Large Forward Open (0x5B) in SendRRData |
| `03`, `04`, `06` `_read_tag_frag_*` | Read Tag Fragmented (0x52), offset 0, in SendUnitData: the create read, the read before the write, the read after it |
| `05_write_tag_*` | Write Tag (0x4D) of `1234` to a DINT, in SendUnitData |
| `07_read_tag_*` | Read Tag (0x4C) in SendUnitData: the create read from a separate capture with `plc=omron-njnx`, because the library uses 0x4C only for PLC types that do not fragment |

The session handle, the connection IDs and the sequence numbers were chosen at random during the capture.
A test that encodes a packet passes in the values found in the captured packet.

The Forward Close and UnRegisterSession packets that followed were dropped: the MVP never sends them.

## Regenerating

```sh
git clone --branch release /Users/kyle/Projects/libplctag ~/tmp/libplctag_release
# build it in ~/tmp/libplctag_release/build with the macOS toolchain, USE_MEM_SANITIZERS=0
B=~/tmp/libplctag_release/build/bin_dist
$B/ab_server --plc=ControlLogix --path=1,0 --port=45125 --tag=TestDINT:DINT[1] &
$B/tag_rw2 --type=sint32 --write=1234 --debug=5 \
    '--tag=protocol=ab_eip&plc=ControlLogix&gateway=127.0.0.1:45125&path=1,0&name=TestDINT&allow_packing=0' > rw.log 2>&1
```

For `07`, run `ab_server --plc=Omron` (no `--path`) and use `plc=omron-njnx&path=18,127.0.0.1` in the tag string,
and keep the first Read Tag request and reply.

Then split the `send_begin` and `recv_finish` hex dump lines of `rw.log` into one file per packet.
`allow_packing=0` stops the library from wrapping each request in a Multiple Service Packet (0x0A).
