Examples of using libplctag from C.

Every example takes the tag to use as --tag=<tag string>.  Put the tag string in single quotes:
it contains '&' characters.  The tag strings below work against the simulators that are built
with the library, ab_server and modbus_server, so you can try each example without a PLC.
Change the gateway, path and name to point an example at a real PLC.  The wiki pages "Tag String
Attributes" and "Example Tag Strings" describe the attributes.

simple, bits, strings --write and multithread WRITE to the tag.  Do not point them at a tag that
controls anything.


The examples
------------

simple.c        Read an integer tag, add one to each element, write it back and read it again.
                Elements of 1, 2, 4 or 8 bytes.  Start here.

bits.c          Read one bit, flip it, write it and read it back: a bit in a word (MyDINT.17,
                B3:0/4), a BOOL, an element of a BOOL array or a Modbus coil.

strings.c       Print every string in a string tag; with --write, set new ones and print them
                again.  Shows the str_* attributes for strings that are not the PLC's standard
                type.

async.c         Create many tags and read them all at once, with a callback reporting when each
                create and read ends.  The tag string has a %d that is replaced by 0, 1, 2 ...
                --count=N sets how many tags (default 10).

multithread.c   Threads that read, change and write one tag, kept apart with plc_tag_lock().
                --threads=N sets how many (default 4).  Runs until ^C, or for --seconds=S.  It
                exits with 1 if any operation failed.  The tag must be one 2- or 4-byte integer.
                Add read_cache_ms=100 to the tag string to see what a read cache saves.

shared_tag.c    Two parts of a program share one tag with find_or_create_tag=1, and the library
                destroys it when it is idle with destroy_tag_after_idle_sec.  Shows what a holder
                sees after the destroy and how it gets the tag back.  Takes about 15 seconds.  The
                tag must be a 4-byte integer.

get_identity.c  Read and decode the @identity tag of any CIP device: vendor, product, serial
                number and so on.

data_dumper.c   A data logger: reads the tags listed in a configuration file, each at its own
                interval, and prints one line per sample.  data_dumper.conf describes the file.


Larger programs
---------------

These are tools, built from src/tools, but they are also complete programs to read and copy from:

tag_rw2         Read or write any tag from the command line, in any data type, including the
                JSON tag listings and strings as text.
list_tags_cip   Print every tag and UDT in a ControlLogix, CompactLogix, Micro800 or Omron NJ/NX
                as one JSON document.
ab_server       The EtherNet/IP simulator: ControlLogix, Micro800, Omron, PLC/5, SLC 500,
                MicroLogix.  Run it with no arguments for its options.
modbus_server   The Modbus TCP simulator.  Run it with --help for its options.


Tag strings for each kind of PLC
--------------------------------

Start the simulator in one window and run the example in another.  The simulators and the
examples are in the build's bin_dist directory.

ControlLogix and CompactLogix

    ab_server --plc=ControlLogix --path=1,0 --tag=TestBigArray:DINT[10] --tag=TestBOOL:BOOL[1]
              --tag=TestBOOLArray:BOOL[64] --tag=TestSTRINGArray:STRING[4]

    simple      '--tag=protocol=ab-eip&gateway=127.0.0.1&path=1,0&plc=ControlLogix&elem_count=10&name=TestBigArray'
    bits        '--tag=protocol=ab-eip&gateway=127.0.0.1&path=1,0&plc=ControlLogix&name=TestBigArray[3].17'
    bits        '--tag=protocol=ab-eip&gateway=127.0.0.1&path=1,0&plc=ControlLogix&name=TestBOOL'
    bits        '--tag=protocol=ab-eip&gateway=127.0.0.1&path=1,0&plc=ControlLogix&name=TestBOOLArray[5]'
    strings     '--tag=protocol=ab-eip&gateway=127.0.0.1&path=1,0&plc=ControlLogix&elem_count=4&name=TestSTRINGArray' --write
    async       '--tag=protocol=ab-eip&gateway=127.0.0.1&path=1,0&plc=ControlLogix&name=TestBigArray[%d]'
    multithread '--tag=protocol=ab-eip&gateway=127.0.0.1&path=1,0&plc=ControlLogix&name=TestBigArray[0]'
    shared_tag  '--tag=protocol=ab-eip&gateway=127.0.0.1&path=1,0&plc=ControlLogix&name=TestBigArray[0]'
    get_identity '--tag=protocol=ab-eip&gateway=127.0.0.1&path=1,0&plc=ControlLogix&name=@identity'

    path=1,0 is the backplane (port 1) and the CPU's slot (0).  A CompactLogix is the same.

    A string type of your own needs its layout in the tag string.  For a UDT of a DINT count
    and 16 SINT characters, 20 bytes in all:

    strings '--tag=protocol=ab-eip&gateway=10.1.2.3&path=1,0&plc=ControlLogix&elem_count=228&name=CB_Rpt&str_count_word_bytes=4&str_is_byte_swapped=0&str_is_counted=1&str_is_fixed_length=1&str_is_zero_terminated=0&str_max_capacity=16&str_pad_bytes=0&str_total_length=20'

