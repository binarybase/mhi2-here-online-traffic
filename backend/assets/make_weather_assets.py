#!/usr/bin/env python3
"""Build the static PNGs for the local Audi connect weather page (rhmi_weather).

Output (default backend/build/weather/, deployed to /mnt/app/armle/etc/weather/):
  radar_base.png    598x378 dark map of the ČHMÚ radar panel (EPSG:3857,
                    lon 11.267-19.624, lat 48.047-51.458): Natural Earth 1:50m
                    country borders (public domain) with town labels
  radar_legend.png  horizontal colour scale sampled from ČHMÚ's scl-dbz-mmh.png
  <icon>.png        104 px weather icons rendered from Meteocons (MIT,
                    @iconify-json/meteocons, "-fill" style)

Needs network, Pillow and rsvg-convert (brew install librsvg).
Usage: python3 assets/make_weather_assets.py [out_dir]
"""
import io
import json
import math
import os
import re
import subprocess
import sys
import tarfile
import tempfile
import urllib.request

from PIL import Image, ImageDraw, ImageFont

OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "..", "build", "weather")
UA = {"User-Agent": "mhi2-weather-assets/1.0 (personal head-unit project)"}

# Radar panel (see rhmi_weather.cpp).
W, E, S, N = 11.267, 19.624, 48.047, 51.458
PX_W, PX_H = 598, 378
OVERSAMPLE = 3  # draw at 3x, downscale for anti-aliased borders

TOWNS = [  # (name, lat, lon)
    ("Praha", 50.0755, 14.4378), ("Brno", 49.1951, 16.6068), ("Ostrava", 49.8209, 18.2625),
    ("Plzeň", 49.7384, 13.3736), ("Liberec", 50.7663, 15.0543), ("Olomouc", 49.5938, 17.2509),
    ("Č. Budějovice", 48.9745, 14.4743), ("Hradec Králové", 50.2104, 15.8252),
    ("Ústí n. L.", 50.6607, 14.0323), ("Pardubice", 50.0343, 15.7812), ("Zlín", 49.2265, 17.6707),
    ("Jihlava", 49.3961, 15.5912), ("Karlovy Vary", 50.2319, 12.8720),
    ("Dresden", 51.0504, 13.7373), ("Wrocław", 51.1079, 17.0385), ("Katowice", 50.2649, 19.0238),
    ("Wien", 48.2082, 16.3738), ("Bratislava", 48.1486, 17.1077), ("Linz", 48.3069, 14.2858),
    ("Nürnberg", 49.4521, 11.0767),
]

ICONS = [
    "clear-day", "clear-night", "partly-cloudy-day", "partly-cloudy-night", "overcast",
    "fog-day", "fog-night", "drizzle", "sleet", "rain", "snow",
    "partly-cloudy-day-rain", "partly-cloudy-night-rain", "partly-cloudy-day-snow",
    "partly-cloudy-night-snow", "thunderstorms-day", "thunderstorms-night", "hail",
]
NATURAL_EARTH = ("https://raw.githubusercontent.com/nvkelso/natural-earth-vector/v5.1.2/"
                 "geojson/ne_50m_admin_0_countries.geojson")
METEOCONS_TGZ = "https://registry.npmjs.org/@iconify-json/meteocons/-/meteocons-1.2.5.tgz"
CHMI_LEGEND = "https://opendata.chmi.cz/meteorology/weather/radar/scl/scl-dbz-mmh.png"


def get(url):
    with urllib.request.urlopen(urllib.request.Request(url, headers=UA), timeout=60) as r:
        return r.read()


def merc_y(lat):
    return math.log(math.tan(math.pi / 4 + math.radians(lat) / 2))


def to_px(lat, lon, scale=1):
    """Panel pixel coordinates (Web Mercator, same as the ČHMÚ composite)."""
    x = (lon - W) / (E - W) * PX_W
    y = (merc_y(N) - merc_y(lat)) / (merc_y(N) - merc_y(S)) * PX_H
    return x * scale, y * scale


def font(size, bold=False):
    for f in ("/System/Library/Fonts/Supplemental/Arial Bold.ttf" if bold else "/System/Library/Fonts/Supplemental/Arial.ttf",
              "/Library/Fonts/Arial Unicode.ttf"):
        if os.path.exists(f):
            return ImageFont.truetype(f, size)
    return ImageFont.load_default()


