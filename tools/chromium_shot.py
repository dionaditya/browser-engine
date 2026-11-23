import sys
from playwright.sync_api import sync_playwright

url = sys.argv[1] if len(sys.argv) > 1 else "https://en.wikipedia.org/wiki/Main_Page"
out = sys.argv[2] if len(sys.argv) > 2 else "/tmp/wiki_chromium.png"
scroll = int(sys.argv[3]) if len(sys.argv) > 3 else 0

with sync_playwright() as p:
    b = p.chromium.launch(args=["--no-sandbox", "--disable-dev-shm-usage"])
    pg = b.new_page(viewport={"width": 1280, "height": 900})
    pg.goto(url, wait_until="load", timeout=90000)
    pg.wait_for_timeout(2500)
    if scroll:
        pg.evaluate(f"window.scrollTo(0, {scroll})")
        pg.wait_for_timeout(400)
    pg.screenshot(path=out)
    info = pg.evaluate("""() => {
      const q = s => document.querySelector(s);
      const box = e => e ? {x: Math.round(e.getBoundingClientRect().x), y: Math.round(e.getBoundingClientRect().y + window.scrollY),
                            w: Math.round(e.getBoundingClientRect().width), h: Math.round(e.getBoundingClientRect().height)} : null;
      const cs = (e, props) => e ? Object.fromEntries(props.map(k => [k, getComputedStyle(e)[k]])) : null;
      const inp = q('.cdx-text-input__input');
      const icon = q('.cdx-text-input__start-icon');
      const btn = q('.cdx-search-input__end-button');
      return {
        docH: document.documentElement.scrollHeight,
        input: box(inp), icon: box(icon), button: box(btn),
        iconStyle: cs(icon, ['top','left','transform','width','height','backgroundImage','maskImage']),
        inputStyle: cs(inp, ['display','height','borderTopWidth','borderRadius','paddingLeft']),
        btnStyle: cs(btn, ['backgroundColor','borderTopWidth','borderColor','height','padding','borderRadius']),
      };
    }""")
    print(info)
    b.close()
