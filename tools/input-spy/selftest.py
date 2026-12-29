#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""Checks the PC side against the firmware's frame format, without hardware.

    python selftest.py [path/to/puck_spy.c]

1. The CRC: the firmware's own crc16(), cut out of puck_spy.c and compiled for
   this machine when a C compiler is around, must agree with spy_server's on
   random data and on the standard check value.
2. The parser: frames survive being split across reads, noise between frames,
   a corrupted frame, and a false header inside a payload.
3. The decoder: every button bit, the grip flags, stick signs and triggers.
4. The wire: the firmware's own command check and reply packets, compiled the
   same way, against spy_server's.
"""
import random
import re
import shutil
import subprocess
import sys
import tempfile
import threading
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import spy_server as S


def frame(flags=1, pad=0, steam=0, sticks=(0, 0, 0, 0), lt=0, rt=0, seq=0):
    body = bytes([flags]) + pad.to_bytes(3, "little") + steam.to_bytes(4, "little")
    for v in sticks:
        body += (v & 0xFFFF).to_bytes(2, "little")
    body += bytes([lt, rt, seq & 0xFF])
    assert len(body) == 19
    return b"\xA5\x5A" + body + S.crc16(body).to_bytes(2, "little")


def test_crc(c_file):
    assert S.crc16(b"123456789") == 0x29B1, "CRC-16/CCITT-FALSE check value"
    cc = shutil.which("cc") or shutil.which("gcc")
    if not (c_file and c_file.exists() and cc):
        return "python only (no puck_spy.c or no C compiler)"
    src = c_file.read_text()
    m = re.search(r"static uint16_t crc16\(.*?\n}\n", src, re.S)
    assert m, "crc16() not found in puck_spy.c"
    prog = ("#include <stdint.h>\n#include <stdio.h>\n" + m.group(0) +
            "int main(void){uint8_t b[64];int n=fread(b,1,64,stdin);"
            "printf(\"%u\",crc16(b,n));return 0;}\n")
    with tempfile.TemporaryDirectory() as d:
        (Path(d) / "t.c").write_text(prog)
        subprocess.run([cc, "-o", f"{d}/t", f"{d}/t.c"], check=True)
        rnd = random.Random(1)
        for _ in range(200):
            data = bytes(rnd.randrange(256) for _ in range(rnd.randrange(1, 40)))
            out = subprocess.run([f"{d}/t"], input=data, capture_output=True, check=True)
            assert int(out.stdout) == S.crc16(data), data.hex()
    return "firmware crc16() == spy_server crc16() on 200 random inputs"


def test_parser():
    rnd = random.Random(2)
    good = [frame(pad=rnd.randrange(1 << 24), seq=i, sticks=[rnd.randrange(-32768, 32768) for _ in range(4)])
            for i in range(300)]
    stream = bytearray()
    for i, f in enumerate(good):
        if i % 7 == 0:
            stream += bytes(rnd.randrange(256) for _ in range(rnd.randrange(1, 9)))  # line noise
        if i % 11 == 0:
            stream += b"\xA5\x5A" + bytes(5)  # a header with nothing real behind it
        stream += f
    bad = bytearray(frame(pad=0x123456, seq=77)); bad[9] ^= 0x40
    stream += bad + frame(seq=200)
    p, got, i = S.Parser(), [], 0
    while i < len(stream):  # arrive in ragged chunks
        n = rnd.randrange(1, 30)
        got += list(p.feed(bytes(stream[i:i + n]))); i += n
    assert got == good + [frame(seq=200)], f"got {len(got)} of {len(good) + 1} frames"
    assert bytes(bad) not in got, "corrupted frame accepted"
    return f"{len(got)} of {len(good) + 1} frames through noise, splits and one corrupt frame ({p.bad} resyncs)"


def test_wire(c_file):
    said = []
    wire = S.Wire()
    p = S.Parser(lambda seq, t: said.append((seq, t)))
    pack = lambda seq, t: (b"\xA5\x5C" + bytes([len(t), seq]) + t +
                           S.crc16(bytes([len(t), seq]) + t).to_bytes(2, "little"))
    # packets and frames mixed, one packet corrupted, arriving a few bytes at a time
    bad = bytearray(pack(3, b"lost\n")); bad[5] ^= 1
    stream = (pack(1, b"<<<CFG\n") + frame(seq=1) + pack(2, b"x" * 64) + bytes(bad) +
              b"\xA5\x5C\xFF" + frame(seq=2, sticks=(0x5CA5, 0x5AA5, 0, 0)) + pack(4, b"CFG>>>\n"))
    got = [f for i in range(0, len(stream), 5) for f in p.feed(stream[i:i + 5])]
    assert [f[20] for f in got] == [1, 2], got
    assert said == [(1, b"<<<CFG\n"), (2, b"x" * 64), (4, b"CFG>>>\n")], said

    # the reply loop, against a puck that loses the first line it is sent
    sent = []
    def puck(line):
        sent.append(line)
        if len(sent) == 2:
            for i, t in enumerate([b"<<<CFG\n", b"a=1\n", b"CFG>>>\n"]):
                threading.Timer(0.01 * (i + 1), wire.on_text, (i, t)).start()
    wire.write = puck
    assert wire.command("get") == "\na=1\n" and len(sent) == 2 and sent[0] == S.Wire.line("get")
    wire.write = lambda line: (wire.on_text(0, b"<<<CFG\n"), wire.on_text(2, b"CFG>>>\n"))
    for cmd, why in (("get", "lost"), ("a\nb", "not a command")):
        try:
            wire.command(cmd); assert False, cmd
        except S.WireError as e:
            assert why in str(e), e

    cc = shutil.which("cc") or shutil.which("gcc")
    if not (c_file and c_file.exists() and cc):
        return "python only"
    src = c_file.read_text()
    cut = lambda sig: re.search(sig + r".*?\n}\n", src, re.S).group(0)
    prog = ("#include <stdint.h>\n#include <stdio.h>\n#include <string.h>\n#include <stdbool.h>\n" +
            cut(r"static uint16_t crc16\(") + cut(r"static bool wire_check\(") + cut(r"static int wire_packet\(") +
            "int main(void){static char l[2000];static uint8_t p[80];uint8_t s=0;while(fgets(l,2000,stdin)){"
            "l[strcspn(l,\"\\n\")]=0;if(wire_check(l+1)){int n=strlen(l+1);"
            "for(int i=0;i<n;i+=64){int k=n-i<64?n-i:64;fwrite(p,1,wire_packet(p,(uint8_t*)l+1+i,k,s++),stdout);}}}}")
    cmds = ["get", "set stick.snap_ms 60", "chime wake set " + "2000:2000:4:2000:1000:255:2:2000:-24 " * 32, "a*b"]
    lines = [S.Wire.line(c) for c in cmds]
    junk = [lines[0].replace(b"get", b"geT"), b"$get\n", b"$get*\n", b"$get*12345\n", b"$*zzzz\n", b"$\n"]
    with tempfile.TemporaryDirectory() as d:
        (Path(d) / "t.c").write_text(prog)
        subprocess.run([cc, "-o", f"{d}/t", f"{d}/t.c"], check=True)
        out = subprocess.run([f"{d}/t"], input=b"".join(lines + junk), capture_output=True, check=True).stdout
    said.clear()
    assert not list(p.feed(out)) and b"".join(t for _, t in said).decode() == "".join(cmds)
    return "firmware takes good commands and drops bad ones; replies survive frames, loss and corruption"


def test_decode():
    for bit, name in S.PAD_BITS.items():
        assert S.decode(frame(pad=1 << bit))["b"] == [name], name
    for bit in set(range(24)) - set(S.PAD_BITS):
        assert S.decode(frame(pad=1 << bit))["b"] == [], f"unused bit {bit} decoded"
    assert S.decode(frame(flags=1 | 2 | 4))["b"] == ["gl", "gr"]
    assert S.decode(frame(flags=0))["live"] is False
    d = S.decode(frame(sticks=(32767, -32768, -16384, 0), lt=255, rt=0, steam=0x80000001))
    assert (d["lx"], d["ly"], d["ry"], d["lt"], d["rt"]) == (1.0, -1.0, 0.0, 1.0, 0.0), d
    assert abs(d["rx"] + 0.5) < 0.001 and d["steam"] == 0x80000001
    return f"{len(S.PAD_BITS)} button bits, grips, stick signs, triggers"


def test_hub_log():
    import csv, os
    with tempfile.TemporaryDirectory() as d:
        path = os.path.join(d, "log.csv")
        hub = S.Hub(path)
        for seq, pad in enumerate([0, 1 << 3, (1 << 3) | (1 << 2), 1 << 2, 0]):
            hub.publish(S.decode(frame(pad=pad, seq=seq)))
        hub.publish(S.decode(frame(pad=0, seq=9)))  # 4 frames missing
        hub._file.close()
        rows = list(csv.reader(open(path)))[1:]
        assert [(r[2], r[3]) for r in rows] == [("press", "a"), ("press", "b"),
                                                ("release", "a"), ("release", "b")], rows
        assert hub.lost == 4, hub.lost
    return "press/release log rows and lost-frame count"


def test_pick_port():
    class P:
        def __init__(self, device, vid=None, description=""):
            self.device, self.vid, self.description = device, vid, description
    assert S.pick_port([])[0] is None
    assert S.pick_port([P("COM3")]) == ("COM3", None)
    # a built-in or Bluetooth port beside the FTDI adapter: the adapter wins
    assert S.pick_port([P("COM1"), P("COM7", 0x0403), P("COM9")]) == ("COM7", None)
    dev, why = S.pick_port([P("COM7", 0x0403), P("COM8", 0x10C4)])
    assert dev is None and "COM7" in why and "COM8" in why
    dev, why = S.pick_port([P("COM1"), P("COM2")])
    assert dev is None and "--port" in why
    return "none, one, adapter among others, two adapters, two unknown"


def test_skin_files():
    with tempfile.TemporaryDirectory() as d:
        root = Path(d) / "skins"; (root / "my skin").mkdir(parents=True)
        (root / "my skin" / "skin.xml").write_text("<skin/>"); (root / "my skin" / "a.png").write_bytes(b"x")
        (root / "my skin" / "notes.txt").write_text("no"); (root / "empty").mkdir()
        (Path(d) / "secret.png").write_bytes(b"x")
        ok = lambda u: S.skin_file(root, u)
        assert ok("/skins/my%20skin/skin.xml") and ok("/skins/my skin/a.png")
        for bad in ["/skins/../secret.png", "/skins/my%20skin/../../secret.png", "/skins/%2e%2e/secret.png",
                    "/skins/my%20skin/notes.txt", "/skins/my%20skin", "/skins/my%20skin/missing.png", "/skins/"]:
            assert ok(bad) is None, bad
        assert S.list_skins(root) == ["my skin"] and S.list_skins(Path(d) / "nope") == []
    return "serves images and XML inside skins/ only; lists folders that have a skin.xml"


if __name__ == "__main__":
    default = Path(__file__).resolve().parents[2] / "switch2_ll" / "src" / "puck_spy.c"
    c_file = Path(sys.argv[1]) if len(sys.argv) > 1 else default
    for name, fn in [("crc", lambda: test_crc(c_file)), ("parser", test_parser),
                     ("wire", lambda: test_wire(c_file)), ("decode", test_decode), ("log", test_hub_log), ("port", test_pick_port),
                     ("skins", test_skin_files)]:
        print(f"ok  {name}: {fn()}")
