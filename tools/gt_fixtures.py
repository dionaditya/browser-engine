#!/usr/bin/env python3
"""Capture Chromium ground-truth PNGs for the fixtures and/or the live pages.

Usage: gt_fixtures.py [ref|live|all] [width]
  ref  -> tests/fixtures/baseline/<name>.png  (full-page, deterministic)
  live -> out/baseline/<slug>.png (clip to LIVE_HEIGHT, matches tools/run_fixtures.sh)

Run with LD_LIBRARY_PATH pointing at the extracted chromium deps.
"""
import os
import sys

from playwright.sync_api import sync_playwright

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FIXTURES = [
    "flex-row",
    "flex-col",
    "table",
    "float",
    "inline",
]
LIVE = {
    "bootstrap": ("https://getbootstrap.com/", 2400),
    "wikipedia": ("https://en.wikipedia.org/wiki/Cat", 2600),
    "python": ("https://www.python.org/", 2400),
    "tailwind": ("https://tailwindcss.com/", 2400),
    "webpack": ("https://webpack.js.org/", 2400),
}

which = sys.argv[1] if len(sys.argv) > 1 else "ref"
width = int(sys.argv[2]) if len(sys.argv) > 2 else 1280
VIEW_H = 1200  # fixed so vh-relative layout is identical between runs


def capture(pg, url, out, clip_h):
    pg.goto(url, wait_until="load", timeout=60000)
    pg.wait_for_timeout(700)
    if os.path.isabs(url):
        pg.evaluate("window.scrollTo(0, 0)")
    if clip_h:
        pg.screenshot(path=out, clip={"x": 0, "y": 0, "width": width, "height": min(clip_h, pg.evaluate("document.documentElement.scrollHeight"))})
    else:
        pg.screenshot(path=out, full_page=True)
    size = pg.evaluate("() => [document.documentElement.scrollHeight, document.documentElement.scrollWidth]")
    print("gt", out, "page", size)


with sync_playwright() as p:
    b = p.chromium.launch(args=["--no-sandbox", "--force-device-scale-factor=1", "--hide-scrollbars"])
    pg = b.new_page(viewport={"width": width, "height": VIEW_H}, device_scale_factor=1)
    if which in ("ref", "all"):
        os.makedirs(os.path.join(ROOT, "tests/fixtures/baseline"), exist_ok=True)
        for name in FIXTURES:
            url = "file://" + os.path.join(ROOT, "tests/fixtures", name + ".html")
            capture(pg, url, os.path.join(ROOT, "tests/fixtures/baseline", name + ".png"), 0)
    if which in ("live", "all"):
        os.makedirs(os.path.join(ROOT, "out/baseline"), exist_ok=True)
        for slug, (url, clip_h) in LIVE.items():
            try:
                capture(pg, url, os.path.join(ROOT, "out/baseline", slug + ".ref.png"), clip_h)
            except Exception as e:  # network hiccup: keep going
                print("gt failed", url, e)
    b.close()