Micro800 (no path)

    ab_server --plc=Micro800 --tag=TestBigArray:DINT[10] --tag=TestSTRINGArray:STRING[4]

    simple  '--tag=protocol=ab-eip&gateway=127.0.0.1&plc=Micro800&elem_count=10&name=TestBigArray'
    bits    '--tag=protocol=ab-eip&gateway=127.0.0.1&plc=Micro800&name=TestBigArray[3].17'
    strings '--tag=protocol=ab-eip&gateway=127.0.0.1&plc=Micro800&elem_count=4&allow_field_resize=1&name=TestSTRINGArray' --write
    async   '--tag=protocol=ab-eip&gateway=127.0.0.1&plc=Micro800&name=TestBigArray[%d]'

    A Micro800 sends its strings packed at their length, so a new string of another length
    changes the size of the tag's data: allow_field_resize=1 lets it.

Omron NJ/NX

    ab_server --plc=Omron --tag=TestBigArray:DINT[10]

    simple '--tag=protocol=ab-eip&gateway=127.0.0.1&path=18,127.0.0.1&plc=omron-njnx&elem_count=10&name=TestBigArray'
    bits   '--tag=protocol=ab-eip&gateway=127.0.0.1&path=18,127.0.0.1&plc=omron-njnx&name=TestBigArray[3].17'
    async  '--tag=protocol=ab-eip&gateway=127.0.0.1&path=18,127.0.0.1&plc=omron-njnx&name=TestBigArray[%d]'

    path=18,<address> routes to the CPU through the Ethernet port; use the PLC's own address.

PLC/5, SLC 500 and MicroLogix

    ab_server --plc=PLC/5 --tag=N7[10] --tag=B3[10] --tag=ST18[6]
    (or --plc=SLC500, or --plc=Micrologix)

    simple      '--tag=protocol=ab-eip&gateway=127.0.0.1&plc=plc5&elem_count=10&name=N7:0'
    bits        '--tag=protocol=ab-eip&gateway=127.0.0.1&plc=plc5&name=B3:0/4'
    strings     '--tag=protocol=ab-eip&gateway=127.0.0.1&plc=plc5&elem_count=6&name=ST18:0' --write
    async       '--tag=protocol=ab-eip&gateway=127.0.0.1&plc=plc5&name=N7:%d'
    multithread '--tag=protocol=ab-eip&gateway=127.0.0.1&plc=plc5&name=N7:1'

    Use plc=slc500 or plc=micrologix for the others.  One request carries about 220 bytes: a
    larger tag, such as the six strings above, is read and written in several requests.  A PLC/5
    behind a ControlLogix DHRIO module on DH+ node 27 of channel A, with the DHRIO in slot 2:
    gateway=<ControlLogix ENBT>&path=1,2,A:27:1&plc=plc5.

ControlLogix through its PCCC mapping

    ab_server --plc=LgxPccc --path=1,0 --tag=N7[10] --tag=B3[10]

    simple '--tag=protocol=ab-eip&gateway=127.0.0.1&path=1,0&plc=lgx-pccc&elem_count=10&name=N7:0'
    bits   '--tag=protocol=ab-eip&gateway=127.0.0.1&path=1,0&plc=lgx-pccc&name=B3:0/4'

    Here a tag must still fit in one request, about 220 bytes.

Modbus TCP

    modbus_server --listen=127.0.0.1:5020

    simple      '--tag=protocol=modbus-tcp&gateway=127.0.0.1:5020&path=1&elem_count=10&name=hr0'
    bits        '--tag=protocol=modbus-tcp&gateway=127.0.0.1:5020&path=1&name=co5'
    async       '--tag=protocol=modbus-tcp&gateway=127.0.0.1:5020&path=1&name=hr%d'
    multithread '--tag=protocol=modbus-tcp&gateway=127.0.0.1:5020&path=1&name=hr1'

    path is the unit ID.  The name is the table and the address: hr holding registers, ir input
    registers, co coils, di discrete inputs.  Input registers and discrete inputs are read-only.
    A real device listens on port 502.
