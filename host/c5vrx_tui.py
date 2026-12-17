#!/usr/bin/env python3
"""
c5vrx_tui — terminal UI for the C5VRX FPV receiver (XIAO ESP32-C5) +
external MS2106 USB capture dongle. Linux + macOS.

    pip install --user textual pyserial
    python3 host/c5vrx_tui.py

Layout (simple vertical stack, resizes cleanly at any terminal size):
  +-------------------------------------------------------------+
  |  Status  (2 compact lines + hint line)                      |
  +-------------------------------------------------------------+
  |  Serial log (fills remaining height, auto-tails)            |
  +-------------------------------------------------------------+
  |  Footer (keybindings)                                       |
  +-------------------------------------------------------------+

Keyboard-only; no buttons. Every firmware print lands in the log.
"""

from __future__ import annotations

import glob
import os
import platform
import re
import shutil
import subprocess
import sys
import threading
import time
from dataclasses import dataclass, field
from typing import Optional

try:
    import serial
    import serial.tools.list_ports
except ImportError:
    sys.exit("pyserial missing — install with: pip install --user pyserial")

try:
    from textual.app import App, ComposeResult
    from textual.binding import Binding
    from textual.message import Message
    from textual.widgets import Footer, Header, RichLog, Static
except ImportError:
    sys.exit("textual missing — install with: pip install --user textual")


ESP_VID_PID = (0x303A, 0x1001)
MS2106_VID_PID = (0x534D, 0x0021)


# ---------- device discovery ----------

def find_c5_port() -> Optional[str]:
    for p in serial.tools.list_ports.comports():
        if p.vid == ESP_VID_PID[0] and p.pid == ESP_VID_PID[1]:
            return p.device
    system = platform.system()
    hits = (sorted(glob.glob("/dev/ttyACM*")) if system == "Linux"
            else sorted(glob.glob("/dev/cu.usbmodem*")) if system == "Darwin"
            else [])
    return hits[0] if hits else None


def _sysfs_vid_pid(video_dev: str) -> tuple[Optional[str], Optional[str]]:
    n = os.path.basename(video_dev).replace("video", "")
    base = f"/sys/class/video4linux/video{n}/device"
    for up in ("", "/..", "/../..", "/../../..", "/../../../.."):
        try:
            with open(f"{base}{up}/idVendor") as f: vid = f.read().strip()
            with open(f"{base}{up}/idProduct") as f: pid = f.read().strip()
            return vid, pid
        except OSError:
            continue
    return None, None


def find_video_device() -> Optional[str]:
    system = platform.system()
    if system == "Linux":
        known = {("534d", "0021"), ("1b71", "3002"), ("eb1a", "5537")}
        for dev in sorted(glob.glob("/dev/video*")):
            vid, pid = _sysfs_vid_pid(dev)
            if vid and pid and (vid, pid) in known:
                return dev
        return None
    elif system == "Darwin":
        try:
            r = subprocess.run(
                ["ffmpeg", "-hide_banner", "-f", "avfoundation",
                 "-list_devices", "true", "-i", ""],
                capture_output=True, text=True, timeout=3)
            m = re.search(r"\[(\d+)\].*(?:MacroSilicon|MS210|USB.*Capture|UVC|uid:0x[0-9a-f]*534d0021)",
                          r.stderr, re.IGNORECASE)
            if m:
                return m.group(1)
        except Exception:
            pass
    return None


# ---------- status parsing ----------

@dataclass
class RxStatus:
    channel: str = "-"
    freq_mhz: int = 0
    afc_locked: int = 0
    standard: str = "-"
    detected: str = "-"
    signal: int = 0
    menu: int = 0
    demod: str = "-"
    live: int = 0
    fw: str = "-"
    gain: int = 0
    uptime_s: int = 0
    heap_internal: int = 0
    heap_largest: int = 0
    cn_db: float = 0.0
    carrier_dbm: float = 0.0


KV_RE = re.compile(r"(\w+)=(\S+)")


