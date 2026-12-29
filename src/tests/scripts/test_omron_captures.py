#!/usr/bin/env python3
"""Compare the Omron simulator, byte for byte, with what NJ and NX PLCs sent.

  test_omron_captures.py AB_SERVER LIST_TAGS_CIP PORT

The requests and replies are from the logs and packet captures of GitHub issues 466, 381, 430 and
434.  ab_server is set up with the variables those PLCs had.  Then the library lists the captured
variables from the simulator.   Not compared: a structure CRC, whose algorithm is not known,
seven bytes of the Tag Name Server's class attributes, and the bit number and flags of one variable.
"""
import json
import socket
import struct
import subprocess
import sys
import time

# Get Instance List, user variables from instance 1, at most 100: the 68 of issue 466.
LISTING_REQUEST = "5f03206a2500000001000000640000000200"
LISTING_REPLY = (
    "df000000440000000100000018006b00010000001043616e5465616368506f736974696f6e00030000000e006b00030000000643616e4a6f6700"
    "0700000018006b0007000000105370696e646c655f53746f704a65726b000900000012006b00090000000b4178536c696465725265660f000000"
    "18006b000f000000105370696e646c655f4a6f67416363656c001000000010006b0010000000095374657053617665641200000018006b001200"
    "000011537465704578706f72744c697374436d641600000014006b00160000000d4379636c65536574706f696e741b00000012006b001b000000"
    "0a53746570547279436d64001d00000014006b001d0000000d53746570496e73657274436d641e00000016006b001e0000000f536c696465725f"
    "4a6f67416363656c2100000012006b00210000000a4379636c65436f756e7400220000001a006b0022000000135370696e646c655f5465616368"
    "416374506f73280000001a006b0028000000135370696e646c655f4578656375746553746f702e00000010006b002e0000000954657374417843"
    "6667300000001e006b0030000000165370696e646c655f4a6f67506f73697469766544697200320000001e006b0032000000165370696e646c65"
    "5f4a6f674e6567617469766544697200350000001a006b003500000012536c696465725f5465616368416374506f73003800000018006b003800"
    "00001153656c656374656453746570496e6465783900000012006b00390000000b5374657053617665436d644300000012006b00430000000a52"
    "65736574436f756e74004500000014006b00450000000c43616e436c6561725374657000480000001a006b0048000000124d6f746f72735f456e"
    "61626c65506f776572004b00000016006b004b0000000e54696d65727353657474696e6773005000000014006b00500000000c53746570436c65"
    "6172436d64005600000010006b005600000009537461727454696d655d00000010006b005d00000009496e746572727570746400000014006b00"
    "640000000d5374657044656c657465436d647000000018006b00700000001143616e496d706f7274537465704c6973747200000014006b007200"
    "00000d43616e44656c657465537465707300000016006b00730000000e4d6f746f72735f506f7765724f6e00750000001a006b00750000001253"
    "6c696465725f4578656375746553746f7000780000001a006b0078000000135370696e646c655f45786563757465486f6d657900000010006b00"
    "7900000009416c61726d4c6973747e00000014006b007e0000000c537465705061737465436d64008a00000012006b008a0000000a43616e5472"
    "7953746570008e00000014006b008e0000000d526573657453657175656e63658f00000018006b008f00000010536c696465725f53746f704465"
    "63656c009000000012006b00900000000b53746570436f7079436d64960000000c006b00960000000553746570739a00000016006b009a000000"
    "0e43757272656e7453746570436667009d0000000c006b009d0000000553706565649e00000014006b009e0000000d52656d61696e696e675469"
    "6d65a70000000c006b00a7000000055374617274a800000016006b00a80000000f43757272656e74546573744e616d65aa00000012006b00aa00"
    "00000b456c617073656454696d65ad00000016006b00ad0000000f536c696465725f4a6f67446563656cb500000010006b00b500000009416c61"
    "726d466c6167b900000010006b00b90000000853746f7054696d6500ba00000014006b00ba0000000c41785370696e646c6552656600bd000000"
    "0c006b00bd0000000541626f7274be0000001a006b00be000000135370696e646c655f4a6f6756656c6f63697479bf0000001c006b00bf000000"
    "15536c696465725f4a6f67506f736974697665446972c20000001c006b00c200000015536c696465725f4a6f674e65676174697665446972c300"
    "000016006b00c30000000f53656c656374656453746570436667cb00000018006b00cb0000001153746570496d706f72744c697374436d64cc00"
    "00001a006b00cc00000012536c696465725f45786563757465486f6d6500d100000014006b00d10000000d43616e496e7365727453746570d300"
    "00000c006b00d3000000055265736574d600000016006b00d60000000f536c696465725f53746f704a65726bd90000001a006b00d90000001253"
    "6c696465725f4a6f6756656c6f6369747900db00000018006b00db0000001143616e4578706f7274537465704c697374de00000018006b00de00"
    "0000105370696e646c655f4a6f67446563656c00e000000018006b00e00000001043757272656e7453746570496e64657800e80000000c006b00"
    "e80000000453746f7000ed00000014006b00ed0000000c4d616368696e65537461746500ee00000014006b00ee0000000c43616e506173746553"
    "74657000f100000018006b00f1000000115370696e646c655f53746f70446563656c"
)

