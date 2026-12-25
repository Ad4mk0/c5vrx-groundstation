# c5vrx_tui

Lightweight terminal UI for the C5VRX FPV receiver (XIAO ESP32-C5 running
stock Twotoz/C5VRX firmware) plus an external MS2106-class USB capture
dongle. Linux and macOS.

## Install

```
pip install --user textual pyserial
# ffmpeg (which ships ffplay) is also required:
#   Ubuntu/Debian: sudo apt install ffmpeg
#   Fedora/Arch:   sudo dnf install ffmpeg   /   sudo pacman -S ffmpeg
#   macOS:         brew install ffmpeg
```

## Run

```
python3 host/c5vrx_tui.py
```

Plug the XIAO C5 (via USB-C) and the MS2106 dongle before launching; the TUI
auto-detects both (ESP: VID:PID 303a:1001; dongle: 534d:0021 on Linux via
sysfs, by name on macOS).

## Keys / buttons

| Key / button | Effect |
|---|---|
| `c` / Next ch | Next FPV channel |
| `b` / Next band | Next FPV band |
| `v` / Standard | Cycle NTSC/PAL/AUTO |
| `s` / Scan | Scan every channel, auto-tune to the best |
| `z` / DAC test | Open the DAC self-test walker modal |
| `v` / Start video | Launch/stop the ffplay capture window |
| `q` | Quit |

The status pane updates live from `STATUS`, `HB`, `C5VRX5`, and `RX_LEVEL`
lines parsed out of the serial log. Use the "Send key:" input to drive any
single-char firmware command the on-board `?` help lists.

## Notes

- The MS2106 dongle latches "no signal" if ffplay starts while CVBS is idle.
  The TUI mitigates this: press `Start video` AFTER the receiver is actually
  locked on a transmitter, or open the on-screen menu (via `Z`/DAC-test) first
  so the DAC is actively driving sync.
- Camera video can be colour; only the C5VRX menu is black and white.
- The ESP32-C5 USB Serial/JTAG has no DTR/RTS; opening and closing the port
  from this TUI does NOT reset the board.
