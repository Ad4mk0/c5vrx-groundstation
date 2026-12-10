# c5vrx-groundstation

Lightweight groundstation for the **XIAO ESP32-C5** running stock
[Twotoz/C5VRX](https://github.com/Twotoz/C5VRX) firmware: a terminal UI to
drive the receiver, view the stream through an MS2106-class USB-AV dongle,
and run the on-board DAC self-test. Linux + macOS.

```
┌──────────────┐  CVBS   ┌───────────────┐  USB   ┌──────────────┐
│ XIAO ESP32-C5├────────►│ MS2106 AV→USB ├───────►│ /dev/video4  │──► ffplay
│   C5VRX FW   │ resistor│    dongle     │ UVC    │ (yuyv 720×…) │
└──────┬───────┘   DAC   └───────────────┘        └──────────────┘
       │ USB-C
       ▼  (CDC-ACM /dev/ttyACM0)
  c5vrx-tui  ◄── status, band/channel, scan, DAC self-test
```

The 5.8 GHz radio runs entirely on the C5 (Wi-Fi PHY used as an FPV
receiver, U85Q demod in the BitScrambler, composite video out of a
6-bit resistor DAC). The groundstation is the host side: parse the
serial telemetry, drive the console, and surface the dongle as a normal
V4L2 / AVFoundation device.

Output is **monochrome by design** — the stock firmware emits sync +
blanking + luma, no chroma subcarrier.

## Hardware

### Build of materials

| # | Part | Notes |
|---|---|---|
| 1 | XIAO ESP32-C5 (HR8 variant) | the only SoC with the right Wi-Fi radio |
| 1 | MS2106-based USB-AV capture dongle | `534d:0021`, cheap generic stick |
| 6 | 1 % resistors: 8.2 k, 3.9 k, 2.0 k, 1.0 k, 470 Ω, 240 Ω | binary-weighted DAC |
| 1 | 200 Ω load resistor | CVBS termination |
| 1 | 5.8 GHz antenna + U.FL pigtail | on the XIAO's connector |

### Wiring

The six GPIOs D4…D9 form a 6-bit binary-weighted DAC. Each pin connects
through its own series resistor to a common summing node, which also
carries the 200 Ω load to GND. The summing node is the CVBS signal.

| C5 pin | Weight (MSB→LSB) | Series R |
|---|---|---|
| D9 | bit 5 | 240 Ω |
| D8 | bit 4 | 470 Ω |
| D7 | bit 3 | 1.0 kΩ |
| D6 | bit 2 | 2.0 kΩ |
| D5 | bit 1 | 3.9 kΩ |
| D4 | bit 0 | 8.2 kΩ |
| GND | — | 200 Ω load |

Summing node → MS2106 dongle **AV** pad; C5 GND → dongle **G** pad.
The dongle's 5 V / A2 / D pads are not used for monochrome video.

Expected levels at the summing node, verified on the bench:

| Pattern | Measured |
|---|---|
| BIT0 only (D4) | 31 mV |
| BIT1 only (D5) | 64 mV |
| BIT2 only (D6) | 125 mV |
| BIT3 only (D7) | 251 mV |
| BIT4 only (D8) | 533 mV |
| BIT5 only (D9) | 1044 mV |
| ALL (0x3F) | 2047 mV |

The TUI runs this whole walk automatically — see **DAC self-test** below.

## Install

```sh
pip install --user textual pyserial
# ffmpeg (ships ffplay) is also required:
#   Ubuntu/Debian: sudo apt install ffmpeg
#   Fedora:        sudo dnf install ffmpeg
#   Arch:          sudo pacman -S ffmpeg
#   macOS:         brew install ffmpeg
```

On Linux, add your user to `dialout` (or `uucp`) once so that
`/dev/ttyACM*` is readable without `sudo`:

```sh
sudo usermod -aG dialout "$USER" && newgrp dialout
```

## Flashing the receiver firmware

Nothing custom — just flash upstream C5VRX. From an ESP-IDF v6.0.2
environment:

```sh
git clone https://github.com/Twotoz/C5VRX && cd C5VRX
idf.py set-target esp32c5
idf.py build flash monitor
```

The USB Serial/JTAG on the C5 has no DTR/RTS, so esptool can't trigger
`--before default-reset`. Hold **BOOT**, replug USB, release BOOT, then
flash with `--before no-reset`. Press **RST** once when the flash
finishes.

## Run the groundstation

Plug the XIAO (USB-C) and the MS2106 dongle, then:

```sh
python3 host/c5vrx_tui.py
```

The TUI auto-detects both devices (ESP32: VID:PID `303a:1001` on any
platform; MS2106: `534d:0021` on Linux via sysfs, by capture-card name
on macOS).

### Keys

| Key | Action |
|---|---|
| `V` | Start/stop the ffplay capture window |
| `s` | Scan all channels, auto-tune to the strongest |
| `z` | Run the DAC self-test walker |
| `c` | Next FPV channel |
| `b` | Next FPV band |
| `v` | Cycle NTSC / PAL / AUTO |
| `T` | Full status dump |
| `?` | On-board help menu |
| `q` | Quit |

The status bar updates live from `STATUS`, `HB`, `C5VRX5`, and
`RX_LEVEL` lines the firmware emits. Every console byte also lands in
the scrolling log pane.

### DAC self-test

`z` walks: `PATTERN → BIT0 → BIT1 → … → BIT5 → ALL → NONE → PATTERN`.
With a multimeter on the CVBS node (relative to GND), read each level
against the expected-mV table above. The whole walk takes ~15 s.

## Known quirks

- **MS2106 latches "no signal" if ffplay opens into a dead CVBS line.**
  Either tune onto a transmitter first, or press `z` to drive the DAC,
  *then* press `V` to open ffplay. The TUI does this ordering by default.
- **The USB Serial/JTAG does not reset the board on open/close.** If the
  port ever wedges (opens but reads zero bytes after many reconnects),
  unplug + replug USB *and* press the C5's **RST** button; a port reopen
  alone won't recover it.
- **Monochrome only.** Colour would need a chroma subcarrier the stock
  firmware doesn't generate; that's a firmware change, not a groundstation
  one.

## Layout

```
host/
  c5vrx_tui.py       main TUI (textual, single-file, keyboard-only)
  c5vrx_usbcam.py    legacy V4L2-loopback bridge (see "Research", below)
  README_tui.md      TUI quickstart
firmware/            experimental usb-video patch against C5VRX (research)
vidcap/              portable sync/row-demod code used by the patch
sim/                 host harness + channel-model sim for the patch
```

## Research: direct-USB video without the dongle

`firmware/`, `vidcap/`, and `sim/` are an **experimental alternative
path**: patch C5VRX to also push a greyscale video stream over the C5's
USB Serial/JTAG FIFO and reconstruct it on the host as a V4L2
loopback, so no capture dongle is needed. It builds cleanly against
C5VRX `c3b74ba` + ESP-IDF v6.0.2 and runs end-to-end in simulation
(`sim/run_sim.py`), but has not been verified on real silicon. The
MS2106 route above is what's currently in use.

## License

MIT — do what you want, no warranty.