def apply_status_line(st: RxStatus, line: str) -> bool:
    def _apply(prefix, fields):
        kv = dict(KV_RE.findall(line[len(prefix):]))
        changed = False
        for src, dst, cast in fields:
            if src in kv:
                try:
                    setattr(st, dst, cast(kv[src]))
                    changed = True
                except ValueError:
                    pass
        return changed

    if line.startswith("STATUS "):
        return _apply("STATUS ", [
            ("channel", "channel", str), ("freq", "freq_mhz", int),
            ("afc_locked", "afc_locked", int), ("standard", "standard", str),
            ("detected", "detected", str), ("signal", "signal", int),
            ("menu", "menu", int), ("demod", "demod", str),
            ("live", "live", int), ("fw", "fw", str),
        ])
    if line.startswith("HB "):
        return _apply("HB ", [
            ("t_s", "uptime_s", int), ("gain", "gain", int), ("menu", "menu", int),
        ])
    if line.startswith("C5VRX5 "):
        return _apply("C5VRX5 ", [
            ("heap_internal", "heap_internal", int),
            ("heap_largest", "heap_largest", int),
        ])
    if line.startswith("RX_LEVEL "):
        return _apply("RX_LEVEL ", [
            ("carrier_dbm", "carrier_dbm", float), ("cn_db", "cn_db", float),
        ])
    return False


# ---------- serial worker ----------

class SerialLine(Message):
    def __init__(self, text: str):
        self.text = text
        super().__init__()


class SerialWorker(threading.Thread):
    def __init__(self, app: "C5VRXApp", port: str, baud: int = 115200):
        super().__init__(daemon=True)
        self.app = app
        self.port = port
        self.baud = baud
        self.ser: Optional[serial.Serial] = None
        self._stop = threading.Event()
        self._lock = threading.Lock()

    def open(self) -> bool:
        try:
            self.ser = serial.Serial(self.port, self.baud, timeout=0.2)
            return True
        except Exception as e:
            self.app.post_message(SerialLine(f"[serial open FAILED: {e}]"))
            return False

    def stop(self):
        self._stop.set()
        try:
            if self.ser: self.ser.close()
        except Exception: pass

    def write(self, data: bytes):
        with self._lock:
            if self.ser:
                try:
                    self.ser.write(data); self.ser.flush()
                except Exception as e:
                    self.app.post_message(SerialLine(f"[write FAILED: {e}]"))

    def run(self):
        if not self.open():
            return
        self.app.post_message(SerialLine(f"[serial opened on {self.port} @ {self.baud}]"))
        buf = b""
        while not self._stop.is_set():
            try:
                chunk = self.ser.read(1024)
                if not chunk:
                    continue
                buf += chunk
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    text = line.decode("utf-8", "replace").rstrip("\r")
                    if text:
                        self.app.post_message(SerialLine(text))
            except Exception as e:
                self.app.post_message(SerialLine(f"[serial error: {e}]"))
                time.sleep(0.5)


# ---------- app ----------

HINT = ("Keys: [c] next-ch   [b] next-band   [v] standard   [s] scan   "
        "[z] dac-step   [T] status   [?] help   [V] video   [q] quit")