# The end of the listing, from requests for 32 variables.
LISTING_PAGES = [
    ("5f03206a25000000e1000000200000000200",
     "df00000004000000e80000000c006b00e80000000453746f7000ed00000014006b00ed0000000c4d616368696e65537461746500ee0000"
     "0014006b00ee0000000c43616e50617374655374657000f100000018006b00f1000000115370696e646c655f53746f70446563656c"),
    ("5f03206a25000000f2000000200000000200",
     "df00000000000000"),
    # any instance but 0
    ("5f03206a2500000100000000640000000200", "df000800"),
]

# Variable Type Object instances: a structure and its members.
TYPES = [
    ("0103206c25006500", "810000002800000000a200000a0000006600dec8134e585c5f734f50525f5345545f504152414d530000000066000000"),
    ("0103206c25007c03", "81000500"),
    ("0103206c25006600", "810000000400000000ca00000000670000000000084d564c6f774c6d74006700000000000000"),
    ("0103206c25006700", "810000000400000000ca00000000680000000000074d5655704c6d746800000000000000"),
    ("0103206c25006800", "810000000400000000ca000000006900000000000b4d616e526573657456616c6900000000000000"),
    ("0103206c25006900", "810000000200000000c1000000006a0000000000094d56547261636b53776a00000000000000"),
    ("0103206c25006a00", "810000000400000000ca000000006b00000000000a4d56547261636b56616c006b00000000000000"),
    ("0103206c25006b00", "810000000400000000ca000000006c00000000000653746f704d56006c00000000000000"),
    ("0103206c25006c00", "810000000400000000ca000000006d0000000000074572726f724d566d00000000000000"),
    ("0103206c25006d00", "810000000400000000ca000000006e000000000005416c7068616e00000000000000"),
    ("0103206c25006e00", "810000000400000000ca000000006f00000000000a415443616c634761696e006f00000000000000"),
    ("0103206c25006f00", "810000000400000000ca00000000000000000000084154487973747273000000000000000000"),
]
TYPE_CRC_AT = {0: (18, 20)}  # of the structure, the first entry

# the class attributes of a PLC with 173 system and 59 user variables, and its first variables
NAME_SERVER = [
    ("0103206a25000000", "810000000001e800e800ffff004fb51c57000000e8000000e8000000ad0000003b000000"),
    ("0103206a25000100", "810000006b000100075f4d435f47525001000000"),
    ("0103206a25000200", "810000006b0002000e5f4549505f4e54505372764572720002000000"),
    ("0103206a25000300", "810000006b0003000b5f434a425f45727253746103000000"),
]
NAME_SERVER_UNKNOWN = (12, 20)

