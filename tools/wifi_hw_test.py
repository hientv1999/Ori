#!/usr/bin/env python3
"""
wifi_hw_test.py — PC side of Ori's WiFi hardware test.

Answers one question before the WiFi pivot builds anything on top of it: can
this board run WiFi, the RGB LCD and the iPhone BLE link at the same time?
(.claude/memory.md, "Connectivity pivot to WiFi".) The firmware half is
firmware/src/wifi_test.cpp, built only in env:ori_wifi_test.

What it does:
  1. Serves back-to-back 4 MB test downloads over HTTP from this PC.
  2. Sends Ori the WiFi credentials and this PC's address over USB serial.
  3. Watches Ori's serial output for the whole run: throughput, data errors,
     memory, HTTPS, WiFi drops, BLE links, reboots and crashes.
  4. Asks what you saw on the screen, then prints a verdict.

Requirements:
    pip install pyserial
    Ori flashed with the test build:   pio run -e ori_wifi_test -t upload
    This PC on the network Ori will join. Windows asks once whether Python may
    accept connections; allow it on private networks or Ori can't download.

Usage:
    python tools/wifi_hw_test.py --port COM7 --ssid "HomeWiFi"
    python tools/wifi_hw_test.py --port COM7 --ssid "HomeWiFi" --minutes 480   # overnight
    python tools/wifi_hw_test.py --port COM7 --stop                           # turn the load off

The password is prompted for unless --password is given. While a run is on, Ori
keeps the config (WiFi password included) in NVS so the load resumes by itself
after a reboot. The end of every run sends a stop, which erases it; after a
--leave-running run, use --stop. Factory reset does NOT erase it.

Load knobs:
    --redraw-hz N   full-screen redraws per second on top of the normal UI
                    (default 10, the worst case; 0 = normal UI only)
    --tls-every S   seconds between HTTPS requests (default 60; 0 = off)
    --host IP       this PC's LAN address, if auto-detect picks the wrong
                    adapter (a VPN, usually)
"""

from __future__ import annotations

import argparse
import getpass
import http.server
import re
import socket
import sys
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Optional

try:
    import serial
except ImportError:
    sys.exit("pyserial is missing: pip install pyserial")

PATTERN_PERIOD = 65536
STATS_RE = re.compile(r"\[wtest\] stats (.*)")
EVENT_RE = re.compile(r"\[wtest\] event (\S+)(.*)")
BOOT_RE = re.compile(r"\[wtest\] boot reset_reason=(\d+)")
CRASH_MARKERS = ("Guru Meditation", "abort() was called", "Backtrace:", "assert failed",
                 "Stack canary", "Brownout detector")
# Lines worth echoing live besides [wtest] events; everything goes to the log file.
ECHO_MARKERS = ("peer connected", "peer disconnected", "adv watchdog", "auth failed",
                "iPhone connected", "iPhone disconnected")
# esp_reset_reason_t
RESET_REASONS = {0: "unknown", 1: "power-on", 2: "external pin", 3: "software restart",
                 4: "panic (crash)", 5: "interrupt watchdog", 6: "task watchdog",
                 7: "other watchdog", 8: "deep sleep", 9: "brownout", 10: "SDIO"}


def pattern_block() -> bytes:
    """One period of the test pattern. Must match pattern_at() in wifi_test.cpp."""
    return bytes(((j * 31) ^ (j >> 8) ^ 0x5A) & 0xFF for j in range(PATTERN_PERIOD))


PATTERN = pattern_block()


# ── HTTP server ────────────────────────────────────────────────────────────

@dataclass
class ServerStats:
    lock: threading.Lock = field(default_factory=threading.Lock)
    completed: int = 0
    aborted: int = 0
    bytes: int = 0


