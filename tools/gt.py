#!/usr/bin/env python3
"""Ground-truth capture: render a URL in real Chromium at a fixed width.

Usage: gt.py <url> <out.png> [width] [height]
Used to compare nordwind's output against what a browser actually draws.
"""
import sys
from playwright.sync_api import sync_playwright

url, out = sys.argv[1], sys.argv[2]
width = int(sys.argv[3]) if len(sys.argv) > 3 else 800
height = int(sys.argv[4]) if len(sys.argv) > 4 else 2400

with sync_playwright() as p:
    b = p.chromium.launch(args=["--no-sandbox"])
    pg = b.new_page(viewport={"width": width, "height": height})
    pg.goto(url, wait_until="load", timeout=45000)
    pg.wait_for_timeout(600)
    pg.screenshot(path=out, full_page=False, clip={"x": 0, "y": 0, "width": width, "height": height})
    size = pg.evaluate("() => [document.documentElement.scrollHeight, document.documentElement.scrollWidth]")
    print("gt", out, "page", size)
    b.close()
