#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""Pair-Raught input spy: serial frames in, OBS browser-source overlay out.

The puck sends a copy of the inputs it gives the console out of its TX pin
(switch2_ll/src/puck_spy.h). This reads them from a USB-serial adapter, serves
an overlay page for OBS, and optionally logs every press and release.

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

VERSION = "1.16"
FRAME_LEN = 23
BAUD = 115200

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
    """Finds frames in a byte stream, resyncing past noise and bad CRCs."""

    def __init__(self):
        self.buf = bytearray()
        self.bad = 0

    def feed(self, data: bytes):
        self.buf += data
        while True:
            i = self.buf.find(b"\xA5\x5A")
            if i < 0:
                # keep a trailing 0xA5 in case its 0x5A is in the next read
                del self.buf[: len(self.buf) - (1 if self.buf.endswith(b"\xA5") else 0)]
                return
            del self.buf[:i]
            if len(self.buf) < FRAME_LEN:
                return
            frame = bytes(self.buf[:FRAME_LEN])
            if crc16(frame[2:21]) == frame[21] | (frame[22] << 8):
                del self.buf[:FRAME_LEN]
                yield frame
            else:
                self.bad += 1
                del self.buf[:1]  # not a real header: look again after it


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


def serial_loop(hub, port):
    import serial  # pyserial

    while True:
        try:
            with serial.Serial(port, BAUD, timeout=0.5) as ser:
                print(f"serial: {port} open at {BAUD}")
                try:   # Linux: ask the adapter's driver not to batch bytes (Windows: see the README)
                    ser.set_low_latency_mode(True)
                except (AttributeError, NotImplementedError, OSError, ValueError):
                    pass
                parser = Parser()
                last = time.monotonic()
                while True:
                    data = ser.read(ser.in_waiting or 1)
                    for frame in parser.feed(data):
                        hub.publish(decode(frame))
                        last = time.monotonic()
                    # the puck sends a keepalive every 2 s
                    if hub.state.get("link") and time.monotonic() - last > 5.0:
                        print("serial: no frames for 5 s (puck unplugged, or wiring?)")
                        hub.link_down()
        except serial.SerialException as e:
            print(f"serial: {e}; retrying in 2 s")
            hub.link_down()
            time.sleep(2)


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


def make_handler(hub, page_dir):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        # Each update is a small write. Without this the OS may hold several back
        # and send them together (Nagle's algorithm), which shows as a stutter.
        disable_nagle_algorithm = True

        def log_message(self, *a):
            pass

        def do_GET(self):
            path = self.path.split("?")[0]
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
    target = (lambda: demo_loop(hub)) if args.demo else (lambda: serial_loop(hub, args.port))
    threading.Thread(target=target, daemon=True).start()

    srv = ThreadingHTTPServer(("127.0.0.1", args.http), make_handler(hub, Path(__file__).parent))
    srv.daemon_threads = True
    url = f"http://127.0.0.1:{args.http}"
    print(f"input spy {VERSION}   Ctrl+C to stop\n  {url}/        outline overlay\n  {url}/pad     controller-shaped")
    for n in list_skins(Path(__file__).parent / "skins"):
        print(f"  {url}/skin/{urllib.parse.quote(n)}")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    sys.exit(main())