class BlobHandler(http.server.BaseHTTPRequestHandler):
    server_version = "OriWifiTest/1"
    stats = ServerStats()

    def do_GET(self) -> None:
        m = re.fullmatch(r"/blob\?bytes=(\d+)", self.path)
        if not m:
            self.send_error(404)
            return
        total = int(m.group(1))
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(total))
        self.end_headers()
        sent = 0
        try:
            # Writes stay period-aligned, so each one starts at pattern offset 0.
            while sent < total:
                n = min(PATTERN_PERIOD, total - sent)
                self.wfile.write(PATTERN[:n])
                sent += n
        except OSError:
            pass
        with self.stats.lock:
            self.stats.bytes += sent
            if sent == total:
                self.stats.completed += 1
            else:
                self.stats.aborted += 1

    def log_message(self, *_args) -> None:
        pass


def start_server(port: int) -> http.server.ThreadingHTTPServer:
    server = http.server.ThreadingHTTPServer(("0.0.0.0", port), BlobHandler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


def detect_lan_ip() -> str:
    # No packet is sent; this just asks the OS which adapter routes outward.
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("8.8.8.8", 80))
        return s.getsockname()[0]
    finally:
        s.close()


# ── Serial ─────────────────────────────────────────────────────────────────

class PortLost(Exception):
    pass


class Device:
    """Ori's USB CDC port. The port vanishes whenever Ori reboots, so reads
    raise PortLost and reopen() waits for it to come back."""

    def __init__(self, port: str) -> None:
        self.port = port
        self.ser: Optional[serial.Serial] = None
        self.pending = b""

    def open(self, wait_s: float) -> bool:
        deadline = time.monotonic() + wait_s
        while True:
            try:
                # The ESP32-S3's built-in USB serial resets the chip on certain
                # DTR/RTS combinations; set both released before opening so
                # attaching the tool never reboots Ori.
                ser = serial.Serial()
                ser.port, ser.baudrate, ser.timeout = self.port, 115200, 0.2
                ser.dtr = False
                ser.rts = False
                ser.open()
                self.ser = ser
                self.pending = b""
                return True
            except serial.SerialException:
                if time.monotonic() >= deadline:
                    return False
                time.sleep(1)

    def send(self, line: str) -> None:
        assert self.ser
        self.ser.write((line + "\n").encode("utf-8"))
        self.ser.flush()

    def readline(self) -> Optional[str]:
        assert self.ser
        try:
            chunk = self.ser.read(4096)
        except (serial.SerialException, OSError) as e:
            self.close()
            raise PortLost() from e
        self.pending += chunk
        if b"\n" not in self.pending:
            return None
        line, self.pending = self.pending.split(b"\n", 1)
        return line.decode("utf-8", errors="replace").rstrip("\r")

    def close(self) -> None:
        try:
            if self.ser:
                self.ser.close()
        except Exception:
            pass
        self.ser = None


# ── Run bookkeeping ────────────────────────────────────────────────────────

@dataclass
class Run:
    samples: int = 0
    kbps: list = field(default_factory=list)
    last: dict = field(default_factory=dict)
    sram_min: Optional[int] = None
    bulk_stack_min: Optional[int] = None
    tls_stack_min: Optional[int] = None
    tls_ms_max: int = 0
    wifi_ever_up: bool = False
    iphone_seen: bool = False
    iphone_drops: int = 0
    orion_drops: int = 0
    reboots: list = field(default_factory=list)
    port_losses: int = 0
    crash_lines: list = field(default_factory=list)
    events: dict = field(default_factory=dict)

    def on_stats(self, s: dict) -> None:
        prev = self.last
        self.samples += 1
        if s.get("wifi") == 1:
            self.wifi_ever_up = True
            if prev:  # the first sample has no interval behind it
                self.kbps.append(s.get("kbps", 0))
        self.sram_min = _min(self.sram_min, s.get("sram_min"))
        self.bulk_stack_min = _min(self.bulk_stack_min, s.get("bulk_stack"))
        self.tls_stack_min = _min(self.tls_stack_min, s.get("tls_stack"))
        self.tls_ms_max = max(self.tls_ms_max, s.get("tls_ms", 0))
        if s.get("iphone") == 1:
            self.iphone_seen = True
        if prev.get("iphone") == 1 and s.get("iphone") == 0:
            self.iphone_drops += 1
        if prev.get("orion") == 1 and s.get("orion") == 0:
            self.orion_drops += 1
        self.last = s


