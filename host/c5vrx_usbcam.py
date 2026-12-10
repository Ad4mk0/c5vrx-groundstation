#!/usr/bin/env python3
"""C5VRX USB video -> /dev/videoN (v4l2loopback).

The C5 sends one packet per video row over its USB serial port (see
vidcap/vstream.h). This rebuilds the picture and writes it to a v4l2loopback
device, so any V4L2 application (OBS, VLC, ffplay, guvcview, browsers) sees
the receiver as a webcam.

  sudo modprobe v4l2loopback video_nr=10 card_label="C5VRX" exclusive_caps=1
  ./c5vrx_usbcam.py --serial /dev/ttyACM0 --video /dev/video10
  ffplay /dev/video10

Other modes:
  --replay capture.stream --png-dir out/     decode a recorded byte stream
  --record capture.stream                    also save the raw serial stream

No dependencies beyond Python 3 and numpy.
"""
import argparse
import binascii
import fcntl
import os
import select
import struct
import sys
import termios
import time
from pathlib import Path

import numpy as np

MAGIC = b'\xc5\x56'
HEADER = 10
FLAG_4BIT, FLAG_PAL = 1, 2


def crc16(data):
    """CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF), as vs_crc16()."""
    return binascii.crc_hqx(data, 0xFFFF)


class Decoder:
    """Byte stream -> rows. Text between packets is collected as lines."""

    def __init__(self, on_row, on_text=None):
        self.buf = bytearray()
        self.on_row = on_row
        self.on_text = on_text
        self.text = bytearray()
        self.good = self.bad = 0

    def feed(self, data):
        self.buf += data
        buf = self.buf
        pos = 0
        while True:
            k = buf.find(MAGIC, pos)
            if k < 0:
                keep = len(buf) - 1 if buf.endswith(MAGIC[:1]) else len(buf)
                self._text(buf[pos:keep])
                pos = keep
                break
            self._text(buf[pos:k])
            if len(buf) - k < HEADER:
                pos = k
                break
            flags, seq, row, width, height = struct.unpack_from('<BBHHH', buf, k + 2)
            four = flags & FLAG_4BIT
            payload = width // 2 if four else width
            if width == 0 or width > 1024 or height == 0 or height > 625 or row >= height:
                pos = k + 1                                  # not a header: magic inside text/noise
                continue
            end = k + HEADER + payload + 2
            if len(buf) < end:
                pos = k
                break
            body = bytes(buf[k + 2:k + HEADER + payload])
            if crc16(body) != struct.unpack_from('<H', buf, end - 2)[0]:
                self.bad += 1
                pos = k + 1
                continue
            self.good += 1
            pix = np.frombuffer(buf, np.uint8, payload, k + HEADER)
            if four:
                pix = (np.stack([pix >> 4, pix & 15], 1).reshape(-1) * 17).astype(np.uint8)
            else:
                pix = pix.copy()
            self.on_row(row, width, height, bool(flags & FLAG_PAL), seq, pix)
            pos = end
        del buf[:pos]

    def _text(self, data):
        if not data or not self.on_text:
            return
        self.text += data
        while b'\n' in self.text:
            line, _, rest = self.text.partition(b'\n')
            self.on_text(line.decode('ascii', 'replace').rstrip('\r'))
            self.text = bytearray(rest)
        if len(self.text) > 4096:
            self.text.clear()


class Picture:
    """Rows -> current picture, with optional temporal noise reduction."""

    def __init__(self, denoise):
        self.img = None
        self.denoise = denoise
        self.seq = None
        self.frames = 0
        self.rows = 0
        self.complete = False

    def row(self, row, width, height, pal, seq, pix):
        if self.img is None or self.img.shape != (height, width):
            self.img = np.zeros((height, width), np.float32)
        if self.seq is not None and seq != self.seq:
            self.frames += 1
            self.complete = True
        self.seq = seq
        self.rows += 1
        if self.denoise > 0:
            # Recursive average per row: noise -> lower, motion -> some smear.
            self.img[row] += (pix - self.img[row]) * (1.0 - self.denoise)
        else:
            self.img[row] = pix

    def take_complete(self):
        done, self.complete = self.complete, False
        return done


VIDIOC_S_FMT = 0xC0D05605          # _IOWR('V', 5, struct v4l2_format), 64-bit
V4L2_BUF_TYPE_VIDEO_OUTPUT = 2
V4L2_FIELD_NONE = 1
V4L2_PIX_FMT_YUYV = struct.unpack('<I', b'YUYV')[0]


class V4L2Out:
    def __init__(self, path, width, height):
        self.fd = os.open(path, os.O_RDWR)
        self.w, self.h = width, height
        fmt = bytearray(208)
        struct.pack_into('<I', fmt, 0, V4L2_BUF_TYPE_VIDEO_OUTPUT)
        # struct v4l2_pix_format at offset 8: width, height, pixelformat,
        # field, bytesperline, sizeimage, colorspace (8 = sRGB)
        struct.pack_into('<7I', fmt, 8, width, height, V4L2_PIX_FMT_YUYV, V4L2_FIELD_NONE,
                         width * 2, width * height * 2, 8)
        fcntl.ioctl(self.fd, VIDIOC_S_FMT, fmt)
        self.frame = np.full((height, width * 2), 128, np.uint8)

    def write(self, y):
        self.frame[:, 0::2] = y
        os.write(self.fd, self.frame.tobytes())