def basemap():
    world = json.loads(get(NATURAL_EARTH))
    k = OVERSAMPLE
    big = Image.new("RGB", (PX_W * k, PX_H * k), (14, 14, 16))
    d = ImageDraw.Draw(big)
    rings = []  # (is_czechia, [(x, y), ...])
    for feat in world["features"]:
        geom = feat["geometry"]
        if not geom:
            continue
        polys = geom["coordinates"] if geom["type"] == "MultiPolygon" else [geom["coordinates"]]
        cz = feat["properties"].get("ISO_A3") == "CZE"
        for poly in polys:
            ring = poly[0]
            lons = [p[0] for p in ring]
            lats = [p[1] for p in ring]
            if max(lons) < W - 3 or min(lons) > E + 3 or max(lats) < S - 3 or min(lats) > N + 3:
                continue
            rings.append((cz, [to_px(lat, lon, k) for lon, lat in ring]))
    for cz, pts in rings:
        d.polygon(pts, fill=(40, 40, 44) if cz else (28, 28, 31))
    for cz, pts in rings:
        if not cz:
            d.line(pts + [pts[0]], fill=(85, 85, 92), width=k)
    for cz, pts in rings:
        if cz:
            d.line(pts + [pts[0]], fill=(150, 150, 160), width=2 * k)
    img = big.resize((PX_W, PX_H), Image.LANCZOS)
    d = ImageDraw.Draw(img)
    f_town = font(13)
    for name, lat, lon in TOWNS:
        px, py = to_px(lat, lon)
        if not (4 <= px <= PX_W - 4 and 4 <= py <= PX_H - 4):
            continue
        d.ellipse((px - 2, py - 2, px + 2, py + 2), fill=(200, 200, 200))
        tw = d.textlength(name, font=f_town)
        tx = px + 5 if px + 5 + tw < PX_W - 2 else px - 5 - tw
        d.text((tx, py - 8), name, font=f_town, fill=(175, 175, 175))
    img.save(os.path.join(OUT, "radar_base.png"), optimize=True)


def legend():
    src = Image.open(io.BytesIO(get(CHMI_LEGEND))).convert("RGB")
    # ČHMÚ's scale: 15 dBZ bands of 15 px from y=11, 60 dBZ (top) to 4 dBZ;
    # thin grey lines inside some bands are its mm/h tick marks.
    colours = [src.getpixel((2, 11 + 15 * b + 7)) for b in range(15)][::-1]  # 4 .. 60 dBZ
    w, h, bar = PX_W, 34, 14
    img = Image.new("RGB", (w, h), (0, 0, 0))
    d = ImageDraw.Draw(img)
    seg = (w - 80) / len(colours)
    for i, c in enumerate(colours):
        d.rectangle((int(i * seg), 0, int((i + 1) * seg) - 1, bar), fill=c)
    f = font(12)
    for dbz, text in ((8, "0,1"), (24, "1"), (40, "10"), (56, "100 mm/h")):
        x = int((dbz - 4) / 4 * seg)
        d.line((x, bar, x, bar + 4), fill=(180, 180, 180))
        d.text((x - 3, bar + 5), text, font=f, fill=(180, 180, 180))
    d.text((w - 74, 1), "ČHMÚ radar", font=f, fill=(140, 140, 140))
    img.save(os.path.join(OUT, "radar_legend.png"), optimize=True)


def icons():
    with tempfile.TemporaryDirectory() as tmp:
        with tarfile.open(fileobj=io.BytesIO(get(METEOCONS_TGZ)), mode="r:gz") as t:
            data = json.load(t.extractfile("package/icons.json"))
        size = data.get("width", 512)
        for name in ICONS:
            icon = data["icons"].get(name + "-fill") or data["icons"][name]
            # Meteocons are SMIL-animated: drops/flakes start at opacity 0 and
            # fade in. For a still image drop the animations and those
            # start states, so the elements are drawn in their rest position.
            body = re.sub(r"<animate(Transform)?\b[^>]*/>", "", icon["body"])
            body = re.sub(r"<animate(Transform)?\b[^>]*>.*?</animate(Transform)?>", "", body, flags=re.S)
            body = body.replace(' opacity="0"', "")
            svg = '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 %d %d">%s</svg>' % (size, size, body)
            src = os.path.join(tmp, name + ".svg")
            with open(src, "w") as fh:
                fh.write(svg)
            subprocess.run(["rsvg-convert", "-w", "104", "-h", "104", "-o", os.path.join(OUT, name + ".png"), src],
                           check=True)


def main():
    os.makedirs(OUT, exist_ok=True)
    icons()
    basemap()
    legend()
    total = sum(os.path.getsize(os.path.join(OUT, f)) for f in os.listdir(OUT))
    print("wrote %d files (%d KB) to %s" % (len(os.listdir(OUT)), total // 1024, os.path.abspath(OUT)))


if __name__ == "__main__":
    main()