def _min(a: Optional[int], b: Optional[int]) -> Optional[int]:
    if b is None:
        return a
    return b if a is None else min(a, b)


def parse_kv(text: str) -> dict:
    out = {}
    for part in text.split():
        if "=" in part:
            k, v = part.split("=", 1)
            try:
                out[k] = int(v)
            except ValueError:
                out[k] = v
    return out


def fmt_elapsed(seconds: float) -> str:
    m, s = divmod(int(seconds), 60)
    h, m = divmod(m, 60)
    return f"{h}:{m:02d}:{s:02d}" if h else f"{m}:{s:02d}"


def progress_line(run: Run, elapsed: float) -> str:
    s = run.last
    if not s:
        return f"  {fmt_elapsed(elapsed):>7}  waiting for Ori's first stats line..."
    avg = sum(run.kbps) / len(run.kbps) if run.kbps else 0
    wifi = f"up {s.get('rssi')} dBm" if s.get("wifi") == 1 else "DOWN"
    return (f"  {fmt_elapsed(elapsed):>7}  WiFi {wifi:<12} {s.get('kbps', 0):>5} KB/s "
            f"(avg {avg:>5.0f})  SRAM min {(run.sram_min or 0) // 1024:>3} KB  "
            f"TLS {s.get('tls_ok', 0)}/{s.get('tls_err', 0)}  drops {s.get('drops', 0)}  "
            f"Orion {s.get('orion')}  iPhone {s.get('iphone')}  ANCS {s.get('ancs')}")


# ── Commands ───────────────────────────────────────────────────────────────

def cmd_stop(dev: Device) -> None:
    dev.send("#wtest stop")
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        try:
            line = dev.readline()
        except PortLost:
            break
        if line and "[wtest] event stop" in line:
            print("Ori stopped the WiFi load and erased the saved WiFi password.")
            return
    print("No confirmation from Ori. Is the test build flashed and is this its port?")


def ask(question: str, default: str) -> str:
    try:
        answer = input(f"{question} ").strip().lower()
    except EOFError:
        return default
    return answer[:1] if answer else default


def run_test(args, dev: Device, host: str, password: str) -> int:
    server = start_server(args.http_port)
    log_path = Path(args.log or time.strftime("wifi_hw_test_%Y%m%d_%H%M%S.log"))
    log = log_path.open("w", encoding="utf-8")

    fields = [args.ssid, password, host, str(args.http_port), str(args.redraw_hz), str(args.tls_every)]
    dev.send("#wtest cfg\t" + "\t".join(fields))

    print(f"Serving test downloads at http://{host}:{args.http_port}/  ->  Ori joins '{args.ssid}'")
    print(f"Running for {args.minutes} min (Ctrl+C ends early). Full serial log: {log_path}")
    print()
    print("While it runs:")
    print("  1. Watch the thin gold frame on the screen edges. It must not move, wrap or flicker.")
    print("  2. Send your iPhone a few notifications; they should still appear on Ori.")
    print("  3. Tap around: Clock, Calendar, Media mode with music playing on the PC.")
    print()

    run = Run()
    start = time.monotonic()
    deadline = start + args.minutes * 60
    next_progress = start + 10
    try:
        while time.monotonic() < deadline:
            try:
                line = dev.readline()
            except PortLost:
                run.port_losses += 1
                print("  ! USB serial dropped: Ori rebooted or the cable moved. Waiting for it...")
                if not dev.open(wait_s=120):
                    print("  ! Ori's port didn't come back within 2 minutes.")
                    break
                continue

            now = time.monotonic()
            if now >= next_progress:
                print(progress_line(run, now - start))
                next_progress = now + 30
            if line is None:
                continue

            log.write(f"{fmt_elapsed(now - start):>8} {line}\n")
            if m := STATS_RE.search(line):
                run.on_stats(parse_kv(m.group(1)))
            elif m := BOOT_RE.search(line):
                reason = int(m.group(1))
                run.reboots.append(reason)
                print(f"  ! Ori rebooted: {RESET_REASONS.get(reason, f'reason {reason}')}")
            elif m := EVENT_RE.search(line):
                kind = m.group(1)
                run.events[kind] = run.events.get(kind, 0) + 1
                print(f"  {fmt_elapsed(now - start):>7}  event {kind}{m.group(2)}")
            elif any(marker in line for marker in CRASH_MARKERS):
                run.crash_lines.append(line)
                print(f"  ! {line}")
            elif any(marker in line for marker in ECHO_MARKERS):
                print(f"  {fmt_elapsed(now - start):>7}  {line.strip()}")
    except KeyboardInterrupt:
        print("\nStopped early.")
    finally:
        elapsed = time.monotonic() - start
        if not args.leave_running and dev.ser:
            dev.send("#wtest stop")
        server.shutdown()
        log.close()

    print()
    drift = None if args.no_prompt else ask(
        "Did the gold frame or the picture ever shift, wrap, tear or flicker? [y/N]", "n")
    notif = None if args.no_prompt or not run.iphone_seen else ask(
        "Did iPhone notifications keep showing up on Ori during the run? [Y/n]", "y")
    return report(run, BlobHandler.stats, elapsed, args, drift, notif)


