import sys, json
from playwright.sync_api import sync_playwright

url = sys.argv[1] if len(sys.argv) > 1 else "https://en.wikipedia.org/wiki/Main_Page"
sels = [".vector-header-container", ".vector-header", ".vector-header-start",
        ".vector-search-box-vue", ".vector-typeahead-search-container",
        ".cdx-search-input", ".cdx-text-input", ".cdx-text-input__input",
        ".cdx-text-input__start-icon", ".cdx-search-input__end-button",
        ".mw-logo", ".vector-header-end", ".vector-sticky-header"]
with sync_playwright() as p:
    b = p.chromium.launch(args=["--no-sandbox", "--disable-dev-shm-usage"])
    pg = b.new_page(viewport={"width": 1280, "height": 900})
    pg.goto(url, wait_until="load", timeout=90000)
    pg.wait_for_timeout(2000)
    out = pg.evaluate("""(sels) => sels.map(s => {
        const e = document.querySelector(s);
        if (!e) return [s, null];
        const r = e.getBoundingClientRect();
        const c = getComputedStyle(e);
        return [s, {x: Math.round(r.x), y: Math.round(r.y), w: Math.round(r.width),
                    h: Math.round(r.height), display: c.display, flex: c.flex,
                    margin: c.margin, padding: c.padding, position: c.position,
                    border: c.borderTopWidth}];
    })""", sels)
    for s, v in out:
        print(s, v)
    b.close()