# Variables, as ab_server takes them, and their attributes.
VARIABLES = [
    ("TimersSettings:LINT[32]",
     "0108910e54696d65727353657474696e6773",
     "8100000008000000a3c50100200000000000000000000000000400000000000000000000"),
    ("Receiver_Level_PID_Integral_Time_SV_TIME:TIME[1]",
     "0115912852656365697665725f4c6576656c5f5049445f496e74656772616c5f54696d655f53565f54494d45",
     "81000000080000000900000000000000000000000004000000000000"),
    ("Spare:BOOL[1]",
     "01049105537061726500",
     "8100000002000000c100000000000000000000000004000000000000"),
    ("EnableFlagsSettings:BOOL[65]",
     "010b9113456e61626c65466c61677353657474696e677300",
     "8100000002000000a3c10100410000000000000000000000000400000000000000000000"),
    ("Spare_Analog_Input_PV_Raw:INT[1]",
     "010e911953706172655f416e616c6f675f496e7075745f50565f52617700",
     "8100000002000000c300000000000000000000000004000000000000"),
    ("Receiver_Level_PID_Integral_Band_SV_LINT:LINT[1]",
     "0115912852656365697665725f4c6576656c5f5049445f496e74656772616c5f42616e645f53565f4c494e54",
     "8100000008000000c500000000000000000000000004000000000000"),
    ("CurrentStepIndex:UINT[1]",
     "0109911043757272656e7453746570496e646578",
     "8100000002000000c700000000000000000000000004000000000000"),
    ("_PowerOnHour:UDINT[1]",
     "0107910c5f506f7765724f6e486f7572",
     "8100000004000000c800000000000000000000000004000000000000"),
    ("HP_Section_2_Memory:REAL[1]",
     "010b911348505f53656374696f6e5f325f4d656d6f727900",
     "8100000004000000ca00000000000000000000000004000000000000"),
    ("Slider_StopJerk:LREAL[1]",
     "0109910f536c696465725f53746f704a65726b00",
     "8100000008000000cb00000000000000000000000004000000000000"),
    ("CurrentTestName:STRING[1]",
     "0109910f43757272656e74546573744e616d6500",
     "8100000000010000d000000000000000000000000004000000000000"),
    ("_DeviceOutHoldCfg:WORD[1]",
     "010a91115f4465766963654f7574486f6c6443666700",
     "8100000002000000d200000000000000000000000004000000000000"),
]

# An array that starts at index 1.  ab_server does not know the bit number and flags in the last field.
FIRST_INDEX = ("_EC_EntrySlavTbl:BOOL[1..192]", "010991105f45435f456e747279536c617654626c",
               "8100000002000000a3c10100c00000000000000000000000000402000000000001000000", (24, 28))

NO_SUCH_VARIABLE = ("0108910d53797374656d2e436861725b5d00", "81000400")

# Variables, the request that sets them if there is one, and reads of them.  AlarmList is BOOL[64],
# packed by name and a byte per element from an index.
READS = [
    ("AlarmList:BOOL[64]", "4d069109416c61726d4c69737400c10001000500000000000000", [
        ("4c069109416c61726d4c697374000100", "cc000000c1000500000000000000"),
        ("4c079109416c61726d4c6973740028004000", "cc000000c100" + "0100" * 2 + "00" * 60),
        ("4c079109416c61726d4c6973740028000100", "cc000000c1000100"),
        ("4c069109416c61726d4c697374000200", "cc0020011780"),
        ("4c069109416c61726d4c697374000101", "cc0020011780"),
    ]),
    ("usint_t:USINT[1]", "4d0591077573696e745f7400c6000100ff", [
        ("4c0591077573696e745f74000100", "cc000000c600ff"),
    ]),
    ("VisionOffset:LREAL[1]", "4d07910c566973696f6e4f6666736574cb000100ae47e17a14ae2840", [
        ("4c07910c566973696f6e4f66667365740100", "cc000000cb00ae47e17a14ae2840"),
    ]),
    ("DintArray:DINT[16]", None, [
        ("4c06910944696e744172726179001000", "cc0020011780"),
    ]),
    ("VisionResult:STRING[1]", "4d07910c566973696f6e526573756c74d000010004006c696f6e", [
        ("4c07910c566973696f6e526573756c740100", "cc000000d00004006c696f6e"),
    ]),
    ("str_test:STRING[1]", "4d0591087374725f74657374d0000100120041444953524120537472696e672054657374", [
        ("4c0591087374725f746573740100", "cc000000d000120041444953524120537472696e672054657374"),
    ]),
    ("StringArray_256:STRING[10]", None, [
        ("4c09910f537472696e6741727261795f323536000200", "cc0020011780"),
        ("4c0a910f537472696e6741727261795f3235360028000200", "cc0020011880"),
    ]),
    ("ArrayOfStrings:STRING[5]", None, [
        ("4c08910e41727261794f66537472696e67730500", "cc0020011780"),
        ("4c08910e41727261794f66537472696e67730100", "cc001f010780"),
    ]),
]

