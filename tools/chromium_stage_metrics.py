"""Chromium's own style/layout numbers for the pages nordwind is measured on.

Uses CDP Performance.getMetrics, which reports cumulative RecalcStyleDuration /
LayoutDuration / ScriptDuration in seconds for the page's lifetime. Same page,
same 1280x900 viewport, same cold profile.
"""
import json
import sys
from playwright.sync_api import sync_playwright

urls = [
    "https://getbootstrap.com/",
    "https://en.wikipedia.org/wiki/Cairo_(graphics)",
    "https://www.python.org/",
]

with sync_playwright() as p:
    browser = p.chromium.launch(headless=True)
    for url in urls:
        ctx = browser.new_context(viewport={"width": 1280, "height": 900})
        page = ctx.new_page()
        cdp = ctx.new_cdp_session(page)
        cdp.send("Performance.enable")
        page.goto(url, wait_until="load", timeout=90000)
        page.wait_for_timeout(1500)
        m = {x["name"]: x["value"] for x in cdp.send("Performance.getMetrics")["metrics"]}
        # Force a scroll so a lazy frame is produced, then read the counters again.
        page.mouse.wheel(0, 600)
        page.wait_for_timeout(600)
        m2 = {x["name"]: x["value"] for x in cdp.send("Performance.getMetrics")["metrics"]}
        print("==", url)
        print("  recalc style %.0f ms | layout %.0f ms | script %.0f ms | task %.0f ms"
              % (m.get("RecalcStyleDuration", 0) * 1000, m.get("LayoutDuration", 0) * 1000,
                 m.get("ScriptDuration", 0) * 1000, m.get("TaskDuration", 0) * 1000))
        print("  after 600px scroll: +style %.0f ms | +layout %.0f ms"
              % ((m2.get("RecalcStyleDuration", 0) - m.get("RecalcStyleDuration", 0)) * 1000,
                 (m2.get("LayoutDuration", 0) - m.get("LayoutDuration", 0)) * 1000))
        print("  nodes %s layouts %s"
              % (int(m.get("Nodes", 0)), int(m.get("LayoutCount", 0))))
        ctx.close()
    browser.close()
