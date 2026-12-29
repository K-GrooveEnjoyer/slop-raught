#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""Pair-Raught input spy: serial frames in, OBS browser-source overlay out.

The puck sends a copy of the inputs it gives the console out of its TX pin
(switch2_ll/src/puck_spy.h). This reads them from a USB-serial adapter, serves
an overlay page for OBS, and optionally logs every press and release. With the
adapter's TX wired to the puck's RX pin, it also serves the puck's config page
and carries its commands, while the puck stays on the console.

    python spy_server.py                        finds the adapter by itself
    python spy_server.py --log inputs.csv       ...and logs presses
    python spy_server.py --port COM5            pick the port (Linux: /dev/ttyUSB0)
    python spy_server.py --list                 show serial ports
    python spy_server.py --demo                 fake inputs, no hardware

On Windows, double-clicking start_overlay.bat does the first of these.

Then add a Browser source in OBS pointing at one of:
    http://127.0.0.1:8777/                 built-in outline overlay
    http://127.0.0.1:8777/pad              built-in controller-shaped overlay
    http://127.0.0.1:8777/skin/<folder>    an image skin from skins/ (see skins/README.txt)

Settings, stick viewer and logs, in a normal browser:
    http://127.0.0.1:8777/config

Needs Python 3.8+ and pyserial (pip install pyserial); --demo needs neither.
"""
import argparse
import csv
import html
import json
import math
import queue
import sys
import threading
import time
import urllib.parse
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

VERSION = "1.17"
FRAME_LEN = 23
TEXT_MAX = 64
BAUDS = (460800, 115200)    # now, and firmware up to v0.2.2-fork.2

# JC_BTN_* in switch2_ll/src/switch_pro.h
PAD_BITS = {
    0: "y", 1: "x", 2: "b", 3: "a", 6: "r", 7: "zr", 8: "minus", 9: "plus",
    10: "rs", 11: "ls", 12: "home", 13: "capture", 16: "down", 17: "up",
    18: "right", 19: "left", 22: "l", 23: "zl",
}
F_LIVE, F_GL, F_GR = 0x01, 0x02, 0x04


def crc16(data: bytes) -> int:
    """CRC-16/CCITT-FALSE, as crc16() in puck_spy.c."""
    c = 0xFFFF
    for b in data:
        c ^= b << 8
        for _ in range(8):
            c = ((c << 1) ^ 0x1021) & 0xFFFF if c & 0x8000 else (c << 1) & 0xFFFF
    return c


def s16(lo: int, hi: int) -> int:
    v = lo | (hi << 8)
    return v - 0x10000 if v & 0x8000 else v


def decode(frame: bytes) -> dict:
    """One verified frame -> the state the overlay is sent."""
    flags = frame[2]
    pad = frame[3] | (frame[4] << 8) | (frame[5] << 16)
    buttons = [name for bit, name in PAD_BITS.items() if pad & (1 << bit)]
    if flags & F_GL:
        buttons.append("gl")
    if flags & F_GR:
        buttons.append("gr")
    ax = [max(-1.0, s16(frame[i], frame[i + 1]) / 32767.0) for i in (10, 12, 14, 16)]
    return {
        "live": bool(flags & F_LIVE),
        "b": sorted(buttons),
        "lx": round(ax[0], 3), "ly": round(ax[1], 3),
        "rx": round(ax[2], 3), "ry": round(ax[3], 3),
        "lt": round(frame[18] / 255.0, 3), "rt": round(frame[19] / 255.0, 3),
        "steam": frame[6] | (frame[7] << 8) | (frame[8] << 16) | (frame[9] << 24),
        "seq": frame[20],
    }


class Parser:
    """Finds frames in a byte stream, resyncing past noise and bad CRCs. Reply
    packets (puck_spy.h) go to on_text(seq, text) instead of being yielded."""

    def __init__(self, on_text=lambda seq, text: None):
        self.buf = bytearray()
        self.bad = 0
        self.on_text = on_text

    def feed(self, data: bytes):
        self.buf += data
        while True:
            at = [i for i in (self.buf.find(b"\xA5\x5A"), self.buf.find(b"\xA5\x5C")) if i >= 0]
            if not at:
                # keep a trailing 0xA5 in case the rest is in the next read
                del self.buf[: len(self.buf) - (1 if self.buf.endswith(b"\xA5") else 0)]
                return
            del self.buf[:min(at)]
            if len(self.buf) < 3:
                return
            text = self.buf[1] == 0x5C
            size = self.buf[2] + 6 if text else FRAME_LEN
            if text and not 1 <= self.buf[2] <= TEXT_MAX:
                self.bad += 1
                del self.buf[:1]
                continue
            if len(self.buf) < size:
                return
            frame = bytes(self.buf[:size])
            if crc16(frame[2:-2]) == frame[-2] | (frame[-1] << 8):
                del self.buf[:size]
                if text:
                    self.on_text(frame[3], frame[4:-2])
                else:
                    yield frame
            else:
                self.bad += 1
                del self.buf[:1]  # not a real header: look again after it


class WireError(Exception):
    pass


class Wire:
    """Commands to the puck and their replies, one at a time."""
    BEGIN, END = b"<<<CFG", b"CFG>>>"

    def __init__(self):
        self.turn = threading.Lock()     # one command at a time
        self.cond = threading.Condition()
        self.write = None                # set while the port is open
        self.buf = b""
        self.seq = None
        self.gap = False
        self.replies = 0

    @staticmethod
    def line(cmd: str) -> bytes:
        raw = cmd.encode("ascii")
        return b"$" + raw + b"*%04x\n" % crc16(raw)

    def on_text(self, seq, text):
        with self.cond:
            if self.seq is not None and seq != (self.seq + 1) & 0xFF:
                self.gap = True
            self.seq = seq
            self.buf = (self.buf + text)[-262144:]
            self.replies += 1
            self.cond.notify_all()

    def probe(self):
        """Ask for a sign of life without waiting for it."""
        if self.write and self.turn.acquire(blocking=False):
            try:
                self.write(self.line("wire"))
            finally:
                self.turn.release()

    def command(self, cmd: str, timeout: float = 3.0) -> str:
        if not cmd or len(cmd) > 1290 or not all(" " <= c < "\x7f" for c in cmd):
            raise WireError("not a command")
        with self.turn:
            # A line lost on the way is sent once more. Not an action or a
            # test note, which could then happen twice.
            tries = 1 if cmd.startswith(("action ", "chime ")) else 2
            end = time.monotonic() + timeout
            for n in range(tries):
                with self.cond:
                    self.buf, self.gap, self.seq = b"", False, None
                    if not self.write:
                        raise WireError("the serial adapter is not open")
                    try:
                        self.write(self.line(cmd))
                    except Exception as e:
                        raise WireError(f"serial: {e}")
                    first = end if n == tries - 1 else min(end, time.monotonic() + 0.8)
                    while self.END not in self.buf:
                        left = (end if self.buf else first) - time.monotonic()
                        if left <= 0:
                            break
                        self.cond.wait(left)
                    else:
                        head, _, _ = self.buf.partition(self.END)
                        _, mark, body = head.rpartition(self.BEGIN)
                        if self.gap or not mark:
                            raise WireError("part of the reply was lost, try again")
                        return body.decode("ascii", "replace")
                    if self.buf:
                        raise WireError("the reply stopped halfway")
            raise WireError("no reply from the puck: is the adapter's TX wired to pin 008?")


class Hub:
    """Latest state, fanned out to every connected overlay."""

    def __init__(self, log_path=None):
        self.lock = threading.Lock()
        self.clients = []
        self.state = {"live": False, "b": [], "lx": 0, "ly": 0, "rx": 0, "ry": 0,
                      "lt": 0, "rt": 0, "steam": 0, "seq": 0, "link": False}
        self.frames = 0
        self.lost = 0
        self._seq = None
        self._held = set()
        self._t0 = time.monotonic()
        self._log = None
        if log_path:
            new = not Path(log_path).exists()
            self._file = open(log_path, "a", newline="", encoding="utf-8")
            self._log = csv.writer(self._file)
            if new:
                self._log.writerow(["time", "ms", "event", "button", "held"])

    def subscribe(self):
        q = queue.Queue(maxsize=64)
        with self.lock:
            self.clients.append(q)
            q.put(self.state)
        return q

    def unsubscribe(self, q):
        with self.lock:
            if q in self.clients:
                self.clients.remove(q)

    def _log_changes(self, held):
        if not self._log:
            return
        now = datetime.now().isoformat(timespec="milliseconds")
        ms = int((time.monotonic() - self._t0) * 1000)
        both = " ".join(sorted(held))
        for name in sorted(held - self._held):
            self._log.writerow([now, ms, "press", name, both])
        for name in sorted(self._held - held):
            self._log.writerow([now, ms, "release", name, both])
        self._file.flush()

    def publish(self, state):
        if "seq" in state and state.get("link", True):
            if self._seq is not None:
                self.lost += (state["seq"] - self._seq - 1) & 0xFF
            self._seq = state["seq"]
            self.frames += 1
        state.setdefault("link", True)
        held = set(state["b"]) if state["live"] else set()
        if held != self._held:
            self._log_changes(held)
            self._held = held
        with self.lock:
            self.state = state
            for q in self.clients:
                try:
                    q.put_nowait(state)
                except queue.Full:  # a stalled page: drop its oldest, keep the newest
                    try:
                        q.get_nowait()
                        q.put_nowait(state)
                    except (queue.Empty, queue.Full):
                        pass

    def link_down(self):
        self._seq = None
        self.publish({**self.state, "live": False, "b": [], "link": False})


def serial_loop(hub, port, wire):
    import serial  # pyserial

    while True:
        try:
            with serial.Serial(port, BAUDS[0], timeout=0.1) as ser:
                print(f"serial: {port} open")
                try:   # Linux: ask the adapter's driver not to batch bytes (Windows: see the README)
                    ser.set_low_latency_mode(True)
                except (AttributeError, NotImplementedError, OSError, ValueError):
                    pass
                parser = Parser(wire.on_text)
                wire.write = ser.write
                last = framed = asked = time.monotonic()
                baud, found, replies = 0, False, wire.replies
                wire.probe()
                while True:
                    data = ser.read(ser.in_waiting or 1)
                    now = time.monotonic()
                    for frame in parser.feed(data):
                        hub.publish(decode(frame))
                        last = framed = now
                    if wire.replies != replies:
                        replies, last = wire.replies, now
                    if last == now and not found:
                        found = True
                        print(f"serial: puck found at {BAUDS[baud]}")
                    # The puck sends a keepalive every 2 s, or with the spy
                    # switched off only answers. Silence at one speed is a
                    # reason to try the other.
                    if now - last > 2.5 and now - asked > 1.0:
                        asked = now
                        wire.probe()
                    if hub.state.get("link") and now - framed > 5.0:
                        hub.link_down()
                    if now - last > (5.0 if found else 3.0):
                        if found:
                            print("serial: nothing from the puck for 5 s (unplugged, or wiring?)")
                        found, last = False, now
                        baud = (baud + 1) % len(BAUDS)
                        with wire.turn:
                            ser.baudrate = BAUDS[baud]
        except (serial.SerialException, OSError) as e:
            print(f"serial: {e}; retrying in 2 s")
            wire.write = None
            hub.link_down()
            time.sleep(2)
        finally:
            wire.write = None


def demo_loop(hub):
    order = ["a", "b", "x", "y", "up", "right", "down", "left", "l", "r", "zl", "zr",
             "minus", "plus", "ls", "rs", "home", "capture", "gl", "gr"]
    t0, seq = time.monotonic(), 0
    while True:
        t = time.monotonic() - t0
        name = order[int(t / 0.4) % len(order)]
        hub.publish({
            "live": True, "b": ([name] + (["a"] if int(t / 0.4) % 7 == 3 and name != "a" else [])) if (t % 0.4) < 0.25 else [],
            "lx": round(math.cos(t * 2), 3), "ly": round(math.sin(t * 2), 3),
            "rx": round(math.cos(-t * 3) * 0.6, 3), "ry": round(math.sin(-t * 3) * 0.6, 3),
            "lt": round((math.sin(t) + 1) / 2, 3) if name == "zl" else 0,
            "rt": round((math.sin(t) + 1) / 2, 3) if name == "zr" else 0,
            "steam": 0, "seq": seq & 0xFF,
        })
        seq += 1
        time.sleep(1 / 60)


# USB-serial bridge chips: FTDI, Silicon Labs CP210x, WCH CH34x, Prolific
ADAPTER_VIDS = {0x0403, 0x10C4, 0x1A86, 0x067B}


def pick_port(ports):
    """Choose the adapter from pyserial's port list. Returns (device, None) or
    (None, why not)."""
    def lines(ps):
        return "".join(f"\n    {p.device}\t{p.description}" for p in ps)

    if not ports:
        return None, "no serial ports found: is the USB-serial adapter plugged in?"
    known = [p for p in ports if getattr(p, "vid", None) in ADAPTER_VIDS]
    pool = known or ports
    if len(pool) == 1:
        return pool[0].device, None
    return None, "more than one serial port, pick one with --port:" + lines(pool)


PAGES = {"/": "overlay.html", "/overlay.html": "overlay.html",
         "/pad": "pad.html", "/pad.html": "pad.html"}


SKIN_TYPES = {".xml": "application/xml", ".png": "image/png", ".jpg": "image/jpeg",
              ".jpeg": "image/jpeg", ".gif": "image/gif", ".webp": "image/webp", ".svg": "image/svg+xml"}


def skin_file(skins_dir, url_path):
    """The file a /skins/<folder>/<file> URL names, or None. Only image and
    XML files that really sit inside skins/ are served."""
    rel = urllib.parse.unquote(url_path[len("/skins/"):])
    target = (skins_dir / rel).resolve()
    root = skins_dir.resolve()
    if root not in target.parents or target.suffix.lower() not in SKIN_TYPES or not target.is_file():
        return None
    return target


def list_skins(skins_dir):
    if not skins_dir.is_dir():
        return []
    return sorted(d.name for d in skins_dir.iterdir() if (d / "skin.xml").is_file())


def config_page(page_dir):
    """raught.html, beside this file in the zip or in config/ in the repo."""
    for f in (page_dir / "raught.html", page_dir.parent.parent / "config" / "raught.html"):
        if f.is_file():
            return f
    return None


def make_handler(hub, page_dir, wire=None):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        # Each update is a small write. Without this the OS may hold several back
        # and send them together (Nagle's algorithm), which shows as a stutter.
        disable_nagle_algorithm = True

        def log_message(self, *a):
            pass

        def reply(self, code, text, kind="text/plain; charset=utf-8"):
            body = text.encode() if isinstance(text, str) else text
            self.send_response(code)
            self.send_header("Content-Type", kind)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self):
            # Any web page can post to this address. X-Puck makes a browser ask
            # first, which nothing here answers, and Host stops a name that was
            # pointed at 127.0.0.1.
            body = self.rfile.read(min(max(int(self.headers.get("Content-Length") or 0), 0), 4096))
            host = (self.headers.get("Host") or "").rsplit(":", 1)[0]
            if self.path != "/cmd" or not wire:
                return self.reply(404, "not here")
            if self.headers.get("X-Puck") != "1" or host not in ("127.0.0.1", "localhost"):
                return self.reply(403, "only from the config page")
            try:
                timeout = min(float(self.headers.get("X-Timeout") or 3), 20)
                self.reply(200, wire.command(body.decode("ascii", "replace"), timeout))
            except (WireError, ValueError) as e:
                self.reply(503, str(e))

        def do_GET(self):
            path = self.path.split("?")[0]
            if path == "/config":
                f = config_page(page_dir)
                if not f:
                    return self.reply(404, "raught.html is missing: put it beside spy_server.py")
                return self.reply(200, f.read_bytes(), "text/html; charset=utf-8")
            page = "skin.html" if path.startswith("/skin/") else PAGES.get(path)
            if path.startswith("/skins/"):
                f = skin_file(page_dir / "skins", path)
                if not f:
                    return self.send_error(404)
                body = f.read_bytes()  # re-read: an edited image shows on refresh
                self.send_response(200)
                self.send_header("Content-Type", SKIN_TYPES[f.suffix.lower()])
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(body)
            elif path == "/skins":
                names = list_skins(page_dir / "skins")
                body = ("<!DOCTYPE html><meta charset=utf-8><title>skins</title>"
                        "<body style='font:16px system-ui;background:#222;color:#eee'><h3>Skins</h3>"
                        + "".join(f"<p><a style='color:#8cf' href='/skin/{urllib.parse.quote(n)}'>"
                                  f"/skin/{html.escape(n)}</a></p>" for n in names)
                        + ("" if names else "<p>none yet: add a folder with a skin.xml to skins/</p>")).encode()
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            elif page:
                body = (page_dir / page).read_bytes()  # re-read: edits show on refresh
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(body)
            elif path == "/events":
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-store")
                self.send_header("Connection", "close")
                self.end_headers()
                q = hub.subscribe()
                try:
                    while True:
                        try:
                            msg = "data: " + json.dumps(q.get(timeout=5)) + "\n\n"
                        except queue.Empty:
                            msg = ": keepalive\n\n"
                        self.wfile.write(msg.encode())
                        self.wfile.flush()
                except (BrokenPipeError, ConnectionError, OSError):
                    pass
                finally:
                    hub.unsubscribe(q)
                    self.close_connection = True
            elif path == "/status":
                body = json.dumps({"version": VERSION, "frames": hub.frames,
                                   "lost": hub.lost, "state": hub.state}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            else:
                self.send_error(404)

    return Handler


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--port", help="serial port of the USB-serial adapter (default: find it)")
    ap.add_argument("--list", action="store_true", help="list serial ports and exit")
    ap.add_argument("--demo", action="store_true", help="fake inputs, no hardware")
    ap.add_argument("--http", type=int, default=8777, help="overlay port (default 8777)")
    ap.add_argument("--log", metavar="FILE.csv", help="append presses and releases to a CSV")
    args = ap.parse_args()

    if not args.demo:
        try:
            from serial.tools import list_ports
        except ImportError:
            sys.exit("pyserial is not installed for this Python. Install it with:\n"
                     f"    {'py' if sys.platform == 'win32' else 'python3'} -m pip install pyserial")
        if args.list:
            for p in list_ports.comports():
                print(f"{p.device}\t{p.description}")
            return
        if not args.port:
            args.port, why = pick_port(list_ports.comports())
            if why:
                sys.exit(why)
            print(f"serial: using {args.port} (found automatically; --port overrides)")

    hub = Hub(args.log)
    wire = Wire()
    target = (lambda: demo_loop(hub)) if args.demo else (lambda: serial_loop(hub, args.port, wire))
    threading.Thread(target=target, daemon=True).start()

    srv = ThreadingHTTPServer(("127.0.0.1", args.http), make_handler(hub, Path(__file__).resolve().parent, wire))
    srv.daemon_threads = True
    url = f"http://127.0.0.1:{args.http}"
    print(f"input spy {VERSION}   Ctrl+C to stop\n  {url}/        outline overlay\n  {url}/pad     controller-shaped\n"
          f"  {url}/config  puck settings and logs")
    for n in list_skins(Path(__file__).parent / "skins"):
        print(f"  {url}/skin/{urllib.parse.quote(n)}")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    sys.exit(main())