def scaled(img, out_w, out_h):
    """Nearest-neighbour resize to the output size (cheap, keeps the grain honest)."""
    h, w = img.shape
    ys = (np.arange(out_h) * h // out_h)
    xs = (np.arange(out_w) * w // out_w)
    return np.clip(img[ys][:, xs], 0, 255).astype(np.uint8)


def open_serial(path):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    a = termios.tcgetattr(fd)
    a[0] = 0                                  # iflag: raw
    a[1] = 0                                  # oflag
    a[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    a[3] = 0                                  # lflag: no echo, no canonical
    a[4] = a[5] = termios.B115200             # ignored by USB CDC
    a[6][termios.VMIN] = 0
    a[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, a)
    termios.tcflush(fd, termios.TCIOFLUSH)
    return fd


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--serial', default='/dev/ttyACM0')
    ap.add_argument('--video', help='v4l2loopback device, e.g. /dev/video10')
    ap.add_argument('--size', default='640x480', help='output size (4:3), default 640x480')
    ap.add_argument('--fps', type=float, default=25.0, help='output frame rate to the video device')
    ap.add_argument('--four-bit', action='store_true', help='ask the C5 for 4-bit pixels (about 2x the frame rate)')
    ap.add_argument('--denoise', type=float, default=0.0,
                    help='temporal noise reduction 0..0.9 (0.5 = average with the previous frame)')
    ap.add_argument('--record', help='save the raw serial stream to this file')
    ap.add_argument('--replay', help='decode a recorded stream instead of the serial port')
    ap.add_argument('--png-dir', help='save every completed frame as PNG (replay/debug)')
    ap.add_argument('--quiet', action='store_true', help='do not print C5 console text')
    args = ap.parse_args()
    out_w, out_h = (int(v) for v in args.size.split('x'))

    pic = Picture(args.denoise)
    text = None if args.quiet else (lambda line: line.strip() and print(f'C5: {line}', file=sys.stderr))
    dec = Decoder(pic.row, text)
    video = V4L2Out(args.video, out_w, out_h) if args.video else None
    png_dir = Path(args.png_dir) if args.png_dir else None
    if png_dir:
        png_dir.mkdir(parents=True, exist_ok=True)

    def save_png(n):
        from PIL import Image
        Image.fromarray(np.clip(pic.img, 0, 255).astype(np.uint8)).save(png_dir / f'frame_{n:05d}.png')

    if args.replay:
        data = Path(args.replay).read_bytes()
        for k in range(0, len(data), 4096):
            dec.feed(data[k:k + 4096])
            if pic.take_complete() and png_dir:
                save_png(pic.frames)
        print(f'packets ok={dec.good} crc_fail={dec.bad} frames={pic.frames}', file=sys.stderr)
        if png_dir and pic.img is not None:
            save_png(pic.frames + 1)
        return

    fd = open_serial(args.serial)
    record = open(args.record, 'wb') if args.record else None
    # 'V' toggles the stream; 'B' toggles 4-bit pixels (both in the C5 console).
    os.write(fd, b'V')
    started = time.monotonic()
    stream_seen = False
    four_sent = False
    next_out = time.monotonic()
    last_stat = time.monotonic()
    rows_at_stat = 0
    try:
        while True:
            r, _, _ = select.select([fd], [], [], 0.01)
            if r:
                try:
                    data = os.read(fd, 65536)
                except BlockingIOError:
                    data = b''
                if data:
                    if record:
                        record.write(data)
                    dec.feed(data)
            now = time.monotonic()
            if dec.good and not stream_seen:
                stream_seen = True
                if args.four_bit and not four_sent:
                    os.write(fd, b'B')
                    four_sent = True
            if not stream_seen and now - started > 1.5:
                os.write(fd, b'V')                    # it was on and we toggled it off: toggle again
                started = now
            if pic.take_complete() and png_dir:
                save_png(pic.frames)
            if video and pic.img is not None and now >= next_out:
                video.write(scaled(pic.img, out_w, out_h))
                next_out = now + 1.0 / args.fps
            if now - last_stat >= 2.0:
                rate = (pic.rows - rows_at_stat) / (now - last_stat)
                h = pic.img.shape[0] if pic.img is not None else 0
                print(f'rows/s={rate:.0f} fps~{rate / h if h else 0:.1f} frames={pic.frames} '
                      f'crc_fail={dec.bad}', file=sys.stderr)
                last_stat, rows_at_stat = now, pic.rows
    except KeyboardInterrupt:
        pass
    finally:
        if stream_seen:
            os.write(fd, b'V')                        # stop streaming
        if record:
            record.close()


if __name__ == '__main__':
    main()
