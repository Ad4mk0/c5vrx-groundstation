#!/usr/bin/env python3
"""Draw the C5VRX resistor-DAC + MS2106 dongle schematic as a PNG."""
import os
import numpy as np
import matplotlib.pyplot as plt
from matplotlib.patches import FancyBboxPatch, Rectangle
from matplotlib.lines import Line2D

FG = "#1f2937"
MUTED = "#6b7280"
ACCENT = "#0ea5e9"
GND_C = "#374151"
BG = "#ffffff"

plt.rcParams.update({
    "font.family": "DejaVu Sans",
    "font.size": 10,
    "axes.linewidth": 0,
})

fig, ax = plt.subplots(figsize=(13, 8.2), dpi=180)
ax.set_xlim(0, 25)
ax.set_ylim(0, 16)
ax.set_aspect("equal")
ax.set_facecolor(BG)
fig.patch.set_facecolor(BG)
ax.axis("off")

def wire(x0, y0, x1, y1, color=FG, lw=1.4, zorder=2):
    ax.add_line(Line2D([x0, x1], [y0, y1], color=color, lw=lw, zorder=zorder,
                       solid_capstyle="round"))

def dot(x, y, r=0.11, color=FG):
    ax.add_patch(plt.Circle((x, y), r, color=color, zorder=5))

def resistor_h(x, y, w=1.8, h=0.44, label=None):
    """Horizontal resistor, (x,y) = left-center. Label sits above."""
    rect = Rectangle((x, y - h/2), w, h, facecolor="white",
                     edgecolor=FG, lw=1.3, zorder=3)
    ax.add_patch(rect)
    n = 7
    xs = np.linspace(x + 0.12, x + w - 0.12, n*2 + 1)
    ys = [y + (h*0.3 if i % 2 else -h*0.3) for i in range(len(xs))]
    ys[0] = ys[-1] = y
    ax.plot(xs, ys, color=FG, lw=1.0, zorder=4)
    if label:
        ax.text(x + w/2, y + h/2 + 0.18, label, ha="center", va="bottom",
                fontsize=10, color=FG, fontweight="bold")

def resistor_v(x, y, w=1.5, h=0.44, label=None):
    """Vertical resistor, (x,y) = bottom-center. Label sits to the right."""
    rect = Rectangle((x - h/2, y), h, w, facecolor="white",
                     edgecolor=FG, lw=1.3, zorder=3)
    ax.add_patch(rect)
    n = 5
    ys = np.linspace(y + 0.12, y + w - 0.12, n*2 + 1)
    xs = [x + (h*0.3 if i % 2 else -h*0.3) for i in range(len(ys))]
    xs[0] = xs[-1] = x
    ax.plot(xs, ys, color=FG, lw=1.0, zorder=4)
    if label:
        ax.text(x + h/2 + 0.22, y + w/2, label, ha="left", va="center",
                fontsize=10, color=FG, fontweight="bold")

def gnd(x, y):
    wire(x, y, x, y - 0.3, color=GND_C)
    for i, w_ in enumerate([0.7, 0.46, 0.24]):
        ax.add_line(Line2D([x - w_/2, x + w_/2], [y - 0.3 - i*0.16]*2,
                           color=GND_C, lw=1.4))

def block(x, y, w, h, title, lines=None):
    box = FancyBboxPatch((x, y), w, h,
                         boxstyle="round,pad=0.05,rounding_size=0.25",
                         facecolor="#f8fafc", edgecolor=FG, lw=1.5, zorder=1)
    ax.add_patch(box)
    ax.text(x + w/2, y + h - 0.5, title, ha="center", va="top",
            fontsize=12, fontweight="bold", color=FG)
    if lines:
        for i, ln in enumerate(lines):
            ax.text(x + w/2, y + h - 1.15 - i*0.45, ln, ha="center", va="top",
                    fontsize=9, color=MUTED)

