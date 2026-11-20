#!/usr/bin/env python3
"""Print how a real browser breaks a paragraph into lines (for wrapping diffing).

Usage: gt_lines.py <url> <selector>
"""
import sys
from playwright.sync_api import sync_playwright

url, sel = sys.argv[1], sys.argv[2]
JS = """(sel) => {
  const el = document.querySelector(sel);
  if (!el) return ['(no element)'];
  const node = el.firstChild;
  const text = node.textContent;
  const lines = [];
  let start = 0, lastTop = null, cur = '';
  for (let i = 0; i < text.length; i++) {
    const r = document.createRange();
    r.setStart(node, i); r.setEnd(node, i + 1);
    const rect = r.getBoundingClientRect();
    if (lastTop === null) lastTop = rect.top;
    if (Math.abs(rect.top - lastTop) > 1) { lines.push(cur.trim()); cur = ''; lastTop = rect.top; }
    cur += text[i];
  }
  if (cur.trim()) lines.push(cur.trim());
  return lines;
}"""

with sync_playwright() as p:
    b = p.chromium.launch(args=["--no-sandbox"])
    pg = b.new_page(viewport={"width": 800, "height": 900})
    pg.goto(url, wait_until="load", timeout=45000)
    for i, line in enumerate(pg.evaluate(JS, sel)):
        print(f"{i}: {line}")
    b.close()