class C5VRXApp(App):
    CSS = """
    Screen { background: $surface; }
    #status_bar {
        height: 3;
        padding: 0 1;
        background: $panel;
        color: $text;
    }
    #hint_bar {
        height: 1;
        padding: 0 1;
        color: $text-muted;
        background: $panel-darken-1;
    }
    #serial_log {
        height: 1fr;
        border: round $primary;
        padding: 0 1;
    }
    """

    BINDINGS = [
        Binding("q", "quit", "Quit"),
        Binding("V", "toggle_video", "Video"),
        Binding("s", "send('s')", "Scan"),
        Binding("z", "send('Z')", "DAC step"),
        Binding("c", "send('c')", "Next ch"),
        Binding("b", "send('b')", "Next band"),
        Binding("v", "send('v')", "Standard"),
        Binding("T", "send('T')", "Status"),
        Binding("question_mark", "send('?')", "Help"),
    ]

    def __init__(self, port: Optional[str], video: Optional[str]):
        super().__init__()
        self.port = port
        self.video_dev = video
        self.worker: Optional[SerialWorker] = None
        self.ffplay_proc: Optional[subprocess.Popen] = None
        self.status = RxStatus()

    # ---- layout ----

    def compose(self) -> ComposeResult:
        yield Header(show_clock=True)
        yield Static(self._status_text(), id="status_bar")
        yield Static(HINT, id="hint_bar")
        yield RichLog(id="serial_log", highlight=False, markup=False,
                      max_lines=5000, auto_scroll=True, wrap=True)
        yield Footer()

    def on_mount(self):
        self.title = "C5VRX TUI"
        self.sub_title = (
            f"serial: {self.port or 'NONE'}   video: {self.video_dev or 'NONE'}"
        )
        self._log(f"c5vrx_tui ready. serial={self.port or 'NONE'}  video={self.video_dev or 'NONE'}")
        self._log(HINT)
        if not self.port:
            self._log("[WARN] No ESP32-C5 serial port found. Plug the board in and restart.")
            return
        self.worker = SerialWorker(self, self.port)
        self.worker.start()
        self.set_timer(0.5, lambda: self._send(b"T"))
        self.set_interval(5.0, lambda: self._send(b"T"))
        self.set_interval(0.5, self._refresh_status)

    def on_unmount(self):
        if self.worker: self.worker.stop()
        self._stop_ffplay()

    # ---- helpers ----

    def _log(self, line: str):
        try:
            self.query_one("#serial_log", RichLog).write(line)
        except Exception:
            pass

    def _send(self, data: bytes):
        if self.worker:
            self.worker.write(data)
            self._log(f">>> {data.decode('ascii','replace')}")
        else:
            self._log("[WARN] no serial port — can't send")

    def _status_text(self) -> str:
        st = self.status
        afc = "LOCKED" if st.afc_locked else "unlocked"
        live = "YES" if st.live else "no "
        line1 = (f"{st.channel:<4} {st.freq_mhz:>4} MHz  |  "
                 f"AFC: {afc:<8}  |  Signal: {st.signal:>3}  |  "
                 f"C/N: {st.cn_db:>5.1f} dB  |  Carrier: {st.carrier_dbm:>6.1f} dBm  |  "
                 f"Live: {live}")
        line2 = (f"Std: {st.standard}/{st.detected:<6}  |  Demod: {st.demod:<8}  |  "
                 f"Gain: {st.gain:>3}  |  Menu: {st.menu}  |  "
                 f"Heap: {st.heap_internal//1024}k (max {st.heap_largest//1024}k)  |  "
                 f"Uptime: {st.uptime_s}s  |  FW: {st.fw}")
        return f"{line1}\n{line2}"

    def _refresh_status(self):
        try:
            self.query_one("#status_bar", Static).update(self._status_text())
        except Exception:
            pass

    # ---- serial → UI ----

    def on_serial_line(self, msg: SerialLine):
        self._log(msg.text)
        apply_status_line(self.status, msg.text)

    # ---- actions ----

    def action_send(self, key: str) -> None:
        self._send(key.encode("ascii", "ignore"))

    def action_toggle_video(self) -> None:
        if self.ffplay_proc and self.ffplay_proc.poll() is None:
            self._stop_ffplay()
            self._log("[ffplay stopped]")
        else:
            self._start_ffplay()

    # ---- video ----

    def _standard_size(self) -> tuple[str, int]:
        if "pal" in (self.status.detected or "").lower():
            return "720x576", 25
        return "720x480", 30

    def _start_ffplay(self) -> bool:
        if not shutil.which("ffplay"):
            self._log("[WARN] ffplay not installed (install the ffmpeg package)")
            return False
        if not self.video_dev:
            self._log("[WARN] no capture device detected — plug in the MS2106")
            return False
        size, fps = self._standard_size()
        if platform.system() == "Linux":
            cmd = ["ffplay", "-hide_banner", "-loglevel", "warning",
                   "-f", "v4l2", "-input_format", "yuyv422",
                   "-video_size", size, "-framerate", str(fps),
                   "-fflags", "nobuffer", "-flags", "low_delay", "-framedrop",
                   "-window_title", "C5VRX live", self.video_dev]
        elif platform.system() == "Darwin":
            cmd = ["ffplay", "-hide_banner", "-loglevel", "warning",
                   "-f", "avfoundation",
                   "-video_size", size, "-framerate", str(fps),
                   "-fflags", "nobuffer", "-flags", "low_delay", "-framedrop",
                   "-window_title", "C5VRX live", self.video_dev]
        else:
            self._log("[WARN] unsupported OS for video launch")
            return False
        try:
            self.ffplay_proc = subprocess.Popen(
                cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                stdin=subprocess.DEVNULL, start_new_session=True)
            self._log(f"[ffplay started pid={self.ffplay_proc.pid} size={size}@{fps}fps]")
            return True
        except Exception as e:
            self._log(f"[ffplay failed: {e}]")
            return False

    def _stop_ffplay(self):
        if self.ffplay_proc and self.ffplay_proc.poll() is None:
            try:
                self.ffplay_proc.terminate()
                self.ffplay_proc.wait(timeout=2)
            except Exception:
                try: self.ffplay_proc.kill()
                except Exception: pass
        self.ffplay_proc = None


def main():
    port = find_c5_port()
    video = find_video_device()
    app = C5VRXApp(port=port, video=video)
    app.run()


if __name__ == "__main__":
    main()