# ---- XIAO C5 block (left) ----
CHIP_X, CHIP_Y, CHIP_W, CHIP_H = 0.5, 2.5, 4.4, 12.0
block(CHIP_X, CHIP_Y, CHIP_W, CHIP_H, "XIAO ESP32-C5")
# subtitle positioned LOW so it doesn't collide with D9 row
ax.text(CHIP_X + CHIP_W/2, CHIP_Y + 1.1, "stock Twotoz/C5VRX",
        ha="center", va="top", fontsize=9, color=MUTED)
ax.text(CHIP_X + CHIP_W/2, CHIP_Y + 0.65, "firmware · 5.8 GHz",
        ha="center", va="top", fontsize=9, color=MUTED)

# Six DAC pins: (name, y, bit label, R value)
pins = [
    ("D9", 12.7, "bit 5 (MSB)", "240 Ω"),
    ("D8", 11.3, "bit 4",       "470 Ω"),
    ("D7",  9.9, "bit 3",       "1.0 kΩ"),
    ("D6",  8.5, "bit 2",       "2.0 kΩ"),
    ("D5",  7.1, "bit 1",       "3.9 kΩ"),
    ("D4",  5.7, "bit 0 (LSB)", "8.2 kΩ"),
]
PIN_X = CHIP_X + CHIP_W         # 4.9  — chip right edge, where pins sit
RES_X = 8.0                     # resistor left edge
RES_W = 1.8
SUM_X = 13.5                    # summing bus x

# ---- pin pads, bit labels, wires, resistors ----
for name, y, bit, rval in pins:
    # pin pad (black square on chip edge)
    ax.add_patch(Rectangle((PIN_X - 0.25, y - 0.18), 0.4, 0.36,
                 facecolor=FG, edgecolor=FG, zorder=4))
    # pin label to the LEFT of the pad (inside the block)
    ax.text(PIN_X - 0.45, y, name, ha="right", va="center",
            fontsize=11, color=FG, fontweight="bold")
    # bit label to the RIGHT of the pad (outside block, before the wire)
    ax.text(PIN_X + 0.4, y + 0.3, bit, ha="left", va="bottom",
            fontsize=8.5, color=MUTED, style="italic")
    # wire from pin to resistor
    wire(PIN_X + 0.15, y, RES_X, y, color=ACCENT, lw=1.6)
    # resistor with value above
    resistor_h(RES_X, y, w=RES_W, label=rval)
    # wire from resistor to summing bus
    wire(RES_X + RES_W, y, SUM_X, y, color=ACCENT, lw=1.6)
    # join dot on bus
    dot(SUM_X, y, r=0.1, color=ACCENT)

# GND pin on chip (just labeled; not wired in this diagram — dongle has its own GND return)
ax.add_patch(Rectangle((PIN_X - 0.25, 3.8 - 0.18), 0.4, 0.36,
             facecolor=FG, edgecolor=FG, zorder=4))
ax.text(PIN_X - 0.45, 3.8, "GND", ha="right", va="center",
        fontsize=11, color=FG, fontweight="bold")
# GND wire exits to the right and runs under everything to dongle's G pad
GND_Y = 3.8
wire(PIN_X + 0.15, GND_Y, 20.0, GND_Y, color=GND_C, lw=1.4)
ax.text(9.0, GND_Y - 0.2, "GND return", ha="center", va="top",
        fontsize=9, color=MUTED, style="italic")

# ---- vertical summing bus (extends above D9 so take-off has a clear row) ----
TOP_Y = pins[0][1]
BOT_Y = pins[-1][1]
TAKE_Y = TOP_Y + 0.6            # a hair above D9 row; clears dongle title
wire(SUM_X, TAKE_Y, SUM_X, BOT_Y, color=ACCENT, lw=2.0)
dot(SUM_X, TAKE_Y, r=0.1, color=ACCENT)

# node label (above the take-off, out of all wire paths)
ax.text(SUM_X - 0.3, TAKE_Y + 0.25, "CVBS summing node",
        ha="right", va="bottom", fontsize=10, color=FG, fontweight="bold")

# ---- CVBS take-off to dongle ----
wire(SUM_X, TAKE_Y, 20.0, TAKE_Y, color=ACCENT, lw=2.0)
ax.text((SUM_X + 20.0)/2, TAKE_Y + 0.25, "CVBS",
        ha="center", va="bottom", fontsize=11, color=ACCENT, fontweight="bold")

