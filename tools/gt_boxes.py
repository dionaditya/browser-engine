#!/usr/bin/env python3
"""Print bounding boxes of key elements from a real browser, for comparison.

Usage: gt_boxes.py <url> [width]
"""
import sys, json
from playwright.sync_api import sync_playwright

url = sys.argv[1]
width = int(sys.argv[2]) if len(sys.argv) > 2 else 800

JS = """() => {
  const out = [];
  const walk = (el, depth) => {
    if (depth > 3) return;
    const r = el.getBoundingClientRect();
    if (r.width > 0 || r.height > 0) {
      out.push({tag: el.tagName.toLowerCase(), y: Math.round(r.top*10)/10,
                x: Math.round(r.left*10)/10, w: Math.round(r.width*10)/10,
                h: Math.round(r.height*10)/10, text: (el.textContent||'').trim().slice(0,28)});
    }
    for (const c of el.children) walk(c, depth+1);
  };
  walk(document.body, 0);
  return out;
}"""

with sync_playwright() as p:
    b = p.chromium.launch(args=["--no-sandbox"])
    pg = b.new_page(viewport={"width": width, "height": 900})
    pg.goto(url, wait_until="load", timeout=45000)
    boxes = pg.evaluate(JS)
    for x in boxes:
        print(f"{x['tag']:8s} y={x['y']:7.1f} x={x['x']:6.1f} w={x['w']:6.1f} h={x['h']:6.1f}  {x['text']}")
    b.close()
