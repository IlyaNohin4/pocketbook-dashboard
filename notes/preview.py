#!/usr/bin/env python3
"""
Renders a static PNG preview of the Notes app's list screen, mirroring the
layout math in main.c's draw_list() as closely as possible (same screen
size, same margin/row_h/header_h formulas, same font sizes), so we can
iterate on layout/sizing without a full device round-trip. Not pixel-
perfect (grayscale e-ink dithering, exact glyph metrics on-device may
differ slightly) but close enough to catch layout/sizing mistakes fast.
"""
from PIL import Image, ImageDraw, ImageFont

SCREEN_W, SCREEN_H = 1072, 1448
PANEL_H = 60  # approximate system status bar height, device confirms real PanelHeight()

FONT_DIR = "/usr/share/fonts/truetype/liberation/"
font_title = ImageFont.truetype(FONT_DIR + "LiberationSans-Bold.ttf", SCREEN_W // 20)
font_row = ImageFont.truetype(FONT_DIR + "LiberationSans-Regular.ttf", SCREEN_W // 22)
font_small = ImageFont.truetype(FONT_DIR + "LiberationSans-Regular.ttf", SCREEN_W // 28)

BLACK = (0, 0, 0)
WHITE = (255, 255, 255)
DGRAY = (0x55, 0x55, 0x55)
STATUSBAR_BG = (235, 235, 235)

img = Image.new("RGB", (SCREEN_W, SCREEN_H), WHITE)
d = ImageDraw.Draw(img)

# fake system status bar, just to show where our content starts
d.rectangle([0, 0, SCREEN_W, PANEL_H], fill=STATUSBAR_BG)
d.text((20, 15), "Sat 12:16", font=font_small, fill=BLACK)
d.text((SCREEN_W - 150, 15), "Wi-Fi  100%", font=font_small, fill=BLACK)
d.line([0, PANEL_H, SCREEN_W, PANEL_H], fill=(150, 150, 150), width=1)

top = PANEL_H
margin = SCREEN_W // 24
header_h = SCREEN_H // 18
row_h = SCREEN_H // 13


def text_h(font):
    bbox = font.getbbox("Ag")
    return bbox[3] - bbox[1]


def vcenter(y0, h, font):
    fh = text_h(font)
    return y0 + (h - fh) // 2


# header
title = "NOTES"
tw = d.textlength(title, font=font_title)
d.text(((SCREEN_W - tw) / 2, vcenter(top, header_h, font_title)), title, font=font_title, fill=BLACK)

plus_w = SCREEN_W // 10
pw = d.textlength("+", font=font_title)
d.text((SCREEN_W - plus_w + (plus_w - pw) / 2, vcenter(top, header_h, font_title)), "+", font=font_title, fill=BLACK)

d.line([0, top + header_h, SCREEN_W, top + header_h], fill=BLACK, width=2)

list_top = top + header_h

# sample notes
notes = [
    "Buy soldering flux for the headunit board",
    "Ask about Lviv dorm application deadline",
    "B16B block - check decking height tolerances",
    "(empty note)",
]

accessory_w = SCREEN_W // 10

for i, title_text in enumerate(notes):
    ry = list_top + i * row_h
    d.text((margin, vcenter(ry, row_h, font_row)), title_text, font=font_row, fill=BLACK)
    dots_w = d.textlength("...", font=font_small)
    dots_x = SCREEN_W - accessory_w + (accessory_w - dots_w) / 2
    d.text((dots_x, vcenter(ry, row_h, font_small)), "...", font=font_small, fill=DGRAY)
    d.line([0, ry + row_h, SCREEN_W, ry + row_h], fill=BLACK, width=1)

# bottom nav bar
by = SCREEN_H - row_h
d.line([0, by, SCREEN_W, by], fill=BLACK, width=2)
label = f"{len(notes)} NOTES"
lw = d.textlength(label, font=font_small)
d.text(((SCREEN_W - lw) / 2, vcenter(by, row_h, font_small)), label, font=font_small, fill=BLACK)

img.save("/home/claude/pocketbook-apps/notes/preview.png")
print("wrote preview.png")