# A Forward Open refused for its connection size.
FORWARD_OPEN = ("5b02200624010a050000000082370000971d3df3454350210100000040420f00a20f004240420f00a20f0042a3",
                "db0001020901cc07971d3df345435021")


class Plc:
    """An ab_server and an unconnected session with it."""

    def __init__(self, server, port, args):
        self.process = subprocess.Popen([server, "--plc=Omron", f"--port={port}", *args],
                                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(100):
            try:
                self.socket = socket.create_connection(("127.0.0.1", port), 5)
                break
            except OSError:
                time.sleep(0.1)
        self.socket.settimeout(5)
        self.session = 0
        self.session = struct.unpack_from("<I", self.eip(0x65, struct.pack("<HH", 1, 0)), 4)[0]

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.socket.close()
        self.process.terminate()
        self.process.wait()

    def eip(self, command, data):
        self.socket.sendall(struct.pack("<HHIIQI", command, len(data), self.session, 0, 0, 0) + data)
        reply = b""
        while len(reply) < 24 or len(reply) < 24 + struct.unpack_from("<H", reply, 2)[0]:
            part = self.socket.recv(65536)
            if not part:
                raise OSError("ab_server closed the connection")
            reply += part
        return reply

    def cip(self, request):
        cpf = struct.pack("<IHHHHHH", 0, 0, 2, 0, 0, 0xB2, len(request)) + request
        return self.eip(0x6F, cpf)[40:]


failures = 0


def check(plc, request, want, unknown=(0, 0)):
    """The reply is want, but for the bytes from unknown[0] to before unknown[1]."""
    global failures
    want = bytearray.fromhex(want)
    got = bytearray(plc.cip(bytes.fromhex(request)))
    shown = got.hex()
    if len(got) == len(want):
        got[slice(*unknown)] = want[slice(*unknown)]
    if got != want:
        failures += 1
        print(f"FAIL: {request}\n  ab_server {shown}\n  PLC       {want.hex()}")


def listed_names(reply):
    """instance: name of each entry of an instance list."""
    data = bytes.fromhex(reply)
    names, at = {}, 8
    while at < len(data):
        rest, instance = struct.unpack_from("<HxxI", data, at + 4)
        names[instance] = data[at + 13:at + 13 + data[at + 12]].decode()
        at += 6 + rest
    return names


def tag_args(names, count):
    """count DINTs, system variables where names has no name.  ab_server lists its last tag first."""
    return [f"--tag={names.get(i, f'_Filler{i}')}:DINT[1]" for i in range(count, 0, -1)]


def test_listing(server, list_tags, port):
    global failures
    names = listed_names(LISTING_REPLY)

    # a reply this long needs a connection, so ask for the variables in smaller parts here.
    with Plc(server, port, tag_args(names, 242)) as plc:
        for request, reply in LISTING_PAGES:
            check(plc, request, reply)

        entries, at, data = [], 8, bytes.fromhex(LISTING_REPLY)
        while at < len(data):
            size = 6 + struct.unpack_from("<H", data, at + 4)[0]
            entries.append(data[at:at + size])
            at += size
        for first in range(0, len(entries), 10):
            page = entries[first:first + 10]
            more = 1 if first + 10 < len(entries) else 0
            check(plc, "5f03206a25000000" + page[0][:4].hex() + "0a0000000200",
                  (bytes([0xDF, 0, 0, 0, len(page), 0, more, 0]) + b"".join(page)).hex())

        result = subprocess.run([list_tags, f"--tag=protocol=ab-eip&gateway=127.0.0.1:{port}&path=18,127.0.0.1&plc=omron-njnx"],
                                stdout=subprocess.PIPE, text=True, timeout=60)
        tags = json.loads(next(line for line in result.stdout.splitlines() if line.startswith("{")))["tags"]["tags"]
        got = {t["instance_id"]: t["name"] for t in tags if not t["name"].startswith("_")}
        if got != names or len(tags) != 242:
            failures += 1
            print(f"FAIL: the library lists {len(tags)} variables, {len(got)} user ones, not 242 and {len(names)}")


def filler_udts(name, instances):
    """Structures that take that many type instances: one each, and one for each of their members."""
    udts = []
    while instances:
        size = min(instances, 32) if instances != 33 else 31  # a structure has at least one member
        members = ",".join(f"f{i}:DINT" for i in range(size - 1))
        udts.append(f"--udt={name}{instances}:{members}")
        instances -= size
    return udts


def test_types(server, port):
    code = {0xCA: "REAL", 0xC1: "BOOL"}
    replies = [bytes.fromhex(reply) for _, reply in TYPES]
    names = [r[21:21 + r[20]].decode() for r in replies if not r[2]]
    members = ",".join(f"{name}:{code[r[9]]}" for name, r in zip(names[1:], [r for r in replies if not r[2]][1:]))

    # the PLC has 198 instances, and this structure is number 0x65.
    udts = [*filler_udts("Before", 0x65 - 1), f"--udt={names[0]}:{members}",
            *filler_udts("After", 198 - (0x65 - 1) - len(names))]

    with Plc(server, port, [*udts, "--tag=Any:DINT[1]"]) as plc:
        check(plc, "0103206c25000000", "810000000001c600c600ffffc6000000c6000000")
        for i, (request, reply) in enumerate(TYPES):
            check(plc, request, reply, TYPE_CRC_AT.get(i, (0, 0)))


def test_variables(server, port):
    first = listed_names_of_name_server()
    tags = [v[0] for v in VARIABLES] + [FIRST_INDEX[0]] + [r[0] for r in READS]
    system = len(first) + sum(tag.startswith("_") for tag in tags)
    user = len(tags) - (system - len(first))
    tags += [f"_S{i}:DINT[1]" for i in range(173 - system)] + [f"U{i}:DINT[1]" for i in range(59 - user)]
    args = [f"--tag={tag}" for tag in tags] + [f"--tag={name}:DINT[1]" for name in reversed(first)]

    with Plc(server, port, [*args, "--reject_size=1", "--supported_size=1996"]) as plc:
        for i, (request, reply) in enumerate(NAME_SERVER):
            check(plc, request, reply, NAME_SERVER_UNKNOWN if i == 0 else (0, 0))

        for _, request, reply in VARIABLES:
            check(plc, request, reply)
        check(plc, *FIRST_INDEX[1:])
        check(plc, *NO_SUCH_VARIABLE)

        for _, write, reads in READS:
            if write:
                check(plc, write, "cd000000")
            for request, reply in reads:
                check(plc, request, reply)

        # the route is the simulator's, eight words of 18,127.0.0.1 where the PLC had three.
        check(plc, FORWARD_OPEN[0] + "0812093132372e302e302e310020022401", FORWARD_OPEN[1] + "0800")


def listed_names_of_name_server():
    replies = [bytes.fromhex(reply) for _, reply in NAME_SERVER[1:]]
    return [r[9:9 + r[8]].decode() for r in replies]


def main():
    server, list_tags, port = sys.argv[1], sys.argv[2], int(sys.argv[3])
    test_types(server, port)
    test_variables(server, port)
    test_listing(server, list_tags, port)
    print("FAILED" if failures else "ab_server sends what the PLCs sent, and the library lists it.")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
