#!/usr/bin/env python3
"""
render_push.py — PC-side renderer for peek-mqtt.

Pillow draws the text with a real TrueType font, auto-sizes to fit, dithers
down to 1 bpp, packs into the Xteink X3's native framebuffer layout, and
publishes the raw 52272 bytes to the MQTT raw topic. The device just memcpys
the payload into its framebuffer and does a full refresh — zero on-device
font engine involved.

Pattern lifted from marigold-os/flowe-os/papyrix: PC-rasterize for quality,
device-blit for speed.

Usage:
    python render_push.py "Card: 7 of hearts"
    python render_push.py --font arialbd.ttf --save preview.png "Hello"

Env (overridable):
    PEEK_MQTT_HOST   broker.hivemq.com
    PEEK_MQTT_PORT   1883
    PEEK_MQTT_RAW_TOPIC  peek/raw/thetank41
    PEEK_FONT_PATH   C:/Windows/Fonts/segoeuib.ttf
"""
from __future__ import annotations
import argparse, os, sys
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

# Panel: physical 792 x 528, logical portrait 528 x 792.
PHYS_W, PHYS_H = 792, 528
LOG_W,  LOG_H  = 528, 792         # how we draw the image (portrait)
FB_SIZE        = PHYS_W * PHYS_H // 8   # 52272 bytes

# Default font — Segoe UI Bold ships with Windows, falls back if missing.
DEFAULT_FONTS = [
    os.environ.get("PEEK_FONT_PATH", ""),
    "C:/Windows/Fonts/segoeuib.ttf",
    "C:/Windows/Fonts/arialbd.ttf",
    "C:/Windows/Fonts/calibrib.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
]

def pick_font_path() -> str:
    for p in DEFAULT_FONTS:
        if p and Path(p).exists():
            return p
    sys.exit("no TrueType font found; set PEEK_FONT_PATH")

def wrap_lines(draw: ImageDraw.ImageDraw, text: str, font: ImageFont.FreeTypeFont, max_w: int):
    words = text.replace("\n", " \n ").split(" ")
    lines, cur = [], ""
    for w in words:
        if w == "\n":
            if cur: lines.append(cur); cur = ""
            continue
        cand = (cur + " " + w).strip() if cur else w
        if draw.textlength(cand, font=font) <= max_w: cur = cand
        else:
            if cur: lines.append(cur)
            cur = w
    if cur: lines.append(cur)
    return lines

def fit_font(text: str, font_path: str, max_w: int, max_h: int,
             min_pt: int = 24, max_pt: int = 200) -> tuple[ImageFont.FreeTypeFont, list[str]]:
    """Binary-search the largest font size whose wrapped text fits (w,h)."""
    tmp = Image.new("L", (10, 10)); d = ImageDraw.Draw(tmp)
    best = None
    lo, hi = min_pt, max_pt
    while lo <= hi:
        mid = (lo + hi) // 2
        try: f = ImageFont.truetype(font_path, mid)
        except OSError: sys.exit(f"cannot open font {font_path}")
        lines = wrap_lines(d, text, f, max_w)
        # vertical check with generous 1.25x line height
        ascent, descent = f.getmetrics()
        line_h = int((ascent + descent) * 1.25)
        total_h = len(lines) * line_h
        longest = max((d.textlength(ln, font=f) for ln in lines), default=0)
        if longest <= max_w and total_h <= max_h:
            best = (f, lines); lo = mid + 1
        else:
            hi = mid - 1
    if best is None:
        f = ImageFont.truetype(font_path, min_pt)
        best = (f, wrap_lines(d, text, f, max_w))
    return best

def render_logical(text: str, font_path: str, margin: int = 24) -> Image.Image:
    img  = Image.new("L", (LOG_W, LOG_H), 255)  # white
    draw = ImageDraw.Draw(img)
    font, lines = fit_font(text, font_path,
                           max_w=LOG_W - 2 * margin,
                           max_h=LOG_H - 2 * margin)
    ascent, descent = font.getmetrics()
    line_h = int((ascent + descent) * 1.25)
    total_h = len(lines) * line_h
    y = (LOG_H - total_h) // 2
    for ln in lines:
        w = draw.textlength(ln, font=font)
        x = (LOG_W - w) // 2
        draw.text((x, y), ln, font=font, fill=0)
        y += line_h
    return img

def logical_to_raw(img: Image.Image) -> bytes:
    """Turn a 528x792 L-mode logical-portrait image into 52272 raw bytes
    matching the device's physical framebuffer layout:
      - physical is 792x528 (landscape); phys[py, px] = logical[py, px]
        (per the device's EPD_ROT=270 pixel mapping: px = logical_y, py = logical_x)
      - panel sendPlane() reverses rows, so pre-flip top<->bottom here.
      - 1 bpp, MSB-first, 1 = white, no row padding (792 is a multiple of 8).
    """
    assert img.size == (LOG_W, LOG_H), f"expected {LOG_W}x{LOG_H}, got {img.size}"
    # Threshold to 1-bit. Everything <128 goes black (0), else white (1).
    bw = img.point(lambda v: 255 if v >= 128 else 0, mode="1")
    # Logical portrait -> physical landscape. See docstring.
    phys = bw.transpose(Image.Transpose.TRANSPOSE)  # (W,H) 792x528
    # Counter the panel's row-reversal in sendPlane().
    phys = phys.transpose(Image.Transpose.FLIP_TOP_BOTTOM)
    raw  = phys.tobytes()
    assert len(raw) == FB_SIZE, f"packed {len(raw)} bytes, expected {FB_SIZE}"
    return raw

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("text", nargs="+", help="text to render")
    ap.add_argument("--font", default=None)
    ap.add_argument("--host", default=os.environ.get("PEEK_MQTT_HOST", "broker.hivemq.com"))
    ap.add_argument("--port", type=int, default=int(os.environ.get("PEEK_MQTT_PORT", "1883")))
    ap.add_argument("--topic", default=os.environ.get("PEEK_MQTT_RAW_TOPIC", "peek/raw/thetank41"))
    ap.add_argument("--save", help="also save the rendered PNG here for inspection")
    ap.add_argument("--no-publish", action="store_true", help="render only, don't publish")
    args = ap.parse_args()

    text = " ".join(args.text)
    font_path = args.font or pick_font_path()
    print(f"[render] font={font_path}  text={text!r}")

    img = render_logical(text, font_path)
    if args.save:
        img.save(args.save); print(f"[render] saved preview: {args.save}")
    raw = logical_to_raw(img)
    print(f"[render] packed {len(raw)} bytes for physical {PHYS_W}x{PHYS_H}")

    if args.no_publish:
        return

    import paho.mqtt.client as mqtt
    import time
    done = {"ok": False}
    def on_pub(c, u, mid, *a, **kw): done["ok"] = True
    c = mqtt.Client(client_id="peek-render-pusher")
    c.on_publish = on_pub
    c.connect(args.host, args.port, keepalive=30)
    c.loop_start()
    info = c.publish(args.topic, raw, qos=1, retain=True)
    for _ in range(60):
        if done["ok"]: break
        time.sleep(0.1)
    c.loop_stop(); c.disconnect()
    print(f"[mqtt] published to {args.host}:{args.port} {args.topic}  "
          f"({'ok retained' if done['ok'] else 'TIMEOUT'})")

if __name__ == "__main__":
    main()