def report(run: Run, srv: ServerStats, elapsed: float, args, drift, notif) -> int:
    s = run.last
    avg = sum(run.kbps) / len(run.kbps) if run.kbps else 0
    low = min(run.kbps) if run.kbps else 0
    fails, warns = [], []

    if run.reboots or run.crash_lines or run.port_losses:
        fails.append(f"Ori rebooted or crashed ({len(run.reboots)} reboot(s), "
                     f"{len(run.crash_lines)} crash line(s), {run.port_losses} USB drop(s)) — see the log")
    if s.get("net_bad", 0) or s.get("psram_bad", 0):
        fails.append(f"Data corruption: {s.get('net_bad', 0)} bytes wrong on arrival, "
                     f"{s.get('psram_bad', 0)} wrong reading back from PSRAM")
    if not run.wifi_ever_up:
        fails.append("Ori never got onto WiFi — check the SSID/password and that it's 2.4 GHz")
    if drift == "y":
        fails.append("Screen drifted or glitched under load")
    if notif == "n":
        fails.append("iPhone notifications stopped arriving under WiFi load")
    if run.sram_min is not None and run.sram_min < 10 * 1024:
        fails.append(f"Internal RAM fell to {run.sram_min // 1024} KB free — too close to running out")
    if args.tls_every and run.wifi_ever_up and s.get("tls_ok", 0) == 0:
        fails.append("No HTTPS request succeeded (a firewall blocking api.open-meteo.com can also cause this)")

    if s.get("drops", 0):
        warns.append(f"WiFi dropped {s['drops']} time(s)")
    if s.get("http_err", 0):
        warns.append(f"{s['http_err']} download(s) failed or came up short")
    if run.kbps and avg < 300:
        warns.append(f"Average throughput {avg:.0f} KB/s is under 300 KB/s")
    if run.sram_min is not None and 10 * 1024 <= run.sram_min < 30 * 1024:
        warns.append(f"Internal RAM low-water mark {run.sram_min // 1024} KB — little headroom")
    if s.get("tls_err", 0):
        warns.append(f"{s['tls_err']} HTTPS request(s) failed")
    if run.iphone_drops:
        warns.append(f"iPhone link dropped {run.iphone_drops} time(s) during the run")
    if run.orion_drops:
        warns.append(f"Orion link dropped {run.orion_drops} time(s) during the run")
    if not run.iphone_seen:
        warns.append("The iPhone was never connected, so WiFi + iPhone BLE wasn't tested")
    for name, val in (("bulk", run.bulk_stack_min), ("TLS", run.tls_stack_min)):
        if val is not None and val < 1024:
            warns.append(f"{name} task stack headroom down to {val} bytes")

    print()
    print("── WiFi hardware test ──────────────────────────────────────────")
    print(f"  Duration              {fmt_elapsed(elapsed)}")
    print(f"  Throughput            avg {avg:.0f} KB/s, lowest 2 s sample {low} KB/s")
    print(f"  Downloads             {s.get('blobs', 0)} complete on Ori, {srv.completed} served "
          f"({srv.bytes / 1e6:.0f} MB), {s.get('http_err', 0)} failed")
    print(f"  Data errors           {s.get('net_bad', 0)} on arrival, {s.get('psram_bad', 0)} in PSRAM")
    print(f"  HTTPS                 {s.get('tls_ok', 0)} ok, {s.get('tls_err', 0)} failed, "
          f"slowest {run.tls_ms_max} ms")
    print(f"  WiFi drops            {s.get('drops', 0)}")
    print(f"  Internal RAM          low-water mark {(run.sram_min or 0) // 1024} KB, "
          f"largest block now {s.get('sram_big', 0) // 1024} KB")
    print(f"  PSRAM free            {s.get('psram_free', 0) // 1024} KB")
    print(f"  Task stack headroom   bulk {run.bulk_stack_min} B, TLS {run.tls_stack_min} B")
    print(f"  BLE                   iPhone {'seen' if run.iphone_seen else 'never connected'}, "
          f"{run.iphone_drops} drop(s); Orion {run.orion_drops} drop(s)")
    print(f"  Reboots               {len(run.reboots)}"
          + (f" ({', '.join(RESET_REASONS.get(r, str(r)) for r in run.reboots)})" if run.reboots else ""))
    print()
    for f in fails:
        print(f"  FAIL  {f}")
    for w in warns:
        print(f"  WARN  {w}")
    verdict = "FAIL" if fails else ("PASS with warnings" if warns else "PASS")
    print(f"\n  Verdict: {verdict}")
    if args.leave_running:
        print("  The load is still running on Ori (--leave-running), and the WiFi password "
              "is still saved on it. Stop and erase with --stop.")
    return 1 if fails else 0