# ---- load resistor: hangs below the bottom of the bus down to GND ----
LOAD_TOP = BOT_Y - 0.1
LOAD_BOT = LOAD_TOP - 1.6
wire(SUM_X, BOT_Y, SUM_X, LOAD_TOP, color=ACCENT)
resistor_v(SUM_X, LOAD_BOT, w=1.4, label="200 Ω load")
wire(SUM_X, LOAD_BOT, SUM_X, LOAD_BOT - 0.4, color=GND_C)
gnd(SUM_X, LOAD_BOT - 0.4)

# ---- MS2106 dongle (right) ----
DONG_X, DONG_Y, DONG_W, DONG_H = 20.0, 2.5, 3.5, 12.0
block(DONG_X, DONG_Y, DONG_W, DONG_H, "MS2106")
ax.text(DONG_X + DONG_W/2, DONG_Y + 1.1, "generic capture",
        ha="center", va="top", fontsize=9, color=MUTED)
ax.text(DONG_X + DONG_W/2, DONG_Y + 0.65, "dongle · 534d:0021",
        ha="center", va="top", fontsize=9, color=MUTED)

# Dongle pads: (name, y, connected?)
pads = [
    ("AV", TAKE_Y, True),       # signal — topmost pad
    ("5V", 11.5, False),
    ("A2",  9.5, False),
    ("D",   7.0, False),
    ("G",  GND_Y, True),        # ground return
]

for name, y, active in pads:
    col = ACCENT if (active and name == "AV") else (GND_C if active else MUTED)
    ax.add_patch(Rectangle((DONG_X - 0.15, y - 0.22), 0.4, 0.44,
                 facecolor=col, edgecolor=col, zorder=4))
    ax.text(DONG_X + 0.45, y, name, ha="left", va="center",
            fontsize=11,
            color=FG if active else MUTED,
            fontweight="bold" if active else "normal")

# USB arrow out of dongle
USB_Y = 8.0
wire(DONG_X + DONG_W, USB_Y, DONG_X + DONG_W + 0.4, USB_Y, color=FG, lw=2.0)
ax.annotate("", xy=(DONG_X + DONG_W + 0.6, USB_Y),
            xytext=(DONG_X + DONG_W + 0.2, USB_Y),
            arrowprops=dict(arrowstyle="->", color=FG, lw=2.0))
ax.text(DONG_X + DONG_W + 0.3, USB_Y - 0.4, "USB",
        ha="left", va="top", fontsize=10, color=FG, fontweight="bold")
ax.text(DONG_X + DONG_W + 0.3, USB_Y - 0.9, "→ /dev/video4",
        ha="left", va="top", fontsize=8.5, color=MUTED, style="italic")

# ---- title ----
ax.text(12.0, 15.3, "C5VRX groundstation — resistor-DAC CVBS → MS2106 dongle",
        ha="center", va="bottom", fontsize=13.5, fontweight="bold", color=FG)
ax.text(12.0, 15.0,
        "6-bit binary-weighted DAC on D4…D9  ·  200 Ω load  ·  composite video, colour passes through",
        ha="center", va="top", fontsize=10, color=MUTED, style="italic")

# ---- expected levels caption below chart ----
cap_y = 1.1
ax.text(0.5, cap_y + 0.5,
        "Expected CVBS levels (relative to GND, ALL=0x3F → 2047 mV):",
        ha="left", va="bottom", fontsize=9.5, fontweight="bold", color=FG)
levels = [
    "BIT0  31 mV", "BIT1  64 mV", "BIT2 125 mV",
    "BIT3 251 mV", "BIT4 533 mV", "BIT5 1044 mV",
]
for i, t in enumerate(levels):
    col = i % 3
    row = i // 3
    ax.text(0.5 + col * 3.6, cap_y - row * 0.45, t,
            ha="left", va="center", fontsize=9, color=MUTED,
            family="DejaVu Sans Mono")

out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "schematic.png")
os.makedirs(os.path.dirname(out), exist_ok=True)
fig.savefig(out, dpi=180, bbox_inches="tight", facecolor=BG)
print("wrote", out)
