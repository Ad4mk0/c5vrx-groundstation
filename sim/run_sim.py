#!/usr/bin/env python3
"""Run vidcap (C) on IQ from the C5VRX simulator and score it.

The picture region of the C5VRX research/sim.py raster is replaced by a test
image, FM-modulated through the C5 channel model, 4-bit quantised exactly as
the ring sees it, then grabbed by sim/host_grab (vidcap.c) and compared with
the source IRE at the grabbed positions.

usage: run_sim.py --c5vrx /path/to/C5VRX [--cnr 20 30] [--std PAL NTSC]
"""
import argparse
import subprocess
import sys
import types
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFont

HERE = Path(__file__).resolve().parent


def load_sim(c5vrx):
    # sim.py only uses numba to speed up U85Q; vidcap does not need it.
    try:
        import numba  # noqa: F401
    except ImportError:
        sys.modules['numba'] = types.SimpleNamespace(njit=lambda *a, **k: (lambda f: f))
    sys.path.insert(0, str(Path(c5vrx) / 'research'))
    import sim
    return sim


def test_image(w=720, h=288):
    img = Image.new('L', (w, h), 0)
    d = ImageDraw.Draw(img)
    for k in range(8):                                   # grey steps
        d.rectangle([k * w // 8, 0, (k + 1) * w // 8, h // 4], fill=k * 255 // 7)
    for x in range(w):                                   # ramp
        d.line([x, h // 4, x, h // 2 - 20], fill=x * 255 // (w - 1))
    for k in range(1, 6):                                # resolution bars
        x0 = 20 + (k - 1) * 70
        for x in range(x0, x0 + 60, 2 * k):
            d.rectangle([x, h // 2, x + k - 1, h - 70], fill=230)
    d.ellipse([w - 330, h // 2 - 10, w - 190, h - 10], outline=255, width=6)
    try:
        font = ImageFont.truetype('DejaVuSans-Bold.ttf', 40)
    except OSError:
        font = ImageFont.load_default()
    d.text((390, h // 2 + 10), 'C5VRX', fill=255, font=font)
    d.text((20, h - 60), 'USB VIDEO 0123', fill=200, font=font)
    return np.asarray(img, np.float64)


def patch_raster(sim, image):
    original = sim._raster

    def raster(standard, seed, fields, legacy):
        ire, region = original(standard, seed, fields, legacy)
        total_lines = (625 if standard == 'PAL' else 525) * fields // 2
        row = 0
        ih, iw = image.shape
        rows = 288 if standard == 'PAL' else 240
        for line in range(total_lines):
            a, b = sim.half_sample(standard, 2 * line), sim.half_sample(standard, 2 * line + 2)
            if b > len(ire):
                break
            seg = region[a:b]
            if np.count_nonzero(seg == 2) > 400:          # broad pulses: new field
                row = 0
                continue
            pic = np.flatnonzero(seg == 1)
            if len(pic) == 0:
                continue
            x0, x1 = a + pic[0], a + pic[-1] + 1
            src = image[min(ih - 1, row * ih // rows)]
            ire[x0:x1] = np.interp(np.linspace(0, iw - 1, x1 - x0), np.arange(iw), src) * 100 / 255
            row += 1
        return ire, region

    sim._raster = raster


def score(img, edges, ire, std, width, avg, lag):
    act_off, act_len = (420, 2080) if std == 'PAL' else (376, 2104)
    step = act_len / width
    truth = np.zeros_like(img, np.float64)
    for r, e in enumerate(edges):
        for x in range(width):
            p = (int(e + act_off + x * step) & ~1) - lag
            truth[r, x] = ire[p:p + 2 * avg + 1].mean()
    t8 = np.clip(truth * 2.55, 0, 255)
    inner = (slice(4, -4), slice(8, -8))
    err = img.astype(np.float64)[inner] - t8[inner]
    return t8, float(np.sqrt(np.mean(err ** 2))), float(np.mean(err))


def flat_noise(img, t8):
    """Noise where the source is flat and mid-grey (no edges, no clipping)."""
    t = t8[2:-2, 2:-2]
    flat = np.ones_like(t, bool)
    for dy in (-2, 0, 2):
        for dx in (-2, 0, 2):
            flat &= np.abs(t8[2 + dy:t8.shape[0] - 2 + dy, 2 + dx:t8.shape[1] - 2 + dx] - t) < 2
    flat &= (t > 40) & (t < 215)
    e = img[2:-2, 2:-2].astype(np.float64)[flat] - t[flat]
    return float(e.std()) if e.size else float('nan')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--c5vrx', required=True)
    ap.add_argument('--cnr', type=float, nargs='+', default=[30, 20, 15, 12])
    ap.add_argument('--std', nargs='+', default=['PAL', 'NTSC'])
    ap.add_argument('--fields', type=int, default=20)
    ap.add_argument('--width', type=int, default=320)
    ap.add_argument('--avg', type=int, default=4)
    ap.add_argument('--bpl', type=float, default=3.4, help='DMA bytes per pair lookup (CPU speed model)')
    ap.add_argument('--usb-kbps', type=float, default=800.0, help='USB payload rate, kB/s')
    ap.add_argument('--four-bit', action='store_true')
    ap.add_argument('--offset-khz', type=float, default=0.0, help='residual AFC error')
    ap.add_argument('--out', default=str(HERE / 'out'))
    args = ap.parse_args()

    out = Path(args.out)
    out.mkdir(exist_ok=True)
    subprocess.run(['make', '-s', '-C', str(HERE)], check=True)
    sim = load_sim(args.c5vrx)
    patch_raster(sim, test_image())
    sys.path.insert(0, str(HERE.parent / 'host'))
    import c5vrx_usbcam as cam

    for std in args.std:
        ires = sim.raster(std, 8, args.fields)[0]          # make_case used seed + 7 = 8 (patched)
        for cnr in args.cnr:
            tag = f'{std}_cnr{cnr:g}'
            for old in out.glob(f'{tag}_*'):
                old.unlink()
            raw = out / f'{tag}.bin'
            if not raw.exists():
                sim.make_case(1, cnr, std, fields=args.fields, offset_hz=args.offset_khz * 1e3)['raw'].tofile(raw)
            res = subprocess.run([str(HERE / 'host_stream'), str(raw), str(out / tag), str(args.width),
                                  str(args.avg), str(args.bpl), str(args.usb_kbps), str(int(args.four_bit))],
                                 capture_output=True, text=True, check=True)
            print(f'--- {tag}: {res.stdout.strip()}')

            # Decode the USB byte stream as the PC tool does.
            decoded = []
            pic = cam.Picture(0.0)

            def on_row(row, width, height, pal, seq, pix):
                if pic.seq is not None and seq != pic.seq:
                    decoded.append(pic.img.copy())
                pic.row(row, width, height, pal, seq, pix)

            texts = []
            dec = cam.Decoder(on_row, texts.append)
            data = (out / f'{tag}.stream').read_bytes()
            for k in range(0, len(data), 4096):
                dec.feed(data[k:k + 4096])
            print(f'    decoder: packets ok={dec.good} crc_fail={dec.bad} text_lines={len(texts)} '
                  f'frames={len(decoded)}')

            for k, frame in enumerate(decoded):
                pgm = out / f'{tag}_{k}.pgm'
                if not pgm.exists():
                    continue
                img = np.asarray(Image.open(pgm))
                same = np.abs(frame.astype(int) - img.astype(int))
                if args.four_bit:
                    match = f'max |decoded - sent| {same.max()} (4-bit rounding)'
                else:
                    match = 'decoded == sent' if not same.any() else f'{np.count_nonzero(same.max(1))} rows differ'
                edges = np.fromfile(out / f'{tag}_{k}.edges', np.uint32)
                # FM path delay: pick the lag that best matches the source.
                best = min((score(img[::8], edges[::8], ires, std, args.width, args.avg, lag)[1], lag)
                           for lag in range(-40, 41, 4))
                t8, rms, bias = score(img, edges, ires, std, args.width, args.avg, best[1])
                Image.fromarray(np.hstack([frame.astype(np.uint8), t8.astype(np.uint8)])).save(out / f'{tag}_{k}.png')
                print(f'    frame {k}: rms {rms:.1f}/255 bias {bias:+.1f} flat-noise {flat_noise(img, t8):.1f}  {match}')


if __name__ == '__main__':
    main()