def main() -> None:
    parser = argparse.ArgumentParser(description="Ori WiFi hardware test (PC side).")
    parser.add_argument("--port", required=True, help="Ori's USB serial port, e.g. COM7")
    parser.add_argument("--ssid", help="2.4 GHz WiFi network for Ori to join")
    parser.add_argument("--password", help="WiFi password (prompted if omitted)")
    parser.add_argument("--host", help="this PC's LAN IP (auto-detected if omitted)")
    parser.add_argument("--http-port", type=int, default=8765)
    parser.add_argument("--minutes", type=float, default=15)
    parser.add_argument("--redraw-hz", type=int, default=10)
    parser.add_argument("--tls-every", type=int, default=60)
    parser.add_argument("--log", help="serial log path (default: timestamped file here)")
    parser.add_argument("--leave-running", action="store_true",
                        help="don't stop the load on Ori at the end")
    parser.add_argument("--no-prompt", action="store_true",
                        help="skip the end-of-run questions (unattended runs)")
    parser.add_argument("--stop", action="store_true", help="stop the load on Ori and exit")
    args = parser.parse_args()

    dev = Device(args.port)
    if not dev.open(wait_s=5):
        sys.exit(f"Can't open {args.port}. Close any serial monitor that has it open.")

    try:
        if args.stop:
            cmd_stop(dev)
            return
        if not args.ssid:
            sys.exit("--ssid is required (or use --stop)")
        password = args.password if args.password is not None else getpass.getpass("WiFi password: ")
        if any(c in args.ssid + password for c in "\t\r\n"):
            sys.exit("The SSID and password can't contain tabs or line breaks.")
        if not 0 <= args.redraw_hz <= 30:
            sys.exit("--redraw-hz must be 0-30")
        host = args.host or detect_lan_ip()
        sys.exit(run_test(args, dev, host, password))
    finally:
        dev.close()


if __name__ == "__main__":
    main()
